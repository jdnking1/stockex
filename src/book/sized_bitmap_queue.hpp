#pragma once

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "book/concepts.hpp"
#include "book/config.hpp"
#include "utils/intrusive_pool.hpp"

namespace stockex::book {

/// Order queue as a list of chunks of N orders, like ChunkQueue<N>, that counts nothing.
/// Everything is read from each chunk's bitmap of live slots, one word per 64 of them:
///   next free slot      the one after the last live order
///   chunk full          its last slot is live
///   chunk has no order  every word is 0
///   queue empty         its only chunk has no order
///
/// With no count of orders in the queue, a cancel that leaves other orders in its chunk
/// is done there: removeInPlace() never looks at the queue, nor the book at the level.
///
/// A cancel of the last order of a chunk also gives its slot back. Time priority holds, as
/// every live order is still in a slot before it, and a stale reference to the slot is
/// refused by the order's id.
///
/// This is BitmapQueue for any chunk size, to measure what the size alone changes. The engine
/// uses BitmapQueue, which stays as it is: its code must not move because of a benchmark.
/// SizedBitmapQueue<64> does the same work, and tells how much of a difference between two
/// sizes comes from the generic code. Up to 64 the header and the first two orders share a
/// cache line.
///
/// The book fills the rest of a level with fill() once a match has gone deep: one loop over
/// the orders of a chunk, which writes each word of the bitmap back once it is done with it.
///
/// Invariant: only the last chunk may hold no live order, so a queue with orders starts
/// with a chunk that has one. pop() has to follow a front() with no remove() in between,
/// as it does in OrderBook::match().
template <std::size_t N> class SizedBitmapQueue {
  static constexpr std::size_t kBits = N < 64 ? N : 64;  // slots per word
  static constexpr std::size_t kWords = N / kBits;
  static_assert(N >= 1 && N % kBits == 0, "a chunk of more than 64 orders fills whole words");
  static constexpr bool kOneWord = kWords == 1;

public:
  static constexpr std::size_t kChunkSize = N;
  static constexpr std::size_t kFillsBeforeSweep = 128;  // see FillingQueue

  struct alignas(64) Chunk {
    // one bit per slot that holds a live order; 0 in a free chunk
    std::conditional_t<kOneWord, std::uint64_t, std::array<std::uint64_t, kWords>> live{};
    Chunk *next{};  // in its queue; in the pool's free list while it is free
    Chunk *prev{};
    void *owner{};
    std::array<BasicOrder, N> orders;
  };
  static_assert(N != 64 || sizeof(Chunk) == 17 * 64);

  struct Handle {
    Chunk *chunk_{};
    std::size_t index_{};
  };

  /// The chunk pool shared by every queue of a book: one chunk per possible level (both sides)
  /// plus room for every live order at chunks a quarter full. That is twice BitmapQueue's, as a
  /// larger chunk stays longer for a few orders left in it.
  struct Context : utils::IntrusivePool<Chunk> {
    explicit Context(std::size_t chunks) : utils::IntrusivePool<Chunk>{chunks} { assert(chunks <= kNoRef / N); }
    explicit Context(const BookConfig &cfg)
        : Context{cfg.queueCapacity ? cfg.queueCapacity : 2 * cfg.maxLevelsPerSide + 4 * cfg.maxOrders / N} {}

    [[nodiscard]] auto ref(Handle h) const noexcept -> OrderRef {
      return static_cast<OrderRef>(this->indexOf(h.chunk_) * N + h.index_);
    }
    [[nodiscard]] auto find(OrderRef r, OrderId id) noexcept -> Handle {
      if (r / N >= this->capacity()) [[unlikely]]
        return {};
      const Handle h{this->at(r / N), r % N};
      return isLive(h) && get(h)->orderId_ == id ? h : Handle{};
    }
  };

  explicit SizedBitmapQueue(Context &ctx, void *owner = nullptr) noexcept : pool_{&ctx}, owner_{owner} { append(); }

  ~SizedBitmapQueue() {
    for (Chunk *c = head_; c != nullptr;) {
      Chunk *next = c->next;
      c->live = {};
      pool_->free(c);
      c = next;
    }
  }

  SizedBitmapQueue(const SizedBitmapQueue &) = delete;
  SizedBitmapQueue &operator=(const SizedBitmapQueue &) = delete;
  SizedBitmapQueue(SizedBitmapQueue &&) = delete;
  SizedBitmapQueue &operator=(SizedBitmapQueue &&) = delete;

  [[nodiscard]] auto push(const BasicOrder &order) noexcept -> Handle {
    if (!tail_ || end(*tail_) == N) [[unlikely]] {
      if (!append())
        return {};
    }
    const std::size_t index = end(*tail_);
    tail_->orders[index] = order;
    word(*tail_, index / kBits) |= std::uint64_t{1} << (index % kBits);
    return {tail_, index};
  }

  [[nodiscard]] static auto valid(Handle h) noexcept -> bool { return h.chunk_ != nullptr; }
  [[nodiscard]] static auto owner(Handle h) noexcept -> void * { return h.chunk_->owner; }
  [[nodiscard]] static auto get(Handle h) noexcept -> BasicOrder * { return &h.chunk_->orders[h.index_]; }
  [[nodiscard]] static auto isLive(Handle h) noexcept -> bool {
    return (word(*h.chunk_, h.index_ / kBits) >> (h.index_ % kBits)) & 1;
  }

  /// See InPlaceRemoval. False if the order is the only one in its chunk.
  [[nodiscard]] static auto removeInPlace(Handle h) noexcept -> bool {
    assert(isLive(h) && "remove of an order that is not live");
    const std::size_t at = h.index_ / kBits;
    std::uint64_t &live = word(*h.chunk_, at);
    const std::uint64_t rest = live & ~(std::uint64_t{1} << (h.index_ % kBits));
    if (rest == 0 && (kOneWord || !liveOutside(*h.chunk_, at)))
      return false;
    live = rest;
    return true;
  }

  auto remove(Handle h) noexcept -> void {
    assert(isLive(h) && "remove of an order that is not live");
    word(*h.chunk_, h.index_ / kBits) &= ~(std::uint64_t{1} << (h.index_ % kBits));
    dropIfDone(h.chunk_);
  }

  [[nodiscard]] auto front() noexcept -> BasicOrder * {
    if (empty())
      return nullptr;
    const std::size_t at = firstWord(*head_);
    const std::uint64_t live = word(*head_, at);
    assert(live != 0 && "a queue with orders starts with a chunk that has one");
    // The compiler cannot know this. In a chunk smaller than the word, GCC 14 follows the case
    // where it is 0, sees slot 64, and warns (-Warray-bounds).
    if constexpr (N < 64)
      if (live == 0)
        std::unreachable();
    return &head_->orders[at * kBits + static_cast<std::size_t>(std::countr_zero(live))];
  }

  auto pop() noexcept -> void {
    if (empty())
      return;
    std::uint64_t &live = word(*head_, firstWord(*head_));
    live &= live - 1;  // clears the lowest bit
    dropIfDone(head_);
  }

  /// On a shorter queue, fill() costs more than it saves. Only for a queue with orders.
  [[nodiscard]] auto fillPays() const noexcept -> bool {
    if (head_ != tail_)
      return true;
    int orders = 0;
    for (std::size_t at = 0; at < kWords; ++at)
      orders += std::popcount(word(*head_, at));
    return orders >= 16;
  }

  [[nodiscard]] auto fill(Quantity quantity, Price price, Fill *out, std::size_t room) noexcept -> Filled {
    assert(quantity > 0 && room > 0 && !empty());
    const Fill *const begin = out;
    std::size_t partly = 0;  // 1 if the last order keeps some of its quantity
    do {
      Chunk *const c = head_;
      prefetch(c->next);  // a long sweep needs it next, and only `next` says where it is
      if constexpr (kOneWord) {
        fillWord(*c, 0, quantity, price, out, room, partly);
      } else {
        for (std::size_t at = 0; at < kWords && quantity > 0 && room > 0; ++at)
          if (word(*c, at) != 0)
            fillWord(*c, at, quantity, price, out, room, partly);
      }
      dropIfDone(c);
    } while (quantity > 0 && room > 0 && !empty());
    const auto fills = static_cast<std::size_t>(out - begin);
    return {fills, fills - partly, quantity};
  }

  [[nodiscard]] auto empty() const noexcept -> bool { return head_ == tail_ && (!head_ || !hasLive(*head_)); }

private:
  /// Fills the live orders of one word of the bitmap, which has at least one.
  [[gnu::always_inline]] static auto fillWord(Chunk &c, std::size_t at, Quantity &quantity, Price price, Fill *&out,
                                              std::size_t &room, std::size_t &partly) noexcept -> void {
    std::uint64_t live = word(c, at);
    const Fill *const first = out;
    std::uint64_t kept = 0;  // live orders there is no room for
    if (room < kBits) [[unlikely]] {
      kept = live;
      for (std::size_t i = 0; i < room; ++i)
        kept &= kept - 1;
      live ^= kept;
    }
    do {
      BasicOrder &order = c.orders[at * kBits + static_cast<std::size_t>(std::countr_zero(live))];
      if (order.qty_ > quantity) {
        order.qty_ -= quantity;
        *out++ = {order.orderId_, price, quantity, order.qty_};
        quantity = 0;
        partly = 1;
        break;
      }
      quantity -= order.qty_;
      *out++ = {order.orderId_, price, order.qty_, 0};
      live &= live - 1;
    } while (live != 0 && quantity > 0);
    room -= static_cast<std::size_t>(out - first);
    word(c, at) = live | kept;
  }

  template <class C> [[nodiscard]] static auto word(C &c, std::size_t at) noexcept -> auto & {
    if constexpr (kOneWord)
      return c.live;
    else
      return c.live[at];
  }

  /// The slot after the last live order, 0 if there is none.
  [[nodiscard]] static auto end(const Chunk &c) noexcept -> std::size_t {
    for (std::size_t at = kWords; at-- > 1;) {
      if (word(c, at) != 0)
        return at * kBits + static_cast<std::size_t>(std::bit_width(word(c, at)));
      keepBranch(at);
    }
    return static_cast<std::size_t>(std::bit_width(word(c, 0)));
  }

  /// The first word with a live order, for a chunk that has one.
  [[nodiscard]] static auto firstWord(const Chunk &c) noexcept -> std::size_t {
    std::size_t at = 0;
    while (at + 1 < kWords && word(c, at) == 0) {
      ++at;
      keepBranch(at);
    }
    return at;
  }

  [[nodiscard]] static auto hasLive(const Chunk &c) noexcept -> bool {
    for (std::size_t at = 0; at < kWords; ++at) {
      if (word(c, at) != 0)
        return true;
      keepBranch(at);
    }
    return false;
  }

  /// Whether a word other than `at` has a live order.
  [[nodiscard]] static auto liveOutside(const Chunk &c, std::size_t at) noexcept -> bool {
    for (std::size_t i = 0; i < kWords; ++i) {
      if (i != at && word(c, i) != 0)
        return true;
      keepBranch(i);
    }
    return false;
  }

  /// Makes the compiler keep the branch it is in. Without it, which word to use is computed from
  /// the words, or they are read together as a vector: either way each order of a match waits for
  /// the bitmap written by the one before, for 13 cycles or more. A branch is guessed, and the
  /// answer rarely changes from one order to the next.
  static auto keepBranch(std::size_t &at) noexcept -> void {
    if constexpr (!kOneWord)
      __asm__("" : "+r"(at));
  }

  static auto prefetch(const Chunk *c) noexcept -> void {
    if (!c)
      return;
    for (std::size_t at = 0; at < sizeof(Chunk); at += alignof(Chunk))
      __builtin_prefetch(reinterpret_cast<const std::byte *>(c) + at, 1);
  }

  auto append() noexcept -> bool {
    Chunk *c = pool_->alloc();
    if (!c) [[unlikely]]
      return false;
    assert(!hasLive(*c) && "a free chunk holds no order");
    c->next = nullptr;
    c->prev = tail_;
    c->owner = owner_;
    (tail_ ? tail_->next : head_) = c;
    tail_ = c;
    return true;
  }

  /// Gives back a chunk with no live order, unless it is the last one.
  auto dropIfDone(Chunk *c) noexcept -> void {
    if (hasLive(*c) || c == tail_)
      return;
    (c->prev ? c->prev->next : head_) = c->next;
    c->next->prev = c->prev;
    pool_->free(c);
  }

  Context *pool_;
  void *owner_;
  Chunk *head_{};
  Chunk *tail_{};
};

} // namespace stockex::book
