#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// ── any_result ───────────────────────────────────────────────────
//
// Result of first-wins combinators: the winner's index and, for
// non-void homogeneous races, the winner's value.  Supports structured
// bindings as an aggregate.

template <class T>
struct any_result {
  size_t index;
  T value;
};

template <>
struct any_result<void> {
  size_t index;
};

}  // namespace ogi
