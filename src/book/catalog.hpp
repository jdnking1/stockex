#pragma once

#include <algorithm>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <tuple>

#include "book/bitmap_queue.hpp"
#include "book/chunk_queue.hpp"
#include "book/levels.hpp"
#include "book/list_queue.hpp"
#include "book/order_book.hpp"
#include "book/sized_bitmap_queue.hpp"
#include "book/small_first_queue.hpp"
#include "book/stats.hpp"
#include "book/tail_list_queue.hpp"

// The order books the tools can build, by name. This is the one place where parts are
// put together: the bench picks a book by name at runtime, the tests run on every one.
// To try a new combination, add a line here.
namespace stockex::book::catalog {

template <std::size_t N> struct Name {
  char text[N]{};
  constexpr Name(const char (&s)[N]) { std::copy_n(s, N, text); }
  [[nodiscard]] constexpr auto view() const -> std::string_view { return {text, N - 1}; }
};

template <Name N, class Book> struct Entry {
  static constexpr std::string_view name = N.view();
  using type = Book;
};

template <std::size_t N> using Chunk = ChunkQueue<N>;
using List = ListQueue;
/// The same two queues with one change each, to tell what their design costs from what our code does.
using ListTail = TailListQueue;
using Chunk64Word = ChunkQueue<64, HeadScan::OneWord>;
/// A small first chunk per level (13 orders: 256 bytes with its header), then chunks of 61 (1 KB),
/// and long sweeps filled a chunk at a time.
using Chunk13Then61 = SmallFirstQueue<13, 61>;
/// Chunks of 64 with no counters: the bitmap says it all, and most cancels end at the chunk.
/// A long sweep is filled a chunk at a time (Bitmap64Sweep) or, to tell what that brings, order
/// by order like any other match (Bitmap64).
using Bitmap64Sweep = BitmapQueue;
struct Bitmap64 : BitmapQueue {
  using BitmapQueue::BitmapQueue;
  auto fillPays() const noexcept -> bool = delete;  // not a FillingQueue
};

/// Bitmap64Sweep with a loop that starts sooner or later, and with chunks of other sizes. Bitmap64Generic
/// is the control: Bitmap64Sweep again, from the code of the other sizes.
struct Bitmap64Sweep64 : BitmapQueue {
  using BitmapQueue::BitmapQueue;
  static constexpr std::size_t kFillsBeforeSweep = 64;
};
struct Bitmap64Sweep256 : BitmapQueue {
  using BitmapQueue::BitmapQueue;
  static constexpr std::size_t kFillsBeforeSweep = 256;
};
using Bitmap32Sweep = SizedBitmapQueue<32>;
using Bitmap64Generic = SizedBitmapQueue<64>;
using Bitmap128Sweep = SizedBitmapQueue<128>;
using Bitmap256Sweep = SizedBitmapQueue<256>;

/// The book to use when the choice does not matter.
using DefaultBook = OrderBook<Bitmap64Sweep, Ladder<>>;

// Names: <queue>-<levels>[+stats].
using Books = std::tuple<
    // the linked-list queue
    Entry<"list-walk", OrderBook<List, Walk>>,
    Entry<"list-tree", OrderBook<List, Tree<>>>,
    Entry<"list-ladder", OrderBook<List, Ladder<>>>,
    Entry<"list-tail-ladder", OrderBook<ListTail, Ladder<>>>,
    // the chunked bitmap queue
    Entry<"chunk128-walk", OrderBook<Chunk<128>, Walk>>,
    Entry<"chunk128-tree", OrderBook<Chunk<128>, Tree<>>>,
    Entry<"chunk128-tree-malloc", OrderBook<Chunk<128>, Tree<MallocNodes>>>,
    Entry<"chunk128-tree-pmr", OrderBook<Chunk<128>, Tree<PmrNodes>>>,
    Entry<"chunk128-tree-h0", OrderBook<Chunk<128>, Tree<FreeListNodes, 0>>>,
    Entry<"chunk128-ladder", OrderBook<Chunk<128>, Ladder<>>>,
    Entry<"chunk128-ladder-h0", OrderBook<Chunk<128>, Ladder<NasdaqGrid<>, 0>>>,
    Entry<"chunk64-tree", OrderBook<Chunk<64>, Tree<>>>,
    Entry<"chunk64-ladder", OrderBook<Chunk<64>, Ladder<>>>,
    Entry<"chunk64-1word-ladder", OrderBook<Chunk64Word, Ladder<>>>,
    Entry<"bitmap64-ladder", OrderBook<Bitmap64, Ladder<>>>,
    Entry<"bitmap64-sweep-ladder", OrderBook<Bitmap64Sweep, Ladder<>>>,
    Entry<"bitmap64-sweep64-ladder", OrderBook<Bitmap64Sweep64, Ladder<>>>,
    Entry<"bitmap64-sweep256-ladder", OrderBook<Bitmap64Sweep256, Ladder<>>>,
    Entry<"bitmap32-sweep-ladder", OrderBook<Bitmap32Sweep, Ladder<>>>,
    Entry<"bitmap64-generic-ladder", OrderBook<Bitmap64Generic, Ladder<>>>,
    Entry<"bitmap128-sweep-ladder", OrderBook<Bitmap128Sweep, Ladder<>>>,
    Entry<"bitmap256-sweep-ladder", OrderBook<Bitmap256Sweep, Ladder<>>>,
    Entry<"chunk13-61-sweep-ladder", OrderBook<Chunk13Then61, Ladder<>>>,
    Entry<"chunk32-ladder", OrderBook<Chunk<32>, Ladder<>>>,
    // diagnostic books: record what each add did to the levels (costs a little)
    Entry<"list-walk+stats", OrderBook<List, Walk, LevelStats>>,
    Entry<"list-ladder+stats", OrderBook<List, Ladder<>, LevelStats>>,
    Entry<"chunk128-walk+stats", OrderBook<Chunk<128>, Walk, LevelStats>>,
    Entry<"chunk128-tree+stats", OrderBook<Chunk<128>, Tree<>, LevelStats>>,
    Entry<"chunk128-ladder+stats", OrderBook<Chunk<128>, Ladder<>, LevelStats>>,
    Entry<"chunk64-ladder+stats", OrderBook<Chunk<64>, Ladder<>, LevelStats>>>;

template <class F> auto forEach(F &&f) -> void {
  [&]<class... E>(std::tuple<E...> *) {
    (f.template operator()<typename E::type>(E::name), ...);
  }(static_cast<Books *>(nullptr));
}

template <class F> auto with(std::string_view name, F &&f) -> bool {
  bool found = false;
  forEach([&]<class Book>(std::string_view n) {
    if (!found && n == name) {
      found = true;
      f.template operator()<Book>();
    }
  });
  return found;
}

template <class Q> struct QueueInfo;
template <> struct QueueInfo<ListQueue> {
  static auto text() -> std::string { return "linked list"; }
};
template <> struct QueueInfo<TailListQueue> {
  static auto text() -> std::string { return "linked list with a tail pointer"; }
};
template <std::size_t N, HeadScan Scan> struct QueueInfo<ChunkQueue<N, Scan>> {
  static auto text() -> std::string {
    return std::format("chunks of {}{}", N, Scan == HeadScan::OneWord ? ", one-word bitmap" : "");
  }
};

template <> struct QueueInfo<Bitmap64> {
  static auto text() -> std::string { return "chunks of 64, bitmap only"; }
};
template <> struct QueueInfo<Bitmap64Sweep> {
  static auto text() -> std::string { return "chunks of 64, bitmap only, long sweeps by chunk"; }
};

template <> struct QueueInfo<Bitmap64Sweep64> {
  static auto text() -> std::string { return "chunks of 64, bitmap only, sweeps by chunk after 64 orders"; }
};
template <> struct QueueInfo<Bitmap64Sweep256> {
  static auto text() -> std::string { return "chunks of 64, bitmap only, sweeps by chunk after 256 orders"; }
};
template <std::size_t N> struct QueueInfo<SizedBitmapQueue<N>> {
  static auto text() -> std::string { return std::format("chunks of {}, bitmap only, long sweeps by chunk (any size)", N); }
};

template <std::size_t S, std::size_t N> struct QueueInfo<SmallFirstQueue<S, N>> {
  static auto text() -> std::string {
    return std::format("a first chunk of {}, then chunks of {}, long sweeps by chunk", S, N);
  }
};

template <class L> struct LevelsInfo {
  static auto text() -> std::string { return L::kName; }
};
template <class Nodes, std::size_t H> struct LevelsInfo<Tree<Nodes, H>> {
  static auto text() -> std::string { return std::format("tree ({} nodes), hint {}", Nodes::kName, H); }
};
template <std::int64_t Max, std::size_t H> struct LevelsInfo<Ladder<NasdaqGrid<Max>, H>> {
  static auto text() -> std::string { return std::format("ladder (Nasdaq ticks to ${}k), hint {}", Max / 1000, H); }
};

template <class Book> auto describe() -> std::string {
  return std::format("queue: {} | levels: {}{}", QueueInfo<typename Book::Queue>::text(),
                     LevelsInfo<typename Book::LevelPolicy>::text(),
                     Book::StatsType::kEnabled ? " | level stats" : "");
}

} // namespace stockex::book::catalog
