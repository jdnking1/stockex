#pragma once

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <immintrin.h>
#include <optional>
#include <utility>

#include "book/concepts.hpp"
#include "book/config.hpp"
#include "utils/memory_pool.hpp"

namespace stockex::book {

/// How a ChunkQueue finds its first live order when it is served.
enum class HeadScan {
  AnySize,  // front() and pop() each look for it, over as many bitmap words as the chunk has
  OneWord   // front() reads the one word of the bitmap, pop() takes out the order front() found
};

/// Order queue as a list of fixed-size chunks of N order slots. Each chunk has a
/// validity bitmap: a cancel clears one bit and leaves a hole, so removal from the
/// middle touches only the order's own chunk; the front skips holes with a bit scan.
/// Orders are packed N per chunk, so a sweep through a deep queue reads contiguous
/// memory.
///
/// Invariant: a chunk holding no live order goes back to the pool at once, except a
/// tail chunk that still has free slots (the next push fills it). Memory is bounded by
/// the number of live orders, not by how many were ever added behind a resting order.
///
/// With HeadScan::OneWord, pop() has to follow a front() with no remove() in between, as
/// it does in OrderBook::match().
template <std::size_t N, HeadScan Scan = HeadScan::AnySize> class ChunkQueue {
  static_assert(N >= 1, "a chunk holds at least one order");
  static constexpr std::size_t kBitsPerWord = 64;
  static constexpr std::size_t kWords = (N + kBitsPerWord - 1) / kBitsPerWord;
  static_assert(Scan != HeadScan::OneWord || kWords == 1, "OneWord needs a bitmap of one word");

public:
  static constexpr std::size_t kChunkSize = N;

  struct Chunk {
    std::array<BasicOrder, N> orders;
    std::array<std::uint64_t, kWords> validityBitmap{};
    std::uint32_t highWaterMark{};
    std::uint32_t liveCount{};  // set bits in validityBitmap
    Chunk *next{};
    Chunk *prev{};
    void *owner{};

    Chunk() {};
  };

  struct Handle {
    Chunk *chunk_{};
    std::size_t index_{};
  };

  /// The chunk pool shared by every queue of a book. Default size: one chunk per
  /// possible level (both sides) plus room for every live order at half-full chunks. A level whose
  /// chunks are mostly cancelled holes needs more: raise BookConfig::queueCapacity if
  /// adds fail with OrderQueuePoolExhausted.
  struct Context : utils::MemoryPool<Chunk> {
    explicit Context(std::size_t chunks) : utils::MemoryPool<Chunk>{chunks} { assert(chunks <= kNoRef / N); }
    explicit Context(const BookConfig &cfg)
        : Context{cfg.queueCapacity ? cfg.queueCapacity : 2 * cfg.maxLevelsPerSide + 2 * cfg.maxOrders / N} {}

    [[nodiscard]] auto ref(Handle h) const noexcept -> OrderRef {
      return static_cast<OrderRef>(this->indexOf(h.chunk_) * N + h.index_);
    }
    [[nodiscard]] auto find(OrderRef r, OrderId id) noexcept -> Handle {
      if (r / N >= this->capacity()) [[unlikely]]
        return {};
      const Handle h{this->at(r / N), r % N};
      return isLive(h) && h.chunk_->orders[h.index_].orderId_ == id ? h : Handle{};
    }
  };

  explicit ChunkQueue(Context &ctx, void *owner = nullptr) noexcept : pool_{&ctx}, owner_{owner} { allocateNewChunk(); }

  ~ChunkQueue() {
    for (Chunk *c = headChunk_; c != nullptr;) {
      Chunk *next = c->next;
      [[maybe_unused]] const bool freed = pool_->free(c);
      assert(freed && "bad free in ~ChunkQueue");
      c = next;
    }
  }

  ChunkQueue(const ChunkQueue &) = delete;
  ChunkQueue &operator=(const ChunkQueue &) = delete;
  ChunkQueue(ChunkQueue &&) = delete;
  ChunkQueue &operator=(ChunkQueue &&) = delete;

  [[nodiscard]] auto push(const BasicOrder &order) noexcept -> Handle {
    if (!tailChunk_ || tailChunk_->highWaterMark >= N) {
      if (!allocateNewChunk()) [[unlikely]]
        return Handle{nullptr, 0};
    }
    const std::size_t index = tailChunk_->highWaterMark;
    tailChunk_->orders[index] = order;
    tailChunk_->validityBitmap[index / kBitsPerWord] |= (1ULL << (index % kBitsPerWord));
    tailChunk_->highWaterMark++;
    tailChunk_->liveCount++;
    totalSize_++;
    return Handle{tailChunk_, index};
  }

  [[nodiscard]] static auto valid(Handle h) noexcept -> bool { return h.chunk_ != nullptr; }
  [[nodiscard]] static auto owner(Handle h) noexcept -> void * { return h.chunk_->owner; }

  auto remove(Handle h) noexcept -> void {
    Chunk *chunk = h.chunk_;
    const std::uint64_t mask = 1ULL << (h.index_ % kBitsPerWord);
    std::uint64_t &word = chunk->validityBitmap[h.index_ / kBitsPerWord];
    assert((word & mask) && "remove of an order that is not live");
    word &= ~mask;
    totalSize_--;
    if (--chunk->liveCount == 0 && (chunk != tailChunk_ || chunk->highWaterMark >= N))
      releaseChunk(chunk);
  }

  [[nodiscard]] static auto get(Handle h) noexcept -> BasicOrder * { return &h.chunk_->orders[h.index_]; }

  [[nodiscard]] static auto isLive(Handle h) noexcept -> bool {
    return h.chunk_ && (h.chunk_->validityBitmap[h.index_ / kBitsPerWord] & (1ULL << (h.index_ % kBitsPerWord)));
  }

  [[nodiscard]] auto front() noexcept -> BasicOrder * {
    if (empty())
      return nullptr;
    advanceHead();
    return &headChunk_->orders[headOrderIndex_];
  }

  auto pop() noexcept -> void {
    if (empty())
      return;
    if constexpr (Scan == HeadScan::AnySize)
      advanceHead();
    remove({headChunk_, headOrderIndex_});
  }

  [[nodiscard]] auto empty() const noexcept -> bool { return totalSize_ == 0; }
  [[nodiscard]] auto size() const noexcept -> std::size_t { return totalSize_; }

private:
  auto allocateNewChunk() noexcept -> bool {
    auto *c = pool_->alloc();
    if (!c) [[unlikely]]
      return false;
    c->owner = owner_;
    if (headChunk_ == nullptr) {
      headChunk_ = tailChunk_ = c;
    } else {
      tailChunk_->next = c;
      c->prev = tailChunk_;
      tailChunk_ = c;
    }
    return true;
  }

  auto releaseChunk(Chunk *chunk) noexcept -> void {
    if (chunk->prev) {
      chunk->prev->next = chunk->next;
    } else {
      headChunk_ = chunk->next;
      headOrderIndex_ = 0;
    }
    if (chunk->next)
      chunk->next->prev = chunk->prev;
    else
      tailChunk_ = chunk->prev;
    [[maybe_unused]] const bool freed = pool_->free(chunk);
    assert(freed && "bad free in releaseChunk");
  }

  [[nodiscard]] auto findNextValidIndexInChunk() const noexcept -> std::optional<std::size_t> {
    auto wordIndex = headOrderIndex_ / kBitsPerWord;
    const auto &bitmap = headChunk_->validityBitmap;

    constexpr std::size_t kWordsPerSimdReg = 4;
    while (wordIndex + kWordsPerSimdReg <= kWords) {
      const __m256i seg = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(&bitmap[wordIndex]));
      if (_mm256_testz_si256(seg, seg) == 0)
        break;
      wordIndex += kWordsPerSimdReg;
    }
    while (wordIndex < kWords) {
      if (bitmap[wordIndex] != 0)
        return wordIndex * kBitsPerWord + static_cast<std::size_t>(std::countr_zero(bitmap[wordIndex]));
      wordIndex++;
    }
    return std::nullopt;
  }

