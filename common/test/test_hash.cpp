#include <ogi/hash.hpp>

#include <ogi/fnv1a.hpp>
#include <ogi/string.hpp>
#include <ogi/string_view.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

using ogi::byte;
using ogi::fnv1a;
using ogi::hash;
using ogi::hash_combine;
using ogi::Hashable;
using ogi::int16_t;
using ogi::int32_t;
using ogi::int64_t;
using ogi::int8_t;
using ogi::string;
using ogi::string_view;
using ogi::uint16_t;
using ogi::uint32_t;
using ogi::uint64_t;
using ogi::uint8_t;

// ── Hashable concept ───────────────────────────────────────────────

static_assert(Hashable<uint8_t>);
static_assert(Hashable<uint16_t>);
static_assert(Hashable<uint32_t>);
static_assert(Hashable<uint64_t>);
static_assert(Hashable<int8_t>);
static_assert(Hashable<int16_t>);
static_assert(Hashable<int32_t>);
static_assert(Hashable<int64_t>);
static_assert(Hashable<bool>);
static_assert(Hashable<char>);
static_assert(Hashable<byte>);
static_assert(Hashable<int*>);
static_assert(Hashable<int const*>);
static_assert(Hashable<string_view>);
static_assert(Hashable<string<32>>);
static_assert(Hashable<string<256>>);

static_assert(Hashable<ogi::span<const byte>>);
static_assert(Hashable<ogi::span<const byte, 32>>);

// An unrelated struct without a hash specialization is NOT Hashable.
struct not_hashable_t {
  int x;
  friend bool operator==(not_hashable_t, not_hashable_t) = default;
};
static_assert(!Hashable<not_hashable_t>);

// ── splitmix64 (uint64_t) ──────────────────────────────────────────

static void test_uint64_distinct() {
  auto h = [](uint64_t k) { return hash<uint64_t>{}(k); };

  // Adjacent inputs must not collide — splitmix64 is a bijection.
  CHECK(h(0) != h(1));
  CHECK(h(1) != h(2));
  CHECK(h(100) != h(101));
  CHECK(h(1000) != h(1001));
  CHECK(h(0xFFFFFFFFFFFFFFFFULL) != h(0xFFFFFFFFFFFFFFFEULL));

  printf("  uint64_distinct: ok\n");
}

static void test_uint64_zero_nonzero() {
  // splitmix64(0) == 0 is a well-known edge case of the raw
  // finalizer.  We tolerate it here because hash_map's fingerprint +
  // index extraction copes with a zero key specifically, but we
  // verify every other small input produces a nonzero hash so the
  // avalanche is real.
  CHECK(hash<uint64_t>{}(1) != 0);
  CHECK(hash<uint64_t>{}(2) != 0);
  CHECK(hash<uint64_t>{}(0xDEADBEEFULL) != 0);

  printf("  uint64_zero_nonzero: ok\n");
}

// ── integer widening ───────────────────────────────────────────────

static void test_widening_unsigned() {
  // Narrower unsigned types should hash equal to the uint64 of the
  // same value — the cast is a zero-extension and splitmix64 is a
  // function of the widened bit pattern.
  CHECK(hash<uint8_t>{}(42)  == hash<uint64_t>{}(42));
  CHECK(hash<uint16_t>{}(42) == hash<uint64_t>{}(42));
  CHECK(hash<uint32_t>{}(42) == hash<uint64_t>{}(42));

  CHECK(hash<uint8_t>{}(0xFF)       == hash<uint64_t>{}(0xFFULL));
  CHECK(hash<uint16_t>{}(0xFFFF)    == hash<uint64_t>{}(0xFFFFULL));
  CHECK(hash<uint32_t>{}(0xFFFFFFFF) == hash<uint64_t>{}(0xFFFFFFFFULL));

  printf("  widening_unsigned: ok\n");
}

