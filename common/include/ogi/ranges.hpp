#pragma once

#include <ogi/interval.hpp>  // ogi::Range, ogi::Iterator concepts

namespace ogi {

// ── default_sentinel ────────────────────────────────────────────────

struct default_sentinel_t {};
inline constexpr default_sentinel_t default_sentinel{};

// ── range algorithms ────────────────────────────────────────────────
//
// FRICTION.md item #15: a small set of algorithms operating on the
// existing ogi::Range concept (interval.hpp).  Replaces the
// hand-rolled iterator loops in clients of Range.  No views or
// adaptors — just the named algorithms.
//
// Each algorithm walks the half-open range [r.begin(), r.end()) once.
// `find` and `find_if` return an iterator equal to `r.end()` if no
// match was found, matching the std:: convention.  `copy` and
// `transform` return the past-the-end output iterator after writing.
//
// All take ranges by forwarding reference so both lvalue and rvalue
// (e.g. ad-hoc constructed) ranges work without ceremony.  The
// Range concept (interval.hpp) only requires `i == s -> bool`, so
// the loop condition is written `!(it == last)`, never `it != last`.

// Compare until the first unequal value or either range ends. No sizing,
// subtraction or contiguous storage is required; both ranges must end for
// equality. Inputs and their element equality stay valid for this call.
template <Range L, Range R>
constexpr bool equal(L&& left, R&& right) noexcept {
  auto left_it = left.begin();
  auto left_last = left.end();
  auto right_it = right.begin();
  auto right_last = right.end();
  while (!(left_it == left_last) && !(right_it == right_last)) {
    if (!(*left_it == *right_it)) return false;
    ++left_it;
    ++right_it;
  }
  return left_it == left_last && right_it == right_last;
}

template <Range R, typename T>
constexpr auto find(R&& r, T const& value) noexcept {
  auto it   = r.begin();
  auto last = r.end();
  for (; !(it == last); ++it) {
    if (*it == value) return it;
  }
  return it;
}

template <Range R, typename Pred>
constexpr auto find_if(R&& r, Pred pred) noexcept {
  auto it   = r.begin();
  auto last = r.end();
  for (; !(it == last); ++it) {
    if (pred(*it)) return it;
  }
  return it;
}

template <Range R, typename Pred>
constexpr bool any_of(R&& r, Pred pred) noexcept {
  auto last = r.end();
  for (auto it = r.begin(); !(it == last); ++it) {
    if (pred(*it)) return true;
  }
  return false;
}

template <Range R, typename Pred>
constexpr size_t count_if(R&& r, Pred pred) noexcept {
  size_t n    = 0;
  auto   last = r.end();
  for (auto it = r.begin(); !(it == last); ++it) {
    if (pred(*it)) ++n;
  }
  return n;
}

template <Range R, typename Fn>
constexpr void for_each(R&& r, Fn fn) noexcept {
  auto last = r.end();
  for (auto it = r.begin(); !(it == last); ++it) {
    fn(*it);
  }
}

template <Range R, typename Out>
constexpr Out copy(R&& r, Out out) noexcept {
  auto last = r.end();
  for (auto it = r.begin(); !(it == last); ++it, ++out) {
    *out = *it;
  }
  return out;
}

template <Range R, typename Out, typename Fn>
constexpr Out transform(R&& r, Out out, Fn fn) noexcept {
  auto last = r.end();
  for (auto it = r.begin(); !(it == last); ++it, ++out) {
    *out = fn(*it);
  }
  return out;
}

}  // namespace ogi
