#pragma once

#include <ogi/type_traits.hpp>
#include <string_view>

namespace ogi {

template <size_t N>
struct fixed_string {
  char data[N]{};

  consteval fixed_string(const char (&str)[N]) noexcept {
    for (size_t i{0}; i < N; ++i) data[i] = str[i];
  }

  consteval size_t size() const noexcept { return N - 1; }

  consteval operator std::string_view() const noexcept { return {data, N - 1}; }

  template <size_t M>
  consteval bool operator==(const fixed_string<M>& other) const noexcept {
    if constexpr (N != M)
      return false;
    else {
      for (size_t i{0}; i < N; ++i) {
        if (data[i] != other.data[i]) return false;
      }
      return true;
    }
  }
};

}  // namespace ogi
