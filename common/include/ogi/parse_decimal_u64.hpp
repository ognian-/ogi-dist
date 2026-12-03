#pragma once

#include <ogi/string_view.hpp>

namespace ogi {

// Parse one complete, nonempty ASCII decimal representation. Leading zeros
// are accepted; signs, whitespace, embedded NULs and overflow are rejected.
// The output is assigned only on success, including the exact u64 maximum.
constexpr bool parse_decimal_u64(string_view input, uint64_t& output) noexcept {
  if (input.empty()) return false;
  uint64_t value{};
  for (size_t i = 0; i < input.size(); ++i) {
    const auto character = input[i];
    if (character < '0' || character > '9') return false;
    const auto digit = uint64_t(character - '0');
    if (value > (~uint64_t{0} - digit) / 10) return false;
    value = value * 10 + digit;
  }
  output = value;
  return true;
}

} // namespace ogi
