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
///   book's BookConfig.
/// - push() returns a Handle that the book keeps for the order; valid() tells whether
///   the push succeeded (it fails only when the Context is exhausted).
/// - remove(h) takes out a live order anywhere in the queue. The book only passes
///   handles of orders it knows are live: a removed or filled order's handle is
///   never used again (its slot may already hold another order).
/// - get(h) reaches a live order through its handle alone.
/// - front()/pop() serve the queue in time priority; front() of an empty queue is
///   nullptr.
template <class Q>
concept OrderQueue =
    requires(Q q, const Q cq, typename Q::Context &ctx, const BasicOrder &o, typename Q::Handle h,
             const BookConfig &cfg) {
      typename Q::Context;
      typename Q::Handle;
      requires std::constructible_from<typename Q::Context, const BookConfig &>;
      requires std::constructible_from<Q, typename Q::Context &>;
      { q.push(o) } -> std::same_as<typename Q::Handle>;
      { Q::valid(h) } -> std::same_as<bool>;
      { q.remove(h) } -> std::same_as<void>;
      { q.front() } -> std::same_as<BasicOrder *>;
      { q.pop() } -> std::same_as<void>;
      { cq.empty() } -> std::same_as<bool>;
      { Q::get(h) } -> std::same_as<BasicOrder *>;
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

/// Order id -> where the order is. A policy with `template <class Record> class Impl`,
/// where Impl satisfies OrderIndexImpl. Ids are the caller's: sparse (an engine-wide
/// sequence shared by every instrument), never kNoOrder, never live twice.
///
/// - find(id): a position, found() or not; get(pos) is its record.
/// - erase(pos): removes a found position (every other position may move).
/// - insert(id, record): id must not be live.
/// - lookup(id): the record or nullptr, for const queries.
template <class I, class Record>
concept OrderIndexImpl =
    requires(I i, const I ci, models::OrderId id, const Record &r, typename I::Pos pos, const BookConfig &cfg) {
      typename I::Pos;
      requires std::constructible_from<I, const BookConfig &>;
      { i.find(id) } -> std::same_as<typename I::Pos>;
      { ci.found(pos) } -> std::same_as<bool>;
      { i.get(pos) } -> std::same_as<Record &>;
      { i.erase(pos) } -> std::same_as<void>;
      { i.insert(id, r) } -> std::same_as<void>;
      { ci.lookup(id) } -> std::same_as<const Record *>;
    };

} // namespace stockex::book
