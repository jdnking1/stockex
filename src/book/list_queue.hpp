#pragma once

#include <cassert>
#include <cstddef>

#include "book/concepts.hpp"
#include "book/config.hpp"
#include "utils/memory_pool.hpp"

namespace stockex::book {

/// Order queue as an intrusive circular doubly-linked list of order nodes, one node
/// per order from a shared pool. Removal anywhere is O(1) (unlink the node); the
/// front is always the head, with no holes to skip. Each order is its own node, so a
/// sweep through a deep queue follows one pointer per order.
class ListQueue {
public:
  struct Node {
    BasicOrder order;
    Node *prev;
    Node *next;
    void *owner;  // nullptr: the node is free
  };
  using Handle = Node *;

  struct Context : utils::MemoryPool<Node> {
    explicit Context(std::size_t nodes) : utils::MemoryPool<Node>{nodes} { assert(nodes <= kNoRef); }
    explicit Context(const BookConfig &cfg) : Context{cfg.queueCapacity ? cfg.queueCapacity : cfg.maxOrders} {}

    [[nodiscard]] auto ref(Handle h) const noexcept -> OrderRef { return static_cast<OrderRef>(this->indexOf(h)); }
    [[nodiscard]] auto find(OrderRef r, OrderId id) noexcept -> Handle {
      if (r >= this->capacity()) [[unlikely]]
        return nullptr;
      Node *n = this->at(r);
      return n->owner && n->order.orderId_ == id ? n : nullptr;
    }
  };

  explicit ListQueue(Context &ctx, void *owner = nullptr) noexcept : pool_{&ctx}, owner_{owner ? owner : this} {}

  ~ListQueue() {
    while (first_)
      remove(first_);
  }

  ListQueue(const ListQueue &) = delete;
  ListQueue &operator=(const ListQueue &) = delete;
  ListQueue(ListQueue &&) = delete;
  ListQueue &operator=(ListQueue &&) = delete;

  [[nodiscard]] auto push(const BasicOrder &order) noexcept -> Handle {
    Node *n = pool_->alloc();
    if (!n) [[unlikely]]
      return nullptr;
    n->order = order;
    n->owner = owner_;
    if (!first_) {
      first_ = n->next = n->prev = n;
    } else {
      Node *last = first_->prev;
      last->next = n;
      n->prev = last;
      n->next = first_;
      first_->prev = n;
    }
    return n;
  }

  [[nodiscard]] static auto valid(Handle h) noexcept -> bool { return h != nullptr; }
  [[nodiscard]] static auto owner(Handle h) noexcept -> void * { return h->owner; }

  auto remove(Handle n) noexcept -> void {
    if (n->next == n) {
      assert(n == first_ && "remove of an order that is not in this queue");
      first_ = nullptr;
    } else {
      n->prev->next = n->next;
      n->next->prev = n->prev;
      if (n == first_)
        first_ = n->next;
    }
    n->owner = nullptr;
    [[maybe_unused]] const bool freed = pool_->free(n);
    assert(freed && "bad free in ListQueue::remove");
  }

  [[nodiscard]] static auto get(Handle h) noexcept -> BasicOrder * { return &h->order; }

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
};

} // namespace stockex::book