static void test_widening_signed_positive() {
  // Positive signed values zero-extend identically to the unsigned
  // form and therefore hash identically to uint64_t.
  CHECK(hash<int8_t>{}(42)  == hash<uint64_t>{}(42));
  CHECK(hash<int16_t>{}(42) == hash<uint64_t>{}(42));
  CHECK(hash<int32_t>{}(42) == hash<uint64_t>{}(42));
  CHECK(hash<int64_t>{}(42) == hash<uint64_t>{}(42));

  printf("  widening_signed_positive: ok\n");
}

static void test_widening_signed_negative() {
  // Negative signed values sign-extend to all-ones-top, and so must
  // hash to the same value as the equivalent unsigned representation.
  CHECK(hash<int8_t>{}(-1)  == hash<uint64_t>{}(0xFFFFFFFFFFFFFFFFULL));
  CHECK(hash<int16_t>{}(-1) == hash<uint64_t>{}(0xFFFFFFFFFFFFFFFFULL));
  CHECK(hash<int32_t>{}(-1) == hash<uint64_t>{}(0xFFFFFFFFFFFFFFFFULL));
  CHECK(hash<int64_t>{}(-1) == hash<uint64_t>{}(0xFFFFFFFFFFFFFFFFULL));

  // Distinct negatives still produce distinct hashes.
  CHECK(hash<int64_t>{}(-1) != hash<int64_t>{}(-2));
  CHECK(hash<int32_t>{}(-100) != hash<int32_t>{}(-101));

  printf("  widening_signed_negative: ok\n");
}

// ── bool / char ────────────────────────────────────────────────────

static void test_bool() {
  CHECK(hash<bool>{}(true)  == hash<uint64_t>{}(1));
  CHECK(hash<bool>{}(false) == hash<uint64_t>{}(0));
  CHECK(hash<bool>{}(true) != hash<bool>{}(false));

  printf("  bool: ok\n");
}

static void test_char() {
  // `char` is picked up by the integer partial specialization.
  CHECK(hash<char>{}('a') == hash<uint64_t>{}(97));
  CHECK(hash<char>{}('a') != hash<char>{}('b'));

  printf("  char: ok\n");
}

// ── pointer ────────────────────────────────────────────────────────

static void test_pointer_distinct() {
  int a = 0;
  int b = 0;
  int c = 0;
  int* pa = &a;
  int* pb = &b;
  int* pc = &c;

  // Three locally-distinct addresses must produce three distinct hashes.
  CHECK(hash<int*>{}(pa) != hash<int*>{}(pb));
  CHECK(hash<int*>{}(pb) != hash<int*>{}(pc));
  CHECK(hash<int*>{}(pa) != hash<int*>{}(pc));

  // Same pointer always hashes the same.
  CHECK(hash<int*>{}(pa) == hash<int*>{}(pa));

  // const-qualified variant works and matches the address.
  int const* cpa = &a;
  CHECK(hash<int const*>{}(cpa) == hash<uint64_t>{}(
      static_cast<uint64_t>(reinterpret_cast<ogi::uintptr_t>(cpa))));

  printf("  pointer_distinct: ok\n");
}

static void test_pointer_null() {
  int* p = nullptr;
  int x = 0;
  int* q = &x;
  CHECK(hash<int*>{}(p) != hash<int*>{}(q));
  // Null pointer hashes to splitmix64(0) — i.e. zero.  Exercised
  // here so a regression that changed the null case would fail
  // loudly.
  CHECK(hash<int*>{}(p) == hash<uint64_t>{}(0));

  printf("  pointer_null: ok\n");
}

// ── byte ───────────────────────────────────────────────────────────

static void test_byte() {
  CHECK(hash<byte>{}(byte{0}) != hash<byte>{}(byte{1}));
  CHECK(hash<byte>{}(byte{0x42}) == hash<uint64_t>{}(0x42ULL));
  CHECK(hash<byte>{}(byte{0xFF}) == hash<uint64_t>{}(0xFFULL));

  printf("  byte: ok\n");
}

// ── string_view ────────────────────────────────────────────────────

