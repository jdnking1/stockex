#pragma once

#include <concepts>
#include <functional>

#include "models/basic_types.hpp"

namespace stockex::book {

using models::Price;

/// A side of the book as a type. Everything that depends on the side (which price is
/// better, which resting price an incoming order can trade with, the comparator of an
/// ordered structure) is fixed at compile time, so the book's inner loops carry no
/// branch on the side.
struct Bid {
  static constexpr models::Side side = models::Side::BUY;
  using Compare = std::greater<Price>;  // best (highest) first
  [[nodiscard]] static constexpr auto better(Price a, Price b) noexcept -> bool { return a > b; }
  [[nodiscard]] static constexpr auto matchable(Price level, Price limit) noexcept -> bool { return level >= limit; }
};

struct Ask {
  static constexpr models::Side side = models::Side::SELL;
  using Compare = std::less<Price>;     // best (lowest) first
  [[nodiscard]] static constexpr auto better(Price a, Price b) noexcept -> bool { return a < b; }
  [[nodiscard]] static constexpr auto matchable(Price level, Price limit) noexcept -> bool { return level <= limit; }
};

template <class S>
concept SideTag = std::same_as<S, Bid> || std::same_as<S, Ask>;

} // namespace stockex::book
