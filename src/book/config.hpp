#pragma once

#include <cstddef>

namespace stockex::book {

/// Capacities of one order book, set at construction. Everything here is sized and
/// touched once when the book is built; nothing grows on the hot path.
///
/// The named configs cover the Nasdaq days profiled so far with at least 2x headroom
/// (scripts/mbo_data.py profile names the one a day needs):
///   small     most names (CSCO, EXC)
///   standard  the default: AAPL, TSLA, QQQ, the April 2025 tariff days
///   large     NVDA (366,405 live orders, 11,766 levels on one side)
///   ipo       an IPO day (ANT: 881,276 live orders)
struct BookConfig {
  /// Live orders. Sizes the order index (HashIndex: a table of 2 x this, rounded up
  /// to a power of two) and the queue pool.
  std::size_t maxOrders = 262'144;

  /// Live price levels on each side. Bids and asks have their own level storage,
  /// lookup table and ordering structure.
  std::size_t maxLevelsPerSide = 16'384;

  /// Ladder books: live levels on each side whose price is off the tick grid (they
  /// go to a small fallback tree).
  std::size_t maxOffGridLevelsPerSide = 256;

  /// Fills one match() can return; a larger sweep stops there and reports overflow.
  std::size_t maxMatchEvents = 1'000;

  /// Storage units of the order queues' shared pool (chunks for ChunkQueue, order
  /// nodes for ListQueue). 0: the queue picks a size from the limits above.
  std::size_t queueCapacity = 0;

  [[nodiscard]] static constexpr auto small() -> BookConfig {
    return {.maxOrders = 65'536, .maxLevelsPerSide = 4'096};
  }
  [[nodiscard]] static constexpr auto standard() -> BookConfig { return {}; }
  [[nodiscard]] static constexpr auto large() -> BookConfig {
    return {.maxOrders = 1'048'576, .maxLevelsPerSide = 32'768};
  }
  [[nodiscard]] static constexpr auto ipo() -> BookConfig {
    return {.maxOrders = 2'097'152, .maxLevelsPerSide = 32'768};
  }
};

} // namespace stockex::book
