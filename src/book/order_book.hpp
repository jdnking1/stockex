#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <expected>
#include <optional>
#include <type_traits>
#include <vector>

#include "book/concepts.hpp"
#include "book/config.hpp"
#include "book/side.hpp"
#include "book/stats.hpp"
#include "book/types.hpp"

namespace stockex::book {

/// A price level: its side, price and the queue of orders resting there.
template <OrderQueue Q> struct Level {
  Side side_;
  Price price_;
  Q orders_;

  Level(Side side, Price price, typename Q::Context &ctx) noexcept : side_{side}, price_{price}, orders_{ctx, this} {}
};

/// A limit order book built from parts:
///   Q       the queue of orders at one price (ChunkQueue<N>, ListQueue, ...)
///   Levels  how each side finds and orders its levels (Walk, Tree<...>, Ladder<...>);
///           Levels::Side<Bid, Level> and Levels::Side<Ask, Level> are the two sides
///   Stats   what the book reports about each add (NoStats compiles away)
///
/// The book keeps prices, queues and time priority, nothing else. It has no table of
/// order ids: addOrder() returns a reference, and the caller hands it back with the id
/// to cancel or reduce. The book refuses a reference whose order is gone, so the caller
/// need not forget the references of filled orders. Ids are the caller's too, and must
/// not be reused. An incoming order is the caller's two steps: match() against the
/// other side, then addOrder() of what is left, under the id the caller gave the order.
///
/// Bids and asks are separate structures with the side as a type, so a public call
/// branches on the side once and everything below it is side-specific code.
template <OrderQueue Q, class Levels, class Stats = NoStats> class OrderBook {
public:
  using Queue = Q;
  using LevelPolicy = Levels;
  using StatsType = Stats;
  using Level = book::Level<Q>;
  using BidLevels = typename Levels::template Side<Bid, Level>;
  using AskLevels = typename Levels::template Side<Ask, Level>;
  static_assert(SideLevels<BidLevels> && SideLevels<AskLevels>);
  static_assert(std::same_as<typename BidLevels::Level, Level> && std::same_as<typename AskLevels::Level, Level>);

  explicit OrderBook(const BookConfig &cfg = {})
      : cfg_{cfg}, queues_{cfg}, bids_{cfg}, asks_{cfg}, fills_(cfg.maxMatchEvents),
        stop_{fillsBeforeSweep(cfg)} {}

  OrderBook(const OrderBook &) = delete;
  OrderBook(OrderBook &&) = delete;
  OrderBook &operator=(const OrderBook &) = delete;
  OrderBook &operator=(OrderBook &&) = delete;

  auto addOrder(OrderId id, Side side, Price price, Quantity quantity) noexcept -> std::expected<OrderRef, BookError> {
    return side == Side::BUY ? addOn(bids_, id, price, quantity) : addOn(asks_, id, price, quantity);
  }

  auto removeOrder(OrderRef ref, OrderId id) noexcept -> std::expected<void, BookError> {
    const auto h = queues_.find(ref, id);
    if (!Q::valid(h)) [[unlikely]]
      return std::unexpected(BookError::UnknownOrderId);
    remove(h);
    return {};
  }

  auto reduceOrder(OrderRef ref, OrderId id, Quantity reduceBy) noexcept -> std::expected<void, BookError> {
    const auto h = queues_.find(ref, id);
    if (!Q::valid(h)) [[unlikely]]
      return std::unexpected(BookError::UnknownOrderId);
    BasicOrder *order = Q::get(h);
    if (reduceBy >= order->qty_)
      remove(h);
    else
      order->qty_ -= reduceBy;
    return {};
  }

  [[nodiscard]] auto match(Side side, Price limit, Quantity quantity) noexcept -> MatchResult {
    return side == Side::BUY ? matchOn(asks_, limit, quantity) : matchOn(bids_, limit, quantity);
  }

  // ---------------------------------------------------------------- queries
  // For checks, tools and tests, not hot paths.

  [[nodiscard]] auto lookupOrder(OrderRef ref, OrderId id) const noexcept -> std::optional<OrderView> {
    const auto h = const_cast<OrderBook *>(this)->queues_.find(ref, id);
    if (!Q::valid(h))
      return std::nullopt;
    const Level *level = static_cast<const Level *>(Q::owner(h));
    return OrderView{level->side_, level->price_, Q::get(h)->qty_};
  }

  [[nodiscard]] auto bestPrice(Side side) const noexcept -> std::optional<Price> {
    const Level *l = side == Side::BUY ? bids_.best() : asks_.best();
    if (!l)
      return std::nullopt;
    return l->price_;
  }

  [[nodiscard]] auto getPriceLevel(Side side, Price price) const noexcept -> const Level * {
    return side == Side::BUY ? bids_.find(price) : asks_.find(price);
  }

  [[nodiscard]] auto getPriceLevel(Price price) const noexcept -> const Level * {
    if (const Level *l = bids_.find(price))
      return l;
    return asks_.find(price);
  }

  [[nodiscard]] auto liveOrders() const noexcept -> std::size_t { return live_; }
  [[nodiscard]] auto bids() const noexcept -> const BidLevels & { return bids_; }
  [[nodiscard]] auto asks() const noexcept -> const AskLevels & { return asks_; }
  [[nodiscard]] auto config() const noexcept -> const BookConfig & { return cfg_; }

  [[nodiscard]] auto stats() const noexcept -> const Stats & { return stats_; }

  [[nodiscard]] auto lastAddStats() const noexcept -> const AddLevelStats &
    requires Stats::kEnabled
  {
    return stats_.last;
  }

private:
  /// A match fills this many orders one by one before it hands long levels to a FillingQueue,
  /// which says how many. Changing over costs more than 100 cycles, which only a long match
  /// wins back.
  static constexpr auto fillsBeforeSweep(const BookConfig &cfg) noexcept -> std::size_t {
    if constexpr (FillingQueue<Q>)
      return std::min(Q::kFillsBeforeSweep, cfg.maxMatchEvents);
    else
      return cfg.maxMatchEvents;
  }

  template <class SideT>
  auto addOn(SideT &levels, OrderId id, Price price, Quantity quantity) noexcept -> std::expected<OrderRef, BookError> {
    stats_.beginAdd();
    if (live_ >= cfg_.maxOrders) [[unlikely]]
      return std::unexpected(BookError::OrderCapacityExhausted);

    Level *level = levels.find(price);
    if (!level) {
      auto made = levels.insert(stats_, price, queues_);
      if (!made) [[unlikely]]
        return std::unexpected(made.error());
      level = *made;
    }

    const auto handle = level->orders_.push({id, quantity});
    if (!Q::valid(handle)) [[unlikely]] {
      if (level->orders_.empty())
        levels.erase(level);
      return std::unexpected(BookError::QueueCapacityExhausted);
    }
    ++live_;
    return queues_.ref(handle);
  }

  template <class SideT> static constexpr bool kBids = std::same_as<SideT, BidLevels>;

  template <class SideT> [[nodiscard]] static auto crosses(const Level *level, Price limit) noexcept -> bool {
    return level && std::conditional_t<kBids<SideT>, Bid, Ask>::matchable(level->price_, limit);
  }

  template <class SideT>
  auto matchOn(SideT &resting, Price limit, Quantity quantity) noexcept -> MatchResult {
    Quantity remaining = quantity;
    std::size_t count = 0;
    Level *best = resting.best();
    while (remaining > 0 && crosses<SideT>(best, limit) && count < stop_)
      fillFront(resting, best, remaining, count);

    if (count == stop_) [[unlikely]] {
      if constexpr (FillingQueue<Q>)
        return sweepOn(resting, limit, remaining, count);
      else
        return {{fills_.data(), count}, remaining, crosses<SideT>(best, limit)};
    }
    return {{fills_.data(), count}, remaining, false};
  }

  /// Fills the first order of the best level, and moves `best` on if that was the last one there.
  template <class SideT>
  [[gnu::always_inline]] auto fillFront(SideT &resting, Level *&best, Quantity &remaining, std::size_t &count) noexcept
      -> void {
    BasicOrder *order = best->orders_.front();
    const Quantity qty = std::min(remaining, order->qty_);
    remaining -= qty;
    order->qty_ -= qty;
    fills_[count++] = {order->orderId_, best->price_, qty, order->qty_};
    if (order->qty_ == 0) {
      --live_;
      best->orders_.pop();
      if (best->orders_.empty()) {
        resting.erase(best);
        best = resting.best();
      }
    }
  }

  /// The rest of a match that has made `count` fills: a level that is deep enough for it is
  /// left to its queue's fill(). A function of its own, because nearly all matches are short: they
  /// never get here, and matchOn() stays as small as without it.
  template <class SideT>
  [[gnu::noinline]] auto sweepOn(SideT &resting, Price limit, Quantity remaining, std::size_t count) noexcept
      -> MatchResult
    requires FillingQueue<Q>
  {
    const std::size_t maxCount = fills_.size();
    Level *best = resting.best();
    while (remaining > 0 && crosses<SideT>(best, limit) && count < maxCount) {
      if (!best->orders_.fillPays()) {
        fillFront(resting, best, remaining, count);
        continue;
      }
      const Filled f = best->orders_.fill(remaining, best->price_, fills_.data() + count, maxCount - count);
      remaining = f.remaining;
      count += f.fills;
      live_ -= f.removed;
      if (best->orders_.empty()) {
        resting.erase(best);
        best = resting.best();
      }
    }
    const bool overflow = count == maxCount && crosses<SideT>(best, limit);
    return {{fills_.data(), count}, remaining, overflow};
  }

  auto remove(typename Q::Handle h) noexcept -> void {
    if constexpr (InPlaceRemoval<Q>) {
      if (Q::removeInPlace(h)) {
        --live_;
        return;
      }
    }
    Level *level = static_cast<Level *>(Q::owner(h));
    --live_;
    level->orders_.remove(h);
    if (level->orders_.empty()) {
      if (level->side_ == Side::BUY)
        bids_.erase(level);
      else
        asks_.erase(level);
    }
  }

  BookConfig cfg_;
  typename Q::Context queues_;
  BidLevels bids_;
  AskLevels asks_;
  std::size_t live_{};
  std::vector<Fill> fills_;
  std::size_t stop_;  // fills after which matchOn() ends: the most there can be, or a sweep takes over
  [[no_unique_address]] Stats stats_;
};

} // namespace stockex::book
