#pragma once

#include <cassert>
#include <cstddef>
#include <vector>

#include "book/types.hpp"

namespace stockex::engine {

/// Order id -> the reference its book gave out, for one book whose ids come from its
/// own counter: a plain array, four bytes per id, so recent orders share cache lines.
/// References of orders that are gone stay in it; the book refuses them.
class RefTable {
public:
  /// Takes ids below `ids`: the most orders the book can receive in a session.
  explicit RefTable(std::size_t ids) : refs_(ids, book::kNoRef) {}

  auto set(book::OrderId id, book::OrderRef ref) noexcept -> void {
    assert(id < refs_.size());
    refs_[id] = ref;
  }

  [[nodiscard]] auto get(book::OrderId id) const noexcept -> book::OrderRef {
    return id < refs_.size() ? refs_[id] : book::kNoRef;
  }

private:
  std::vector<book::OrderRef> refs_;
};

} // namespace stockex::engine
