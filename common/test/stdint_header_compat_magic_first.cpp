#include <ogi/magic/cstdint.hpp>
#include <ogi/magic/cstdint.hpp>
static_assert(ogi::magic::INT64_MIN == (-9223372036854775807LL - 1));
static_assert(ogi::magic::UINT64_MAX == 18446744073709551615ULL);
#include <stdint.h>
#include "stdint_header_compat_capture.hpp"
// The low-level header is already once-included when the facade sees C macros.
#include <ogi/type_traits.hpp>
#include "stdint_header_compat_leaves.hpp"
#include "stdint_header_compat_macro_checks.hpp"

bool stdint_header_compat_magic_first() noexcept {
  return stdint_header_compat_test::runtime_leaves();
}
