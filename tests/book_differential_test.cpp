// Every book of the catalog against the reference book (src/book/reference_book.hpp:
// standard containers, obviously correct) on the same random stream of adds, cancels,
// reduces and matches: every outcome must be identical (errors, fills in order,
// remaining sizes, best prices, order lookups).
#include <memory>
#include <random>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "book/catalog.hpp"
#include "book/reference_book.hpp"
#include "book_by_id.hpp"

namespace stockex::book {
namespace {

using enum models::Side;

template <class T> struct ToTypes;
template <class... E> struct ToTypes<std::tuple<E...>> {
  using type = ::testing::Types<ById<typename E::type>...>;
};

template <class Book> class DifferentialTest : public ::testing::Test {};
TYPED_TEST_SUITE(DifferentialTest, ToTypes<catalog::Books>::type);

auto sameMatch(const MatchResult &a, const MatchResult &b) -> ::testing::AssertionResult {
  if (a.fills_.size() != b.fills_.size() || a.remaining_ != b.remaining_ || a.overflow_ != b.overflow_)
    return ::testing::AssertionFailure() << "fills " << a.fills_.size() << " vs " << b.fills_.size() << ", left "
                                         << a.remaining_ << " vs " << b.remaining_ << ", overflow " << a.overflow_
                                         << " vs " << b.overflow_;
  for (std::size_t i = 0; i < a.fills_.size(); ++i) {
    const auto &x = a.fills_[i];
    const auto &y = b.fills_[i];
    if (x.orderId_ != y.orderId_ || x.price_ != y.price_ || x.quantity_ != y.quantity_ ||
        x.remaining_ != y.remaining_)
      return ::testing::AssertionFailure() << "fill " << i << " differs: id " << x.orderId_ << " vs " << y.orderId_
                                           << ", px " << x.price_ << " vs " << y.price_;
  }
  return ::testing::AssertionSuccess();
}

TYPED_TEST(DifferentialTest, SameOutcomesAsTheReferenceBook) {
  BookConfig cfg;
  cfg.maxOrders = 100'000;
  cfg.maxLevelsPerSide = 16'384;
  cfg.maxOffGridLevelsPerSide = 16'384;
  cfg.maxMatchEvents = 8;  
  ReferenceBook ref{cfg};
  auto book = std::make_unique<TypeParam>(cfg);
  std::mt19937_64 rng(2026);
  std::vector<models::OrderId> known; 
  models::OrderId nextId = (models::OrderId{1} << 36) + 5;
  const Price mid = 180'000'000'000;  // $180
  std::size_t fills = 0, overflows = 0;

  auto price = [&](models::Side side) -> Price {
    const int dir = side == BUY ? -1 : 1; 
    switch (rng() % 10) {
    case 0: return mid + dir * static_cast<Price>(rng() % 50'000) * 10'000'000;
    case 1: return mid + dir * static_cast<Price>(rng() % 2'000) * 1'000'000; 
    default: return mid + dir * static_cast<Price>(rng() % 40) * 10'000'000;
    }
  };
  auto someId = [&]() { return known[known.size() - 1 - rng() % std::min<std::size_t>(known.size(), 3'000)]; };

  for (int step = 0; step < 150'000; ++step) {
    const auto r = rng() % 100;
    if (r < 45 || known.empty()) {
      const auto side = rng() % 2 ? BUY : SELL;
      const Price p = price(side);
      const auto qty = static_cast<models::Quantity>(rng() % 500 + 1);
      const auto id = nextId;
      nextId += 1 + rng() % 30;  
      auto a = ref.addOrder(id, side, p, qty);
      auto b = book->addOrder(id, side, p, qty);
      ASSERT_EQ(a.has_value(), b.has_value()) << "step " << step;
      ASSERT_TRUE(a.has_value()) << "step " << step;
      known.push_back(id);
    } else if (r < 75) {
      const auto id = someId();
      auto a = ref.removeOrder(id);
      auto b = book->removeOrder(id);
      ASSERT_EQ(a.has_value(), b.has_value()) << "cancel of " << id << " at step " << step;
    } else if (r < 85) {
      const auto id = someId();
      const auto by = static_cast<models::Quantity>(rng() % 300 + 1);
      auto a = ref.reduceOrder(id, by);
      auto b = book->reduceOrder(id, by);
      ASSERT_EQ(a.has_value(), b.has_value()) << "reduce of " << id << " at step " << step;
    } else if (r < 97) {
      const auto side = rng() % 2 ? BUY : SELL;
      const Price limit = mid + (side == BUY ? 1 : -1) * static_cast<Price>(rng() % 20) * 10'000'000;
      const auto qty = static_cast<models::Quantity>(rng() % 3'000 + 1);
      auto a = ref.match(side, limit, qty);
      auto b = book->match(side, limit, qty);
      ASSERT_TRUE(sameMatch(a, b)) << "match at step " << step;
      fills += a.fills_.size();
      overflows += a.overflow_;
    
      if (a.remaining_ > 0 && rng() % 2) {
        const auto id = nextId++;
        ASSERT_TRUE(ref.addOrder(id, side, limit, a.remaining_).has_value());
        ASSERT_TRUE(book->addOrder(id, side, limit, a.remaining_).has_value());
        known.push_back(id);
      }
    } else {
      const auto id = static_cast<models::OrderId>(rng()); 
      ASSERT_EQ(ref.lookupOrder(id).has_value(), book->lookupOrder(id).has_value());
      ASSERT_EQ(ref.removeOrder(id).has_value(), book->removeOrder(id).has_value());
    }
    ASSERT_EQ(ref.liveOrders(), book->liveOrders()) << "step " << step;
    if (step % 997 == 0) {
      ASSERT_EQ(ref.bestPrice(BUY), book->bestPrice(BUY)) << "step " << step;
      ASSERT_EQ(ref.bestPrice(SELL), book->bestPrice(SELL)) << "step " << step;
      for (int k = 0; k < 50; ++k) {
        const auto id = someId();
        auto x = ref.lookupOrder(id);
        auto y = book->lookupOrder(id);
        ASSERT_EQ(x.has_value(), y.has_value()) << id;
        if (x) {
          ASSERT_EQ(x->price_, y->price_);
          ASSERT_EQ(x->qty_, y->qty_);
          ASSERT_EQ(x->side_, y->side_);
        }
      }
      std::vector<Price> got;
      for (auto *l = book->bids().best(); l; l = book->bids().next(l))
        got.push_back(l->price_);
      ASSERT_EQ(got, ref.levels(BUY)) << "step " << step;
    }
  }
  EXPECT_GT(fills, 10'000u) << "the stream should trade a lot";
  EXPECT_GT(overflows, 0u) << "some sweeps should hit maxMatchEvents";
}

// Few prices with long queues full of holes, and matches from one order to all of them:
// what a book does differently on a long sweep. With limits on the fills of a match below,
// at and above the point where that starts.
TYPED_TEST(DifferentialTest, SameLongSweepsAsTheReferenceBook) {
  for (const std::size_t maxFills : {5, 64, 65, 128, 129, 250, 5'000}) {
    BookConfig cfg;
    cfg.maxOrders = 20'000;
    cfg.maxLevelsPerSide = 64;
    cfg.maxOffGridLevelsPerSide = 64;
    cfg.maxMatchEvents = maxFills;
    cfg.queueCapacity = 20'000;
    ReferenceBook ref{cfg};
    auto book = std::make_unique<TypeParam>(cfg);
    std::mt19937_64 rng(maxFills);
    std::vector<models::OrderId> known;
    models::OrderId nextId = 1;
    std::size_t longest = 0;
    for (int step = 0; step < 40'000; ++step) {
      const auto r = rng() % 1'000;
      if (r < 600 && ref.liveOrders() < 10'000) {
        const Price p = 100'000'000'000 + static_cast<Price>(rng() % 6) * 10'000'000;
        const auto qty = static_cast<models::Quantity>(rng() % 100 + 1);
        ASSERT_TRUE(ref.addOrder(nextId, SELL, p, qty).has_value());
        ASSERT_TRUE(book->addOrder(nextId, SELL, p, qty).has_value());
        known.push_back(nextId++);
      } else if (r < 960 && !known.empty()) {
        const auto id = known[rng() % known.size()];
        ASSERT_EQ(ref.removeOrder(id).has_value(), book->removeOrder(id).has_value()) << "step " << step;
      } else {
        const Price limit = 100'000'000'000 + static_cast<Price>(rng() % 6) * 10'000'000;
        const auto qty = static_cast<models::Quantity>(1 + rng() % (std::uint64_t{50} << rng() % 12));
        auto a = ref.match(BUY, limit, qty);
        auto b = book->match(BUY, limit, qty);
        ASSERT_TRUE(sameMatch(a, b)) << "match at step " << step << ", at most " << maxFills << " fills";
        longest = std::max(longest, a.fills_.size());
      }
      ASSERT_EQ(ref.liveOrders(), book->liveOrders()) << "step " << step;
      ASSERT_EQ(ref.bestPrice(SELL), book->bestPrice(SELL)) << "step " << step;
    }
    EXPECT_GE(longest, std::min<std::size_t>(maxFills, 300));
  }
}

} // namespace
} // namespace stockex::book