  auto advanceHead() noexcept -> void {
    if constexpr (Scan == HeadScan::OneWord) {
      // The queue is not empty, so its first chunk has a live order: a chunk without one
      // is given back at once, and only the last chunk may stay empty.
      const std::uint64_t live = headChunk_->validityBitmap[0];
      assert(live != 0 && "a queue with orders starts with a live chunk");
      if (live == 0)
        std::unreachable();
      headOrderIndex_ = static_cast<std::size_t>(std::countr_zero(live));
      return;
    }
    while (headChunk_ != nullptr) {
      if (auto next = findNextValidIndexInChunk(); next.has_value()) {
        headOrderIndex_ = *next;
        return;
      }
      Chunk *old = headChunk_;
      headChunk_ = headChunk_->next;
      [[maybe_unused]] const bool freed = pool_->free(old);
      assert(freed && "bad free in advanceHead");
      if (headChunk_ != nullptr)
        headChunk_->prev = nullptr;
      else
        tailChunk_ = nullptr;
      headOrderIndex_ = 0;
    }
  }

  Context *pool_;
  void *owner_;
  Chunk *headChunk_{};
  Chunk *tailChunk_{};
  std::size_t headOrderIndex_{};
  std::size_t totalSize_{};
};

} // namespace stockex::book
