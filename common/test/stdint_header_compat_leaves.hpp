#pragma once

#include <ogi/load_le_u64.hpp>
#include <ogi/parse_decimal_u64.hpp>
#include <ogi/load_le_u64.hpp>
#include <ogi/parse_decimal_u64.hpp>

namespace stdint_header_compat_test {
static_assert(sizeof(ogi::int8_t) * __CHAR_BIT__ == 8 && sizeof(ogi::uint8_t) * __CHAR_BIT__ == 8);
static_assert(ogi::int8_t(-1) < 0 && ogi::uint8_t(-1) > 0);
static_assert(sizeof(ogi::int16_t) * __CHAR_BIT__ == 16 && sizeof(ogi::uint16_t) * __CHAR_BIT__ == 16);
static_assert(ogi::int16_t(-1) < 0 && ogi::uint16_t(-1) > 0);
static_assert(sizeof(ogi::int32_t) * __CHAR_BIT__ == 32 && sizeof(ogi::uint32_t) * __CHAR_BIT__ == 32);
static_assert(ogi::int32_t(-1) < 0 && ogi::uint32_t(-1) > 0);
static_assert(sizeof(ogi::int64_t) * __CHAR_BIT__ == 64 && sizeof(ogi::uint64_t) * __CHAR_BIT__ == 64);
static_assert(ogi::int64_t(-1) < 0 && ogi::uint64_t(-1) > 0);
static_assert(ogi::is_same_v<ogi::int8_t, ogi::magic::int8_t>);
static_assert(ogi::is_same_v<ogi::int16_t, ogi::magic::int16_t>);
static_assert(ogi::is_same_v<ogi::int32_t, ogi::magic::int32_t>);
static_assert(ogi::is_same_v<ogi::int64_t, ogi::magic::int64_t>);
static_assert(ogi::is_same_v<ogi::uint8_t, ogi::magic::uint8_t>);
static_assert(ogi::is_same_v<ogi::uint16_t, ogi::magic::uint16_t>);
static_assert(ogi::is_same_v<ogi::uint32_t, ogi::magic::uint32_t>);
static_assert(ogi::is_same_v<ogi::uint64_t, ogi::magic::uint64_t>);
static_assert(ogi::is_same_v<ogi::intptr_t, ogi::magic::intptr_t>);
static_assert(ogi::is_same_v<ogi::uintptr_t, ogi::magic::uintptr_t>);
static_assert(ogi::is_same_v<ogi::intmax_t, ogi::magic::intmax_t>);
static_assert(ogi::is_same_v<ogi::uintmax_t, ogi::magic::uintmax_t>);
static_assert(sizeof(ogi::intptr_t) == sizeof(void*) && sizeof(ogi::uintptr_t) == sizeof(void*));
static_assert(ogi::intptr_t(-1) < 0 && ogi::uintptr_t(-1) > 0);
static_assert(sizeof(ogi::intmax_t) >= sizeof(ogi::int64_t) && sizeof(ogi::uintmax_t) >= sizeof(ogi::uint64_t));
static_assert(ogi::intmax_t(-1) < 0 && ogi::uintmax_t(-1) > 0);
using reader = ogi::uint64_t (*)(ogi::uint8_t const*) noexcept;
using parser = bool (*)(ogi::string_view, ogi::uint64_t&) noexcept;
static_assert(ogi::is_same_v<decltype(&ogi::load_le_u64), reader>);
static_assert(ogi::is_same_v<decltype(&ogi::parse_decimal_u64), parser>);
constexpr ogi::uint8_t ordered[8]{1,2,3,4,5,6,7,8};
constexpr ogi::uint8_t high[8]{0,0,0,0,0,0,0,0x80};
static_assert(ogi::load_le_u64(ordered) == 0x0807060504030201ULL);
static_assert(ogi::load_le_u64(high) == 0x8000000000000000ULL);
static_assert(noexcept(ogi::load_le_u64(ordered)));
constexpr bool decimal_literals() noexcept {
  ogi::uint64_t value = 79;
  static_assert(noexcept(ogi::parse_decimal_u64("0", value)));
  if (!ogi::parse_decimal_u64("18446744073709551615", value) || value != 18446744073709551615ULL) return false;
  value = 91;
  return !ogi::parse_decimal_u64("18446744073709551616", value) && value == 91;
}
static_assert(decimal_literals());

inline bool runtime_leaves() noexcept {
  reader volatile load = &ogi::load_le_u64;
  parser volatile parse = &ogi::parse_decimal_u64;
  ogi::uint8_t exact[8]{1,2,3,4,5,6,7,8};
  ogi::uint8_t high_bit[8]{0,0,0,0,0,0,0,0x80};
  if (load(exact) != 0x0807060504030201ULL || load(high_bit) != 0x8000000000000000ULL) return false;
  struct guarded { ogi::uint64_t before, value, after; } out{31, 79, 97};
  if (!parse("18446744073709551615", out.value) || out.value != 18446744073709551615ULL) return false;
  out.value = 0x123456789abcdef0ULL;
  if (parse("18446744073709551616", out.value) || out.value != 0x123456789abcdef0ULL) return false;
  if (parse("18446744073709551615x", out.value) || out.value != 0x123456789abcdef0ULL) return false;
  return out.before == 31 && out.after == 97;
}
} // namespace stdint_header_compat_test
