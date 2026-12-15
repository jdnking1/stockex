#pragma once

#include <array>
#include <cstddef>
#include <expected>
#include <vector>

#include "models/basic_types.hpp"
#include "models/constants.hpp"
#include "types.hpp"
#include "utils/memory_pool.hpp"

namespace stockex::engine {

struct OrderBookV1Order {
  models::OrderId orderId_;
  models::Quantity qty_;
  models::ClientId clientId_;
  models::Price price_;
  OrderBookV1Order *next_{nullptr};
  OrderBookV1Order *prev_{nullptr};

  OrderBookV1Order(models::OrderId id, models::Quantity qty,
                   models::ClientId cid, models::Price p)
      : orderId_{id}, qty_{qty}, clientId_{cid}, price_{p} {}
};

struct OrderBookV1PriceLevel {
  models::Side side_;
  models::Price price_;
  OrderBookV1PriceLevel *prev_{nullptr};
  OrderBookV1PriceLevel *next_{nullptr};
  OrderBookV1Order *first_order_{nullptr};

  OrderBookV1PriceLevel(models::Side side, models::Price price) noexcept
      : side_{side}, price_{price} {
    prev_ = next_ = this;
  }

  auto isMatchable(models::Price p) const noexcept {
    return side_ == models::Side::BUY ? price_ >= p : price_ <= p;
  }

  auto isBetter(const OrderBookV1PriceLevel *p) const noexcept {
    return side_ == models::Side::BUY ? price_ > p->price_ : price_ < p->price_;
  }

  auto addOrder(OrderBookV1Order *o) {
    if (first_order_ == nullptr) {
      first_order_ = o;
      o->next_ = o;
      o->prev_ = o;
    } else {
      auto *last_order = first_order_->prev_;
      last_order->next_ = o;
      o->prev_ = last_order;
      o->next_ = first_order_;
      first_order_->prev_ = o;
    }
  }

  auto removeOrder(OrderBookV1Order *o) {
    if (o == first_order_ && first_order_->next_ == first_order_) {
      first_order_ = nullptr;
      return;
    }

    auto right = o->next_;
    auto left = o->prev_;

    left->next_ = right;
    right->prev_ = left;

    if (o == first_order_) {
      first_order_ = right;
    }
  }

  auto getFrontOrder() { return first_order_; }

  auto isEmpty() { return first_order_ == nullptr; }
};

class OrderBookV1 {
public:
  explicit OrderBookV1(models::InstrumentId instrument,
                       std::size_t maxOrders = models::MAX_NUM_ORDERS)
      : orders_{maxOrders}, instrument_{instrument} {
    freeList_.reserve(maxOrders);
  }

  OrderBookV1(const OrderBookV1 &) = delete;
  OrderBookV1(OrderBookV1 &&) = delete;
  OrderBookV1 &operator=(const OrderBookV1 &) = delete;
  OrderBookV1 &operator=(OrderBookV1 &&) = delete;

  [[nodiscard]] auto addOrder(models::ClientId clientId, models::Side side,
                              models::Price price,
                              models::Quantity quantity) noexcept
      -> std::expected<models::OrderId, OrderBookError>;

  auto removeOrder(models::OrderId orderId) noexcept
      -> std::expected<void, OrderBookError>;

  [[nodiscard]] MatchResultSet match(models::ClientId clientId,
                                     models::Side side, models::Price price,
                                     models::Quantity quantity) noexcept;

  [[nodiscard]] static auto getPriceIndex(models::Price price) noexcept {
    return static_cast<std::size_t>(price) & models::PRICE_LEVEL_TABLE_MASK;
  }

  [[nodiscard]] auto getOrder(models::OrderId orderId) const noexcept
      -> const OrderBookV1Order * {
    return orders_[orderId];
  }

  [[nodiscard]] auto getPriceLevel(models::Price price) noexcept
      -> OrderBookV1PriceLevel * {
    auto slot = getPriceIndex(price);

    while (priceLevels_[slot]) {
      if (priceLevels_[slot]->price_ == price)
        return priceLevels_[slot];
      slot = (slot + 1) & models::PRICE_LEVEL_TABLE_MASK;
    }

    return nullptr;
  }

  [[nodiscard]] auto getPriceLevel(models::Price price) const noexcept
      -> const OrderBookV1PriceLevel * {
    auto slot = getPriceIndex(price);

    while (priceLevels_[slot]) {
      if (priceLevels_[slot]->price_ == price)
        return priceLevels_[slot];
      slot = (slot + 1) & models::PRICE_LEVEL_TABLE_MASK;
    }

    return nullptr;
  }

private:
  auto allocateOrderId() noexcept -> models::OrderId {
    if (!freeList_.empty()) {
      auto id = freeList_.back();
      freeList_.pop_back();
      return id;
    }
    return nextId_++;
  }

  [[nodiscard]] auto peekNextOrderId() const noexcept -> models::OrderId {
    if (!freeList_.empty()) {
      return freeList_.back();
    }
    return nextId_;
  }

  auto releaseOrderId(models::OrderId id) noexcept -> void {
    freeList_.push_back(id);
  }

  [[nodiscard]] auto findEmptySlot(models::Price price) noexcept
      -> std::size_t {
    auto slot = getPriceIndex(price);

    while (priceLevels_[slot]) {
      slot = (slot + 1) & models::PRICE_LEVEL_TABLE_MASK;
    }

    return slot;
  }

  [[nodiscard]] auto findOccupiedSlot(models::Price price) const noexcept
      -> std::size_t {
    auto slot = getPriceIndex(price);

    while (!priceLevels_[slot] || priceLevels_[slot]->price_ != price) {
      slot = (slot + 1) & models::PRICE_LEVEL_TABLE_MASK;
    }

    return slot;
  }

  auto addPriceLevel(models::Side side, models::Price price) noexcept
      -> OrderBookV1PriceLevel *;

  auto removePriceLevel(OrderBookV1PriceLevel *priceLevel) noexcept -> void;

  auto removeHeadOrder(OrderBookV1PriceLevel *priceLevel,
                       OrderBookV1Order *order) noexcept -> void {
    auto id = priceLevel->getFrontOrder()->orderId_;
    releaseOrderId(id);
    priceLevel->removeOrder(priceLevel->getFrontOrder());
    orderAllocator_.free(order);
    if (priceLevel->isEmpty()) {
      removePriceLevel(priceLevel);
    }
    orders_[id] = nullptr;
  }

  auto insertPriceLevelBefore(OrderBookV1PriceLevel *current,
                              OrderBookV1PriceLevel *newPriceLevel) noexcept
      -> void;

  OrderBookV1PriceLevel *bestBid_{};
  OrderBookV1PriceLevel *bestAsk_{};

  std::array<OrderBookV1PriceLevel *, models::PRICE_LEVEL_TABLE_SIZE> priceLevels_{};

  std::vector<OrderBookV1Order *> orders_;
  std::vector<models::OrderId> freeList_;
  models::OrderId nextId_{0};

  std::array<MatchResult, models::MAX_MATCH_EVENTS> matchResults_{};

  utils::MemoryPool<OrderBookV1PriceLevel> priceLevelAllocator_{
      models::MAX_PRICE_LEVELS};

  utils::MemoryPool<OrderBookV1Order> orderAllocator_{models::MAX_NUM_ORDERS};

  models::InstrumentId instrument_{};
};
} // namespace stockex::engine
