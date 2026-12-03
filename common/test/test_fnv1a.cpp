#include <ogi/fnv1a.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

using ogi::fnv1a;
using ogi::fnv1a_fold;
using ogi::fnv1a_init;
using ogi::fnv1a_word_fold;
using ogi::string_view;
using ogi::uint8_t;
using ogi::uint32_t;
using ogi::uint64_t;

// ── batch API ───────────────────────────────────────────────────────

static void test_batch_empty() {
  uint64_t h = fnv1a("", 0);
  CHECK(h == fnv1a_init());

  CHECK(fnv1a(string_view{}) == fnv1a_init());

  printf("  batch_empty: ok\n");
}

static void test_batch_known_values() {
  // FNV-1a 64-bit test vectors.
  // "a" -> 0xaf63dc4c8601ec8c
  uint64_t ha = fnv1a("a", 1);
  CHECK(ha == 0xaf63dc4c8601ec8cULL);

  // "foobar" -> 0x85944171f73967e8
  uint64_t hfb = fnv1a("foobar", 6);
  CHECK(hfb == 0x85944171f73967e8ULL);

  printf("  batch_known_values: ok\n");
}

static void test_batch_string_view() {
  string_view sv{"hello"};
  uint64_t h1 = fnv1a(sv);
  uint64_t h2 = fnv1a(sv.data(), sv.size());
  CHECK(h1 == h2);

  printf("  batch_string_view: ok\n");
}

static void test_batch_byte_ptr() {
  ogi::byte data[] = {ogi::byte(0x61), ogi::byte(0x62), ogi::byte(0x63)};
  uint64_t h1 = fnv1a(data, 3);
  uint64_t h2 = fnv1a("abc", 3);
  CHECK(h1 == h2);

  printf("  batch_byte_ptr: ok\n");
}

// ── incremental API ─────────────────────────────────────────────────

static void test_incremental_matches_batch() {
  // Byte-at-a-time should equal batch.
  char const* s = "hello";
  uint64_t h = fnv1a_init();
  for (int i = 0; i < 5; ++i)
    h = fnv1a_fold(h, static_cast<uint8_t>(s[i]));
  CHECK(h == fnv1a("hello", 5));

  printf("  incremental_matches_batch: ok\n");
}

static void test_incremental_range() {
  // Range fold should equal byte-at-a-time.
  char const* s = "test string";
  uint64_t h1 = fnv1a_init();
  for (int i = 0; s[i]; ++i)
    h1 = fnv1a_fold(h1, static_cast<uint8_t>(s[i]));

  uint64_t h2 = fnv1a_fold(fnv1a_init(), s, 11);
  CHECK(h1 == h2);

  // And both match batch.
  CHECK(h1 == fnv1a(s, 11));

  printf("  incremental_range: ok\n");
}

static void test_incremental_uint64() {
  // Folding a uint64_t should equal folding its bytes individually.
  uint64_t val = 0x0102030405060708ULL;

  uint64_t h1 = fnv1a_init();
  for (int i = 0; i < 8; ++i)
    h1 = fnv1a_fold(h1, static_cast<uint8_t>((val >> (i * 8)) & 0xFF));

  uint64_t h2 = fnv1a_fold(fnv1a_init(), val);
  CHECK(h1 == h2);

  printf("  incremental_uint64: ok\n");
}

static void test_incremental_uint64_zero() {
  uint64_t val = 0;
  uint64_t h = fnv1a_fold(fnv1a_init(), val);
  // Should not equal init (zero bytes are still folded).
  CHECK(h != fnv1a_init());

  printf("  incremental_uint64_zero: ok\n");
}

static void test_incremental_uint32() {
  // Folding a uint32_t should equal folding its 4 little-endian bytes.
  uint32_t val = 0xDEADBEEFu;

  uint64_t h1 = fnv1a_init();
  for (int i = 0; i < 4; ++i)
    h1 = fnv1a_fold(h1, static_cast<uint8_t>((val >> (i * 8)) & 0xFF));

  uint64_t h2 = fnv1a_fold(fnv1a_init(), val);
  CHECK(h1 == h2);

  // The uint32 byte fold and the uint64 byte fold of the same numeric
  // value MUST differ — the uint64 fold processes 4 extra zero bytes.
  uint64_t h64 = fnv1a_fold(fnv1a_init(), static_cast<uint64_t>(val));
  CHECK(h2 != h64);

  printf("  incremental_uint32: ok\n");
}

