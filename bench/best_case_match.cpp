// The best case for a long match: fills N orders of one price with nothing else around, to
// see how close a book gets.
//
//   bestCaseMatch --ghz F [--runs N] ORDERS...
//   e.g. bench 3 build/bench/bestCaseMatch --ghz 4.289 7381 9016
//
// Every row does the work of a match for every order: take its quantity off, see if the match is
// done, write a Fill. There are no price levels, no empty slots to give back and no pool. The
// orders are not marked as gone either: a real queue has to, and it costs the list a write per
// order and the chunks one per chunk.
//
//   array            the orders side by side, 16 bytes each
//   list, in order   an intrusive list whose nodes follow each other in memory, as in a new pool
//   list, scattered  the same list in random order in memory, as in a used pool
//   chunks, K live   chunks of 64 slots with K live orders each, as cancels leave them, in random
//                    order in memory; the loop is the one of BitmapQueue::fill()
//
// "in L2": the orders and the fills were used just before (what fits stays in L2).
// "from L3": 6 MiB of other memory was used since, more than L2 holds.
// "from RAM": they were flushed out of every cache.
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <memory>
#include <numeric>
#include <print>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <immintrin.h>

#include "book/bitmap_queue.hpp"
#include "book/list_queue.hpp"
#include "book/types.hpp"

namespace {

using stockex::book::BasicOrder;
using stockex::book::Fill;
using stockex::models::Price;
using stockex::models::Quantity;
using Chunk = stockex::book::BitmapQueue::Chunk;

// A list node as it lies in the pool: the pool keeps an index next to it.
struct ListNode {
  stockex::book::ListQueue::Node node;
  std::size_t poolNext;
};
static_assert(sizeof(ListNode) == 48);

constexpr Price kPrice = 100;
constexpr std::size_t kLine = 64;

[[gnu::noinline]] auto fillArray(const BasicOrder *o, Quantity quantity, Fill *out) noexcept -> std::size_t {
  const Fill *const begin = out;
  for (; quantity > 0; ++o) {
    const Quantity qty = std::min(quantity, o->qty_);
    quantity -= qty;
    *out++ = {o->orderId_, kPrice, qty, o->qty_ - qty};
  }
  return static_cast<std::size_t>(out - begin);
}

[[gnu::noinline]] auto fillList(const stockex::book::ListQueue::Node *n, Quantity quantity, Fill *out) noexcept
    -> std::size_t {
  const Fill *const begin = out;
  for (; quantity > 0; n = n->next) {
    const Quantity qty = std::min(quantity, n->order.qty_);
    quantity -= qty;
    *out++ = {n->order.orderId_, kPrice, qty, n->order.qty_ - qty};
  }
  return static_cast<std::size_t>(out - begin);
}

[[gnu::noinline]] auto fillChunks(const Chunk *c, Quantity quantity, Fill *out) noexcept -> std::size_t {
  const Fill *const begin = out;
  for (; quantity > 0; c = c->next) {
    if (c->next)
      for (std::size_t at = 0; at < sizeof(Chunk); at += kLine)
        __builtin_prefetch(reinterpret_cast<const std::byte *>(c->next) + at, 1);
    for (std::uint64_t live = c->live; live != 0 && quantity > 0; live &= live - 1) {
      const BasicOrder &o = c->orders[static_cast<std::size_t>(std::countr_zero(live))];
      const Quantity qty = std::min(quantity, o.qty_);
      quantity -= qty;
      *out++ = {o.orderId_, kPrice, qty, o.qty_ - qty};
    }
  }
  return static_cast<std::size_t>(out - begin);
}

enum Where : std::size_t { kInL2, kFromL3, kFromRam, kPlaces };

class Bench {
public:
  Bench(std::size_t orders, std::size_t runs, double ghz)
      : n_{orders}, runs_{runs}, ghz_{ghz}, fills_(orders), other_(std::size_t{6} << 20, 1) {}

  /// Times `match`, which reads `bytes` bytes at `data`, from the three places, and prints a row.
  template <class F> auto row(std::string_view name, const void *data, std::size_t bytes, F match) -> void {
    std::string line = std::format("  {:<18} {:>6} KiB", name, bytes / 1024);
    for (std::size_t where = 0; where < kPlaces; ++where) {
      const double ns = median(static_cast<Where>(where), data, bytes, match);
      line += std::format("  {:>9.2f} us {:>6.1f}", ns / 1000, ns * ghz_ / static_cast<double>(n_));
    }
    std::println("{}", line);
  }

private:
  template <class F> auto median(Where where, const void *data, std::size_t bytes, F &match) -> double {
    std::vector<double> ns;
    for (std::size_t run = 0; run < runs_; ++run) {
      if (where == kFromL3) {
        for (int twice = 0; twice < 2; ++twice)
          for (std::size_t at = 0; at < other_.size(); at += kLine)
            other_[at] = static_cast<unsigned char>(other_[at] + 1);
      } else if (where == kFromRam) {
        flush(data, bytes);
        flush(fills_.data(), fills_.size() * sizeof(Fill));
      }
      _mm_mfence();
      _mm_lfence();
      const auto begin = std::chrono::steady_clock::now();
      _mm_lfence();
      const std::size_t filled = match(fills_.data());
      _mm_lfence();
      const auto end = std::chrono::steady_clock::now();
      if (filled != n_ || fills_[n_ - 1].orderId_ != n_) {
        std::println(stderr, "wrong fills: {} of {}", filled, n_);
        std::exit(1);
      }
      ns.push_back(std::chrono::duration<double, std::nano>(end - begin).count());
    }
    const auto mid = ns.begin() + static_cast<std::ptrdiff_t>(ns.size() / 2);
    std::ranges::nth_element(ns, mid);
    return *mid;
  }

