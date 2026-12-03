#pragma once

#include <compare>

#include <ogi/concepts.hpp>

namespace ogi {

// ── three-way comparison ────────────────────────────────────────────

template <class T>
concept ThreeWayComparable = requires(const T& a, const T& b) {
  { a <=> b };
};

// ── classical comparison ────────────────────────────────────────────
//
// Synthesized from <=> when available; also satisfied by types that
// only define the relational operators manually.

template <class T>
concept EqualityComparable = requires(const T& a, const T& b) {
  { a == b } -> SameAs<bool>;
  { a != b } -> SameAs<bool>;
};

template <class T>
concept TotallyOrdered =
    EqualityComparable<T> && requires(const T& a, const T& b) {
      { a < b } -> SameAs<bool>;
    };

}  // namespace ogi