static void test_string_view_delegates_to_fnv1a() {
  // The specialization must equal the standalone fnv1a(sv) call so a
  // hand-computed literal hash matches the container's stored hash.
  string_view sv{"hello"};
  CHECK(hash<string_view>{}(sv) == fnv1a(sv));

  string_view longer{"the quick brown fox jumps over the lazy dog"};
  CHECK(hash<string_view>{}(longer) == fnv1a(longer));

  printf("  string_view_delegates_to_fnv1a: ok\n");
}

static void test_string_view_empty() {
  // Empty view hashes to the FNV-1a offset basis.
  CHECK(hash<string_view>{}(string_view{}) == 14695981039346656037ULL);
  CHECK(hash<string_view>{}(string_view{""}) == 14695981039346656037ULL);

  printf("  string_view_empty: ok\n");
}

static void test_string_view_distinct() {
  // Non-anagram distinct strings differ.
  CHECK(hash<string_view>{}("abc") != hash<string_view>{}("abd"));

  // Anagrams differ because FNV-1a is order-sensitive.
  CHECK(hash<string_view>{}("abc") != hash<string_view>{}("cba"));

  // Prefix vs whole word.
  CHECK(hash<string_view>{}("hello") != hash<string_view>{}("hell"));

  printf("  string_view_distinct: ok\n");
}

static void test_string_view_known_vector() {
  // Canonical FNV-1a 64-bit test vectors — shared with test_fnv1a.
  CHECK(hash<string_view>{}("a")      == 0xaf63dc4c8601ec8cULL);
  CHECK(hash<string_view>{}("foobar") == 0x85944171f73967e8ULL);

  printf("  string_view_known_vector: ok\n");
}

// ── string<N> ──────────────────────────────────────────────────────

static void test_string_fixed_matches_view() {
  // A string<N> and a string_view over the same bytes must hash
  // identically, so the same content compares equal across types.
  string<32> s32{"hello"};
  CHECK(hash<string<32>>{}(s32) == hash<string_view>{}("hello"));

  string<256> s256{"the quick brown fox"};
  CHECK(hash<string<256>>{}(s256) == hash<string_view>{}("the quick brown fox"));

  printf("  string_fixed_matches_view: ok\n");
}

static void test_string_fixed_empty() {
  string<16> empty{};
  CHECK(hash<string<16>>{}(empty) == 14695981039346656037ULL);

  printf("  string_fixed_empty: ok\n");
}

static void test_string_fixed_distinct() {
  string<32> a{"alpha"};
  string<32> b{"beta"};
  CHECK(hash<string<32>>{}(a) != hash<string<32>>{}(b));

  printf("  string_fixed_distinct: ok\n");
}

// ── span equality ──────────────────────────────────────────────────

static void test_span_equality_same_content() {
  byte a[] = {byte{1}, byte{2}, byte{3}};
  byte b[] = {byte{1}, byte{2}, byte{3}};
  ogi::span<const byte> sa{a, 3};
  ogi::span<const byte> sb{b, 3};
  CHECK(sa == sb);
  CHECK(!(sa != sb));

  printf("  span_equality_same_content: ok\n");
}

static void test_span_equality_different_content() {
  byte a[] = {byte{1}, byte{2}, byte{3}};
  byte b[] = {byte{1}, byte{2}, byte{4}};
  ogi::span<const byte> sa{a, 3};
  ogi::span<const byte> sb{b, 3};
  CHECK(!(sa == sb));
  CHECK(sa != sb);

  printf("  span_equality_different_content: ok\n");
}

static void test_span_equality_different_length() {
  byte a[] = {byte{1}, byte{2}, byte{3}};
  ogi::span<const byte> sa{a, 3};
  ogi::span<const byte> sb{a, 2};
  CHECK(!(sa == sb));

  printf("  span_equality_different_length: ok\n");
}

static void test_span_equality_empty() {
  ogi::span<const byte> sa{nullptr, 0};
  ogi::span<const byte> sb{nullptr, 0};
  CHECK(sa == sb);

  printf("  span_equality_empty: ok\n");
}

// ── span<const byte> hash ──────────────────────────────────────────

