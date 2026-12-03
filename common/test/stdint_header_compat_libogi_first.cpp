#include <ogi/type_traits.hpp>
#include <ogi/type_traits.hpp>

// Qualified legacy constants are checked while the identical C macros are absent.
static_assert(ogi::INT8_MIN == -128 && ogi::is_same_v<decltype(ogi::INT8_MIN), const ogi::int8_t> && &ogi::INT8_MIN == &ogi::magic::INT8_MIN);
static_assert(ogi::INT8_MAX == 127 && ogi::is_same_v<decltype(ogi::INT8_MAX), const ogi::int8_t> && &ogi::INT8_MAX == &ogi::magic::INT8_MAX);
static_assert(ogi::UINT8_MAX == 255 && ogi::is_same_v<decltype(ogi::UINT8_MAX), const ogi::uint8_t> && &ogi::UINT8_MAX == &ogi::magic::UINT8_MAX);
static_assert(ogi::INT16_MIN == -32768 && ogi::is_same_v<decltype(ogi::INT16_MIN), const ogi::int16_t> && &ogi::INT16_MIN == &ogi::magic::INT16_MIN);
static_assert(ogi::INT16_MAX == 32767 && ogi::is_same_v<decltype(ogi::INT16_MAX), const ogi::int16_t> && &ogi::INT16_MAX == &ogi::magic::INT16_MAX);
static_assert(ogi::UINT16_MAX == 65535 && ogi::is_same_v<decltype(ogi::UINT16_MAX), const ogi::uint16_t> && &ogi::UINT16_MAX == &ogi::magic::UINT16_MAX);
static_assert(ogi::INT32_MIN == (-2147483647 - 1) && ogi::is_same_v<decltype(ogi::INT32_MIN), const ogi::int32_t> && &ogi::INT32_MIN == &ogi::magic::INT32_MIN);
static_assert(ogi::INT32_MAX == 2147483647 && ogi::is_same_v<decltype(ogi::INT32_MAX), const ogi::int32_t> && &ogi::INT32_MAX == &ogi::magic::INT32_MAX);
static_assert(ogi::UINT32_MAX == 4294967295ULL && ogi::is_same_v<decltype(ogi::UINT32_MAX), const ogi::uint32_t> && &ogi::UINT32_MAX == &ogi::magic::UINT32_MAX);
static_assert(ogi::INT64_MIN == (-9223372036854775807LL - 1) && ogi::is_same_v<decltype(ogi::INT64_MIN), const ogi::int64_t> && &ogi::INT64_MIN == &ogi::magic::INT64_MIN);
static_assert(ogi::INT64_MAX == 9223372036854775807LL && ogi::is_same_v<decltype(ogi::INT64_MAX), const ogi::int64_t> && &ogi::INT64_MAX == &ogi::magic::INT64_MAX);
static_assert(ogi::UINT64_MAX == 18446744073709551615ULL && ogi::is_same_v<decltype(ogi::UINT64_MAX), const ogi::uint64_t> && &ogi::UINT64_MAX == &ogi::magic::UINT64_MAX);
static_assert(ogi::INTPTR_MIN == (-__INTPTR_MAX__ - 1) && ogi::is_same_v<decltype(ogi::INTPTR_MIN), const ogi::intptr_t> && &ogi::INTPTR_MIN == &ogi::magic::INTPTR_MIN);
static_assert(ogi::INTPTR_MAX == __INTPTR_MAX__ && ogi::is_same_v<decltype(ogi::INTPTR_MAX), const ogi::intptr_t> && &ogi::INTPTR_MAX == &ogi::magic::INTPTR_MAX);
static_assert(ogi::UINTPTR_MAX == __UINTPTR_MAX__ && ogi::is_same_v<decltype(ogi::UINTPTR_MAX), const ogi::uintptr_t> && &ogi::UINTPTR_MAX == &ogi::magic::UINTPTR_MAX);
static_assert(ogi::INTMAX_MIN == (-__INTMAX_MAX__ - 1) && ogi::is_same_v<decltype(ogi::INTMAX_MIN), const ogi::intmax_t> && &ogi::INTMAX_MIN == &ogi::magic::INTMAX_MIN);
static_assert(ogi::INTMAX_MAX == __INTMAX_MAX__ && ogi::is_same_v<decltype(ogi::INTMAX_MAX), const ogi::intmax_t> && &ogi::INTMAX_MAX == &ogi::magic::INTMAX_MAX);
static_assert(ogi::UINTMAX_MAX == __UINTMAX_MAX__ && ogi::is_same_v<decltype(ogi::UINTMAX_MAX), const ogi::uintmax_t> && &ogi::UINTMAX_MAX == &ogi::magic::UINTMAX_MAX);

#include <stdint.h>
#include "stdint_header_compat_capture.hpp"
#include "stdint_header_compat_leaves.hpp"
#include <ogi/type_traits.hpp>
#include "stdint_header_compat_macro_checks.hpp"

bool stdint_header_compat_libogi_first() noexcept {
  return stdint_header_compat_test::runtime_leaves();
}
