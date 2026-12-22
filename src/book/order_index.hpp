#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <map>
#include <unordered_map>
#include <vector>

#include "book/config.hpp"
#include "book/types.hpp"

namespace stockex::book {

// Order id -> record (queue handle and level). Ids are the caller's: an engine-wide
// sequence, so one book sees a sparse, increasing subset of it. Each policy below has
// `template <class Record> class Impl` satisfying OrderIndexImpl (concepts.hpp).

/// Open addressing with linear probing, the record stored in the slot next to its id:
/// a lookup is a hash and (almost always) one cache line. At most half full: the table
/// has the next power of two above 2 x maxOrders slots, built and touched once. Removal
/// shifts the rest of the probe chain back, so there are no tombstones and no rehash,
/// ever.
struct HashIndex {
  static constexpr const char *kName = "hash";

  template <class Record> class Impl {
    struct Slot {
      OrderId id = kNoOrder;
      Record rec{};
    };

  public:
    using Pos = Slot *;

    explicit Impl(const BookConfig &cfg)
        : slots_(std::bit_ceil(2 * std::max<std::size_t>(cfg.maxOrders, 1))), mask_{slots_.size() - 1},
          shift_{64 - std::countr_zero(slots_.size())} {}
    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;

    /// Fibonacci hashing: consecutive ids (the common case) land far apart.
    [[nodiscard]] auto home(OrderId id) const noexcept -> std::size_t {
      return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> shift_);
    }

    [[nodiscard]] auto find(OrderId id) noexcept -> Pos {
      for (std::size_t s = home(id); slots_[s].id != kNoOrder; s = (s + 1) & mask_)
        if (slots_[s].id == id)
          return &slots_[s];
      return nullptr;
    }
    [[nodiscard]] auto found(Pos p) const noexcept -> bool { return p != nullptr; }
    [[nodiscard]] auto get(Pos p) noexcept -> Record & { return p->rec; }

    [[nodiscard]] auto lookup(OrderId id) const noexcept -> const Record * {
      for (std::size_t s = home(id); slots_[s].id != kNoOrder; s = (s + 1) & mask_)
        if (slots_[s].id == id)
          return &slots_[s].rec;
      return nullptr;
    }

    auto insert(OrderId id, const Record &r) noexcept -> void {
      assert(id != kNoOrder && "kNoOrder is reserved");
      std::size_t s = home(id);
      while (slots_[s].id != kNoOrder) {
        assert(slots_[s].id != id && "id is already live");
        s = (s + 1) & mask_;
      }
      slots_[s] = {id, r};
    }

    auto erase(Pos p) noexcept -> void {
      assert(p && "erase of a position that was not found");
      std::size_t slot = static_cast<std::size_t>(p - slots_.data());
      slots_[slot].id = kNoOrder;
      for (std::size_t next = (slot + 1) & mask_; slots_[next].id != kNoOrder; next = (next + 1) & mask_) {
        const std::size_t natural = home(slots_[next].id);
        const bool shift = slot < next ? (natural <= slot || natural > next) : (natural <= slot && natural > next);
        if (shift) {
          slots_[slot] = slots_[next];
          slots_[next].id = kNoOrder;
          slot = next;
        }
      }
    }

  private:
    std::vector<Slot> slots_;
    std::size_t mask_;
    int shift_;
  };
};

/// std::unordered_map: one node per order from malloc, a bucket array that grows by
/// rehashing every element. Reserve = true sizes the buckets for maxOrders up front
/// (no rehash, still a node allocation per order); false lets it grow and rehash.
template <bool Reserve = false> struct StdUnorderedIndex {
  static constexpr const char *kName = Reserve ? "std::unordered_map, reserved" : "std::unordered_map";

  template <class Record> class Impl {
    using Map = std::unordered_map<OrderId, Record>;

  public:
    using Pos = typename Map::iterator;

    explicit Impl(const BookConfig &cfg) {
      if constexpr (Reserve)
        map_.reserve(cfg.maxOrders);
    }

    [[nodiscard]] auto find(OrderId id) -> Pos { return map_.find(id); }
    [[nodiscard]] auto found(Pos p) const noexcept -> bool { return p != map_.end(); }
    [[nodiscard]] auto get(Pos p) noexcept -> Record & { return p->second; }
    [[nodiscard]] auto lookup(OrderId id) const -> const Record * {
      const auto it = map_.find(id);
      return it == map_.end() ? nullptr : &it->second;
    }
    auto insert(OrderId id, const Record &r) -> void {
      [[maybe_unused]] const bool inserted = map_.emplace(id, r).second;
      assert(inserted && "id is already live");
    }
    auto erase(Pos p) -> void { map_.erase(p); }

  private:
    Map map_;
  };
};

/// std::map: a red-black tree, one node per order from malloc, O(log n) lookups and
/// no rehashing.
struct StdMapIndex {
  static constexpr const char *kName = "std::map";

  template <class Record> class Impl {
    using Map = std::map<OrderId, Record>;

  public:
    using Pos = typename Map::iterator;

    explicit Impl(const BookConfig &) {}

    [[nodiscard]] auto find(OrderId id) -> Pos { return map_.find(id); }
    [[nodiscard]] auto found(Pos p) const noexcept -> bool { return p != map_.end(); }
    [[nodiscard]] auto get(Pos p) noexcept -> Record & { return p->second; }
    [[nodiscard]] auto lookup(OrderId id) const -> const Record * {
      const auto it = map_.find(id);
      return it == map_.end() ? nullptr : &it->second;
    }
    auto insert(OrderId id, const Record &r) -> void {
      [[maybe_unused]] const bool inserted = map_.emplace(id, r).second;
      assert(inserted && "id is already live");
    }
    auto erase(Pos p) -> void { map_.erase(p); }

  private:
    Map map_;
  };
};

} // namespace stockex::book
