// Intentionally no include guard: validate after each real include boundary.
#ifdef INT8_MIN
static_assert(u333_macro::had_INT8_MIN,"INT8_MIN unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INT8_MIN,U333_STRING(INT8_MIN)),"INT8_MIN replacement changed");
#else
static_assert(!u333_macro::had_INT8_MIN,"INT8_MIN unexpectedly undefined");
#endif
#ifdef INT8_MAX
static_assert(u333_macro::had_INT8_MAX,"INT8_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INT8_MAX,U333_STRING(INT8_MAX)),"INT8_MAX replacement changed");
#else
static_assert(!u333_macro::had_INT8_MAX,"INT8_MAX unexpectedly undefined");
#endif
#ifdef UINT8_MAX
static_assert(u333_macro::had_UINT8_MAX,"UINT8_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_UINT8_MAX,U333_STRING(UINT8_MAX)),"UINT8_MAX replacement changed");
#else
static_assert(!u333_macro::had_UINT8_MAX,"UINT8_MAX unexpectedly undefined");
#endif
#ifdef INT16_MIN
static_assert(u333_macro::had_INT16_MIN,"INT16_MIN unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INT16_MIN,U333_STRING(INT16_MIN)),"INT16_MIN replacement changed");
#else
static_assert(!u333_macro::had_INT16_MIN,"INT16_MIN unexpectedly undefined");
#endif
#ifdef INT16_MAX
static_assert(u333_macro::had_INT16_MAX,"INT16_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INT16_MAX,U333_STRING(INT16_MAX)),"INT16_MAX replacement changed");
#else
static_assert(!u333_macro::had_INT16_MAX,"INT16_MAX unexpectedly undefined");
#endif
#ifdef UINT16_MAX
static_assert(u333_macro::had_UINT16_MAX,"UINT16_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_UINT16_MAX,U333_STRING(UINT16_MAX)),"UINT16_MAX replacement changed");
#else
static_assert(!u333_macro::had_UINT16_MAX,"UINT16_MAX unexpectedly undefined");
#endif
#ifdef INT32_MIN
static_assert(u333_macro::had_INT32_MIN,"INT32_MIN unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INT32_MIN,U333_STRING(INT32_MIN)),"INT32_MIN replacement changed");
#else
static_assert(!u333_macro::had_INT32_MIN,"INT32_MIN unexpectedly undefined");
#endif
#ifdef INT32_MAX
static_assert(u333_macro::had_INT32_MAX,"INT32_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INT32_MAX,U333_STRING(INT32_MAX)),"INT32_MAX replacement changed");
#else
static_assert(!u333_macro::had_INT32_MAX,"INT32_MAX unexpectedly undefined");
#endif
#ifdef UINT32_MAX
static_assert(u333_macro::had_UINT32_MAX,"UINT32_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_UINT32_MAX,U333_STRING(UINT32_MAX)),"UINT32_MAX replacement changed");
#else
static_assert(!u333_macro::had_UINT32_MAX,"UINT32_MAX unexpectedly undefined");
#endif
#ifdef INT64_MIN
static_assert(u333_macro::had_INT64_MIN,"INT64_MIN unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INT64_MIN,U333_STRING(INT64_MIN)),"INT64_MIN replacement changed");
#else
static_assert(!u333_macro::had_INT64_MIN,"INT64_MIN unexpectedly undefined");
#endif
#ifdef INT64_MAX
static_assert(u333_macro::had_INT64_MAX,"INT64_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INT64_MAX,U333_STRING(INT64_MAX)),"INT64_MAX replacement changed");
#else
static_assert(!u333_macro::had_INT64_MAX,"INT64_MAX unexpectedly undefined");
#endif
#ifdef UINT64_MAX
static_assert(u333_macro::had_UINT64_MAX,"UINT64_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_UINT64_MAX,U333_STRING(UINT64_MAX)),"UINT64_MAX replacement changed");
#else
static_assert(!u333_macro::had_UINT64_MAX,"UINT64_MAX unexpectedly undefined");
#endif
#ifdef INTPTR_MIN
static_assert(u333_macro::had_INTPTR_MIN,"INTPTR_MIN unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INTPTR_MIN,U333_STRING(INTPTR_MIN)),"INTPTR_MIN replacement changed");
#else
static_assert(!u333_macro::had_INTPTR_MIN,"INTPTR_MIN unexpectedly undefined");
#endif
#ifdef INTPTR_MAX
static_assert(u333_macro::had_INTPTR_MAX,"INTPTR_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INTPTR_MAX,U333_STRING(INTPTR_MAX)),"INTPTR_MAX replacement changed");
#else
static_assert(!u333_macro::had_INTPTR_MAX,"INTPTR_MAX unexpectedly undefined");
#endif
#ifdef UINTPTR_MAX
static_assert(u333_macro::had_UINTPTR_MAX,"UINTPTR_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_UINTPTR_MAX,U333_STRING(UINTPTR_MAX)),"UINTPTR_MAX replacement changed");
#else
static_assert(!u333_macro::had_UINTPTR_MAX,"UINTPTR_MAX unexpectedly undefined");
#endif
#ifdef INTMAX_MIN
static_assert(u333_macro::had_INTMAX_MIN,"INTMAX_MIN unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INTMAX_MIN,U333_STRING(INTMAX_MIN)),"INTMAX_MIN replacement changed");
#else
static_assert(!u333_macro::had_INTMAX_MIN,"INTMAX_MIN unexpectedly undefined");
#endif
#ifdef INTMAX_MAX
static_assert(u333_macro::had_INTMAX_MAX,"INTMAX_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_INTMAX_MAX,U333_STRING(INTMAX_MAX)),"INTMAX_MAX replacement changed");
#else
static_assert(!u333_macro::had_INTMAX_MAX,"INTMAX_MAX unexpectedly undefined");
#endif
#ifdef UINTMAX_MAX
static_assert(u333_macro::had_UINTMAX_MAX,"UINTMAX_MAX unexpectedly defined");
static_assert(u333_macro::equal(u333_macro::text_UINTMAX_MAX,U333_STRING(UINTMAX_MAX)),"UINTMAX_MAX replacement changed");
#else
static_assert(!u333_macro::had_UINTMAX_MAX,"UINTMAX_MAX unexpectedly undefined");
#endif
