// The parts of the generic book on their own: every order queue against a model
// queue, every level structure against a std::set, and the tick grid.
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <vector>

#include <gtest/gtest.h>

#include "book/catalog.hpp"
#include "engine/ref_table.hpp"
#include "utils/intrusive_pool.hpp"

namespace stockex::book {
namespace {

using models::OrderId;

// ================================================================ order queues

template <class Q> class QueueTest : public ::testing::Test {};
using Queues = ::testing::Types<ChunkQueue<1>, ChunkQueue<4>, ChunkQueue<64>, ChunkQueue<128>, ChunkQueue<300>, ListQueue,
                                ChunkQueue<1, HeadScan::OneWord>, ChunkQueue<4, HeadScan::OneWord>,
                                ChunkQueue<64, HeadScan::OneWord>,
                                SmallFirstQueue<1, 2>, SmallFirstQueue<5, 13>, SmallFirstQueue<13, 61>,
                                BitmapQueue, SizedBitmapQueue<1>, SizedBitmapQueue<5>, SizedBitmapQueue<32>,
                                SizedBitmapQueue<64>, SizedBitmapQueue<128>, SizedBitmapQueue<256>, TailListQueue>;
TYPED_TEST_SUITE(QueueTest, Queues);

static_assert(OrderQueue<ChunkQueue<128>> && OrderQueue<ListQueue> && OrderQueue<ChunkQueue<64, HeadScan::OneWord>> &&
              FillingQueue<SmallFirstQueue<13, 61>> && OrderQueue<TailListQueue>);
static_assert(FillingQueue<catalog::Bitmap64Sweep> && !FillingQueue<catalog::Bitmap64> &&
              InPlaceRemoval<catalog::Bitmap64>);
static_assert(FillingQueue<catalog::Bitmap64Sweep256> && catalog::Bitmap64Sweep256::kFillsBeforeSweep == 256 &&
              FillingQueue<SizedBitmapQueue<128>> && InPlaceRemoval<SizedBitmapQueue<128>>);
static_assert(InPlaceRemoval<BitmapQueue> && !InPlaceRemoval<ChunkQueue<64>> && !InPlaceRemoval<TailListQueue>);

TYPED_TEST(QueueTest, StartsEmpty) {
  typename TypeParam::Context ctx{std::size_t{16}};
  TypeParam q{ctx};
  EXPECT_TRUE(q.empty());
  EXPECT_EQ(q.front(), nullptr);
  q.pop();  // no-op
  EXPECT_TRUE(q.empty());
}

// Random pushes, removals anywhere and pops, checked against a std::list after every
// step: FIFO order, contents and handles that stay valid while their order lives.
TYPED_TEST(QueueTest, MatchesAModelQueue) {
  typename TypeParam::Context ctx{std::size_t{4'096}};
  auto q = std::make_unique<TypeParam>(ctx);
  struct Live {
    OrderId id;
    typename TypeParam::Handle h;
  };
  std::list<Live> model;
  std::mt19937_64 rng(3);
  OrderId next = 1;
  for (int step = 0; step < 50'000; ++step) {
    const auto r = rng() % 10;
    if (r < 5 || model.empty()) {
      auto h = q->push({next, static_cast<models::Quantity>(next % 97 + 1)});
      ASSERT_TRUE(TypeParam::valid(h));
      EXPECT_EQ(TypeParam::get(h)->orderId_, next);
      model.push_back({next++, h});
    } else if (r < 8) {
      auto it = std::next(model.begin(), static_cast<std::ptrdiff_t>(rng() % model.size()));
      ASSERT_EQ(TypeParam::get(it->h)->orderId_, it->id);
      q->remove(it->h);
      model.erase(it);
    } else {
      ASSERT_NE(q->front(), nullptr);
      ASSERT_EQ(q->front()->orderId_, model.front().id);
      q->pop();
      model.pop_front();
    }
    ASSERT_EQ(q->empty(), model.empty());
    if (!model.empty()) {
      ASSERT_EQ(q->front()->orderId_, model.front().id) << "step " << step;
    }
  }
  while (!model.empty()) {
    ASSERT_EQ(q->front()->orderId_, model.front().id);
    q->pop();
    model.pop_front();
  }
  EXPECT_TRUE(q->empty());
  q.reset();  // the queue gives back all its storage: a new one can use all of it
  TypeParam again{ctx};
  for (int i = 0; i < 64; ++i)
    ASSERT_TRUE(TypeParam::valid(again.push({static_cast<OrderId>(i), 1})));
}

// One order rests at the front while others come and go behind it: storage must not
// leak (a chunk emptied behind the resting order goes back to the pool).
TYPED_TEST(QueueTest, ChurnBehindARestingOrderDoesNotExhaustThePool) {
  typename TypeParam::Context ctx{std::size_t{2}};
  TypeParam q{ctx};
  ASSERT_TRUE(TypeParam::valid(q.push({1, 10})));
  for (OrderId id = 2; id < 10'000; ++id) {
    auto h = q.push({id, 10});
    ASSERT_TRUE(TypeParam::valid(h)) << "pool exhausted after " << id - 2 << " add+cancel cycles";
    q.remove(h);
  }
  ASSERT_NE(q.front(), nullptr);
  EXPECT_EQ(q.front()->orderId_, 1u);
}

TYPED_TEST(QueueTest, PushFailsWhenThePoolIsEmpty) {
  typename TypeParam::Context ctx{std::size_t{1}};
  TypeParam a{ctx};
  std::size_t pushed = 0;
  while (TypeParam::valid(a.push({static_cast<OrderId>(pushed), 1})))
    ASSERT_LT(++pushed, 1'000u);
  EXPECT_GE(pushed, 1u);
  ASSERT_NE(a.front(), nullptr);
  a.pop();  // frees a slot (or the chunk once empty)
  if (pushed == 1) {
    EXPECT_TRUE(TypeParam::valid(a.push({99, 1})));
  }
}

// Any number is safe to look up: whatever the reference, an order is only found by its own.
// The ids have nearly every bit set, so that memory in the middle of a chunk would look like
// a chunk full of orders to a lookup that did not check.
TYPED_TEST(QueueTest, NoMadeUpReferenceFindsAnOrder) {
  typename TypeParam::Context ctx{std::size_t{16}};
  TypeParam q{ctx};
  std::vector<std::pair<OrderRef, OrderId>> live;
  while (live.size() < 100) {
    const OrderId id = ~OrderId{0} - 1 - live.size();
    const auto h = q.push({id, 1});
    if (!TypeParam::valid(h))
      break;
    live.emplace_back(ctx.ref(h), id);
  }
  ASSERT_FALSE(live.empty());
  const auto check = [&](OrderRef r) {
    for (const auto &[ref, id] : live)
      ASSERT_EQ(TypeParam::valid(ctx.find(r, id)), r == ref) << "reference " << r << ", order at " << ref;
  };
  for (OrderRef r = 0; r < 30'000; ++r)
    ASSERT_NO_FATAL_FAILURE(check(r));
  for (OrderRef r = kNoRef; r > kNoRef - 200; --r)
    ASSERT_NO_FATAL_FAILURE(check(r));
}

// Every live order of several queues sharing a pool is found by its reference and id,
// with its queue's owner; one that left is not, also when its slot has a new order.
TYPED_TEST(QueueTest, ReferencesFindLiveOrdersOnly) {
  typename TypeParam::Context ctx{std::size_t{3'000}};
  int owners[3];
  std::unique_ptr<TypeParam> queues[3];
  for (int k = 0; k < 3; ++k)
    queues[k] = std::make_unique<TypeParam>(ctx, &owners[k]);
  struct Known {
    OrderRef ref;
    std::size_t queue;
  };
  std::map<OrderId, Known> live, gone;
  std::mt19937_64 rng(4);
  for (OrderId id = 0; id < 20'000; ++id) {
    const std::size_t k = rng() % 3;
    const auto h = queues[k]->push({id, 1});
    ASSERT_TRUE(TypeParam::valid(h));
    live[id] = {ctx.ref(h), k};
    if (live.size() > 1'000) {
      const auto it = std::next(live.begin(), static_cast<std::ptrdiff_t>(rng() % 50));
      queues[it->second.queue]->remove(ctx.find(it->second.ref, it->first));
      gone.insert(*it);
      live.erase(it);
    }
    if (id % 1'000)
      continue;
    std::set<OrderRef> seen;
    for (const auto &[i, x] : live) {
      ASSERT_TRUE(seen.insert(x.ref).second);
      const auto found = ctx.find(x.ref, i);
      ASSERT_TRUE(TypeParam::valid(found));
      ASSERT_EQ(TypeParam::get(found)->orderId_, i);
      ASSERT_EQ(TypeParam::owner(found), &owners[x.queue]);
      ASSERT_EQ(ctx.ref(found), x.ref);
      ASSERT_FALSE(TypeParam::valid(ctx.find(x.ref, i + 1)));
    }
    for (const auto &[i, x] : gone)
      ASSERT_FALSE(TypeParam::valid(ctx.find(x.ref, i))) << i;
  }
}

// ============================================================ filling queues

template <class Q> class FillingQueueTest : public ::testing::Test {};
using FillingQueues = ::testing::Types<SmallFirstQueue<5, 13>, SmallFirstQueue<13, 61>, BitmapQueue,
                                       SizedBitmapQueue<5>, SizedBitmapQueue<32>, SizedBitmapQueue<64>,
                                       SizedBitmapQueue<128>, SizedBitmapQueue<256>>;
TYPED_TEST_SUITE(FillingQueueTest, FillingQueues);

// fill() against front() and pop() on a second queue with the same orders and holes: the same
// fills, for any quantity and any room, and the same queue after it.
TYPED_TEST(FillingQueueTest, FillsAsOneOrderAtATimeWould) {
  typename TypeParam::Context ctx{std::size_t{2'000}};
  TypeParam a{ctx}, b{ctx};
  std::vector<std::pair<OrderRef, OrderRef>> refs;  // of each id, in a and in b
  std::mt19937_64 rng(11);
  std::size_t noRoom = 0, partly = 0, emptied = 0, longest = 0, live = 0;
  for (int round = 0; round < 4'000; ++round) {
    for (auto n = live < 300 ? rng() % 150 : 0; n-- > 0; ++live) {
      const BasicOrder o{refs.size(), static_cast<Quantity>(rng() % 20 + 1)};
      const auto ha = a.push(o), hb = b.push(o);
      ASSERT_TRUE(TypeParam::valid(ha) && TypeParam::valid(hb));
      refs.emplace_back(ctx.ref(ha), ctx.ref(hb));
    }
    for (auto n = rng() % 80; n-- > 0 && !refs.empty();) {
      const OrderId id = refs.size() - 1 - rng() % std::min<std::size_t>(refs.size(), 400);
      const auto h = ctx.find(refs[id].first, id);
      if (!TypeParam::valid(h))
        continue;
      a.remove(h);
      b.remove(ctx.find(refs[id].second, id));
      --live;
    }
    if (a.empty())
      continue;

    const auto quantity = static_cast<Quantity>(1 + rng() % (rng() % 2 ? 100 : 5'000));
    const std::size_t room = 1 + rng() % (rng() % 2 ? 70 : 400);
    std::vector<Fill> expected;
    std::size_t removed = 0;
    Quantity left = quantity;
    while (left > 0 && expected.size() < room && !b.empty()) {
      BasicOrder *o = b.front();
      const Quantity q = std::min(left, o->qty_);
      left -= q;
      o->qty_ -= q;
      expected.push_back({o->orderId_, 7, q, o->qty_});
      if (o->qty_ == 0) {
        b.pop();
        ++removed;
      }
    }

    std::vector<Fill> got(room + 1, Fill{kNoOrder, 0, 0, 0});
    const Filled f = a.fill(quantity, 7, got.data(), room);
    ASSERT_EQ(f.fills, expected.size()) << "round " << round;
    ASSERT_EQ(f.removed, removed) << "round " << round;
    live -= removed;
    ASSERT_EQ(f.remaining, left) << "round " << round;
    for (std::size_t i = 0; i < f.fills; ++i) {
      ASSERT_EQ(got[i].orderId_, expected[i].orderId_) << "round " << round << ", fill " << i;
      ASSERT_EQ(got[i].price_, 7);
      ASSERT_EQ(got[i].quantity_, expected[i].quantity_);
      ASSERT_EQ(got[i].remaining_, expected[i].remaining_);
    }
    ASSERT_EQ(got[room].orderId_, kNoOrder) << "wrote past the room it had";
    ASSERT_EQ(a.empty(), b.empty());
    if (!a.empty()) {
      ASSERT_EQ(a.front()->orderId_, b.front()->orderId_);
      ASSERT_EQ(a.front()->qty_, b.front()->qty_);
    }
    noRoom += left > 0 && !b.empty();
    partly += f.fills > f.removed;
    emptied += a.empty();
    longest = std::max(longest, f.fills);
  }
  EXPECT_GT(noRoom, 100u);
  EXPECT_GT(partly, 100u);
  EXPECT_GT(emptied, 100u);
  EXPECT_GT(longest, 130u) << "several chunks in one fill()";
}

// ============================================================ bitmap queue

TEST(BitmapQueue, RemovesInPlaceUnlessTheOrderIsAloneInItsChunk) {
  BitmapQueue::Context ctx{std::size_t{4}};
  BitmapQueue q{ctx};
  const auto a = q.push({1, 10});
  const auto b = q.push({2, 10});
  EXPECT_TRUE(BitmapQueue::removeInPlace(a));
  EXPECT_FALSE(BitmapQueue::isLive(a));
  EXPECT_FALSE(BitmapQueue::removeInPlace(b));
  EXPECT_TRUE(BitmapQueue::isLive(b)) << "false: nothing has changed";
  EXPECT_EQ(q.front()->orderId_, 2u);
  q.remove(b);
  EXPECT_TRUE(q.empty());
}

TEST(SizedBitmapQueue, RemovesInPlaceWhateverWordTheOtherOrdersAreIn) {
  using Q = SizedBitmapQueue<128>;
  Q::Context ctx{std::size_t{4}};
  Q q{ctx};
  std::vector<Q::Handle> h;
  for (OrderId id = 0; id < 100; ++id)
    h.push_back(q.push({id, 10}));
  for (OrderId id = 1; id < 99; ++id)
    ASSERT_TRUE(Q::removeInPlace(h[id])) << id;
  EXPECT_TRUE(Q::removeInPlace(h[0])) << "99 is left, in the second word";
  EXPECT_EQ(q.front()->orderId_, 99u);
  EXPECT_FALSE(Q::removeInPlace(h[99]));
  EXPECT_TRUE(Q::isLive(h[99])) << "false: nothing has changed";
  q.remove(h[99]);
  EXPECT_TRUE(q.empty());
  EXPECT_EQ(q.push({200, 10}).index_, 0u) << "an empty chunk starts again from its first slot";
}

TEST(BitmapQueue, ReusesTheSlotsAtItsEndInTimeOrder) {
  BitmapQueue::Context ctx{std::size_t{4}};
  BitmapQueue q{ctx};
  const auto a = q.push({1, 10});
  const auto b = q.push({2, 10});
  const auto c = q.push({3, 10});
  const auto stale = ctx.ref(c);
  q.remove(a);  // a hole in front of 2: not used again
  q.remove(c);
  const auto d = q.push({4, 10});
  EXPECT_EQ(ctx.ref(d), stale);
  EXPECT_FALSE(BitmapQueue::valid(ctx.find(stale, 3)));
  EXPECT_TRUE(BitmapQueue::valid(ctx.find(stale, 4)));
  EXPECT_EQ(q.front()->orderId_, 2u);
  q.remove(b);
  EXPECT_EQ(q.front()->orderId_, 4u);
}

// ========================================================== intrusive pool

struct PoolItem {
  int value{};
  PoolItem *next{};
};

TEST(IntrusivePool, HandsOutEachObjectOnceAndTheLastFreedFirst) {
  utils::IntrusivePool<PoolItem> pool{3};
  PoolItem *a = pool.alloc(), *b = pool.alloc(), *c = pool.alloc();
  EXPECT_EQ(pool.indexOf(a), 0u);
  EXPECT_EQ(pool.indexOf(b), 1u);
  EXPECT_EQ(pool.indexOf(c), 2u);
  EXPECT_EQ(pool.alloc(), nullptr);
  b->value = 7;
  pool.free(a);
  pool.free(b);
  EXPECT_EQ(b->value, 7) << "a free object stays readable";
  EXPECT_EQ(pool.alloc(), b);
  EXPECT_EQ(pool.alloc(), a);
  EXPECT_EQ(pool.alloc(), nullptr);
}

#ifndef NDEBUG
TEST(IntrusivePoolDeathTest, RefusesBadPointersInDebugBuilds) {
  utils::IntrusivePool<PoolItem> pool{2};
  PoolItem *a = pool.alloc();
  pool.free(a);
  EXPECT_DEATH(pool.free(a), "already free");
  PoolItem other;
  EXPECT_DEATH(pool.free(&other), "not an object of this pool");
}
#endif

// ================================================================ id table

TEST(RefTable, KeepsTheReferenceOfEachId) {
  // volatile: GCC 16 knows that the table takes 400 bytes but not that get() refuses id 100, and
  // warns about a read that never happens (-Warray-bounds)
  const volatile std::size_t ids = 100;
  engine::RefTable table{ids};
  EXPECT_EQ(table.get(5), kNoRef);
  table.set(5, 77);
  table.set(99, 0);
  table.set(0, 3);
  EXPECT_EQ(table.get(5), 77u);
  EXPECT_EQ(table.get(99), 0u);
  EXPECT_EQ(table.get(6), kNoRef);
  EXPECT_EQ(table.get(100), kNoRef);
  EXPECT_EQ(table.get(kNoOrder), kNoRef);
}

// ================================================================ level structures

struct FakeQueueCtx {};
struct FakeLevel {
  models::Side side_;
  Price price_;
  FakeLevel(models::Side s, Price p, FakeQueueCtx &) noexcept : side_{s}, price_{p} {}
};

template <class S> auto S_better(Price a, Price b) -> bool { return S::better(a, b); }

template <class Policy, class S> struct LevelCase {
  using Levels = typename Policy::template Side<S, FakeLevel>;
  using Side = S;
};

template <class C> class LevelsTest : public ::testing::Test {};
using LevelCases = ::testing::Types<
    LevelCase<Walk, Bid>, LevelCase<Walk, Ask>, LevelCase<Tree<>, Bid>, LevelCase<Tree<>, Ask>,
    LevelCase<Tree<MallocNodes>, Bid>, LevelCase<Tree<PmrNodes, 0>, Ask>, LevelCase<Tree<FreeListNodes, 1>, Bid>,
    LevelCase<Ladder<>, Bid>, LevelCase<Ladder<>, Ask>, LevelCase<Ladder<NasdaqGrid<>, 0>, Bid>,
    LevelCase<Ladder<NasdaqGrid<>, 1>, Ask>,
    // a grid that ends at $1: most prices of the test are off the grid (fallback tree)
    LevelCase<Ladder<NasdaqGrid<1>>, Bid>, LevelCase<Ladder<NasdaqGrid<1>>, Ask>>;
TYPED_TEST_SUITE(LevelsTest, LevelCases);

static_assert(SideLevels<Walk::Side<Bid, FakeLevel>> && SideLevels<Ladder<>::Side<Ask, FakeLevel>>);

// Random inserts (near the best, deep, on and off the tick grid, both ends of the
// range) and erases, checked against a std::set: find, best, next and size.
TYPED_TEST(LevelsTest, MatchesASetModel) {
  using S = typename TypeParam::Side;
  BookConfig cfg;
  cfg.maxLevelsPerSide = 3'000;
  cfg.maxOffGridLevelsPerSide = 3'000;
  FakeQueueCtx ctx;
  NoStats stats;
  auto levels = std::make_unique<typename TypeParam::Levels>(cfg);
  std::set<Price, typename S::Compare> model;  // best first
  std::mt19937_64 rng(5);
  auto randomPrice = [&]() -> Price {
    switch (rng() % 6) {
    case 0: return static_cast<Price>(rng() % 20'000) * 10'000'000;                 // cents to $200
    case 1: return static_cast<Price>(rng() % 10'000) * 100'000;                    // sub-dollar ticks
    case 2: return static_cast<Price>(rng() % 2'000'000) * 1'000;                   // off the grid
    case 3: return -static_cast<Price>(rng() % 1'000) * 10'000'000;                 // negative
    case 4: return model.empty() ? Price{100} : *model.begin() + (S::better(1, 0) ? 1 : -1) * 10'000'000;  // new best
    default: return model.empty() ? Price{100} : *model.rbegin() + (S::better(1, 0) ? -1 : 1) * 10'000'000;  // new worst
    }
  };
  for (int step = 0; step < 40'000; ++step) {
    if (model.size() < 2'500 && (rng() % 3 != 0 || model.empty())) {
      const Price p = randomPrice();
      if (model.contains(p)) {
        ASSERT_NE(levels->find(p), nullptr);
        continue;
      }
      auto made = levels->insert(stats, p, ctx);
      ASSERT_TRUE(made.has_value());
      auto *l = *made;
      ASSERT_EQ(l->price_, p);
      ASSERT_EQ(l->side_, S::side);
      model.insert(p);
    } else {
      auto it = std::next(model.begin(), static_cast<std::ptrdiff_t>(rng() % model.size()));
      auto *l = levels->find(*it);
      ASSERT_NE(l, nullptr);
      levels->erase(l);
      ASSERT_EQ(levels->find(*it), nullptr);
      model.erase(it);
    }
    ASSERT_EQ(levels->size(), model.size());
    if (model.empty()) {
      ASSERT_EQ(levels->best(), nullptr);
    } else {
      ASSERT_NE(levels->best(), nullptr);
      ASSERT_EQ(levels->best()->price_, *model.begin()) << "step " << step;
    }
    if (step % 2'000 == 0) {
      std::vector<Price> got;
      for (auto *l = levels->best(); l; l = levels->next(l))
        got.push_back(l->price_);
      ASSERT_EQ(got, std::vector<Price>(model.begin(), model.end())) << "step " << step;
    }
  }
}

TYPED_TEST(LevelsTest, FullSideRefusesAndRecycles) {
  BookConfig cfg;
  cfg.maxLevelsPerSide = 64;
  cfg.maxOffGridLevelsPerSide = 64;
  FakeQueueCtx ctx;
  NoStats stats;
  typename TypeParam::Levels levels{cfg};
  for (int round = 0; round < 3; ++round) {
    for (int i = 0; i < 64; ++i)
      ASSERT_TRUE(levels.insert(stats, Price{i} * 10'000'000 + round, ctx).has_value());
    auto full = levels.insert(stats, Price{100'000}, ctx);  // $0.0001: on every grid
    ASSERT_FALSE(full.has_value());
    EXPECT_EQ(full.error(), BookError::PriceLevelCapacityExhausted);
    while (levels.best())
      levels.erase(levels.best());
    EXPECT_EQ(levels.size(), 0u);
  }
}

// Ladder only: off-grid levels have their own limit, checked before the side changes.
TYPED_TEST(LevelsTest, OffGridLimit) {
  using Levels = typename TypeParam::Levels;
  BookConfig cfg;
  cfg.maxLevelsPerSide = 64;
  cfg.maxOffGridLevelsPerSide = 3;
  FakeQueueCtx ctx;
  NoStats stats;
  Levels levels{cfg};
  const Price offGrid[] = {10'005'000'000, 20'005'000'000, 30'005'000'000, 40'005'000'000};  // half cents
  for (int i = 0; i < 3; ++i)
    ASSERT_TRUE(levels.insert(stats, offGrid[i], ctx).has_value());
  auto fourth = levels.insert(stats, offGrid[3], ctx);
  if constexpr (requires { Levels::IndexImpl::offGrid(Price{}); }) {
    ASSERT_FALSE(fourth.has_value());
    EXPECT_EQ(fourth.error(), BookError::OffGridCapacityExhausted);
    EXPECT_EQ(levels.size(), 3u);
    EXPECT_EQ(levels.find(offGrid[3]), nullptr);
    ASSERT_TRUE(levels.insert(stats, Price{500'000'000}, ctx).has_value()) << "on-grid prices still fit";  // $0.50: on every grid
    levels.erase(levels.find(offGrid[1]));
    ASSERT_TRUE(levels.insert(stats, offGrid[3], ctx).has_value()) << "a freed off-grid slot is reused";
  } else {
    ASSERT_TRUE(fourth.has_value()) << "only the ladder limits off-grid levels";
  }
  std::vector<Price> got;
  for (auto *l = levels.best(); l; l = levels.next(l))
    got.push_back(l->price_);
  EXPECT_TRUE(std::is_sorted(got.begin(), got.end(), [](Price a, Price b) { return S_better<typename TypeParam::Side>(a, b); }));
}

// ================================================================ tick grid

using Grid = NasdaqGrid<>;

TEST(NasdaqGrid, GridPointsAndTheirTicks) {
  EXPECT_TRUE(Grid::onGrid(0));
  EXPECT_TRUE(Grid::onGrid(100'000));             // $0.0001
  EXPECT_FALSE(Grid::onGrid(150'000));
  EXPECT_TRUE(Grid::onGrid(999'900'000));         // $0.9999
  EXPECT_TRUE(Grid::onGrid(1'000'000'000));       // $1
  EXPECT_FALSE(Grid::onGrid(1'000'100'000));      // $1.0001: sub-penny above $1
  EXPECT_TRUE(Grid::onGrid(1'010'000'000));       // $1.01
  EXPECT_TRUE(Grid::onGrid(Grid::kMaxPrice));
  EXPECT_FALSE(Grid::onGrid(Grid::kMaxPrice + 10'000'000));
  EXPECT_FALSE(Grid::onGrid(-10'000'000));
  for (Price p : {Price{0}, Price{100'000}, Price{999'900'000}, Price{1'000'000'000}, Price{1'010'000'000},
                  Price{180'050'000'000}, Grid::kMaxPrice})
    EXPECT_EQ(Grid::price(Grid::tick(p)), p) << p;
  EXPECT_EQ(Grid::tick(Grid::kMaxPrice), Grid::kTicks - 1);
}

TEST(NasdaqGrid, StrictNeighbourTicks) {
  std::mt19937_64 rng(9);
  for (int i = 0; i < 200'000; ++i) {
    const Price p = static_cast<Price>(rng() % static_cast<std::uint64_t>(Grid::kMaxPrice + 2'000'000'000)) - 1'000'000'000;
    const auto above = Grid::firstTickAbove(p);
    const auto below = Grid::lastTickBelow(p);
    if (above != Grid::npos) {
      ASSERT_GT(Grid::price(above), p);
      if (above > 0) {
        ASSERT_LE(Grid::price(above - 1), p);
      }
    } else {
      ASSERT_GE(p, Grid::kMaxPrice);
    }
    if (below != Grid::npos) {
      ASSERT_LT(Grid::price(below), p);
      if (below + 1 < Grid::kTicks) {
        ASSERT_GE(Grid::price(below + 1), p);
      }
    } else {
      ASSERT_LE(p, 0);
    }
  }
}

TEST(TickBitmapBook, MatchesASetModel) {
  TickBitmap b{100'000};
  std::set<std::size_t> model;
  std::mt19937_64 rng(1);
  for (int i = 0; i < 100'000; ++i) {
    const std::size_t x = rng() % 100'000;
    if (rng() % 2) {
      b.set(x);
      model.insert(x);
    } else {
      b.clear(x);
      model.erase(x);
    }
    const std::size_t q = rng() % 100'000;
    auto up = model.lower_bound(q);
    ASSERT_EQ(b.nextAtOrAbove(q), up == model.end() ? TickBitmap::npos : *up);
    auto down = model.upper_bound(q);
    ASSERT_EQ(b.prevAtOrBelow(q), down == model.begin() ? TickBitmap::npos : *std::prev(down));
  }
}

} // namespace
} // namespace stockex::book
