#pragma once

#include <algorithm>
#include <expected>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "book/config.hpp"
#include "book/types.hpp"

namespace stockex::book {

/// A slow, obviously correct book with the same interface and the same outcomes as
/// OrderBook: standard containers, no pools, no tricks. Used to check the real books
/// (tests, abReplay --verify), never to measure. Capacity limits: only maxOrders and
/// maxMatchEvents (it has no level or queue pools).
class ReferenceBook {
  struct Order {
    OrderId id;
    Quantity qty;
  };
  using Queue = std::list<Order>;
  using Bids = std::map<Price, Queue, std::greater<>>;
  using Asks = std::map<Price, Queue, std::less<>>;
  struct Where {
    Side side;
    Price price;
    Queue::iterator it;
  };

public:
  explicit ReferenceBook(const BookConfig &cfg = {}) : cfg_{cfg} {}

  auto addOrder(OrderId id, Side side, Price price, Quantity qty) -> std::expected<void, BookError> {
    if (where_.size() >= cfg_.maxOrders)
      return std::unexpected(BookError::OrderCapacityExhausted);
    Queue &q = side == Side::BUY ? bids_[price] : asks_[price];
    q.push_back({id, qty});
    where_.emplace(id, Where{side, price, std::prev(q.end())});
    return {};
  }

  auto removeOrder(OrderId id) -> std::expected<void, BookError> {
    auto w = where_.find(id);
    if (w == where_.end())
      return std::unexpected(BookError::UnknownOrderId);
    erase(w);
    return {};
  }

  auto reduceOrder(OrderId id, Quantity by) -> std::expected<void, BookError> {
    auto w = where_.find(id);
    if (w == where_.end())
      return std::unexpected(BookError::UnknownOrderId);
    if (by >= w->second.it->qty)
      erase(w);
    else
      w->second.it->qty -= by;
    return {};
  }

  auto match(Side side, Price limit, Quantity qty) -> MatchResult {
    fills_.clear();
    return side == Side::BUY ? sweep(asks_, [&](Price p) { return p <= limit; }, qty)
                             : sweep(bids_, [&](Price p) { return p >= limit; }, qty);
  }

  [[nodiscard]] auto lookupOrder(OrderId id) const -> std::optional<OrderView> {
    auto w = where_.find(id);
    if (w == where_.end())
      return std::nullopt;
    return OrderView{w->second.side, w->second.price, w->second.it->qty};
  }

  [[nodiscard]] auto bestPrice(Side side) const -> std::optional<Price> {
    if (side == Side::BUY)
      return bids_.empty() ? std::nullopt : std::optional{bids_.begin()->first};
    return asks_.empty() ? std::nullopt : std::optional{asks_.begin()->first};
  }

  [[nodiscard]] auto liveOrders() const -> std::size_t { return where_.size(); }

  /// Prices of one side's levels, best first.
  [[nodiscard]] auto levels(Side side) const -> std::vector<Price> {
    std::vector<Price> v;
    if (side == Side::BUY)
      for (const auto &[p, q] : bids_)
        v.push_back(p);
    else
      for (const auto &[p, q] : asks_)
        v.push_back(p);
    return v;
  }

private:
  template <class Map, class Ok> auto sweep(Map &levels, Ok ok, Quantity qty) -> MatchResult {
    while (qty > 0 && !levels.empty() && ok(levels.begin()->first) && fills_.size() < cfg_.maxMatchEvents) {
      auto lvl = levels.begin();
      Order &o = lvl->second.front();
      const Quantity t = std::min(qty, o.qty);
      qty -= t;
      o.qty -= t;
      fills_.push_back({o.id, lvl->first, t, o.qty});
      if (o.qty == 0) {
        where_.erase(o.id);
        lvl->second.pop_front();
        if (lvl->second.empty())
          levels.erase(lvl);
      }
    }
    const bool overflow = fills_.size() == cfg_.maxMatchEvents && !levels.empty() && ok(levels.begin()->first);
    return {{fills_.data(), fills_.size()}, qty, overflow};
  }

  auto erase(std::unordered_map<OrderId, Where>::iterator w) -> void {
    const Where x = w->second;
    where_.erase(w);
    auto drop = [&](auto &levels) {
      auto lvl = levels.find(x.price);
      lvl->second.erase(x.it);
      if (lvl->second.empty())
        levels.erase(lvl);
    };
    if (x.side == Side::BUY)
      drop(bids_);
    else
      drop(asks_);
  }

  BookConfig cfg_;
  Bids bids_;
  Asks asks_;
  std::unordered_map<OrderId, Where> where_;
  std::vector<Fill> fills_;
};

} // namespace stockex::book
