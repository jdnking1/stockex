#pragma once

#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "models/basic_types.hpp"

namespace stockex::book {

using models::Price;

/// Price -> level lookup for one side: open addressing with linear probing, at most
/// half full (the table has the next power of two above 2 x capacity slots), so
/// probe sequences stay short. Deletion shifts the rest of the probe chain back, so
/// there are no tombstones. Node must have price_.
template <class Node> class LevelMap {
public:
  explicit LevelMap(std::size_t capacity)
      : slots_(std::bit_ceil(2 * (capacity ? capacity : 1)), nullptr), mask_{slots_.size() - 1},
        shift_{64 - std::countr_zero(slots_.size())} {}


  [[nodiscard]] auto home(Price p) const noexcept -> std::size_t {
    return static_cast<std::size_t>((static_cast<std::uint64_t>(p) * 0x9E3779B97F4A7C15ull) >> shift_);
  }

  [[nodiscard]] auto find(Price p) const noexcept -> Node * {
    for (std::size_t s = home(p); slots_[s]; s = (s + 1) & mask_)
      if (slots_[s]->price_ == p)
        return slots_[s];
    return nullptr;
  }

  auto insert(Node *n) noexcept -> void {
    std::size_t s = home(n->price_);
    while (slots_[s])
      s = (s + 1) & mask_;
    slots_[s] = n;
  }

  auto erase(Node *n) noexcept -> void {
    std::size_t slot = home(n->price_);
    while (slots_[slot] != n) {
      assert(slots_[slot] && "erase of a level that is not in the table");
      slot = (slot + 1) & mask_;
    }
    slots_[slot] = nullptr;
    for (std::size_t next = (slot + 1) & mask_; slots_[next]; next = (next + 1) & mask_) {
      const std::size_t natural = home(slots_[next]->price_);
      const bool shift = slot < next ? (natural <= slot || natural > next) : (natural <= slot && natural > next);
      if (shift) {
        slots_[slot] = slots_[next];
        slots_[next] = nullptr;
        slot = next;
      }
    }
  }

  [[nodiscard]] auto slots() const noexcept -> std::size_t { return slots_.size(); }

private:
  std::vector<Node *> slots_;
  std::size_t mask_;
  int shift_;
};

} // namespace stockex::book
