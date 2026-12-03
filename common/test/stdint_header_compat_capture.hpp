#pragma once

// Capture libc macros as C++ values before the remaining include sequence.
#if !defined(INT8_MIN) || \
    !defined(INT8_MAX) || \
    !defined(UINT8_MAX) || \
    !defined(INT16_MIN) || \
    !defined(INT16_MAX) || \
    !defined(UINT16_MAX) || \
    !defined(INT32_MIN) || \
    !defined(INT32_MAX) || \
    !defined(UINT32_MAX) || \
    !defined(INT64_MIN) || \
    !defined(INT64_MAX) || \
    !defined(UINT64_MAX) || \
    !defined(INTPTR_MIN) || \
    !defined(INTPTR_MAX) || \
    !defined(UINTPTR_MAX) || \
    !defined(INTMAX_MIN) || \
    !defined(INTMAX_MAX) || \
    !defined(UINTMAX_MAX)
#error "the composition fixture needs all eighteen libc limit macros"
#endif

namespace stdint_header_compat_test {
inline constexpr auto saved_INT8_MIN = INT8_MIN;
inline constexpr auto saved_INT8_MAX = INT8_MAX;
inline constexpr auto saved_UINT8_MAX = UINT8_MAX;
inline constexpr auto saved_INT16_MIN = INT16_MIN;
inline constexpr auto saved_INT16_MAX = INT16_MAX;
inline constexpr auto saved_UINT16_MAX = UINT16_MAX;
inline constexpr auto saved_INT32_MIN = INT32_MIN;
inline constexpr auto saved_INT32_MAX = INT32_MAX;
inline constexpr auto saved_UINT32_MAX = UINT32_MAX;
inline constexpr auto saved_INT64_MIN = INT64_MIN;
inline constexpr auto saved_INT64_MAX = INT64_MAX;
inline constexpr auto saved_UINT64_MAX = UINT64_MAX;
inline constexpr auto saved_INTPTR_MIN = INTPTR_MIN;
inline constexpr auto saved_INTPTR_MAX = INTPTR_MAX;
inline constexpr auto saved_UINTPTR_MAX = UINTPTR_MAX;
inline constexpr auto saved_INTMAX_MIN = INTMAX_MIN;
inline constexpr auto saved_INTMAX_MAX = INTMAX_MAX;
inline constexpr auto saved_UINTMAX_MAX = UINTMAX_MAX;
} // namespace stdint_header_compat_test
