#include <ogi/type_traits.hpp>
#include <stdint.h>
#include <ogi/string_view.hpp>
#include <ogi/load_le_u64.hpp>
#include <ogi/load_le_u64.hpp>

namespace {
constexpr ogi::uint8_t bytes[8]{0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01};
static_assert(ogi::load_le_u64(bytes) == 0x0123456789abcdefULL);
static_assert(noexcept(ogi::load_le_u64(bytes)));
static_assert(ogi::is_same_v<decltype(ogi::load_le_u64(bytes)), ogi::uint64_t>);
} // namespace

bool load_le_u64_reverse_header_composition() noexcept {
  ogi::uint8_t const exact[8]{0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01};
  ogi::uint64_t (*volatile load)(ogi::uint8_t const*) noexcept = &ogi::load_le_u64;
  return load(exact) == 0x0123456789abcdefULL;
}
