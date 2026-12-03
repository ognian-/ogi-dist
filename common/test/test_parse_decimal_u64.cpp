#include <ogi/parse_decimal_u64.hpp>
#include <ogi/parse_decimal_u64.hpp>
#include <ogi/function_ref.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

bool decimal_u64_reverse_header_composition() noexcept;

namespace {
const char* stage = "setup";
[[noreturn]] void failed(const char* expression, int line) {
  fprintf(stderr, "decimal u64:%d %s stage=%s\n", line, expression, stage);
  abort();
}
#define CHECK(x) do { if (!(x)) failed(#x, __LINE__); } while (false)
using parser = bool (*)(ogi::string_view, ogi::uint64_t&) noexcept;
static_assert(ogi::is_same_v<decltype(&ogi::parse_decimal_u64), parser>);
constexpr bool constant_evaluation() {
  ogi::uint64_t value = 79;
  return ogi::parse_decimal_u64("18446744073709551615", value) && value == UINT64_MAX &&
    !ogi::parse_decimal_u64("18446744073709551616", value) && value == UINT64_MAX &&
    !ogi::parse_decimal_u64("", value) && value == UINT64_MAX &&
    ogi::parse_decimal_u64("00042", value) && value == 42;
}
static_assert(constant_evaluation());

void accepted(ogi::string_view text, ogi::uint64_t expected) {
  ogi::uint64_t value = 0xabcdef0123456789ULL;
  CHECK(ogi::parse_decimal_u64(text, value));
  CHECK(value == expected);
}
void rejected(ogi::string_view text) {
  const ogi::uint64_t sentinels[]{0, 79, UINT64_MAX};
  for (const auto sentinel : sentinels) {
    struct guarded { ogi::uint64_t before, value, after; } output{31, sentinel, 97};
    CHECK(!ogi::parse_decimal_u64(text, output.value));
    CHECK(output.value == sentinel && output.before == 31 && output.after == 97);
  }
}
void boundaries_and_complete_views() {
  stage = "literal boundaries and bounded nonterminated slices";
  struct example { const char* text; ogi::uint64_t value; };
  const example examples[]{
    {"0", 0}, {"1", 1}, {"9", 9}, {"10", 10}, {"42", 42},
    {"4294967295", 4294967295ULL}, {"4294967296", 4294967296ULL},
    {"9223372036854775807", 9223372036854775807ULL},
    {"9223372036854775808", 9223372036854775808ULL},
    {"18446744073709551614", 18446744073709551614ULL},
    {"18446744073709551615", UINT64_MAX}, {"00000042", 42}, {"000", 0}
  };
  for (const auto& example : examples) accepted(example.text, example.value);
  const char slice[]{'x', '4', '2', 'y'};
  accepted({slice + 1, 2}, 42);
  rejected({slice + 1, 3});
  const char digits[]{'4', '2'};
  accepted({digits, sizeof digits}, 42);
  const char nul[]{'4', '2', '\0', '7'};
  accepted({nul, 2}, 42);
  rejected({nul, 3}); rejected({nul, sizeof nul}); rejected({nul + 2, 1});
}
void invalid_bytes_and_late_failures() {
  stage = "all non-ASCII-decimal bytes reject without output mutation";
  for (unsigned byte = 0; byte != 256; ++byte) {
    const char text[]{'1', static_cast<char>(byte), '2'};
    if (byte >= '0' && byte <= '9') accepted({text, sizeof text}, 102 + 10 * (byte - '0'));
    else rejected({text, sizeof text});
  }
  stage = "empty, signs, whitespace, partial consumption and overflow";
  rejected({}); rejected({static_cast<char const*>(nullptr), 19}); rejected("");
  const char* invalid[]{
    "+1", "-1", " 1", "1 ", "\t1", "1\n", "1x", "0x10", "1.0", "1e2",
    "18446744073709551616", "184467440737095516150", "99999999999999999999",
    "18446744073709551615x"
  };
  for (const auto* text : invalid) rejected(text);
  stage = "length is bounded by caller view, not a decimal digit quota";
  char zeros[512]{}; char nines[512]{};
  for (ogi::size_t i = 0; i < sizeof zeros; ++i) { zeros[i] = '0'; nines[i] = '9'; }
  accepted({zeros, sizeof zeros}, 0); rejected({nines, sizeof nines});
  char padded[532]{};
  for (ogi::size_t i = 0; i < 512; ++i) padded[i] = '0';
  constexpr char maximum[] = "18446744073709551615";
  for (ogi::size_t i = 0; i < sizeof maximum - 1; ++i) padded[512 + i] = maximum[i];
  accepted({padded, sizeof padded}, UINT64_MAX);
}
} // namespace

int main() {
  boundaries_and_complete_views(); invalid_bytes_and_late_failures();
  stage = "libc and libogi headers compose in both include orders";
  CHECK(decimal_u64_reverse_header_composition());
  puts("PASS: strict decimal u64 boundaries, complete ASCII views, unchanged failures and header composition");
}
