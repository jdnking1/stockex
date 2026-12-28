// The generic order book: every test runs on every book of the catalog.
#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "book/catalog.hpp"
#include "book_by_id.hpp"

namespace stockex::book {
namespace {

using models::OrderId;
using models::Quantity;
using enum models::Side;

constexpr Price usd(double dollars) { return static_cast<Price>(dollars * 1e9 + (dollars >= 0 ? 0.5 : -0.5)); }

template <class T> struct ToTypes;
template <class... E> struct ToTypes<std::tuple<E...>> {
  using type = ::testing::Types<ById<typename E::type>...>;
};
using AllBooks = ToTypes<catalog::Books>::type;

/// Small enough to build fast for every test and book; tests that need more levels
/// build their own book.
auto smallConfig() -> BookConfig {
  BookConfig c;
  c.maxOrders = 20'000;
  c.maxLevelsPerSide = 2'048;
  c.maxOffGridLevelsPerSide = 2'048;  // the level-order tests use many off-grid prices
  c.maxMatchEvents = 1'000;            // MatchStopsAtMaxEvents fills up to it
  return c;
}

/// The engine's id sequence as one book sees it: increasing, with gaps (the ids in
/// between went to other instruments), far beyond 32 bits.
struct IdSequence {
  OrderId next = (OrderId{1} << 40) + 17;
  auto operator()() -> OrderId {
    const OrderId id = next;
    next += 1 + (next * 7) % 13;
    return id;
  }
};

template <class Book> class BookTest : public ::testing::Test {
protected:
  std::unique_ptr<Book> book_ = std::make_unique<Book>(smallConfig());
  IdSequence ids_;

  /// Adds under the next id of the sequence and returns that id.
  auto add(models::Side side, Price price, Quantity qty) -> OrderId {
    const OrderId id = ids_();
    auto r = book_->addOrder(id, side, price, qty);
    EXPECT_TRUE(r.has_value());
    auto v = book_->lookupOrder(id);
    EXPECT_TRUE(v.has_value());
    if (v) {
      EXPECT_EQ(v->side_, side);
      EXPECT_EQ(v->price_, price);
      EXPECT_EQ(v->qty_, qty);
    }
    return id;
  }

  static auto expectFill(const Fill &f, OrderId resting, Price price, Quantity qty, Quantity left) -> void {
    EXPECT_EQ(f.orderId_, resting);
    EXPECT_EQ(f.price_, price);
    EXPECT_EQ(f.quantity_, qty);
    EXPECT_EQ(f.remaining_, left);
  }

  /// Prices of one side's levels, best first, by walking best()/next().
  auto levelPrices(models::Side side) const -> std::vector<Price> {
    std::vector<Price> v;
    auto walk = [&](const auto &levels) {
      for (auto *l = levels.best(); l; l = levels.next(l))
        v.push_back(l->price_);
    };
    if (side == BUY)
      walk(book_->bids());
    else
      walk(book_->asks());
    return v;
  }
};

TYPED_TEST_SUITE(BookTest, AllBooks);

// ---------------------------------------------------------------- basics

TYPED_TEST(BookTest, AddSingleOrders) {
  this->add(BUY, 100, 50);
  this->add(SELL, 200, 30);
  EXPECT_EQ(this->book_->bestPrice(BUY), 100);
  EXPECT_EQ(this->book_->bestPrice(SELL), 200);
  EXPECT_EQ(this->book_->bids().size(), 1u);
  EXPECT_EQ(this->book_->asks().size(), 1u);
  EXPECT_EQ(this->book_->liveOrders(), 2u);
}

TYPED_TEST(BookTest, IdsAreTheCallers) {
  // Any ids, in any order, sparse and 64-bit: the book takes them as given.
  const OrderId ids[] = {7, OrderId{1} << 63, 123'456'789'012ULL, 8, 1};
  Price p = 100;
  for (OrderId id : ids)
    ASSERT_TRUE(this->book_->addOrder(id, BUY, p++, 10).has_value());
  for (OrderId id : ids)
    EXPECT_EQ(this->book_->lookupOrder(id)->qty_, 10u) << id;
  EXPECT_FALSE(this->book_->lookupOrder(9).has_value());
  ASSERT_TRUE(this->book_->removeOrder(OrderId{1} << 63).has_value());
  EXPECT_FALSE(this->book_->lookupOrder(OrderId{1} << 63).has_value());
  EXPECT_EQ(this->book_->lookupOrder(123'456'789'012ULL)->price_, 102);
}

TYPED_TEST(BookTest, SamePriceSharesALevel) {
  this->add(BUY, 100, 50);
  this->add(BUY, 100, 30);
  EXPECT_EQ(this->book_->bids().size(), 1u);
}

TYPED_TEST(BookTest, LevelsComeBestFirst) {
  for (Price p : {100, 102, 101, 99})
    this->add(BUY, p, 1);
  for (Price p : {200, 198, 199, 201})
    this->add(SELL, p, 1);
  EXPECT_EQ(this->levelPrices(BUY), (std::vector<Price>{102, 101, 100, 99}));
  EXPECT_EQ(this->levelPrices(SELL), (std::vector<Price>{198, 199, 200, 201}));
}

TYPED_TEST(BookTest, RemoveOrder) {
  auto id = this->add(BUY, 100, 50);
  EXPECT_TRUE(this->book_->removeOrder(id).has_value());
  EXPECT_EQ(this->book_->getPriceLevel(100), nullptr);
  EXPECT_FALSE(this->book_->bestPrice(BUY).has_value());
  EXPECT_FALSE(this->book_->lookupOrder(id).has_value());
  EXPECT_EQ(this->book_->liveOrders(), 0u);
}

TYPED_TEST(BookTest, RemoveFromMultiOrderLevelKeepsTheRest) {
  auto id1 = this->add(BUY, 100, 50);
  auto id2 = this->add(BUY, 100, 30);
  EXPECT_TRUE(this->book_->removeOrder(id1).has_value());
  auto m = this->book_->match(SELL, 100, 100);
  ASSERT_EQ(m.fills_.size(), 1u);
  this->expectFill(m.fills_[0], id2, 100, 30, 0);
}

// ---------------------------------------------------------------- matching

TYPED_TEST(BookTest, MatchSingleFullFill) {
  auto sell = this->add(SELL, 100, 50);
  auto r = this->book_->match(BUY, 100, 50);
  ASSERT_EQ(r.fills_.size(), 1u);
  this->expectFill(r.fills_[0], sell, 100, 50, 0);
  EXPECT_EQ(r.remaining_, 0u);
  EXPECT_FALSE(r.overflow_);
  EXPECT_EQ(this->book_->getPriceLevel(100), nullptr);
  EXPECT_FALSE(this->book_->lookupOrder(sell).has_value());
}

TYPED_TEST(BookTest, MatchPartialFillOfIncoming) {
  auto sell = this->add(SELL, 100, 30);
  auto r = this->book_->match(BUY, 100, 50);
  ASSERT_EQ(r.fills_.size(), 1u);
  this->expectFill(r.fills_[0], sell, 100, 30, 0);
  EXPECT_EQ(r.remaining_, 20u);
  EXPECT_EQ(this->book_->getPriceLevel(100), nullptr);
}

TYPED_TEST(BookTest, MatchPartialFillOfResting) {
  auto sell = this->add(SELL, 100, 50);
  auto r = this->book_->match(BUY, 100, 30);
  ASSERT_EQ(r.fills_.size(), 1u);
  this->expectFill(r.fills_[0], sell, 100, 30, 20);
  EXPECT_EQ(this->book_->lookupOrder(sell)->qty_, 20u);
}

TYPED_TEST(BookTest, MatchTimePriorityWithinALevel) {
  auto s1 = this->add(SELL, 100, 20);
  auto s2 = this->add(SELL, 100, 20);
  auto r = this->book_->match(BUY, 100, 50);
  ASSERT_EQ(r.fills_.size(), 2u);
  this->expectFill(r.fills_[0], s1, 100, 20, 0);
  this->expectFill(r.fills_[1], s2, 100, 20, 0);
  EXPECT_EQ(r.remaining_, 10u);
}

TYPED_TEST(BookTest, MatchPricePriorityAcrossLevels) {
  auto s1 = this->add(SELL, 100, 20);
  auto s2 = this->add(SELL, 99, 20);
  auto r = this->book_->match(BUY, 100, 50);
  ASSERT_EQ(r.fills_.size(), 2u);
  this->expectFill(r.fills_[0], s2, 99, 20, 0);
  this->expectFill(r.fills_[1], s1, 100, 20, 0);
  EXPECT_FALSE(this->book_->bestPrice(SELL).has_value());
}

TYPED_TEST(BookTest, SellSweepsBidsFromTheTop) {
  auto b1 = this->add(BUY, 100, 10);
  auto b2 = this->add(BUY, 101, 10);
  this->add(BUY, 98, 10);
  auto r = this->book_->match(SELL, 99, 30);
  ASSERT_EQ(r.fills_.size(), 2u);
  this->expectFill(r.fills_[0], b2, 101, 10, 0);
  this->expectFill(r.fills_[1], b1, 100, 10, 0);
  EXPECT_EQ(r.remaining_, 10u);
  EXPECT_EQ(this->book_->bestPrice(BUY), 98);
}

TYPED_TEST(BookTest, NoMatchOutsideTheLimit) {
  this->add(SELL, 101, 50);
  auto r = this->book_->match(BUY, 100, 50);
  EXPECT_TRUE(r.fills_.empty());
  EXPECT_EQ(r.remaining_, 50u);
  EXPECT_FALSE(r.overflow_);
}

TYPED_TEST(BookTest, MatchStopsAtMaxEvents) {
  const auto maxEvents = this->book_->config().maxMatchEvents;
  for (std::size_t i = 0; i < maxEvents + 1; ++i)
    this->add(SELL, 100, 10);
  auto r = this->book_->match(BUY, 100, 100'000);
  EXPECT_EQ(r.fills_.size(), maxEvents);
  EXPECT_TRUE(r.overflow_);
  EXPECT_EQ(r.remaining_, 100'000 - maxEvents * 10);
  EXPECT_NE(this->book_->getPriceLevel(100), nullptr);
  EXPECT_EQ(this->book_->liveOrders(), 1u);
}

// The engine's incoming order: match first, then rest the remainder under the id the
// engine gave it. The resting order it filled leaves the book with its own id, and a
// late cancel of that id must not touch the new order.
TYPED_TEST(BookTest, IncomingOrderKeepsItsIdAcrossMatchAndAdd) {
  const OrderId resting = this->add(SELL, 100, 100);
  const OrderId incoming = this->ids_();
  auto m = this->book_->match(BUY, 100, 150);
  ASSERT_EQ(m.fills_.size(), 1u);
  this->expectFill(m.fills_[0], resting, 100, 100, 0);
  ASSERT_TRUE(this->book_->addOrder(incoming, BUY, 100, m.remaining_).has_value());
  EXPECT_EQ(this->book_->lookupOrder(incoming)->qty_, 50u);
  auto late = this->book_->removeOrder(resting);
  ASSERT_FALSE(late.has_value());
  EXPECT_EQ(late.error(), BookError::UnknownOrderId);
  EXPECT_EQ(this->book_->lookupOrder(incoming)->qty_, 50u);
  EXPECT_EQ(this->book_->bestPrice(BUY), 100);
}

TYPED_TEST(BookTest, ComplexScenario) {
  auto s1 = this->add(SELL, 100, 25);
  this->add(SELL, 101, 30);
  auto s3 = this->add(SELL, 99, 40);
  this->add(BUY, 98, 50);
  this->add(BUY, 97, 60);
  auto r = this->book_->match(BUY, 100, 100);
  ASSERT_EQ(r.fills_.size(), 2u);
  this->expectFill(r.fills_[0], s3, 99, 40, 0);
  this->expectFill(r.fills_[1], s1, 100, 25, 0);
  EXPECT_EQ(r.remaining_, 35u);
  EXPECT_EQ(this->book_->bestPrice(SELL), 101);
  EXPECT_EQ(this->book_->bestPrice(BUY), 98);
}

// ---------------------------------------------------------------- capacity and errors

TYPED_TEST(BookTest, OrderCapacity) {
  BookConfig c = smallConfig();
  c.maxOrders = 2;
  TypeParam tiny(c);
  ASSERT_TRUE(tiny.addOrder(10, BUY, 100, 10).has_value());
  ASSERT_TRUE(tiny.addOrder(20, BUY, 100, 10).has_value());
  auto r = tiny.addOrder(30, BUY, 101, 10);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), BookError::OrderCapacityExhausted);
  EXPECT_EQ(tiny.bids().size(), 1u) << "the refused add must not create a level";
  ASSERT_TRUE(tiny.removeOrder(10).has_value());
  EXPECT_TRUE(tiny.addOrder(30, BUY, 101, 10).has_value()) << "capacity is live orders";
  ASSERT_EQ(tiny.match(SELL, 100, 20).fills_.size(), 2u);
  EXPECT_EQ(tiny.liveOrders(), 0u);
  EXPECT_TRUE(tiny.addOrder(40, BUY, 101, 10).has_value()) << "filled orders free capacity too";
}

TYPED_TEST(BookTest, UnknownIdsAreRefused) {
  for (OrderId bad : {OrderId{0}, OrderId{999}, OrderId{1} << 50}) {
    auto r = this->book_->removeOrder(bad);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), BookError::UnknownOrderId);
    auto q = this->book_->reduceOrder(bad, 1);
    ASSERT_FALSE(q.has_value());
    EXPECT_EQ(q.error(), BookError::UnknownOrderId);
  }
}

TYPED_TEST(BookTest, RemoveTwiceFails) {
  auto id = this->add(BUY, 100, 50);
  ASSERT_TRUE(this->book_->removeOrder(id).has_value());
  auto r = this->book_->removeOrder(id);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), BookError::UnknownOrderId);
}

TYPED_TEST(BookTest, CancelOfFilledOrderIsRefused) {
  auto filled = this->add(SELL, 100, 10);
  auto resting = this->add(SELL, 100, 10);
  ASSERT_EQ(this->book_->match(BUY, 100, 10).fills_.size(), 1u);
  auto r = this->book_->removeOrder(filled);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), BookError::UnknownOrderId);
  EXPECT_EQ(this->book_->lookupOrder(resting)->qty_, 10u);
}