// ── composability ───────────────────────────────────────────────────

static void test_incremental_composition() {
  // Folding "hello" then "world" incrementally should differ from
  // either alone, and equal folding the concatenation.
  uint64_t h = fnv1a_fold(fnv1a_init(), "hello", 5);
  h = fnv1a_fold(h, "world", 5);
  CHECK(h == fnv1a("helloworld", 10));

  printf("  incremental_composition: ok\n");
}

// ── word-at-a-time mix (fnv1a_word_fold) ────────────────────────────

static void test_word_fold_matches_inline() {
  // The helper should equal the inline (h ^ v) * prime expression that
  // historical call sites hand-rolled before the helper existed.
  uint64_t v = 0x0102030405060708ULL;
  uint64_t h_inline = (fnv1a_init() ^ v) * 1099511628211ULL;
  uint64_t h_helper = fnv1a_word_fold(fnv1a_init(), v);
  CHECK(h_inline == h_helper);

  printf("  word_fold_matches_inline: ok\n");
}

static void test_word_fold_distinct_from_byte_fold() {
  // Word fold (single mix) and byte fold (8 mixes) must produce
  // different hashes for the same input — that's the whole reason
  // word_fold has to exist as a separate helper.
  uint64_t v = 0x0102030405060708ULL;
  uint64_t h_word = fnv1a_word_fold(fnv1a_init(), v);
  uint64_t h_byte = fnv1a_fold(fnv1a_init(), v);
  CHECK(h_word != h_byte);

  printf("  word_fold_distinct_from_byte_fold: ok\n");
}

static void test_word_fold_uint32_overload() {
  // The uint32_t overload should equal the uint64_t version with the
  // value zero-extended.
  uint32_t v32 = 0xDEADBEEFu;
  uint64_t h32 = fnv1a_word_fold(fnv1a_init(), v32);
  uint64_t h64 = fnv1a_word_fold(fnv1a_init(),
                                 static_cast<uint64_t>(v32));
  CHECK(h32 == h64);

  printf("  word_fold_uint32_overload: ok\n");
}

static void test_word_fold_composition() {
  // Repeated word folds should reproduce the per-word XOR-multiply
  // loop pattern several call sites use.
  uint64_t vs[] = {0x1111111111111111ULL, 0x2222222222222222ULL,
                   0x3333333333333333ULL};
  uint64_t h1 = fnv1a_init();
  for (uint64_t v : vs)
    h1 = fnv1a_word_fold(h1, v);

  uint64_t h2 = fnv1a_init();
  for (uint64_t v : vs) {
    h2 ^= v;
    h2 *= 1099511628211ULL;
  }
  CHECK(h1 == h2);

  printf("  word_fold_composition: ok\n");
}

static void test_word_fold_distinct_inputs() {
  CHECK(fnv1a_word_fold(fnv1a_init(), uint64_t{1}) !=
        fnv1a_word_fold(fnv1a_init(), uint64_t{2}));
  // Order matters.
  uint64_t a_then_b = fnv1a_word_fold(
      fnv1a_word_fold(fnv1a_init(), uint64_t{1}), uint64_t{2});
  uint64_t b_then_a = fnv1a_word_fold(
      fnv1a_word_fold(fnv1a_init(), uint64_t{2}), uint64_t{1});
  CHECK(a_then_b != b_then_a);

  printf("  word_fold_distinct_inputs: ok\n");
}

// ── distinct inputs ─────────────────────────────────────────────────

static void test_distinct_inputs() {
  CHECK(fnv1a("a", 1) != fnv1a("b", 1));
  CHECK(fnv1a("ab", 2) != fnv1a("ba", 2));
  CHECK(fnv1a("", 0) != fnv1a("a", 1));

  printf("  distinct_inputs: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  test_batch_empty();
  test_batch_known_values();
  test_batch_string_view();
  test_batch_byte_ptr();
  test_incremental_matches_batch();
  test_incremental_range();
  test_incremental_uint64();
  test_incremental_uint64_zero();
  test_incremental_uint32();
  test_incremental_composition();
  test_word_fold_matches_inline();
  test_word_fold_distinct_from_byte_fold();
  test_word_fold_uint32_overload();
  test_word_fold_composition();
  test_word_fold_distinct_inputs();
  test_distinct_inputs();

  return ::ogi::test::report("test_fnv1a");
}
