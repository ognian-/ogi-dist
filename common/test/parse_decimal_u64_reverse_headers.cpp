#include <ogi/type_traits.hpp>
#include <stdint.h>
#include <ogi/string_view.hpp>
#include <ogi/parse_decimal_u64.hpp>
#include <ogi/function_ref.hpp>

bool decimal_u64_reverse_header_composition() noexcept {
  ogi::uint64_t value = 17;
  return ogi::parse_decimal_u64("18446744073709551615", value) && value == UINT64_MAX &&
    !ogi::parse_decimal_u64("18446744073709551616", value) && value == UINT64_MAX;
}
