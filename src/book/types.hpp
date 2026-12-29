#pragma once

#include <cstdint>
#include <span>

#include "models/basic_types.hpp"

namespace stockex::book {

using models::OrderId;
using models::Price;
using models::Quantity;
using models::Side;

inline constexpr OrderId kNoOrder = models::INVALID_ORDER_ID;

/// Where an order rests in its book: addOrder() gives it out, the caller keeps it and
/// hands it back with the order's id. Any value is safe to pass.
using OrderRef = std::uint32_t;
inline constexpr OrderRef kNoRef = ~OrderRef{0};

enum class BookError : std::uint8_t {
  UnknownOrderId,           
  OrderCapacityExhausted,   
  PriceLevelCapacityExhausted, 
  QueueCapacityExhausted,
  OffGridCapacityExhausted,
};

struct Fill {
  OrderId orderId_;     
  Price price_;         
  Quantity quantity_; 
  Quantity remaining_;
};

/// What FillingQueue::fill() did to one queue.
struct Filled {
  std::size_t fills;    // written
  std::size_t removed;  // orders filled completely, which left the queue
  Quantity remaining;   // of the quantity asked for
};

struct MatchResult {
  std::span<const Fill> fills_;
  Quantity remaining_;  
  bool overflow_;      
};

struct OrderView {
  Side side_;
  Price price_;
  Quantity qty_;
};

struct AddLevelStats {
  bool newLevel{};         
  std::uint32_t sideLevels{};  
  std::uint32_t walked{};  
  std::uint32_t better{};
  bool hinted{};
  bool offGrid{};
};

} // namespace stockex::book
