#pragma once

#include <cstddef>

namespace stockex::book {

/// Capacities of one order book, set at construction. Everything here is sized and
/// touched once when the book is built; nothing grows on the hot path.
///
/// Defaults are sized from real Nasdaq TotalView data (NVDA 2026-11-24: up to 18,399
/// live price levels; ANT IPO day 2026-11-19: up to 881,276 live orders).
struct BookConfig {
  /// Live orders. Sizes the order index (HashIndex: a table of 2 x this, rounded up
  /// to a power of two) and the queue pool.
  std::size_t maxOrders = 2'000'000;

  /// Live price levels on each side. Bids and asks have their own level storage,
  /// lookup table and ordering structure. 2 x 32,768 is the 65,536 levels per book
  /// the engine had before the split.
  std::size_t maxLevelsPerSide = 32'768;

  /// Fills one match() can return; a larger sweep stops there and reports overflow.
  std::size_t maxMatchEvents = 1'000;

  /// Storage units of the order queues' shared pool (chunks for ChunkQueue, order
  /// nodes for ListQueue). 0: the queue picks a size from the two limits above.
  std::size_t queueCapacity = 0;
};

} // namespace stockex::book
