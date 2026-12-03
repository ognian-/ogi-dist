#include <ogi/format.hpp>
#include <ogi/u8text.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

// Small page allocator for testing: 4 GiB region, 16 KiB pages.
using alloc_t = ogi::page_allocator<32, 14>;
using txt_t = ogi::u8text<alloc_t>;
using storage_t = ogi::storage<txt_t>;
using locator_t = ogi::locate_ref<storage_t>;
using view_t = ogi::view<txt_t, locator_t>;

struct test_env {
  ogi::mapped_region<32> region;
  char metadata[alloc_t::metadata_size];
  alloc_t alloc;
  storage_t st;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        metadata{},
        alloc{metadata, region.as_span().data},
        st{alloc} {}
};

static bool eq(view_t& v, const char* expected) {
  auto it = v.begin();
  for (; *expected; ++expected) {
    if (it == v.end()) return false;
    if (*it !=
        static_cast<ogi::uint32_t>(static_cast<unsigned char>(*expected)))
      return false;
    ++it;
  }
  return it == v.end();
}

// ── literal pass-through ────────────────────────────────────────────

static void test_literal() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "hello");
  CHECK(eq(v, "hello"));
  printf("  literal: ok\n");
}

// ── empty format string ─────────────────────────────────────────────

static void test_empty() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "");
  CHECK(v.empty());
  printf("  empty: ok\n");
}

// ── single substitution ─────────────────────────────────────────────

static void test_single_arg() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "x={}!", 42);
  CHECK(eq(v, "x=42!"));
  printf("  single_arg: ok\n");
}

// ── multiple substitutions ──────────────────────────────────────────

static void test_multiple_args() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{} + {} = {}", 1, 2, 3);
  CHECK(eq(v, "1 + 2 = 3"));
  printf("  multiple_args: ok\n");
}

// ── bool ────────────────────────────────────────────────────────────

static void test_bool() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{} {}", true, false);
  CHECK(eq(v, "true false"));
  printf("  bool: ok\n");
}

// ── char ────────────────────────────────────────────────────────────

static void test_char() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "[{}]", 'A');
  CHECK(eq(v, "[A]"));
  printf("  char: ok\n");
}

// ── string literal ──────────────────────────────────────────────────

static void test_string_literal() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "hello {}", "world");
  CHECK(eq(v, "hello world"));
  printf("  string_literal: ok\n");
}

// ── const char* ─────────────────────────────────────────────────────

static void test_cstr() {
  test_env env;
  view_t v{locator_t{env.st}};
  const char* s = "foo";
  ogi::format(v, "[{}]", s);
  CHECK(eq(v, "[foo]"));
  printf("  cstr: ok\n");
}

// ── null pointer ────────────────────────────────────────────────────

static void test_null_cstr() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "[{}]", static_cast<const char*>(nullptr));
  CHECK(eq(v, "[]"));
  printf("  null_cstr: ok\n");
}

// ── negative integer ────────────────────────────────────────────────

static void test_negative() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{}", -123);
  CHECK(eq(v, "-123"));
  printf("  negative: ok\n");
}

// ── zero ────────────────────────────────────────────────────────────

static void test_zero() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{} {}", 0, 0u);
  CHECK(eq(v, "0 0"));
  printf("  zero: ok\n");
}

// ── large unsigned ──────────────────────────────────────────────────

static void test_uint64_max() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{}", ogi::UINT64_MAX);
  CHECK(eq(v, "18446744073709551615"));
  printf("  uint64_max: ok\n");
}

// ── INT64_MIN ───────────────────────────────────────────────────────

static void test_int64_min() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{}", ogi::INT64_MIN);
  CHECK(eq(v, "-9223372036854775808"));
  printf("  int64_min: ok\n");
}

// ── escaped braces ──────────────────────────────────────────────────

static void test_escaped_braces() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{{}}");
  CHECK(eq(v, "{}"));
  printf("  escaped_braces: ok\n");
}

// ── mixed escapes and args ──────────────────────────────────────────

static void test_mixed_escapes() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{{{}}}", 42);
  CHECK(eq(v, "{42}"));
  printf("  mixed_escapes: ok\n");
}

// ── appends to existing content ─────────────────────────────────────

static void test_append() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "hello");
  ogi::format(v, " {}", "world");
  CHECK(eq(v, "hello world"));
  printf("  append: ok\n");
}

// ── hex formatting ──────────────────────────────────────────────────

static void test_hex_basic() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{}", ogi::hex(ogi::uint32_t{255}));
  CHECK(eq(v, "ff"));
  printf("  hex_basic: ok\n");
}

static void test_hex_zero() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{}", ogi::hex(ogi::uint32_t{0}));
  CHECK(eq(v, "0"));
  printf("  hex_zero: ok\n");
}

static void test_hex_padded() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{}", ogi::hex(ogi::uint32_t{255}, 8));
  CHECK(eq(v, "000000ff"));
  printf("  hex_padded: ok\n");
}

static void test_hex_uint64_max() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{}", ogi::hex(ogi::UINT64_MAX, 16));
  CHECK(eq(v, "ffffffffffffffff"));
  printf("  hex_uint64_max: ok\n");
}

static void test_hex_with_prefix() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "0x{}", ogi::hex(ogi::uint64_t{0xdeadbeef}, 16));
  CHECK(eq(v, "0x00000000deadbeef"));
  printf("  hex_with_prefix: ok\n");
}

static void test_hex_signed() {
  test_env env;
  view_t v{locator_t{env.st}};
  ogi::format(v, "{}", ogi::hex(ogi::int32_t{-1}, 8));
  CHECK(eq(v, "ffffffff"));
  printf("  hex_signed: ok\n");
}

// ── format_to ───────────────────────────────────────────────────────

static void test_format_to_string() {
  auto s = ogi::format_to<64>("/proc/self/fd/{}", 42);
  CHECK(s.view() == ogi::string_view{"/proc/self/fd/42"});
  printf("  format_to_string: ok\n");
}

static void test_format_to_hex() {
  auto s = ogi::format_to<32>("hash=0x{}", ogi::hex(ogi::uint64_t{0x45f9}, 16));
  CHECK(s.view() == ogi::string_view{"hash=0x00000000000045f9"});
  printf("  format_to_hex: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  printf("format:\n");

  test_literal();
  test_empty();
  test_single_arg();
  test_multiple_args();
  test_bool();
  test_char();
  test_string_literal();
  test_cstr();
  test_null_cstr();
  test_negative();
  test_zero();
  test_uint64_max();
  test_int64_min();
  test_escaped_braces();
  test_mixed_escapes();
  test_append();
  test_hex_basic();
  test_hex_zero();
  test_hex_padded();
  test_hex_uint64_max();
  test_hex_with_prefix();
  test_hex_signed();
  test_format_to_string();
  test_format_to_hex();

  return ::ogi::test::report("test_format");
}