// A queue's storage of filled orders is freed and reused by another level. Cancels
// and reduces of the filled ids must be refused and leave the new orders alone.
TYPED_TEST(BookTest, FilledOrdersDoNotTouchReusedStorage) {
  constexpr std::size_t n = 300;  // more than a chunk of every chunked queue
  std::vector<OrderId> filled;
  for (std::size_t i = 0; i < n; ++i)
    filled.push_back(this->add(SELL, 100, 1));
  const auto last = this->add(SELL, 100, 5);
  ASSERT_EQ(this->book_->match(BUY, 100, n).fills_.size(), n);
  ASSERT_EQ(this->book_->match(BUY, 100, 1).fills_.size(), 1u);

  std::vector<OrderId> fresh;
  for (int i = 0; i < 8; ++i)
    fresh.push_back(this->add(SELL, 200, 7));
  for (auto id : filled) {
    EXPECT_FALSE(this->book_->removeOrder(id).has_value()) << id;
    EXPECT_FALSE(this->book_->reduceOrder(id, 1).has_value()) << id;
  }
  for (auto id : fresh)
    EXPECT_EQ(this->book_->lookupOrder(id)->qty_, 7u);
  EXPECT_EQ(this->book_->lookupOrder(last)->qty_, 4u);
}

// A queue pool that runs out refuses the add and does not leave behind the empty
// level made for it.
TYPED_TEST(BookTest, QueuePoolExhaustionLeavesNoEmptyLevel) {
  BookConfig c = smallConfig();
  c.queueCapacity = 1;  // one chunk or one order node
  TypeParam tiny(c);
  std::size_t added = 0;
  Price p = 100;
  for (;; ++p) {
    auto r = tiny.addOrder(static_cast<OrderId>(p), BUY, p, 1);
    if (!r) {
      EXPECT_EQ(r.error(), BookError::QueueCapacityExhausted);
      break;
    }
    ++added;
    ASSERT_LT(added, 1000u);
  }
  EXPECT_EQ(tiny.getPriceLevel(BUY, p), nullptr);
  EXPECT_EQ(tiny.bids().size(), added);
  EXPECT_FALSE(tiny.lookupOrder(static_cast<OrderId>(p)).has_value());
  EXPECT_EQ(tiny.liveOrders(), added);
}

