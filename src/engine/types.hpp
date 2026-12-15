#pragma once

#include <span>

#include "models/basic_types.hpp"

namespace stockex::engine {
enum class OrderBookError : uint8_t {
  OrderIdExhausted,
  PriceLevelPoolExhausted,
  OrderQueuePoolExhausted,
  InvalidOrderId,
};

struct MatchResult {
  models::OrderId incomingOrderId_{};
  models::OrderId matchedOrderId_{};
  models::Price price_{};
  models::Quantity quantity_{};
  models::Quantity matchedOrderRemainingQty_{};
  models::ClientId incomingClientId_{};
  models::ClientId matchedClientId_{};
  models::Side incomingOrderSide_;
  models::Side matchedOrderSide_;
};

struct MatchResultSet {
  std::span<MatchResult> matches_{};
  models::Quantity remainingQuantity_{};
  models::InstrumentId instrument_{};
  bool overflow_{false};
};
} // namespace stockex::engine