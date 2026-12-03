#include <stdint.h>
#include "u333_synthetic_limits_save.hpp"
#undef INT8_MIN
#undef INT8_MAX
#define INT8_MAX (U333_MIXED_TOKEN_INT8_MAX + 333)
#undef UINT8_MAX
#undef INT16_MIN
#define INT16_MIN (U333_MIXED_TOKEN_INT16_MIN + 333)
#undef INT16_MAX
#undef UINT16_MAX
#define UINT16_MAX (U333_MIXED_TOKEN_UINT16_MAX + 333)
#undef INT32_MIN
#undef INT32_MAX
#define INT32_MAX (U333_MIXED_TOKEN_INT32_MAX + 333)
#undef UINT32_MAX
#undef INT64_MIN
#define INT64_MIN (U333_MIXED_TOKEN_INT64_MIN + 333)
#undef INT64_MAX
#undef UINT64_MAX
#define UINT64_MAX (U333_MIXED_TOKEN_UINT64_MAX + 333)
#undef INTPTR_MIN
#undef INTPTR_MAX
#define INTPTR_MAX (U333_MIXED_TOKEN_INTPTR_MAX + 333)
#undef UINTPTR_MAX
#undef INTMAX_MIN
#define INTMAX_MIN (U333_MIXED_TOKEN_INTMAX_MIN + 333)
#undef INTMAX_MAX
#undef UINTMAX_MAX
#define UINTMAX_MAX (U333_MIXED_TOKEN_UINTMAX_MAX + 333)
#include "u333_macro_capture.hpp"
#include <ogi/sanitizer.hpp>
#include "u333_macro_assert.hpp"
#include <ogi/sanitizer.hpp>
#include "u333_macro_assert.hpp"
// Both the undefined and custom-defined entering states were checked above.
// Restore the original numeric stdint macros before generic consumers.
#include "u333_synthetic_limits_restore.hpp"
#include <ogi/type_traits.hpp>
#include <ogi/chain.hpp>
#include <ogi/memory.hpp>
#include <ogi/sanitizer.hpp>
#include "u333_header_runtime.hpp"
bool u333_mixed_first(){return u333_header::exercise();}
