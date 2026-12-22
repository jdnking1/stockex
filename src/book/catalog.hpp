#pragma once

#include <algorithm>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <tuple>

#include "book/chunk_queue.hpp"
#include "book/levels.hpp"
#include "book/list_queue.hpp"
#include "book/order_book.hpp"
#include "book/order_index.hpp"
#include "book/stats.hpp"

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
using UMap = StdUnorderedIndex<false>;
using UMapReserved = StdUnorderedIndex<true>;

/// What the tools use when no book is named (the synthetic data generator).
using DefaultBook = OrderBook<Chunk<128>, Ladder<>>;

// Names: <queue>-<levels>[-<order index>][+stats]. No index in the name: HashIndex.
using Books = std::tuple<
    // the linked-list queue
    Entry<"list-walk", OrderBook<List, Walk>>,
    Entry<"list-tree", OrderBook<List, Tree<>>>,
    Entry<"list-ladder", OrderBook<List, Ladder<>>>,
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
    Entry<"chunk32-ladder", OrderBook<Chunk<32>, Ladder<>>>,
    // order index: the standard containers against HashIndex
    Entry<"list-ladder-umap", OrderBook<List, Ladder<>, UMap>>,
    Entry<"list-ladder-umap-reserved", OrderBook<List, Ladder<>, UMapReserved>>,
    Entry<"list-ladder-map", OrderBook<List, Ladder<>, StdMapIndex>>,
    Entry<"chunk128-ladder-umap", OrderBook<Chunk<128>, Ladder<>, UMap>>,
    Entry<"chunk128-ladder-umap-reserved", OrderBook<Chunk<128>, Ladder<>, UMapReserved>>,
    Entry<"chunk128-ladder-map", OrderBook<Chunk<128>, Ladder<>, StdMapIndex>>,
    Entry<"chunk64-ladder-umap", OrderBook<Chunk<64>, Ladder<>, UMap>>,
    Entry<"chunk64-ladder-umap-reserved", OrderBook<Chunk<64>, Ladder<>, UMapReserved>>,
    Entry<"chunk64-ladder-map", OrderBook<Chunk<64>, Ladder<>, StdMapIndex>>,
    // diagnostic books: record what each add did to the levels (costs a little)
    Entry<"list-walk+stats", OrderBook<List, Walk, HashIndex, LevelStats>>,
    Entry<"list-ladder+stats", OrderBook<List, Ladder<>, HashIndex, LevelStats>>,
    Entry<"chunk128-walk+stats", OrderBook<Chunk<128>, Walk, HashIndex, LevelStats>>,
    Entry<"chunk128-tree+stats", OrderBook<Chunk<128>, Tree<>, HashIndex, LevelStats>>,
    Entry<"chunk128-ladder+stats", OrderBook<Chunk<128>, Ladder<>, HashIndex, LevelStats>>,
    Entry<"chunk64-ladder+stats", OrderBook<Chunk<64>, Ladder<>, HashIndex, LevelStats>>>;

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
template <std::size_t N> struct QueueInfo<ChunkQueue<N>> {
  static auto text() -> std::string { return std::format("chunks of {}", N); }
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
  return std::format("queue: {} | levels: {} | index: {}{}", QueueInfo<typename Book::Queue>::text(),
                     LevelsInfo<typename Book::LevelPolicy>::text(), Book::IndexPolicy::kName,
                     Book::StatsType::kEnabled ? " | level stats" : "");
}

} // namespace stockex::book::catalog