// The add is refused before anything changes, the side's other levels and the other
// side are unaffected, and the space comes back when an off-grid level goes.
TYPED_TEST(BookTest, OffGridCapacity) {
  BookConfig c = smallConfig();
  c.maxOffGridLevelsPerSide = 2;
  TypeParam book(c);
  const Price halfCents[] = {usd(10.005), usd(10.015), usd(10.025)};
  ASSERT_TRUE(book.addOrder(1, BUY, halfCents[0], 1).has_value());
  ASSERT_TRUE(book.addOrder(2, BUY, halfCents[1], 1).has_value());
  ASSERT_TRUE(book.addOrder(3, BUY, halfCents[1], 1).has_value()) << "an existing off-grid level takes more orders";
  auto third = book.addOrder(4, BUY, halfCents[2], 1);
  if constexpr (TypeParam::LevelPolicy::kLadder) {
    ASSERT_FALSE(third.has_value());
    EXPECT_EQ(third.error(), BookError::OffGridCapacityExhausted);
    EXPECT_FALSE(book.lookupOrder(4).has_value());
    EXPECT_EQ(book.getPriceLevel(BUY, halfCents[2]), nullptr);
    EXPECT_EQ(book.bids().size(), 2u);
    EXPECT_EQ(book.liveOrders(), 3u);
    EXPECT_TRUE(book.addOrder(5, BUY, usd(10.00), 1).has_value()) << "on-grid prices still fit";
    EXPECT_TRUE(book.addOrder(6, SELL, usd(11.005), 1).has_value()) << "the limit is per side";
    ASSERT_TRUE(book.removeOrder(1).has_value());
    EXPECT_TRUE(book.addOrder(4, BUY, halfCents[2], 1).has_value()) << "a freed off-grid slot is reused";
    auto m = book.match(SELL, usd(10.00), 10);
    ASSERT_EQ(m.fills_.size(), 4u);
    EXPECT_EQ(m.fills_[0].price_, halfCents[2]);
    EXPECT_EQ(m.fills_[1].price_, halfCents[1]);
    EXPECT_EQ(m.fills_[3].price_, usd(10.00));
  } else {
    EXPECT_TRUE(third.has_value()) << "only ladder books limit off-grid levels";
  }
}

