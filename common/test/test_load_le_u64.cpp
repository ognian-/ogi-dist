#include <ogi/load_le_u64.hpp>
#include <ogi/load_le_u64.hpp>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <ogi/type_traits.hpp>

bool load_le_u64_reverse_header_composition() noexcept;

namespace {
using reader = ogi::uint64_t (*)(ogi::uint8_t const*) noexcept;
static_assert(ogi::is_same_v<decltype(&ogi::load_le_u64), reader>);

constexpr ogi::uint8_t zero[8]{};
constexpr ogi::uint8_t maximum[8]{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
constexpr ogi::uint8_t ordered[8]{1, 2, 3, 4, 5, 6, 7, 8};
constexpr ogi::uint8_t high_first[8]{0x80, 0, 0, 0, 0, 0, 0, 0};
constexpr ogi::uint8_t high_last[8]{0, 0, 0, 0, 0, 0, 0, 0x80};
constexpr ogi::uint8_t mixed[8]{0x80, 0x01, 0xfe, 0x7f, 0x00, 0xaa, 0x55, 0xff};
static_assert(ogi::load_le_u64(zero) == 0);
static_assert(ogi::load_le_u64(maximum) == UINT64_MAX);
static_assert(ogi::load_le_u64(ordered) == 0x0807060504030201ULL);
static_assert(ogi::load_le_u64(high_first) == 0x80ULL);
static_assert(ogi::load_le_u64(high_last) == 0x8000000000000000ULL);
static_assert(ogi::load_le_u64(mixed) == 0xff55aa007ffe0180ULL);
static_assert(noexcept(ogi::load_le_u64(ordered)));

[[noreturn]] void failed(const char* expression, int line) {
  fprintf(stderr, "load_le_u64:%d: %s\n", line, expression);
  abort();
}
#define CHECK(x) do { if (!(x)) failed(#x, __LINE__); } while (false)

void exact_eight_and_literal_values() {
  // Indirect calls through a volatile pointer keep these runtime checks from
  // being satisfied solely by the constant-evaluation assertions above.
  reader volatile load = &ogi::load_le_u64;
  ogi::uint8_t exact[8]{1, 2, 3, 4, 5, 6, 7, 8};
  CHECK(load(exact) == 0x0807060504030201ULL);
  CHECK(load(zero) == 0);
  CHECK(load(maximum) == UINT64_MAX);
  CHECK(load(high_first) == 0x80ULL);
  CHECK(load(high_last) == 0x8000000000000000ULL);
  CHECK(load(mixed) == 0xff55aa007ffe0180ULL);
}

void every_byte_alignment() {
  // Each pointer designates at least eight bytes; offset7 ends at the final
  // array element. Values are literal endian vectors, not a second decoder.
  alignas(8) ogi::uint8_t bytes[15]{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  constexpr ogi::uint64_t expected[8]{
    0x0807060504030201ULL, 0x0908070605040302ULL,
    0x0a09080706050403ULL, 0x0b0a090807060504ULL,
    0x0c0b0a0908070605ULL, 0x0d0c0b0a09080706ULL,
    0x0e0d0c0b0a090807ULL, 0x0f0e0d0c0b0a0908ULL
  };
  reader volatile load = &ogi::load_le_u64;
  for (unsigned offset = 0; offset < 8; ++offset)
    CHECK(load(bytes + offset) == expected[offset]);
}

void input_and_surrounding_bytes_stay_unchanged() {
  ogi::uint8_t guarded[10]{0xa5, 1, 2, 3, 4, 5, 6, 7, 8, 0x5a};
  constexpr ogi::uint8_t original[10]{0xa5, 1, 2, 3, 4, 5, 6, 7, 8, 0x5a};
  reader volatile load = &ogi::load_le_u64;
  CHECK(load(guarded + 1) == 0x0807060504030201ULL);
  for (unsigned i = 0; i < 10; ++i) CHECK(guarded[i] == original[i]);
}
} // namespace

int main() {
  exact_eight_and_literal_values();
  every_byte_alignment();
  input_and_surrounding_bytes_stay_unchanged();
  CHECK(load_le_u64_reverse_header_composition());
  puts("PASS: LE64 literal values, exact8, offsets0..7, unchanged bytes and both header orders");
}
