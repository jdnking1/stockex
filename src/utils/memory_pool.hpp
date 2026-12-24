#pragma once

#include <cassert>
#include <cstddef>
#include <limits>
#include <type_traits>
#include <vector>

#include "utils.hpp"

namespace stockex::utils {

template <typename T> class MemoryPool {
public:
  explicit MemoryPool(std::size_t size) : freeBlockCount_{size} {
    memory_.resize(size);

    for (std::size_t i = 0; i < size - 1; i++) {
      memory_[i].next_ = i + 1;
    }

    ASSERT(static_cast<void *>(&(memory_[0].data_)) ==
               static_cast<void *>(&(memory_[0])),
           "T object should be first member of ObjectBlock.");
  }

  template <typename... Args> auto alloc(Args &&...args) -> T * {
    if (freeBlockCount_ == 0) [[unlikely]]
      return nullptr;
    auto memory_block = &memory_[freeBlockIndex_];
#ifndef NDEBUG
    assert(memory_block->isFree_ && "Memory block is not free.");
    memory_block->isFree_ = false;
#endif
    auto result = reinterpret_cast<T *>(&memory_block->data_);
    result = new (result) T(std::forward<Args>(args)...);
    freeBlockIndex_ = memory_[freeBlockIndex_].next_;
    --freeBlockCount_;
    return result;
  }

  auto rawAlloc() -> T * {
    if (freeBlockCount_ == 0) [[unlikely]]
      return nullptr;
    auto *memory_block = &memory_[freeBlockIndex_];
#ifndef NDEBUG
    assert(memory_block->isFree_ && "Memory block is not free.");
    memory_block->isFree_ = false;
#endif
    std::size_t current_index = freeBlockIndex_;
    freeBlockIndex_ = memory_block->next_;
    freeBlockCount_--;
    return reinterpret_cast<T *>(&memory_[current_index].data_);
  }

  auto free(T *ptr) -> bool {
    std::size_t block_index =
        reinterpret_cast<const MemoryBlock *>(ptr) - &memory_[0];
    if (block_index >= memory_.size()) [[unlikely]] {
      assert(false && "Invalid memory block index.");
      return false;
    }
    auto memory_block = &memory_[block_index];
#ifndef NDEBUG
    assert(!memory_block->isFree_ && "Memory block is already free.");
    memory_block->isFree_ = true;
#endif
    // Trivial objects stay readable in a free block: the order queues look there to
    // refuse a reference to an order that is gone.
    if constexpr (!std::is_trivially_destructible_v<T>)
      ptr->~T();
    memory_block->next_ = freeBlockIndex_;
    freeBlockIndex_ = block_index;
    freeBlockCount_++;
    return true;
  }

  [[nodiscard]] auto capacity() const noexcept -> std::size_t { return memory_.size(); }

  [[nodiscard]] auto indexOf(const T *ptr) const noexcept -> std::size_t {
    return static_cast<std::size_t>(reinterpret_cast<const MemoryBlock *>(ptr) - memory_.data());
  }

  [[nodiscard]] auto at(std::size_t index) noexcept -> T * { return reinterpret_cast<T *>(&memory_[index].data_); }

  MemoryPool(const MemoryPool &) = delete;
  MemoryPool(MemoryPool &&) = delete;

  MemoryPool &operator=(const MemoryPool &) = delete;
  MemoryPool &operator=(const MemoryPool &&) = delete;

private:
  struct MemoryBlock {
    alignas(T) char data_[sizeof(T)];
    std::size_t next_{std::numeric_limits<std::size_t>::max()};
#ifndef NDEBUG
    bool isFree_{true};
#endif
  };

  std::vector<MemoryBlock> memory_;
  std::size_t freeBlockCount_{};
  std::size_t freeBlockIndex_{};
};

} // namespace stockex::utils