// ---------------------------------------------------------------- references

// Whatever reference comes in, the book only acts on the live order with that id.
TYPED_TEST(BookTest, WrongReferencesAreRefused) {
  using Book = TypeParam;
  auto &book = static_cast<typename Book::Base &>(*this->book_);
  const auto zero = book.addOrder(0, BUY, 100, 10);
  const auto one = book.addOrder(1, BUY, 100, 20);
  const auto other = book.addOrder(2, SELL, 200, 30);
  ASSERT_TRUE(zero && one && other);
  ASSERT_NE(*zero, *one);
  auto refused = [&](OrderRef ref, OrderId id) {
    const auto a = book.removeOrder(ref, id);
    const auto b = book.reduceOrder(ref, id, 1);
    EXPECT_FALSE(a.has_value() || b.has_value() || book.lookupOrder(ref, id)) << ref << " with id " << id;
    if (!a) {
      EXPECT_EQ(a.error(), BookError::UnknownOrderId);
    }
  };
  refused(*zero, 1);
  refused(*one, 2);
  refused(*other, 0);
  refused(kNoRef, 0);
  std::mt19937_64 rng(6);
  for (int i = 0; i < 2'000; ++i) {
    const auto far = static_cast<OrderRef>(rng());
    const auto near = static_cast<OrderRef>(rng() % 1'000);  // slots never used
    for (OrderId id : {OrderId{0}, OrderId{1}, kNoOrder})
      for (OrderRef ref : {far, near})
        if (ref != *zero && ref != *one && ref != *other)
          refused(ref, id);
  }
  EXPECT_EQ(book.lookupOrder(*zero, 0)->qty_, 10u);
  EXPECT_EQ(book.lookupOrder(*one, 1)->qty_, 20u);
  EXPECT_EQ(book.lookupOrder(*other, 2)->qty_, 30u);
  EXPECT_EQ(book.liveOrders(), 3u);
}

// ---------------------------------------------------------------- reduce

TYPED_TEST(BookTest, ReduceKeepsQueuePriority) {
  auto first = this->add(SELL, usd(180.05), 10);
  auto second = this->add(SELL, usd(180.05), 10);
  ASSERT_TRUE(this->book_->reduceOrder(first, 4).has_value());
  auto m = this->book_->match(BUY, usd(180.05), 6);
  ASSERT_EQ(m.fills_.size(), 1u);
  this->expectFill(m.fills_[0], first, usd(180.05), 6, 0);
  auto m2 = this->book_->match(BUY, usd(180.05), 10);
  ASSERT_EQ(m2.fills_.size(), 1u);
  EXPECT_EQ(m2.fills_[0].orderId_, second);
}

TYPED_TEST(BookTest, ReduceToZeroOrBeyondRemoves) {
  auto a = this->add(BUY, usd(180.00), 10);
  ASSERT_TRUE(this->book_->reduceOrder(a, 10).has_value());
  EXPECT_EQ(this->book_->getPriceLevel(usd(180.00)), nullptr);
  EXPECT_FALSE(this->book_->reduceOrder(a, 1).has_value());
  auto b = this->add(BUY, usd(180.00), 10);
  ASSERT_TRUE(this->book_->reduceOrder(b, 25).has_value());
  EXPECT_EQ(this->book_->getPriceLevel(usd(180.00)), nullptr);
  EXPECT_EQ(this->book_->liveOrders(), 0u);
}

TYPED_TEST(BookTest, ReduceAfterPartialFill) {
  auto id = this->add(BUY, usd(10.0), 10);
  ASSERT_EQ(this->book_->match(SELL, usd(10.0), 4).fills_.size(), 1u);
  ASSERT_TRUE(this->book_->reduceOrder(id, 3).has_value());
  EXPECT_EQ(this->book_->lookupOrder(id)->qty_, 3u);
  ASSERT_TRUE(this->book_->reduceOrder(id, 3).has_value());
  EXPECT_FALSE(this->book_->lookupOrder(id).has_value());
  EXPECT_FALSE(this->book_->bestPrice(BUY).has_value());
}

TYPED_TEST(BookTest, ReduceOfCancelledOrderFails) {
  auto id = this->add(BUY, usd(50.0), 10);
  this->add(BUY, usd(50.0), 10);
  ASSERT_TRUE(this->book_->removeOrder(id).has_value());
  auto r = this->book_->reduceOrder(id, 1);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), BookError::UnknownOrderId);
}

