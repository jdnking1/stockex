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
#include "book/order_index.hpp"
#include "book/side.hpp"
#include "book/stats.hpp"
#include "book/types.hpp"

namespace stockex::book {

/// A price level: its side, price and the queue of orders resting there.
template <OrderQueue Q> struct Level {
  Side side_;
  Price price_;
  Q orders_;

  Level(Side side, Price price, typename Q::Context &ctx) noexcept : side_{side}, price_{price}, orders_{ctx} {}
};

/// A limit order book built from parts:
///   Q       the queue of orders at one price (ChunkQueue<N>, ListQueue, ...)
///   Levels  how each side finds and orders its levels (Walk, Tree<...>, Ladder<...>);
///           Levels::Side<Bid, Level> and Levels::Side<Ask, Level> are the two sides
///   Index   order id -> the order's queue handle and level (HashIndex, ...)
///   Stats   what the book reports about each add (NoStats compiles away)
///
/// The book keeps prices, queues and time priority, nothing else. Order ids are the
/// caller's (the engine's sequence; the book does not check them), and who sent an
/// order is the engine's business. An incoming order is the caller's two steps:
/// match() against the other side, then addOrder() of what is left, under the id the
/// caller gave the order.
///
/// Bids and asks are separate structures with the side as a type, so a public call
/// branches on the side once and everything below it is side-specific code.
template <OrderQueue Q, class Levels, class Index = HashIndex, class Stats = NoStats> class OrderBook {
public:
  using Queue = Q;
  using LevelPolicy = Levels;
  using IndexPolicy = Index;
  using StatsType = Stats;
  using Level = book::Level<Q>;
  using BidLevels = typename Levels::template Side<Bid, Level>;
  using AskLevels = typename Levels::template Side<Ask, Level>;
  static_assert(SideLevels<BidLevels> && SideLevels<AskLevels>);
  static_assert(std::same_as<typename BidLevels::Level, Level> && std::same_as<typename AskLevels::Level, Level>);

  struct Record {
    typename Q::Handle handle{};
    Level *level{};
  };
  using Orders = typename Index::template Impl<Record>;
  static_assert(OrderIndexImpl<Orders, Record>);

  explicit OrderBook(const BookConfig &cfg = {})
      : cfg_{cfg}, queues_{cfg}, bids_{cfg}, asks_{cfg}, orders_{cfg}, fills_(cfg.maxMatchEvents) {}

  OrderBook(const OrderBook &) = delete;
  OrderBook(OrderBook &&) = delete;
  OrderBook &operator=(const OrderBook &) = delete;
  OrderBook &operator=(OrderBook &&) = delete;

  auto addOrder(OrderId id, Side side, Price price, Quantity quantity) noexcept -> std::expected<void, BookError> {
    return side == Side::BUY ? addOn(bids_, id, price, quantity) : addOn(asks_, id, price, quantity);
  }

  auto removeOrder(OrderId id) noexcept -> std::expected<void, BookError> {
    const auto pos = orders_.find(id);
    if (!orders_.found(pos)) [[unlikely]]
      return std::unexpected(BookError::UnknownOrderId);
    removeAt(pos);
    return {};
  }

  auto reduceOrder(OrderId id, Quantity reduceBy) noexcept -> std::expected<void, BookError> {
    const auto pos = orders_.find(id);
    if (!orders_.found(pos)) [[unlikely]]
      return std::unexpected(BookError::UnknownOrderId);
    BasicOrder *order = Q::get(orders_.get(pos).handle);
    if (reduceBy >= order->qty_)
      removeAt(pos);
    else
      order->qty_ -= reduceBy;
    return {};
  }

  [[nodiscard]] auto match(Side side, Price limit, Quantity quantity) noexcept -> MatchResult {
    return side == Side::BUY ? matchOn(asks_, limit, quantity) : matchOn(bids_, limit, quantity);
  }

  // ---------------------------------------------------------------- queries
  // For checks, tools and tests, not hot paths.

  [[nodiscard]] auto lookupOrder(OrderId id) const noexcept -> std::optional<OrderView> {
    const Record *r = orders_.lookup(id);
    if (!r)
      return std::nullopt;
    return OrderView{r->level->side_, r->level->price_, Q::get(r->handle)->qty_};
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
  template <class SideT>
  auto addOn(SideT &levels, OrderId id, Price price, Quantity quantity) noexcept -> std::expected<void, BookError> {
    stats_.beginAdd();
    if (live_ >= cfg_.maxOrders) [[unlikely]]
      return std::unexpected(BookError::OrderCapacityExhausted);

    Level *level = levels.find(price);
    if (!level) {
      level = levels.insert(stats_, price, queues_);
      if (!level) [[unlikely]]
        return std::unexpected(BookError::PriceLevelCapacityExhausted);
    }

    const auto handle = level->orders_.push({id, quantity});
    if (!Q::valid(handle)) [[unlikely]] {
      if (level->orders_.empty())
        levels.erase(level);
      return std::unexpected(BookError::QueueCapacityExhausted);
    }
    orders_.insert(id, {handle, level});
    ++live_;
    return {};
  }

  template <class SideT>
  auto matchOn(SideT &resting, Price limit, Quantity quantity) noexcept -> MatchResult {
    using S = std::conditional_t<std::same_as<SideT, BidLevels>, Bid, Ask>;
    Quantity remaining = quantity;
    std::size_t count = 0;
    const std::size_t maxCount = fills_.size();

    Level *best = resting.best();
    while (remaining > 0 && best && S::matchable(best->price_, limit) && count < maxCount) {
      BasicOrder *order = best->orders_.front();
      const Quantity qty = std::min(remaining, order->qty_);
      remaining -= qty;
      order->qty_ -= qty;
      fills_[count++] = {order->orderId_, best->price_, qty, order->qty_};
      if (order->qty_ == 0) {
        const auto pos = orders_.find(order->orderId_);
        assert(orders_.found(pos));
        orders_.erase(pos);
        --live_;
        best->orders_.pop();
        if (best->orders_.empty()) {
          resting.erase(best);
          best = resting.best();
        }
      }
    }
    const bool overflow = count == maxCount && best && S::matchable(best->price_, limit);
    return {{fills_.data(), count}, remaining, overflow};
  }

  auto removeAt(typename Orders::Pos pos) noexcept -> void {
    const Record rec = orders_.get(pos);
    orders_.erase(pos);
    --live_;
    rec.level->orders_.remove(rec.handle);
    if (rec.level->orders_.empty()) {
      if (rec.level->side_ == Side::BUY)
        bids_.erase(rec.level);
      else
        asks_.erase(rec.level);
    }
  }

  BookConfig cfg_;
  typename Q::Context queues_;
  BidLevels bids_;
  AskLevels asks_;
  Orders orders_;
  std::size_t live_{};
  std::vector<Fill> fills_;
  [[no_unique_address]] Stats stats_;
};

} // namespace stockex::book
