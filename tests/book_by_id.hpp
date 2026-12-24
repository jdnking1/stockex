#pragma once

#include <expected>
#include <optional>
#include <unordered_map>

#include "book/types.hpp"

namespace stockex::book {

/// A book driven by order id, as its caller would: keeps the reference of every order
/// ever added, and never forgets one, so late cancels reach the book with a stale one.
template <class Book> struct ById : Book {
  using Base = Book;
  using Book::Book;

  auto addOrder(OrderId id, Side side, Price price, Quantity qty) -> std::expected<OrderRef, BookError> {
    auto r = Book::addOrder(id, side, price, qty);
    if (r)
      refs[id] = *r;
    return r;
  }
  auto removeOrder(OrderId id) { return Book::removeOrder(refOf(id), id); }
  auto reduceOrder(OrderId id, Quantity by) { return Book::reduceOrder(refOf(id), id, by); }
  [[nodiscard]] auto lookupOrder(OrderId id) const { return Book::lookupOrder(refOf(id), id); }

  [[nodiscard]] auto refOf(OrderId id) const -> OrderRef {
    const auto it = refs.find(id);
    return it == refs.end() ? kNoRef : it->second;
  }

  std::unordered_map<OrderId, OrderRef> refs;
};

} // namespace stockex::book