// ---------------------------------------------------------------- prices and sides

TYPED_TEST(BookTest, ExtremeAndNegativePrices) {
  const Price prices[] = {usd(0.0001), usd(179.995), usd(180.04), usd(199999.0), usd(-5.25)};
  for (Price p : prices)
    this->add(BUY, p, 1);
  for (Price p : prices)
    EXPECT_NE(this->book_->getPriceLevel(p), nullptr) << p;
  auto m = this->book_->match(SELL, usd(180.04), 5);
  ASSERT_EQ(m.fills_.size(), 2u);
  EXPECT_EQ(m.fills_[0].price_, usd(199999.0));
  EXPECT_EQ(m.fills_[1].price_, usd(180.04));
  EXPECT_EQ(m.remaining_, 3u);
}

TYPED_TEST(BookTest, LargeQuantities) {
  constexpr Quantity big = 108'086'607;  // largest order on ANT's IPO day
  auto id = this->add(SELL, usd(100.00), big);
  auto m = this->book_->match(BUY, usd(100.00), 100'000'000);
  ASSERT_EQ(m.fills_.size(), 1u);
  this->expectFill(m.fills_[0], id, usd(100.00), 100'000'000, big - 100'000'000u);
}

// Before an auction orders build up without matching: bids and asks can sit at the
// same price or cross. Each side keeps its own level.
TYPED_TEST(BookTest, LockedAndCrossedBookKeepsSidesApart) {
  auto bid = this->add(BUY, usd(124.50), 1);
  auto ask = this->add(SELL, usd(124.50), 1);
  auto low = this->add(SELL, usd(0.03), 5);
  EXPECT_NE(this->book_->getPriceLevel(BUY, usd(124.50)), nullptr);
  EXPECT_NE(this->book_->getPriceLevel(SELL, usd(124.50)), nullptr);
  EXPECT_EQ(this->book_->bestPrice(BUY), usd(124.50));
  EXPECT_EQ(this->book_->bestPrice(SELL), usd(0.03));
  ASSERT_TRUE(this->book_->removeOrder(ask).has_value());
  EXPECT_EQ(this->book_->getPriceLevel(SELL, usd(124.50)), nullptr);
  EXPECT_NE(this->book_->getPriceLevel(BUY, usd(124.50)), nullptr);
  ASSERT_TRUE(this->book_->reduceOrder(low, 2).has_value());
  EXPECT_EQ(this->book_->lookupOrder(low)->qty_, 3u);
  ASSERT_TRUE(this->book_->removeOrder(bid).has_value());
  EXPECT_FALSE(this->book_->bestPrice(BUY).has_value());
  EXPECT_EQ(this->book_->bestPrice(SELL), usd(0.03));
}

