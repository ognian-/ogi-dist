#ifndef OGI_MAGIC_BIT_HPP
#define OGI_MAGIC_BIT_HPP

#include <ogi/magic/cstdint.hpp>

namespace ogi::magic {

// countl_zero — count leading zeros

constexpr int countl_zero(unsigned x) noexcept {
  return x == 0 ? static_cast<int>(sizeof(unsigned) * __CHAR_BIT__)
                : __builtin_clz(x);
}

constexpr int countl_zero(unsigned long long x) noexcept {
  return x == 0 ? static_cast<int>(sizeof(unsigned long long) * __CHAR_BIT__)
                : __builtin_clzll(x);
}

// countr_zero — count trailing zeros

constexpr int countr_zero(unsigned x) noexcept {
  return x == 0 ? static_cast<int>(sizeof(unsigned) * __CHAR_BIT__)
                : __builtin_ctz(x);
}

constexpr int countr_zero(unsigned long long x) noexcept {
  return x == 0 ? static_cast<int>(sizeof(unsigned long long) * __CHAR_BIT__)
                : __builtin_ctzll(x);
}

// popcount — count set bits

constexpr int popcount(unsigned x) noexcept { return __builtin_popcount(x); }

constexpr int popcount(unsigned long long x) noexcept {
  return __builtin_popcountll(x);
}

// parity — 1 if odd number of set bits

constexpr int parity(unsigned x) noexcept { return __builtin_parity(x); }

constexpr int parity(unsigned long long x) noexcept {
  return __builtin_parityll(x);
}

// find_first_set — 1-indexed position of lowest set bit, 0 if none

constexpr int find_first_set(int x) noexcept { return __builtin_ffs(x); }

constexpr int find_first_set(long long x) noexcept {
  return __builtin_ffsll(x);
}

// bswap — byte swap

constexpr uint16_t bswap(uint16_t x) noexcept { return __builtin_bswap16(x); }

constexpr uint32_t bswap(uint32_t x) noexcept { return __builtin_bswap32(x); }

constexpr uint64_t bswap(uint64_t x) noexcept { return __builtin_bswap64(x); }

// bit_width — minimum bits needed to represent a value

constexpr int bit_width(unsigned x) noexcept {
  return x == 0 ? 0
                : static_cast<int>(sizeof(unsigned) * __CHAR_BIT__) -
                      countl_zero(x);
}

constexpr int bit_width(unsigned long long x) noexcept {
  return x == 0 ? 0
                : static_cast<int>(sizeof(unsigned long long) * __CHAR_BIT__) -
                      countl_zero(x);
}

// bit_cast — reinterpret object representation

template <class To, class From>
  requires(sizeof(To) == sizeof(From) && __is_trivially_copyable(To) &&
           __is_trivially_copyable(From))
constexpr To bit_cast(const From& from) noexcept {
  return __builtin_bit_cast(To, from);
}

}  // namespace ogi::magic

#endif  // OGI_MAGIC_BIT_HPP