static void test_span_byte_hash_matches_fnv1a() {
  byte data[] = {byte{'h'}, byte{'e'}, byte{'l'}, byte{'l'}, byte{'o'}};
  ogi::span<const byte> s{data, 5};
  CHECK(hash<ogi::span<const byte>>{}(s) == fnv1a(data, 5));

  printf("  span_byte_hash_matches_fnv1a: ok\n");
}

static void test_span_byte_hash_empty() {
  ogi::span<const byte> s{nullptr, 0};
  CHECK(hash<ogi::span<const byte>>{}(s) == 14695981039346656037ULL);

  printf("  span_byte_hash_empty: ok\n");
}

static void test_span_byte_hash_distinct() {
  byte a[] = {byte{1}, byte{2}, byte{3}};
  byte b[] = {byte{1}, byte{2}, byte{4}};
  ogi::span<const byte> sa{a, 3};
  ogi::span<const byte> sb{b, 3};
  CHECK(hash<ogi::span<const byte>>{}(sa) !=
        hash<ogi::span<const byte>>{}(sb));

  printf("  span_byte_hash_distinct: ok\n");
}

// ── hash_combine ───────────────────────────────────────────────────

static void test_hash_combine_deterministic() {
  // Determinism: same inputs → same output.
  uint64_t h1 = 0xDEADBEEFULL;
  CHECK(hash_combine(h1, uint64_t{42}) == hash_combine(h1, uint64_t{42}));
  CHECK(hash_combine(h1, string_view{"abc"}) ==
        hash_combine(h1, string_view{"abc"}));

  printf("  hash_combine_deterministic: ok\n");
}

static void test_hash_combine_avoids_zero_trap() {
  // A plain XOR mix would collapse to zero here; the golden-ratio
  // constant in hash_combine prevents that.
  CHECK(hash_combine(uint64_t{0}, uint64_t{0}) != 0);
  CHECK(hash_combine(uint64_t{0}, int32_t{0}) != 0);

  printf("  hash_combine_avoids_zero_trap: ok\n");
}

static void test_hash_combine_order_matters() {
  // Order-dependent: combine(h, a) then combine(_, b) must differ
  // from combining b first.
  uint64_t h0 = 0;
  uint64_t ab = hash_combine(hash_combine(h0, uint64_t{1}), uint64_t{2});
  uint64_t ba = hash_combine(hash_combine(h0, uint64_t{2}), uint64_t{1});
  CHECK(ab != ba);

  printf("  hash_combine_order_matters: ok\n");
}

static void test_hash_combine_mixes_value() {
  // Combining different values into the same accumulator must
  // produce different outputs, so the accumulator is actually
  // sensitive to `v`.
  uint64_t h0 = 0xDEADBEEFULL;
  CHECK(hash_combine(h0, uint64_t{1}) != hash_combine(h0, uint64_t{2}));
  CHECK(hash_combine(h0, string_view{"abc"}) !=
        hash_combine(h0, string_view{"xyz"}));

  printf("  hash_combine_mixes_value: ok\n");
}

// ── main ───────────────────────────────────────────────────────────

int main() {
  test_uint64_distinct();
  test_uint64_zero_nonzero();

  test_widening_unsigned();
  test_widening_signed_positive();
  test_widening_signed_negative();

  test_bool();
  test_char();

  test_pointer_distinct();
  test_pointer_null();

  test_byte();

  test_string_view_delegates_to_fnv1a();
  test_string_view_empty();
  test_string_view_distinct();
  test_string_view_known_vector();

  test_string_fixed_matches_view();
  test_string_fixed_empty();
  test_string_fixed_distinct();

  test_span_equality_same_content();
  test_span_equality_different_content();
  test_span_equality_different_length();
  test_span_equality_empty();

  test_span_byte_hash_matches_fnv1a();
  test_span_byte_hash_empty();
  test_span_byte_hash_distinct();

  test_hash_combine_deterministic();
  test_hash_combine_avoids_zero_trap();
  test_hash_combine_order_matters();
  test_hash_combine_mixes_value();

  return ::ogi::test::report("test_hash");
}
