#pragma once

#include <concepts>
#include <cstddef>

#include "book/config.hpp"
#include "book/side.hpp"
#include "book/stats.hpp"
#include "book/types.hpp"
#include "models/basic_types.hpp"

namespace stockex::book {

/// What a price level's queue stores per resting order. Who sent it is not the book's
/// business: the engine maps order ids to clients.
struct BasicOrder {
  models::OrderId orderId_;
  models::Quantity qty_;
};

/// The FIFO of resting orders at one price.
///
/// - Every queue of a book draws its storage from one shared Context, built from the
///   book's BookConfig. A queue also takes a pointer to its owner (the level).
/// - push() returns a Handle that the book keeps for the order; valid() tells whether
///   the push succeeded (it fails only when the Context is exhausted).
/// - remove(h) takes out a live order anywhere in the queue. The book only passes
///   handles of orders it knows are live: a removed or filled order's handle is
///   never used again (its slot may already hold another order).
/// - get(h) reaches a live order through its handle alone, owner(h) its queue's owner.
/// - Context::ref(h) is the order's reference; Context::find(r, id) the handle back, or
///   an invalid one unless r holds a live order with that id. Any r is safe.
/// - front()/pop() serve the queue in time priority; front() of an empty queue is
///   nullptr. Call front() right before pop(): a queue may pop the order it returned.
template <class Q>
concept OrderQueue =
    requires(Q q, const Q cq, typename Q::Context &ctx, const BasicOrder &o, typename Q::Handle h,
             const BookConfig &cfg, OrderRef r, OrderId id) {
      typename Q::Context;
      typename Q::Handle;
      requires std::constructible_from<typename Q::Context, const BookConfig &>;
      requires std::constructible_from<Q, typename Q::Context &, void *>;
      { ctx.ref(h) } -> std::same_as<OrderRef>;
      { ctx.find(r, id) } -> std::same_as<typename Q::Handle>;
      { Q::owner(h) } -> std::same_as<void *>;
      { q.push(o) } -> std::same_as<typename Q::Handle>;
      { Q::valid(h) } -> std::same_as<bool>;
      { q.remove(h) } -> std::same_as<void>;
      { q.front() } -> std::same_as<BasicOrder *>;
      { q.pop() } -> std::same_as<void>;
      { cq.empty() } -> std::same_as<bool>;
      { Q::get(h) } -> std::same_as<BasicOrder *>;
    };

/// A queue that can fill orders from its front by itself, many at a time, instead of one
/// front() and pop() per order. The book uses it for long sweeps, on the levels where
/// fillPays() says that it is faster. fill(quantity, price, out, room) writes at most `room`
/// fills to `out` and stops when the quantity, the room or the queue runs out. None of the
/// three is empty when the book calls it. A match fills Q::kFillsBeforeSweep orders one by one
/// before the book asks at all.
template <class Q>
concept FillingQueue = OrderQueue<Q> && requires(Q q, Quantity quantity, Price price, Fill *out, std::size_t room) {
  { q.fill(quantity, price, out, room) } -> std::same_as<Filled>;
  { q.fillPays() } -> std::same_as<bool>;
  { Q::kFillsBeforeSweep } -> std::convertible_to<std::size_t>;
};

/// A queue that can take an order out without looking at anything but the order's own
/// storage. removeInPlace(h) does so if the queue keeps other orders for sure, and returns
/// true: the level stays, and the book does not have to touch it. Otherwise it changes
/// nothing and returns false, and the book calls remove(h).
template <class Q>
concept InPlaceRemoval = OrderQueue<Q> && requires(typename Q::Handle h) {
  { Q::removeInPlace(h) } -> std::same_as<bool>;
};

/// The price levels of one side, best first. It owns the levels' memory: insert()
/// builds a level (its arguments go to the level's constructor) and erase() destroys
/// it. Lookup by price and the order of levels are both its business; the book only
/// sees this interface.
///
/// - find(p): the level at price p, or nullptr.
/// - insert(stats, p, args...): a new level at p (p must not be live yet), placed in
///   price order, or why it could not be made (the side or its off-grid fallback is
///   full; the side is then unchanged). Reports to `stats` what it did.
/// - erase(level): removes a live level.
/// - best(), next(level): the best level and the next worse one (nullptr at the end).
template <class L>
concept SideLevels =
    requires(L l, const L cl, Price p, typename L::Level *level, NoStats &stats) {
      typename L::Level;
      requires std::constructible_from<L, const BookConfig &>;
      { cl.find(p) } -> std::same_as<typename L::Level *>;
      { l.erase(level) } -> std::same_as<void>;
      { cl.best() } -> std::same_as<typename L::Level *>;
      { cl.next(level) } -> std::same_as<typename L::Level *>;
      { cl.size() } -> std::same_as<std::size_t>;
    };

} // namespace stockex::book
