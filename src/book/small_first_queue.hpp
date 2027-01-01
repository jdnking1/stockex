#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

#include "book/concepts.hpp"
#include "book/config.hpp"

namespace stockex::book {

/// Order queue as a list of chunks, like ChunkQueue, whose first chunk is small.
///
/// Most price levels only ever get a few orders (on the Nasdaq days profiled, 88 to 97%
/// never get more than 8), and a chunk of N for each of them is nearly all unused. Here
/// a new queue takes a chunk of S slots, and chunks of N once that one is full: a short
/// queue stays small, a long one is still swept N orders at a time.
///
/// A chunk starts with its header, in the same cache line as its first order. Its bitmap
/// is one word: a cancel clears a bit, the front is the lowest bit set. Chunks of both
/// kinds are a power of two in size (13 orders and the header: 256 bytes, 61: 1 KB), so
/// checking that a reference names the start of a chunk is one mask.
///
/// Invariant, as in ChunkQueue: a chunk holding no live order is given back at once,
/// except a last chunk that still has free slots. So a queue with orders starts with a
/// chunk that has one.
///
/// The book fills the rest of a level with fill() once a match has gone deep: one loop over
/// the orders of a chunk, which looks at the chunk and the queue again only once the chunk
/// is done.
template <std::size_t S, std::size_t N> class SmallFirstQueue {
  static constexpr std::size_t kLine = 64;
  static constexpr std::size_t kMaxSlots = 64;  // bits in a chunk's bitmap
  static_assert(S >= 1 && S < N && N <= kMaxSlots, "a small chunk, then larger ones of at most 64 orders");

public:
  static constexpr std::size_t kFillsBeforeSweep = 64;  // see FillingQueue

  struct alignas(BasicOrder) Chunk {
    std::uint64_t live{};      // one bit per slot that holds a live order
    std::uint32_t used{};      // slots filled so far: the next push takes this one
    std::uint32_t capacity{};  // S or N
    Chunk *next{};             // in its queue; in the free list while it is free
    Chunk *prev{};
    void *owner{};
    std::uint32_t line{};      // where it starts in the Context's memory, for references
    std::uint32_t unused{};

    [[nodiscard]] auto slot(std::size_t i) noexcept -> BasicOrder * {
      return reinterpret_cast<BasicOrder *>(reinterpret_cast<std::byte *>(this) + sizeof(Chunk)) + i;
    }
  };

private:
  template <std::size_t Slots> struct alignas(kLine) Block {
    Chunk chunk;
    std::array<BasicOrder, Slots> orders;
  };
  static_assert(std::has_single_bit(sizeof(Block<S>)) && std::has_single_bit(sizeof(Block<N>)));
  static_assert(offsetof(Block<S>, orders) == sizeof(Chunk) && offsetof(Block<N>, orders) == sizeof(Chunk));

public:
  static constexpr std::size_t kSmallBytes = sizeof(Block<S>);
  static constexpr std::size_t kFullBytes = sizeof(Block<N>);

  struct Handle {
    Chunk *chunk_{};
    std::size_t index_{};
  };

  /// The chunks shared by every queue of a book: one block of memory, those of N first,
  /// then the small ones. A reference holds the cache line where the order's chunk starts and
  /// its slot, so the way from a reference to the order is one shift and one addition,
  /// whatever the size of the chunk.
  class Context {
  public:
    explicit Context(std::size_t chunks) : Context{chunks, chunks} {}

    /// One small chunk per possible level (both sides). Chunks of N for every live order
    /// at half-full chunks, plus some for the levels with a few orders more than S. A book
    /// whose long levels are mostly cancelled holes needs more: BookConfig::queueCapacity
    /// sets the number of chunks of N (and is also the most small ones there will be).
    explicit Context(const BookConfig &cfg)
        : Context{std::min(2 * cfg.maxLevelsPerSide, cfg.queueCapacity ? cfg.queueCapacity : SIZE_MAX),
                  cfg.queueCapacity ? cfg.queueCapacity : 2 * cfg.maxOrders / N + cfg.maxLevelsPerSide / 4} {}

    Context(const Context &) = delete;
    Context(Context &&) = delete;
    Context &operator=(const Context &) = delete;
    Context &operator=(Context &&) = delete;

    [[nodiscard]] auto ref(Handle h) const noexcept -> OrderRef {
      return static_cast<OrderRef>(h.chunk_->line * kMaxSlots + h.index_);
    }

    [[nodiscard]] auto find(OrderRef r, OrderId id) noexcept -> Handle {
      const std::size_t line = r / kMaxSlots;
      if (!startsChunk(line)) [[unlikely]]
        return {};
      const Handle h{at(line), r % kMaxSlots};
      return ((h.chunk_->live >> h.index_) & 1) && get(h)->orderId_ == id ? h : Handle{};
    }

  private:
    friend class SmallFirstQueue;

    struct alignas(kLine) Line {
      std::byte bytes[kLine];
    };
    static constexpr std::size_t kSmallLines = sizeof(Block<S>) / kLine;
    static constexpr std::size_t kFullLines = sizeof(Block<N>) / kLine;

    Context(std::size_t small, std::size_t full)
        : lines_(full * kFullLines + small * kSmallLines), smallAt_{full * kFullLines} {
      assert(lines_.size() <= kNoRef / kMaxSlots);
      fill(full, 0, kFullLines, N);
      fill(small, smallAt_, kSmallLines, S);
    }

    auto fill(std::size_t chunks, std::size_t from, std::size_t lines, std::uint32_t capacity) -> void {
      for (std::size_t i = chunks; i-- > 0;) {
        Chunk *c = new (at(from + i * lines)) Chunk{};
        c->line = static_cast<std::uint32_t>(from + i * lines);
        c->capacity = capacity;
        give(c);
      }
    }

    [[nodiscard]] auto at(std::size_t line) noexcept -> Chunk * { return reinterpret_cast<Chunk *>(&lines_[line]); }

    /// False for a line in the middle of a chunk, which only a made-up reference names.
    /// Every chunk starts at a multiple of its size: the full ones start at 0, and the
    /// small ones after a whole number of full ones.
    [[nodiscard]] auto startsChunk(std::size_t line) const noexcept -> bool {
      const std::size_t mask = (line < smallAt_ ? kFullLines : kSmallLines) - 1;
      return (line < lines_.size()) & ((line & mask) == 0);
    }

    auto take(std::uint32_t capacity) noexcept -> Chunk * {
      Chunk *&free = free_[capacity == N];
      Chunk *c = free;
      if (c)
        free = c->next;
      return c;
    }

    auto give(Chunk *c) noexcept -> void {
      Chunk *&free = free_[c->capacity == N];
      c->live = 0;  // so that find() refuses references to it
      c->next = free;
      free = c;
    }

    std::vector<Line> lines_;
    std::size_t smallAt_;
    std::array<Chunk *, 2> free_{};  // small, full: the last one given back is the first one taken again
  };

  explicit SmallFirstQueue(Context &ctx, void *owner = nullptr) noexcept : ctx_{&ctx}, owner_{owner} { append(); }

  ~SmallFirstQueue() {
    for (Chunk *c = head_; c != nullptr;) {
      Chunk *next = c->next;
      ctx_->give(c);
      c = next;
    }
  }

  SmallFirstQueue(const SmallFirstQueue &) = delete;
  SmallFirstQueue &operator=(const SmallFirstQueue &) = delete;
  SmallFirstQueue(SmallFirstQueue &&) = delete;
  SmallFirstQueue &operator=(SmallFirstQueue &&) = delete;

  [[nodiscard]] auto push(const BasicOrder &order) noexcept -> Handle {
    if (!tail_ || tail_->used == tail_->capacity) {
      if (!append()) [[unlikely]]
        return {};
    }
    const std::size_t index = tail_->used++;
    *tail_->slot(index) = order;
    tail_->live |= std::uint64_t{1} << index;
    ++size_;
    return {tail_, index};
  }

  [[nodiscard]] static auto valid(Handle h) noexcept -> bool { return h.chunk_ != nullptr; }
  [[nodiscard]] static auto owner(Handle h) noexcept -> void * { return h.chunk_->owner; }
  [[nodiscard]] static auto get(Handle h) noexcept -> BasicOrder * { return h.chunk_->slot(h.index_); }

  auto remove(Handle h) noexcept -> void {
    const std::uint64_t bit = std::uint64_t{1} << h.index_;
    assert((h.chunk_->live & bit) && "remove of an order that is not live");
    h.chunk_->live &= ~bit;
    removed(h.chunk_);
  }

  [[nodiscard]] auto front() noexcept -> BasicOrder * {
    if (empty())
      return nullptr;
    assert(head_->live != 0 && "a queue with orders starts with a live chunk");
    return head_->slot(static_cast<std::size_t>(std::countr_zero(head_->live)));
  }

  auto pop() noexcept -> void {
    if (empty())
      return;
    head_->live &= head_->live - 1;  // clears the lowest bit
    removed(head_);
  }

  /// On a shorter queue, fill() costs more than it saves.
  [[nodiscard]] auto fillPays() const noexcept -> bool { return size_ >= 16; }

  [[nodiscard]] auto fill(Quantity quantity, Price price, Fill *out, std::size_t room) noexcept -> Filled {
    assert(quantity > 0 && room > 0 && !empty());
    Fill *const begin = out;
    std::size_t partly = 0;  // 1 if the last order keeps some of its quantity
    do {
      Chunk *const c = head_;
      std::uint64_t todo = c->live;
      std::uint64_t kept = 0;  // live orders there is no room for
      if (room < kMaxSlots) [[unlikely]] {
        std::uint64_t past = todo;
        for (std::size_t i = 0; i < room; ++i)
          past &= past - 1;
        kept = past;
        todo ^= past;
      }
      Fill *const first = out;
      while (todo) {
        BasicOrder *order = c->slot(static_cast<std::size_t>(std::countr_zero(todo)));
        if (order->qty_ >= quantity) {  // the last one
          order->qty_ -= quantity;
          *out++ = {order->orderId_, price, quantity, order->qty_};
          quantity = 0;
          partly = order->qty_ > 0;
          if (!partly)
            todo &= todo - 1;
          break;
        }
        quantity -= order->qty_;
        *out++ = {order->orderId_, price, order->qty_, 0};
        todo &= todo - 1;
      }
      const auto fills = static_cast<std::size_t>(out - first);
      room -= fills;
      size_ -= fills - partly;
      c->live = todo | kept;
      dropIfDone(c);
    } while (quantity > 0 && size_ > 0 && room > 0);
    const auto fills = static_cast<std::size_t>(out - begin);
    return {fills, fills - partly, quantity};
  }

  [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }
  [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }

private:
  /// A new last chunk: a small one for an empty queue, else (or if there is none left) a full one.
  auto append() noexcept -> bool {
    Chunk *c = tail_ ? nullptr : ctx_->take(S);
    if (!c)
      c = ctx_->take(N);
    if (!c) [[unlikely]]
      return false;
    c->live = 0;
    c->used = 0;
    c->next = nullptr;
    c->prev = tail_;
    c->owner = owner_;
    (tail_ ? tail_->next : head_) = c;
    tail_ = c;
    return true;
  }

  auto removed(Chunk *c) noexcept -> void {
    --size_;
    dropIfDone(c);
  }

  /// Gives back a chunk with no live order, unless it is the last one and has free slots.
  auto dropIfDone(Chunk *c) noexcept -> void {
    if (c->live == 0 && (c != tail_ || c->used == c->capacity)) {
      (c->prev ? c->prev->next : head_) = c->next;
      (c->next ? c->next->prev : tail_) = c->prev;
      ctx_->give(c);
    }
  }

  Context *ctx_;
  void *owner_;
  Chunk *head_{};
  Chunk *tail_{};
  std::size_t size_{};
};

} // namespace stockex::book
