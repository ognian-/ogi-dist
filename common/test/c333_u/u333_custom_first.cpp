#include <stdint.h>
#include "u333_synthetic_limits_save.hpp"
#undef INT8_MIN
#define INT8_MIN U333_PRIVATE_TOKEN_INT8_MIN
#undef INT8_MAX
#define INT8_MAX U333_PRIVATE_TOKEN_INT8_MAX
#undef UINT8_MAX
#define UINT8_MAX U333_PRIVATE_TOKEN_UINT8_MAX
#undef INT16_MIN
#define INT16_MIN U333_PRIVATE_TOKEN_INT16_MIN
#undef INT16_MAX
#define INT16_MAX U333_PRIVATE_TOKEN_INT16_MAX
#undef UINT16_MAX
#define UINT16_MAX U333_PRIVATE_TOKEN_UINT16_MAX
#undef INT32_MIN
#define INT32_MIN U333_PRIVATE_TOKEN_INT32_MIN
#undef INT32_MAX
#define INT32_MAX U333_PRIVATE_TOKEN_INT32_MAX
#undef UINT32_MAX
#define UINT32_MAX U333_PRIVATE_TOKEN_UINT32_MAX
#undef INT64_MIN
#define INT64_MIN U333_PRIVATE_TOKEN_INT64_MIN
#undef INT64_MAX
#define INT64_MAX U333_PRIVATE_TOKEN_INT64_MAX
#undef UINT64_MAX
#define UINT64_MAX U333_PRIVATE_TOKEN_UINT64_MAX
#undef INTPTR_MIN
#define INTPTR_MIN U333_PRIVATE_TOKEN_INTPTR_MIN
#undef INTPTR_MAX
#define INTPTR_MAX U333_PRIVATE_TOKEN_INTPTR_MAX
#undef UINTPTR_MAX
#define UINTPTR_MAX U333_PRIVATE_TOKEN_UINTPTR_MAX
#undef INTMAX_MIN
#define INTMAX_MIN U333_PRIVATE_TOKEN_INTMAX_MIN
#undef INTMAX_MAX
#define INTMAX_MAX U333_PRIVATE_TOKEN_INTMAX_MAX
#undef UINTMAX_MAX
#define UINTMAX_MAX U333_PRIVATE_TOKEN_UINTMAX_MAX
#include "u333_macro_capture.hpp"
#include <ogi/sanitizer.hpp>
#include "u333_macro_assert.hpp"
#include <ogi/sanitizer.hpp>
#include "u333_macro_assert.hpp"
// Synthetic text has served its boundary oracle. Numeric consumers now see
// the original stdint values; exact synthetic replacement checks stay above.
#include "u333_synthetic_limits_restore.hpp"
#include <ogi/memory.hpp>
#include <ogi/chain.hpp>
#include <ogi/sanitizer.hpp>
#include <stdint.h>
#include "u333_header_runtime.hpp"
bool u333_custom_first(){return u333_header::exercise();}
