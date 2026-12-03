// Deliberately partial preexisting macro state; no manual undef/restoration and
// no libc stdint is included in this TU. Other legacy declarations must survive.
#define INT8_MIN (-37)
#define UINT16_MAX 60001U
#define INT64_MAX 7000000001LL
#define UINTPTR_MAX 101U
#define INTMAX_MIN (-401LL)
#define UINT64_MAX 23ULL

namespace partial_shadow {
inline constexpr auto saved_INT8_MIN = INT8_MIN;
inline constexpr auto saved_UINT16_MAX = UINT16_MAX;
inline constexpr auto saved_INT64_MAX = INT64_MAX;
inline constexpr auto saved_UINTPTR_MAX = UINTPTR_MAX;
inline constexpr auto saved_INTMAX_MIN = INTMAX_MIN;
inline constexpr auto saved_UINT64_MAX = UINT64_MAX;
}
#include <ogi/type_traits.hpp>
#include <ogi/magic/cstdint.hpp>
#include "stdint_header_compat_leaves.hpp"

#if !defined(INT8_MIN) || \
    !defined(UINT16_MAX) || \
    !defined(INT64_MAX) || \
    !defined(UINTPTR_MAX) || \
    !defined(INTMAX_MIN) || \
    !defined(UINT64_MAX)
#error "a preexisting partial limit macro was removed"
#endif
static_assert(INT8_MIN == partial_shadow::saved_INT8_MIN);
static_assert(UINT16_MAX == partial_shadow::saved_UINT16_MAX);
static_assert(INT64_MAX == partial_shadow::saved_INT64_MAX);
static_assert(UINTPTR_MAX == partial_shadow::saved_UINTPTR_MAX);
static_assert(INTMAX_MIN == partial_shadow::saved_INTMAX_MIN);
static_assert(UINT64_MAX == partial_shadow::saved_UINT64_MAX);

// Guards are independent; the twelve unshadowed legacy objects remain usable.
static_assert(ogi::INT8_MAX == 127 && ogi::is_same_v<decltype(ogi::INT8_MAX), const ogi::int8_t> && &ogi::INT8_MAX == &ogi::magic::INT8_MAX);
static_assert(ogi::UINT8_MAX == 255 && ogi::is_same_v<decltype(ogi::UINT8_MAX), const ogi::uint8_t> && &ogi::UINT8_MAX == &ogi::magic::UINT8_MAX);
static_assert(ogi::INT16_MIN == -32768 && ogi::is_same_v<decltype(ogi::INT16_MIN), const ogi::int16_t> && &ogi::INT16_MIN == &ogi::magic::INT16_MIN);
static_assert(ogi::INT16_MAX == 32767 && ogi::is_same_v<decltype(ogi::INT16_MAX), const ogi::int16_t> && &ogi::INT16_MAX == &ogi::magic::INT16_MAX);
static_assert(ogi::INT32_MIN == (-2147483647 - 1) && ogi::is_same_v<decltype(ogi::INT32_MIN), const ogi::int32_t> && &ogi::INT32_MIN == &ogi::magic::INT32_MIN);
static_assert(ogi::INT32_MAX == 2147483647 && ogi::is_same_v<decltype(ogi::INT32_MAX), const ogi::int32_t> && &ogi::INT32_MAX == &ogi::magic::INT32_MAX);
static_assert(ogi::UINT32_MAX == 4294967295ULL && ogi::is_same_v<decltype(ogi::UINT32_MAX), const ogi::uint32_t> && &ogi::UINT32_MAX == &ogi::magic::UINT32_MAX);
static_assert(ogi::INT64_MIN == (-9223372036854775807LL - 1) && ogi::is_same_v<decltype(ogi::INT64_MIN), const ogi::int64_t> && &ogi::INT64_MIN == &ogi::magic::INT64_MIN);
static_assert(ogi::INTPTR_MIN == (-__INTPTR_MAX__ - 1) && ogi::is_same_v<decltype(ogi::INTPTR_MIN), const ogi::intptr_t> && &ogi::INTPTR_MIN == &ogi::magic::INTPTR_MIN);
static_assert(ogi::INTPTR_MAX == __INTPTR_MAX__ && ogi::is_same_v<decltype(ogi::INTPTR_MAX), const ogi::intptr_t> && &ogi::INTPTR_MAX == &ogi::magic::INTPTR_MAX);
static_assert(ogi::INTMAX_MAX == __INTMAX_MAX__ && ogi::is_same_v<decltype(ogi::INTMAX_MAX), const ogi::intmax_t> && &ogi::INTMAX_MAX == &ogi::magic::INTMAX_MAX);
static_assert(ogi::UINTMAX_MAX == __UINTMAX_MAX__ && ogi::is_same_v<decltype(ogi::UINTMAX_MAX), const ogi::uintmax_t> && &ogi::UINTMAX_MAX == &ogi::magic::UINTMAX_MAX);

bool stdint_header_compat_partial() noexcept {
  return stdint_header_compat_test::runtime_leaves();
}
