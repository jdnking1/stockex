#pragma once
// Compact replay format for real market data, written by scripts/mbo_to_events.py
// from Databento MBO files and read by abReplay --real.
//
// File: RealEventFileHeader, then `count` RealEvent records (little endian).
#include <cstdint>

namespace stockex::benchmarks {

enum class RealEventType : uint8_t {
  CLEAR = 0,   // remove every resting order (book reset)
  ADD = 1,     // ref = venue order id; price, qty, side of the new order
  CANCEL = 2,  // ref = venue order id; the whole remaining size is cancelled
  REDUCE = 3,  // ref = venue order id; qty is removed, the order keeps its place
  EXEC = 4,    // ref = venue order id; qty executed against a resting order
  MATCH = 5,   // an aggressive order: side, limit price (worst book price it reached)
               // and qty; ref = number of EXEC records that follow and belong to it
};

inline constexpr uint8_t REAL_FLAG_SNAPSHOT = 1;  // part of the start-of-day book snapshot
inline constexpr uint8_t REAL_FLAG_AUCTION = 2;   // execution in an auction/cross, no MATCH
inline constexpr uint8_t REAL_FLAG_NONFIFO = 4;   // aggressive execution the venue allocated
                                                  // differently from price-time priority, no MATCH

struct RealEvent {
  uint64_t ts;    // venue timestamp, ns since the epoch
  uint64_t ref;   // see RealEventType
  int64_t price;  // 1e-9 units
  uint32_t qty;
  RealEventType type;
  uint8_t side;   // models::Side: 1 = BUY, 2 = SELL
  uint8_t flags;
  uint8_t pad;
};
static_assert(sizeof(RealEvent) == 32);

struct RealEventFileHeader {
  char magic[8];        // "STKXEV01"
  uint32_t version;     // 1
  uint32_t recordSize;  // sizeof(RealEvent)
  uint64_t count;
  uint64_t reserved;
};
static_assert(sizeof(RealEventFileHeader) == 32);

} // namespace stockex::benchmarks
