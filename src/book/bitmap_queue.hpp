#pragma once

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>

#include "book/concepts.hpp"
#include "book/config.hpp"
#include "utils/intrusive_pool.hpp"

namespace stockex::book {

/// Order queue as a list of chunks of 64 orders, like ChunkQueue<64>, that counts nothing.
/// Everything is read from each chunk's word of live slots:
///   next free slot      bit_width(live): the one after the last live order
///   chunk full          bit_width(live) == 64
///   chunk has no order  live == 0
///   queue empty         its only chunk has no order
///
/// With no count of orders in the queue, a cancel that leaves other orders in its chunk
/// is done there: removeInPlace() never looks at the queue, nor the book at the level.
///
/// A cancel of the last order of a chunk also gives its slot back. Time priority holds, as
/// every live order is still in a slot before it, and a stale reference to the slot is
/// refused by the order's id.
///
/// The header and the first two orders share a cache line.
///
/// The book fills the rest of a level with fill() once a match has gone deep: one loop over
/// the orders of a chunk, which writes the chunk's word back once the chunk is done.
///
/// Invariant: only the last chunk may hold no live order, so a queue with orders starts
/// with a chunk that has one. pop() has to follow a front() with no remove() in between,
/// as it does in OrderBook::match().
class BitmapQueue {
public:
  static constexpr std::size_t kChunkSize = 64;
  static constexpr std::size_t kFillsBeforeSweep = 128;  // see FillingQueue

  struct alignas(64) Chunk {
    std::uint64_t live{};  // one bit per slot that holds a live order; 0 in a free chunk
    Chunk *next{};         // in its queue; in the pool's free list while it is free
    Chunk *prev{};
    void *owner{};
    std::array<BasicOrder, kChunkSize> orders;
  };
  static_assert(sizeof(Chunk) == 17 * 64);

  struct Handle {
    Chunk *chunk_{};
    std::size_t index_{};
  };

  /// The chunk pool shared by every queue of a book, sized as ChunkQueue's: one chunk per
  /// possible level (both sides) plus room for every live order at half-full chunks.
  struct Context : utils::IntrusivePool<Chunk> {
    explicit Context(std::size_t chunks) : utils::IntrusivePool<Chunk>{chunks} {
      assert(chunks <= kNoRef / kChunkSize);
    }
    explicit Context(const BookConfig &cfg)
        : Context{cfg.queueCapacity ? cfg.queueCapacity
                                    : 2 * cfg.maxLevelsPerSide + 2 * cfg.maxOrders / kChunkSize} {}

    [[nodiscard]] auto ref(Handle h) const noexcept -> OrderRef {
      return static_cast<OrderRef>(this->indexOf(h.chunk_) * kChunkSize + h.index_);
    }
    [[nodiscard]] auto find(OrderRef r, OrderId id) noexcept -> Handle {
      if (r / kChunkSize >= this->capacity()) [[unlikely]]
        return {};
      const Handle h{this->at(r / kChunkSize), r % kChunkSize};
      return isLive(h) && get(h)->orderId_ == id ? h : Handle{};
    }
  };

  explicit BitmapQueue(Context &ctx, void *owner = nullptr) noexcept : pool_{&ctx}, owner_{owner} { append(); }

  ~BitmapQueue() {
    for (Chunk *c = head_; c != nullptr;) {
      Chunk *next = c->next;
      c->live = 0;
      pool_->free(c);
      c = next;
    }
  }

  BitmapQueue(const BitmapQueue &) = delete;
  BitmapQueue &operator=(const BitmapQueue &) = delete;
  BitmapQueue(BitmapQueue &&) = delete;
  BitmapQueue &operator=(BitmapQueue &&) = delete;

  [[nodiscard]] auto push(const BasicOrder &order) noexcept -> Handle {
    if (!tail_ || std::bit_width(tail_->live) == kChunkSize) [[unlikely]] {
      if (!append())
        return {};
    }
    const auto index = static_cast<std::size_t>(std::bit_width(tail_->live));
    tail_->orders[index] = order;
    tail_->live |= std::uint64_t{1} << index;
    return {tail_, index};
  }

  [[nodiscard]] static auto valid(Handle h) noexcept -> bool { return h.chunk_ != nullptr; }
  [[nodiscard]] static auto owner(Handle h) noexcept -> void * { return h.chunk_->owner; }
  [[nodiscard]] static auto get(Handle h) noexcept -> BasicOrder * { return &h.chunk_->orders[h.index_]; }
  [[nodiscard]] static auto isLive(Handle h) noexcept -> bool { return (h.chunk_->live >> h.index_) & 1; }

  /// See InPlaceRemoval. False if the order is the only one in its chunk.
  [[nodiscard]] static auto removeInPlace(Handle h) noexcept -> bool {
    assert(isLive(h) && "remove of an order that is not live");
    const std::uint64_t rest = h.chunk_->live & ~(std::uint64_t{1} << h.index_);
    if (rest == 0)
      return false;
    h.chunk_->live = rest;
    return true;
  }

  auto remove(Handle h) noexcept -> void {
    assert(isLive(h) && "remove of an order that is not live");
    h.chunk_->live &= ~(std::uint64_t{1} << h.index_);
    dropIfDone(h.chunk_);
  }

  [[nodiscard]] auto front() noexcept -> BasicOrder * {
    return empty() ? nullptr : &head_->orders[static_cast<std::size_t>(std::countr_zero(head_->live))];
  }

  auto pop() noexcept -> void {
    if (empty())
      return;
    head_->live &= head_->live - 1;  // clears the lowest bit
    dropIfDone(head_);
  }

  /// On a shorter queue, fill() costs more than it saves. Only for a queue with orders.
  [[nodiscard]] auto fillPays() const noexcept -> bool {
    return head_ != tail_ || std::popcount(head_->live) >= 16;
  }

  [[nodiscard]] auto fill(Quantity quantity, Price price, Fill *out, std::size_t room) noexcept -> Filled {
    assert(quantity > 0 && room > 0 && !empty());
    const Fill *const begin = out;
    std::size_t partly = 0;  // 1 if the last order keeps some of its quantity
    do {
      Chunk *const c = head_;
      prefetch(c->next);  // all of it: a long sweep needs it next, and only `next` says where it is
      std::uint64_t live = c->live;
      const Fill *const first = out;
      std::uint64_t kept = 0;  // live orders there is no room for
      if (room < kChunkSize) [[unlikely]] {
        kept = live;
        for (std::size_t i = 0; i < room; ++i)
          kept &= kept - 1;
        live ^= kept;
      }
      do {
        BasicOrder &order = c->orders[static_cast<std::size_t>(std::countr_zero(live))];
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
      c->live = live | kept;
      dropIfDone(c);
    } while (quantity > 0 && room > 0 && !empty());
    const auto fills = static_cast<std::size_t>(out - begin);
    return {fills, fills - partly, quantity};
  }

  [[nodiscard]] auto empty() const noexcept -> bool { return head_ == tail_ && (!head_ || head_->live == 0); }

private:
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
    assert(c->live == 0 && "a free chunk holds no order");
    c->next = nullptr;
    c->prev = tail_;
    c->owner = owner_;
    (tail_ ? tail_->next : head_) = c;
    tail_ = c;
    return true;
  }

  /// Gives back a chunk with no live order, unless it is the last one.
  auto dropIfDone(Chunk *c) noexcept -> void {
    if (c->live != 0 || c == tail_)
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