// Prices with the same home slot in the side's lookup table: the probe and the
// backward-shift deletion must still find every remaining level.
TYPED_TEST(BookTest, CollidingPricesSurviveDeletion) {
  const auto &bids = this->book_->bids();
  std::vector<Price> same;
  const auto target = bids.homeSlot(usd(180.00));
  for (std::int64_t cents = 1; same.size() < 3 && cents < 100'000'000; ++cents)
    if (bids.homeSlot(cents * 10'000'000) == target)
      same.push_back(cents * 10'000'000);
  ASSERT_EQ(same.size(), 3u);
  std::vector<OrderId> ids;
  for (Price p : same)
    ids.push_back(this->add(BUY, p, 1));
  ASSERT_TRUE(this->book_->removeOrder(ids[0]).has_value());
  EXPECT_EQ(this->book_->getPriceLevel(same[0]), nullptr);
  EXPECT_NE(this->book_->getPriceLevel(same[1]), nullptr);
  EXPECT_NE(this->book_->getPriceLevel(same[2]), nullptr);
  ASSERT_TRUE(this->book_->removeOrder(ids[2]).has_value());
  EXPECT_NE(this->book_->getPriceLevel(same[1]), nullptr);
  EXPECT_EQ(this->book_->getPriceLevel(same[2]), nullptr);
  ASSERT_TRUE(this->book_->removeOrder(ids[1]).has_value());
  EXPECT_EQ(this->book_->bids().size(), 0u);
}

// ---------------------------------------------------------------- level order under churn

