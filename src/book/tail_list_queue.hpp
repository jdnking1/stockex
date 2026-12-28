#pragma once

#include <cassert>

#include "book/concepts.hpp"
#include "book/list_queue.hpp"

namespace stockex::book {

/// ListQueue with a pointer to its last order: the same nodes from the same pool, but
/// the list is open at both ends instead of a circle.
///
/// The circular list keeps only its first order, so it reaches the last one through the
/// first: a push touches the first node as well, and a pop the last. Here a push touches
/// the old last order and the new one, a pop the order that leaves and the next one.
/// The price is one more pointer per level.
class TailListQueue {
public:
  using Node = ListQueue::Node;  // prev is nullptr at the front, next at the back
  using Handle = ListQueue::Handle;
  using Context = ListQueue::Context;

  explicit TailListQueue(Context &ctx, void *owner = nullptr) noexcept : pool_{&ctx}, owner_{owner ? owner : this} {}

  ~TailListQueue() {
    while (first_)
      remove(first_);
  }

  TailListQueue(const TailListQueue &) = delete;
  TailListQueue &operator=(const TailListQueue &) = delete;
  TailListQueue(TailListQueue &&) = delete;
  TailListQueue &operator=(TailListQueue &&) = delete;

  [[nodiscard]] auto push(const BasicOrder &order) noexcept -> Handle {
    Node *n = pool_->alloc();
    if (!n) [[unlikely]]
      return nullptr;
    n->order = order;
    n->owner = owner_;
    n->next = nullptr;
    n->prev = last_;
    if (last_)
      last_->next = n;
    else
      first_ = n;
    last_ = n;
    return n;
  }

  [[nodiscard]] static auto valid(Handle h) noexcept -> bool { return ListQueue::valid(h); }
  [[nodiscard]] static auto owner(Handle h) noexcept -> void * { return ListQueue::owner(h); }

  auto remove(Handle n) noexcept -> void {
    assert((n->prev || n == first_) && (n->next || n == last_) && "remove of an order that is not in this queue");
    if (n->prev)
      n->prev->next = n->next;
    else
      first_ = n->next;
    if (n->next)
      n->next->prev = n->prev;
    else
      last_ = n->prev;
    n->owner = nullptr;
    [[maybe_unused]] const bool freed = pool_->free(n);
    assert(freed && "bad free in TailListQueue::remove");
  }

  [[nodiscard]] static auto get(Handle h) noexcept -> BasicOrder * { return ListQueue::get(h); }

  [[nodiscard]] auto front() noexcept -> BasicOrder * { return first_ ? &first_->order : nullptr; }

  auto pop() noexcept -> void {
    if (first_)
      remove(first_);
  }

  [[nodiscard]] auto empty() const noexcept -> bool { return first_ == nullptr; }

private:
  Context *pool_;
  void *owner_;
  Node *first_{};
  Node *last_{};
};

} // namespace stockex::book
