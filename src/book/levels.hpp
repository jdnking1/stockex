#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <map>
#include <utility>

#include "book/config.hpp"
#include "book/level_map.hpp"
#include "book/node_alloc.hpp"
#include "book/side.hpp"
#include "book/tick_grid.hpp"
#include "book/types.hpp"
#include "utils/memory_pool.hpp"

namespace stockex::book {

// ============================================================ ordering indexes
// SortedLevels keeps one side's levels in a doubly-linked list in price order (best
// first), which is all matching needs. An index only speeds up finding where a NEW
// level goes when that is far from the best price. Each index is a policy with
//   template <SideTag S, class Node> class Impl {
//     using Hook = ...;                             // what a level keeps to find itself
//     explicit Impl(const BookConfig &);
//     void insertNear(Node *n, Node *worse);        // neighbour already known
//     Node *insertSearch(Node *n, Lookup find);     // find it; returns the next worse
//     void erase(Node *n);
//   };
// Node has price_ and hook_. Impl's class body may only use Node through pointers (it
// is instantiated while Node is still being defined).

/// No index: a new level walks the list from the best price.
struct NoIndex {
  template <SideTag S, class Node> struct Impl {
    struct Hook {};
    explicit Impl(const BookConfig &) noexcept {}
    auto insertNear(Node *, Node *) noexcept -> void {}
    template <class Lookup> auto insertSearch(Node *, Lookup &&) noexcept -> Node * { return nullptr; }
    auto erase(Node *) noexcept -> void {}
  };
};

/// Ordered index: a std::map of the side's levels, its comparator the side's, with
/// tree nodes from `Nodes` (MallocNodes, FreeListNodes or PmrNodes). Each level keeps
/// its tree position, so removal is erase(iterator) with no search.
template <class Nodes> struct TreeIndex {
  template <SideTag S, class Node> class Impl {
    using Value = std::pair<const Price, Node *>;
    using Alloc = decltype(Nodes::template allocator<Value>(std::declval<typename Nodes::Resource &>()));
    using Tree = std::map<Price, Node *, typename S::Compare, Alloc>;

  public:
    using Hook = typename Tree::iterator;

    explicit Impl(const BookConfig &cfg)
        : res_{cfg.maxLevelsPerSide}, tree_{typename S::Compare{}, Nodes::template allocator<Value>(res_)} {}
    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;

    auto insertNear(Node *n, Node *worse) -> void {
      n->hook_ = tree_.emplace_hint(worse ? worse->hook_ : tree_.end(), n->price_, n);
    }

    template <class Lookup> auto insertSearch(Node *n, Lookup &&) -> Node * {
      const auto it = tree_.emplace(n->price_, n).first;
      n->hook_ = it;
      const auto next = std::next(it);
      return next == tree_.end() ? nullptr : next->second;
    }
    auto erase(Node *n) -> void { tree_.erase(n->hook_); }

  private:
    typename Nodes::Resource res_;
    Tree tree_;
  };
};

/// Price ladder: one bit per tick of the grid. Adding or removing a level sets or
/// clears its bit; the next worse level is the next set bit, found with a few bit
/// scans whether it is 1 or 10,000 ticks away, and its level comes from the price
/// lookup. No rebalancing, no node allocation. Prices off the grid go to a small
/// fallback tree; when the side has such levels, the nearer candidate wins.
template <class Grid> struct LadderIndex {
  template <SideTag S, class Node> class Impl {
    using Value = std::pair<const Price, Node *>;
    using Alloc = FreeListAllocator<Value>;
    using Tree = std::map<Price, Node *, typename S::Compare, Alloc>;

  public:
    using Hook = typename Tree::iterator;

    explicit Impl(const BookConfig &cfg)
        : bits_{Grid::kTicks}, nodes_{cfg.maxOffGridLevelsPerSide}, tree_{typename S::Compare{}, Alloc{&nodes_}},
          offGridCap_{cfg.maxOffGridLevelsPerSide} {}
    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;

    [[nodiscard]] static constexpr auto offGrid(Price p) noexcept -> bool { return !Grid::onGrid(p); }
    [[nodiscard]] auto canInsert(Price p) const noexcept -> bool {
      return Grid::onGrid(p) || tree_.size() < offGridCap_;
    }

    auto insertNear(Node *n, Node *) -> void { record(n); }

    template <class Lookup> auto insertSearch(Node *n, Lookup &&find) -> Node * {
      record(n);
      Node *worse = nullptr;
      std::size_t t = TickBitmap::npos;
      if constexpr (std::same_as<S, Bid>) {  
        if (const std::size_t from = Grid::lastTickBelow(n->price_); from != Grid::npos)
          t = bits_.prevAtOrBelow(from);
      } else {            
        if (const std::size_t from = Grid::firstTickAbove(n->price_); from != Grid::npos)
          t = bits_.nextAtOrAbove(from);
      }
      if (t != TickBitmap::npos) {
        worse = find(Grid::price(t));
        assert(worse && "a set tick must have a live level");
      }
      if (!tree_.empty()) [[unlikely]] {
        const auto it = tree_.upper_bound(n->price_);
        if (it != tree_.end() && (!worse || S::better(it->second->price_, worse->price_)))
          worse = it->second;
      }
      return worse;
    }

    auto erase(Node *n) -> void {
      if (Grid::onGrid(n->price_)) [[likely]]
        bits_.clear(Grid::tick(n->price_));
      else
        tree_.erase(n->hook_);
    }

  private:
    auto record(Node *n) -> void {
      if (Grid::onGrid(n->price_)) [[likely]]
        bits_.set(Grid::tick(n->price_));
      else
        n->hook_ = tree_.emplace(n->price_, n).first;
    }

    TickBitmap bits_;
    NodeFreeList nodes_;
    Tree tree_;
    std::size_t offGridCap_;
  };
};

// ============================================================ one side's levels

/// The levels of one side: a pool of level nodes, a price -> level table, the list of
/// levels in price order (best first) and an optional index. Hint > 0: a new level
/// first looks at the Hint levels nearest the best price (hot in cache) for its
/// neighbour; found there, it goes into the index with no search. Satisfies SideLevels.
template <SideTag S, class Payload, class Index, std::size_t Hint> class SortedLevels {
public:
  struct Node;
  using IndexImpl = typename Index::template Impl<S, Node>;

  struct Node : Payload {
    template <class... A> explicit Node(A &&...a) noexcept : Payload(std::forward<A>(a)...) {}
    Node *prev_{};
    Node *next_{};
    [[no_unique_address]] typename IndexImpl::Hook hook_{};
  };

  using Level = Payload;
  static constexpr bool kWalk = std::same_as<Index, NoIndex>;

  explicit SortedLevels(const BookConfig &cfg)
      : pool_{cfg.maxLevelsPerSide}, map_{cfg.maxLevelsPerSide}, index_{cfg} {}
  SortedLevels(const SortedLevels &) = delete;
  SortedLevels &operator=(const SortedLevels &) = delete;

  [[nodiscard]] auto find(Price p) const noexcept -> Level * { return map_.find(p); }
  [[nodiscard]] auto best() const noexcept -> Level * { return best_; }
  [[nodiscard]] auto next(Level *l) const noexcept -> Level * {
    Node *n = static_cast<Node *>(l)->next_;
    return n == best_ ? nullptr : n;
  }
  [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }

  [[nodiscard]] auto homeSlot(Price p) const noexcept -> std::size_t { return map_.home(p); }

  template <class Stats, class... A>
  auto insert(Stats &stats, Price p, A &&...args) noexcept -> std::expected<Level *, BookError> {
    if constexpr (requires { index_.canInsert(p); })
      if (!index_.canInsert(p)) [[unlikely]]
        return std::unexpected(BookError::OffGridCapacityExhausted);
    Node *n = pool_.alloc(S::side, p, std::forward<A>(args)...);
    if (!n) [[unlikely]]
      return std::unexpected(BookError::PriceLevelCapacityExhausted);
    stats.newLevel(static_cast<std::uint32_t>(size_));
    if constexpr (requires { IndexImpl::offGrid(p); })
      stats.offGrid(IndexImpl::offGrid(p));
    ++size_;
    map_.insert(n);

    if (!best_) {
      n->prev_ = n->next_ = n;
      index_.insertNear(n, nullptr);
      best_ = n;
      return n;
    }

    if constexpr (kWalk) {
      if (S::better(p, best_->price_)) {
        linkBefore(best_, n);
        best_ = n;
        return n;
      }
      Node *cur = best_->next_;
      std::uint32_t walked = 0;
      while (cur != best_ && !S::better(p, cur->price_)) {
        cur = cur->next_;
        ++walked;
      }
      stats.walked(walked);
      stats.better(walked + 1);
      linkBefore(cur, n);
      return n;
    } else {
      Node *worse = best_;
      bool found = false;
      std::size_t steps = 0;
      for (; steps < Hint; ++steps) {
        if (S::better(p, worse->price_)) {
          found = true;
          break;
        }
        worse = worse->next_;
        if (worse == best_) {
          worse = nullptr;
          found = true;
          break;
        }
      }
      stats.hinted(found);
      stats.walked(static_cast<std::uint32_t>(steps));
      if (found)
        index_.insertNear(n, worse);
      else
        worse = index_.insertSearch(n, [this](Price q) { return map_.find(q); });
      linkBefore(worse ? worse : best_, n);
      if (S::better(p, best_->price_))
        best_ = n;
      return n;
    }
  }

  auto erase(Level *l) noexcept -> void {
    Node *n = static_cast<Node *>(l);
    if (n->next_ == n) {
      best_ = nullptr;
    } else {
      n->prev_->next_ = n->next_;
      n->next_->prev_ = n->prev_;
      if (best_ == n)
        best_ = n->next_;
    }
    map_.erase(n);
    index_.erase(n);
    --size_;
    pool_.free(n);
  }

private:
  static auto linkBefore(Node *cur, Node *n) noexcept -> void {
    n->prev_ = cur->prev_;
    n->next_ = cur;
    cur->prev_->next_ = n;
    cur->prev_ = n;
  }

  utils::MemoryPool<Node> pool_;
  LevelMap<Node> map_;
  IndexImpl index_;
  Node *best_{};
  std::size_t size_{};
};

// ============================================================ level policies
// What a book is parameterized with: `Side<S, Level>` is the levels of side S.

/// New levels walk the level list from the best price (no index).
struct Walk {
  static constexpr const char *kName = "walk";
  static constexpr std::size_t kHint = 0;
  static constexpr bool kIndexed = false;
  static constexpr bool kLadder = false;
  template <SideTag S, class Level> using Side = SortedLevels<S, Level, NoIndex, 0>;
};

/// Ordered index (std::map per side) with nodes from `Nodes`, after a hint walk of
/// `Hint` levels.
template <class Nodes = FreeListNodes, std::size_t Hint = 8> struct Tree {
  static constexpr const char *kName = "tree";
  static constexpr std::size_t kHint = Hint;
  static constexpr bool kIndexed = true;
  static constexpr bool kLadder = false;
  template <SideTag S, class Level> using Side = SortedLevels<S, Level, TreeIndex<Nodes>, Hint>;
};

/// Price ladder on `Grid`, after a hint walk of `Hint` levels.
template <class Grid = NasdaqGrid<>, std::size_t Hint = 8> struct Ladder {
  static constexpr const char *kName = "ladder";
  static constexpr std::size_t kHint = Hint;
  static constexpr bool kIndexed = true;
  static constexpr bool kLadder = true;
  template <SideTag S, class Level> using Side = SortedLevels<S, Level, LadderIndex<Grid>, Hint>;
};

} // namespace stockex::book