template <class Book> auto drain(Book &book, models::Side side) -> std::vector<Price> {
  const auto aggressor = side == BUY ? SELL : BUY;
  const Price limit = side == BUY ? std::numeric_limits<Price>::min() : std::numeric_limits<Price>::max() - 1;
  std::vector<Price> filled;
  while (true) {
    auto m = book.match(aggressor, limit, 1'000);
    for (const auto &f : m.fills_)
      filled.push_back(f.price_);
    if (m.fills_.empty())
      return filled;
  }
}

auto bestFirst(const std::set<Price> &live, models::Side side) -> std::vector<Price> {
  std::vector<Price> v(live.begin(), live.end());
  if (side == BUY)
    std::reverse(v.begin(), v.end());
  return v;
}

// Thousands of levels added and removed in random order, checked against a model.
TYPED_TEST(BookTest, ManyLevelsAddRemoveMatchesModel) {
  constexpr int kLevels = 20'000;
  BookConfig c = smallConfig();
  c.maxLevelsPerSide = kLevels / 2;
  c.maxOrders = kLevels;
  auto book = std::make_unique<TypeParam>(c);
  std::mt19937_64 rng(42);
  std::vector<std::pair<Price, OrderId>> live;
  std::set<Price> model;
  for (int i = 0; i < kLevels; ++i) {
    const bool bid = i % 2 == 0;
    const std::int64_t cents = bid ? 18'000 - 1 - i / 2 : 18'000 + i / 2;
    const Price p = cents * 10'000'000;
    const OrderId id = this->ids_();
    ASSERT_TRUE(book->addOrder(id, bid ? BUY : SELL, p, 1).has_value()) << i;
    live.emplace_back(p, id);
    model.insert(p);
  }
  EXPECT_FALSE(book->addOrder(this->ids_(), BUY, usd(1.0), 1).has_value()) << "capacity reached";
  std::shuffle(live.begin(), live.end(), rng);
  for (int round = 0; round < 2; ++round) {
    const auto half = live.size() / 2;
    for (std::size_t i = 0; i < half; ++i) {
      ASSERT_TRUE(book->removeOrder(live[i].second).has_value());
      model.erase(live[i].first);
    }
    live.erase(live.begin(), live.begin() + static_cast<std::ptrdiff_t>(half));
    for (int cents = 18'000 - kLevels / 2; cents < 18'000 + kLevels / 2; ++cents) {
      const Price p = static_cast<Price>(cents) * 10'000'000;
      ASSERT_EQ(book->getPriceLevel(p) != nullptr, model.contains(p)) << "round " << round << " price " << p;
    }
  }
  const Price bestAsk = *model.lower_bound(18'000 * 10'000'000LL);
  auto m = book->match(BUY, bestAsk, 1);
  ASSERT_EQ(m.fills_.size(), 1u);
  EXPECT_EQ(m.fills_[0].price_, bestAsk);
}

// Every way a new level can find its place: first level of a side, a new best, right
// behind the best (short walk), new worst of a small and a large side, deep inside
// (index search), the ends of the int64 range; then a scattered half removed by
// stored position and added again.
TYPED_TEST(BookTest, EveryLevelInsertPathKeepsOrder) {
  constexpr Price kMin = std::numeric_limits<Price>::min();
  constexpr Price kMax = std::numeric_limits<Price>::max() - 1;  // max() is INVALID_PRICE
  std::mt19937_64 rng(11);
  for (auto side : {BUY, SELL}) {
    std::set<Price> live;
    std::vector<std::pair<Price, OrderId>> ids;
    auto put = [&](Price p) {
      if (live.insert(p).second)
        ids.emplace_back(p, this->add(side, p, 1));
    };
    const int dir = side == BUY ? 1 : -1;  // +dir = better
    const Price base = usd(100.0);
    put(base);
    for (int i = 1; i <= 20; ++i)
      put(base + dir * i * usd(0.01));
    for (int i = 1; i <= 20; ++i)
      put(base + dir * i * usd(0.01) - dir * usd(0.005));
    for (int i = 1; i <= 50; ++i)
      put(base - dir * i * usd(1.0));
    std::uniform_int_distribution<std::int64_t> deep(-50'000, 0);
    for (int i = 0; i < 1'500; ++i)
      put(base + dir * deep(rng) * usd(0.001));
    put(kMin);
    put(kMax);
    put(-usd(5.25));
    put(0);

    std::shuffle(ids.begin(), ids.end(), rng);
    std::vector<Price> again;
    for (std::size_t i = 0; i < ids.size(); i += 2) {
      ASSERT_TRUE(this->book_->removeOrder(ids[i].second).has_value());
      live.erase(ids[i].first);
      again.push_back(ids[i].first);
    }
    std::shuffle(again.begin(), again.end(), rng);
    for (std::size_t i = 0; i < again.size(); i += 2)
      put(again[i]);

    EXPECT_EQ(this->levelPrices(side), bestFirst(live, side));
    ASSERT_EQ(drain(*this->book_, side), bestFirst(live, side)) << (side == BUY ? "bids" : "asks");
    EXPECT_FALSE(this->book_->bestPrice(side).has_value());
  }
}

TYPED_TEST(BookTest, NewWorstLevelsOfASmallSide) {
  for (auto side : {BUY, SELL}) {
    std::set<Price> live;
    const int dir = side == BUY ? 1 : -1;
    for (int i = 0; i < 40; ++i) {
      const Price p = usd(50.0) - dir * i * usd(0.01);
      this->add(side, p, 1);
      live.insert(p);
    }
    ASSERT_EQ(drain(*this->book_, side), bestFirst(live, side));
  }
}

// Both sides filled to capacity, one more level refused cleanly, everything removed
// and filled again: level storage (and any index storage) is recycled.
TYPED_TEST(BookTest, FullLevelCapacityIsRecycled) {
  const std::size_t perSide = this->book_->config().maxLevelsPerSide;
  for (int round = 0; round < 2; ++round) {
    std::vector<OrderId> ids;
    for (std::size_t i = 0; i < perSide; ++i) {
      ids.push_back(this->add(BUY, usd(100.0) - static_cast<Price>(i) * usd(0.01), 1));
      ids.push_back(this->add(SELL, usd(100.01) + static_cast<Price>(i) * usd(0.01), 1));
    }
    auto full = this->book_->addOrder(this->ids_(), BUY, usd(-1000.0), 1);
    ASSERT_FALSE(full.has_value());
    EXPECT_EQ(full.error(), BookError::PriceLevelCapacityExhausted);
    EXPECT_TRUE(this->book_->addOrder(this->ids_(), BUY, usd(100.0), 1).has_value()) << "an existing level still works";
    std::shuffle(ids.begin(), ids.end(), std::mt19937_64(round));
    for (auto id : ids)
      ASSERT_TRUE(this->book_->removeOrder(id).has_value());
    ASSERT_EQ(drain(*this->book_, BUY).size(), 1u);
    EXPECT_FALSE(this->book_->bestPrice(BUY).has_value());
    EXPECT_FALSE(this->book_->bestPrice(SELL).has_value());
    EXPECT_EQ(this->book_->liveOrders(), 0u);
  }
}

// ---------------------------------------------------------------- stats books

TYPED_TEST(BookTest, LevelStatsDescribeTheLastAdd) {
  if constexpr (TypeParam::StatsType::kEnabled) {
    this->add(BUY, 100, 1);
    EXPECT_TRUE(this->book_->lastAddStats().newLevel);
    EXPECT_EQ(this->book_->lastAddStats().sideLevels, 0u);
    this->add(BUY, 100, 1);
    EXPECT_FALSE(this->book_->lastAddStats().newLevel);
    for (Price p = 99; p > 90; --p)
      this->add(BUY, p, 1);
    const auto &s = this->book_->lastAddStats();
    EXPECT_TRUE(s.newLevel);
    EXPECT_EQ(s.sideLevels, 9u);
    if constexpr (TypeParam::LevelPolicy::kIndexed) {
      EXPECT_EQ(s.walked, std::min<std::size_t>(TypeParam::LevelPolicy::kHint, 9));
    } else {
      EXPECT_EQ(s.walked, 8u);
      EXPECT_EQ(s.better, 9u);
    }
  }  // books without stats: nothing to check
}

TEST(BookConfigTest, NamedConfigs) {
  static_assert(BookConfig::standard().maxOrders == BookConfig{}.maxOrders);
  constexpr BookConfig tiers[] = {BookConfig::small(), BookConfig::standard(), BookConfig::large(), BookConfig::ipo()};
  for (std::size_t i = 1; i < std::size(tiers); ++i) {
    EXPECT_GE(tiers[i].maxOrders, tiers[i - 1].maxOrders);
    EXPECT_GE(tiers[i].maxLevelsPerSide, tiers[i - 1].maxLevelsPerSide);
  }
  for (const BookConfig &c : {BookConfig::small(), BookConfig::standard()}) {
    auto book = std::make_unique<catalog::DefaultBook>(c);
    ASSERT_TRUE(book->addOrder(1, SELL, usd(100.0), 5).has_value());
    EXPECT_EQ(book->match(BUY, usd(100.0), 5).fills_.size(), 1u);
  }
}

} // namespace
} // namespace stockex::book
