#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// Load exactly eight readable bytes in little-endian order. The caller owns
// extent validation; the bytes need no alignment. This never advances a
// cursor or mutates input, and performs no allocation or domain validation.
constexpr uint64_t load_le_u64(uint8_t const* bytes) noexcept {
  uint64_t value{};
  for (unsigned i = 0; i < 8; ++i)
    value |= uint64_t(bytes[i]) << (8 * i);
  return value;
}

} // namespace ogi
