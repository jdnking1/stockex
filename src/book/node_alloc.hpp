#pragma once

#include <cstddef>
#include <memory>
#include <memory_resource>
#include <new>
#include <vector>

namespace stockex::book {

/// Fixed-size free list for tree nodes: `capacity` blocks of 64 bytes, reserved and
/// touched once at construction, then reused last-in first-out (the block handed out
/// next is the one freed last, likely still in cache). Allocation and release are a
/// pointer pop and push: no size classes, no search, no virtual call, and memory is
/// never returned to the system, so the hot path never reaches malloc or the kernel.
/// Blocks are 64-byte aligned: a tree node (48 bytes) sits in exactly one cache line.
class NodeFreeList {
public:
  static constexpr std::size_t kBlock = 64;

  explicit NodeFreeList(std::size_t capacity)
      : mem_{static_cast<std::byte *>(::operator new(capacity * kBlock, std::align_val_t{kBlock}))} {
    for (std::size_t i = capacity; i-- > 0;)  // first allocations come out in address order
      push(mem_ + i * kBlock);
  }
  ~NodeFreeList() { ::operator delete(mem_, std::align_val_t{kBlock}); }
  NodeFreeList(const NodeFreeList &) = delete;
  NodeFreeList &operator=(const NodeFreeList &) = delete;

  [[nodiscard]] auto allocate() -> void * {
    if (!head_) [[unlikely]]
      throw std::bad_alloc();
    Free *f = head_;
    head_ = f->next;
    return f;
  }
  auto deallocate(void *p) noexcept -> void { push(p); }

private:
  struct Free {
    Free *next;
  };
  auto push(void *p) noexcept -> void { head_ = ::new (p) Free{head_}; }

  std::byte *mem_;
  Free *head_{nullptr};
};

/// std-compatible allocator over a NodeFreeList (node containers allocate one node
/// at a time; the rebound node type must fit a block).
template <class T> struct FreeListAllocator {
  using value_type = T;
  NodeFreeList *list;

  explicit FreeListAllocator(NodeFreeList *l) noexcept : list{l} {}
  template <class U> FreeListAllocator(const FreeListAllocator<U> &o) noexcept : list{o.list} {}

  [[nodiscard]] auto allocate(std::size_t n) -> T * {
    static_assert(sizeof(T) <= NodeFreeList::kBlock && alignof(T) <= NodeFreeList::kBlock,
                  "tree node does not fit a free-list block");
    if (n != 1) [[unlikely]]
      throw std::bad_alloc();
    return static_cast<T *>(list->allocate());
  }
  auto deallocate(T *p, std::size_t) noexcept -> void { list->deallocate(p); }
  template <class U> auto operator==(const FreeListAllocator<U> &o) const noexcept -> bool {
    return list == o.list;
  }
};

// Where an ordered index gets its tree nodes. Each is a Resource (built with the
// number of levels it must hold) and the allocator that draws from it.

/// Each node from malloc, each freed node back to free.
struct MallocNodes {
  static constexpr const char *kName = "malloc";
  struct Resource {
    explicit Resource(std::size_t) {}
  };
  template <class V> static auto allocator(Resource &) noexcept { return std::allocator<V>{}; }
};

/// Nodes from a NodeFreeList reserved up front: one block per possible level.
struct FreeListNodes {
  static constexpr const char *kName = "freelist";
  using Resource = NodeFreeList;
  template <class V> static auto allocator(Resource &r) noexcept { return FreeListAllocator<V>{&r}; }
};

/// Nodes from a std::pmr pool over a buffer reserved up front (kept for comparison:
/// slower than the free list).
struct PmrNodes {
  static constexpr const char *kName = "pmr";
  struct Resource {
    explicit Resource(std::size_t levels)
        : buffer(levels * 96), arena{buffer.data(), buffer.size()}, pool{&arena} {}
    std::vector<std::byte> buffer;
    std::pmr::monotonic_buffer_resource arena;
    std::pmr::unsynchronized_pool_resource pool;
  };
  template <class V> static auto allocator(Resource &r) noexcept { return std::pmr::polymorphic_allocator<V>{&r.pool}; }
};

} // namespace stockex::book
