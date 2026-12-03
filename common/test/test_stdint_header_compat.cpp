#include <stdint.h>
#include "stdint_header_compat_capture.hpp"
#include "stdint_header_compat_leaves.hpp"
#include <stdint.h>
#include <ogi/type_traits.hpp>
#include <stdio.h>
#include <stdlib.h>
#include "stdint_header_compat_macro_checks.hpp"

static_assert(ogi::is_same_v<ogi::int8_t, ::int8_t>);
static_assert(ogi::is_same_v<ogi::int16_t, ::int16_t>);
static_assert(ogi::is_same_v<ogi::int32_t, ::int32_t>);
static_assert(ogi::is_same_v<ogi::int64_t, ::int64_t>);
static_assert(ogi::is_same_v<ogi::uint8_t, ::uint8_t>);
static_assert(ogi::is_same_v<ogi::uint16_t, ::uint16_t>);
static_assert(ogi::is_same_v<ogi::uint32_t, ::uint32_t>);
static_assert(ogi::is_same_v<ogi::uint64_t, ::uint64_t>);
static_assert(ogi::is_same_v<ogi::intptr_t, ::intptr_t>);
static_assert(ogi::is_same_v<ogi::uintptr_t, ::uintptr_t>);
static_assert(ogi::is_same_v<ogi::intmax_t, ::intmax_t>);
static_assert(ogi::is_same_v<ogi::uintmax_t, ::uintmax_t>);

bool stdint_header_compat_libogi_first() noexcept;
bool stdint_header_compat_magic_first() noexcept;
bool stdint_header_compat_partial() noexcept;

namespace {
[[noreturn]] void failed(const char* expression, int line) {
  fprintf(stderr, "stdint header compatibility:%d: %s\n", line, expression);
  abort();
}
#define CHECK(x) do { if (!(x)) failed(#x, __LINE__); } while (false)
}
int main() {
  CHECK(stdint_header_compat_test::runtime_leaves());
  CHECK(stdint_header_compat_libogi_first());
  CHECK(stdint_header_compat_magic_first());
  CHECK(stdint_header_compat_partial());
  puts("PASS: eighteen C limit macros, legacy limits, four include boundaries and actual LE64/decimal leaves");
}