  static auto flush(const void *data, std::size_t bytes) -> void {
    for (std::size_t at = 0; at < bytes; at += kLine)
      _mm_clflush(static_cast<const std::byte *>(data) + at);
  }

  std::size_t n_;
  std::size_t runs_;
  double ghz_;
  std::vector<Fill> fills_;
  std::vector<unsigned char> other_;  // what "from L3" uses in between
};

auto shuffled(std::size_t n, std::mt19937_64 &rng) -> std::vector<std::size_t> {
  std::vector<std::size_t> at(n);
  std::iota(at.begin(), at.end(), std::size_t{0});
  std::ranges::shuffle(at, rng);
  return at;
}

auto run(std::size_t n, std::size_t runs, double ghz) -> void {
  std::vector<BasicOrder> orders(n);
  Quantity total = 0;
  for (std::size_t i = 0; i < n; ++i) {
    orders[i] = {static_cast<stockex::models::OrderId>(i + 1), static_cast<Quantity>(1 + i * 7919 % 500)};
    total += orders[i].qty_;
  }
  std::println("{} orders filled: median of {} runs, and cycles per order at {} GHz", n, runs, ghz);
  std::println("  {:<18} {:>10}  {:>19}  {:>19}  {:>19}", "", "memory", "in L2", "from L3", "from RAM");

  Bench bench{n, runs, ghz};
  std::mt19937_64 rng{42};

  bench.row("array", orders.data(), n * sizeof(BasicOrder),
            [&](Fill *out) { return fillArray(orders.data(), total, out); });

  for (const bool scattered : {false, true}) {
    std::vector<std::size_t> at = shuffled(n, rng);
    if (!scattered)
      std::iota(at.begin(), at.end(), std::size_t{0});
    std::vector<ListNode> nodes(n);
    for (std::size_t i = 0; i < n; ++i)
      nodes[at[i]].node = {orders[i], &nodes[at[(i + n - 1) % n]].node, &nodes[at[(i + 1) % n]].node, nullptr};
    bench.row(scattered ? "list, scattered" : "list, in order", nodes.data(), n * sizeof(ListNode),
              [&](Fill *out) { return fillList(&nodes[at[0]].node, total, out); });
  }

  for (const std::size_t live : {64, 48, 32, 16, 8, 4, 2, 1}) {
    const std::size_t count = (n + live - 1) / live;
    const std::vector<std::size_t> at = shuffled(count, rng);
    const auto chunks = std::make_unique<Chunk[]>(count);
    std::size_t next = 0;
    for (std::size_t i = 0; i < count; ++i) {
      Chunk &c = chunks[at[i]];
      const std::vector<std::size_t> slots = shuffled(64, rng);
      for (std::size_t k = 0; k < std::min(live, n - next); ++k)
        c.live |= std::uint64_t{1} << slots[k];
      for (std::uint64_t w = c.live; w != 0; w &= w - 1)
        c.orders[static_cast<std::size_t>(std::countr_zero(w))] = orders[next++];
      c.next = i + 1 < count ? &chunks[at[i + 1]] : nullptr;
    }
    bench.row(std::format("chunks, {} live", live), chunks.get(), count * sizeof(Chunk),
              [&](Fill *out) { return fillChunks(&chunks[at[0]], total, out); });
  }
  std::println("");
}

} // namespace

auto main(int argc, char **argv) -> int {
  double ghz = 0;
  std::size_t runs = 501;
  std::vector<std::size_t> sizes;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--ghz" && i + 1 < argc)
      ghz = std::strtod(argv[++i], nullptr);
    else if (a == "--runs" && i + 1 < argc)
      runs = std::strtoull(argv[++i], nullptr, 10);
    else
      sizes.push_back(std::strtoull(argv[i], nullptr, 10));
  }
  // The quantities add up to about 250 per order, and a match takes 32 bits of them.
  if (ghz <= 0 || runs == 0 || sizes.empty() ||
      std::ranges::any_of(sizes, [](std::size_t n) { return n == 0 || n > 1'000'000; })) {
    std::println(stderr, "usage: bestCaseMatch --ghz F [--runs N] ORDERS...   (1 to 1,000,000 orders)");
    return 2;
  }
  for (const std::size_t n : sizes)
    run(n, runs, ghz);
}
