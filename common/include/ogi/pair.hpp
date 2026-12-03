#pragma once

#include <compare>

namespace ogi {

template <class First, class Second>
struct pair {
  First first;
  Second second;

  constexpr bool operator==(const pair&) const = default;
  constexpr auto operator<=>(const pair&) const = default;
};

template <class F, class S>
pair(F, S) -> pair<F, S>;

}  // namespace ogi
