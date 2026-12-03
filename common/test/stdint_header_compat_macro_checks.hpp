// Deliberately no include guard: each inclusion checks the current macro state.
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
#error "a Libogi include removed a libc fixed-width limit macro"
#endif

static_assert(INT8_MIN == stdint_header_compat_test::saved_INT8_MIN);
static_assert(INT8_MAX == stdint_header_compat_test::saved_INT8_MAX);
static_assert(UINT8_MAX == stdint_header_compat_test::saved_UINT8_MAX);
static_assert(INT16_MIN == stdint_header_compat_test::saved_INT16_MIN);
static_assert(INT16_MAX == stdint_header_compat_test::saved_INT16_MAX);
static_assert(UINT16_MAX == stdint_header_compat_test::saved_UINT16_MAX);
static_assert(INT32_MIN == stdint_header_compat_test::saved_INT32_MIN);
static_assert(INT32_MAX == stdint_header_compat_test::saved_INT32_MAX);
static_assert(UINT32_MAX == stdint_header_compat_test::saved_UINT32_MAX);
static_assert(INT64_MIN == stdint_header_compat_test::saved_INT64_MIN);
static_assert(INT64_MAX == stdint_header_compat_test::saved_INT64_MAX);
static_assert(UINT64_MAX == stdint_header_compat_test::saved_UINT64_MAX);
static_assert(INTPTR_MIN == stdint_header_compat_test::saved_INTPTR_MIN);
static_assert(INTPTR_MAX == stdint_header_compat_test::saved_INTPTR_MAX);
static_assert(UINTPTR_MAX == stdint_header_compat_test::saved_UINTPTR_MAX);
static_assert(INTMAX_MIN == stdint_header_compat_test::saved_INTMAX_MIN);
static_assert(INTMAX_MAX == stdint_header_compat_test::saved_INTMAX_MAX);
static_assert(UINTMAX_MAX == stdint_header_compat_test::saved_UINTMAX_MAX);
