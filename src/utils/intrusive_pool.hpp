#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#ifndef NDEBUG
#include <vector>
#endif

namespace stockex::utils {

/// Fixed-size pool whose free list goes through the objects' own `next` pointer. MemoryPool
/// keeps its link after each object instead: one more word per object, which costs an
/// object that fills its cache lines a whole line more, and is one more line to touch.
///
/// The objects are built once, with the pool, and stay readable while they are free.
/// alloc() returns one as free() left it, except for `next`: the caller sets it up.
/// Debug builds check that every pointer given back is an object of this pool in use.
template <class T>
  requires requires(T t) {
    { t.next } -> std::same_as<T *&>;
  }
class IntrusivePool {
public:
  explicit IntrusivePool(std::size_t size) : objects_{std::make_unique<T[]>(size)}, size_{size} {
#ifndef NDEBUG
    inUse_.resize(size);
#endif
    for (std::size_t i = size; i-- > 0;)  // the first ones come out in address order
      push(&objects_[i]);
  }

  IntrusivePool(const IntrusivePool &) = delete;
  IntrusivePool(IntrusivePool &&) = delete;
  IntrusivePool &operator=(const IntrusivePool &) = delete;
  IntrusivePool &operator=(IntrusivePool &&) = delete;

  /// The object freed last, or nullptr if none is left.
  [[nodiscard]] auto alloc() noexcept -> T * {
    T *object = free_;
    if (!object) [[unlikely]]
      return nullptr;
    free_ = object->next;
#ifndef NDEBUG
    assert(!inUse_[indexOf(object)] && "the free list holds an object in use");
    inUse_[indexOf(object)] = true;
#endif
    return object;
  }

  auto free(T *object) noexcept -> void {
#ifndef NDEBUG
    assert(owns(object) && "not an object of this pool");
    assert(inUse_[indexOf(object)] && "object is already free");
    inUse_[indexOf(object)] = false;
#endif
    push(object);
  }

  [[nodiscard]] auto capacity() const noexcept -> std::size_t { return size_; }
  [[nodiscard]] auto indexOf(const T *object) const noexcept -> std::size_t {
    return static_cast<std::size_t>(object - objects_.get());
  }
  [[nodiscard]] auto at(std::size_t index) noexcept -> T * { return &objects_[index]; }

private:
  auto push(T *object) noexcept -> void {
    object->next = free_;
    free_ = object;
  }

#ifndef NDEBUG
  [[nodiscard]] auto owns(const T *object) const noexcept -> bool {
    const T *first = objects_.get();
    return std::greater_equal<>{}(object, first) && std::less<>{}(object, first + size_) &&
           (reinterpret_cast<const std::byte *>(object) - reinterpret_cast<const std::byte *>(first)) %
                   static_cast<std::ptrdiff_t>(sizeof(T)) == 0;
  }
  std::vector<bool> inUse_;  // beside the objects: their layout is the same in every build
#endif

  std::unique_ptr<T[]> objects_;
  std::size_t size_;
  T *free_{};
};

} // namespace stockex::utils
