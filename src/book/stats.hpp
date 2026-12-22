#pragma once

#include <cstdint>

#include "book/types.hpp"

namespace stockex::book {

/// The book reports what an add did to the level structure through a Stats type.
/// NoStats is the default: every call is empty and inlines away, so a book without
/// stats carries no bookkeeping at all.
struct NoStats {
  static constexpr bool kEnabled = false;
  auto beginAdd() noexcept -> void {}
  auto newLevel(std::uint32_t /*levelsOnSideBefore*/) noexcept -> void {}
  auto walked(std::uint32_t /*levels*/) noexcept -> void {}
  auto better(std::uint32_t /*levels*/) noexcept -> void {}
  auto hinted(bool) noexcept -> void {}
  auto offGrid(bool) noexcept -> void {}
};

/// Records what the last addOrder did to the level structure (a diagnostic book:
/// the bookkeeping costs a little on every add).
struct LevelStats {
  static constexpr bool kEnabled = true;
  AddLevelStats last{};

  auto beginAdd() noexcept -> void { last = {}; }
  auto newLevel(std::uint32_t levelsOnSideBefore) noexcept -> void {
    last.newLevel = true;
    last.sideLevels = levelsOnSideBefore;
  }

  auto walked(std::uint32_t levels) noexcept -> void { last.walked = levels; }
  auto better(std::uint32_t levels) noexcept -> void { last.better = levels; }
  auto hinted(bool h) noexcept -> void { last.hinted = h; }
  auto offGrid(bool o) noexcept -> void { last.offGrid = o; }
};

} // namespace stockex::book
