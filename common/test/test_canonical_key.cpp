#include <ogi/canonical_key.hpp>
#include <ogi/test.hpp>

#include <stdio.h>

static void test_same_tuple_same_key() {
  ogi::uint64_t a[] = {11, 22, 33};
  ogi::uint64_t b[] = {11, 22, 33};

  auto ka = ogi::canonical_boundary_hash(
      1, 99, a, 3, ogi::boundary_order_mode::ordered);
  auto kb = ogi::canonical_boundary_hash(
      1, 99, b, 3, ogi::boundary_order_mode::ordered);

  CHECK(ka == kb);
  printf("  same_tuple_same_key: ok\n");
}

static void test_rank_and_feature_discriminate() {
  ogi::uint64_t a[] = {11, 22};
  ogi::uint64_t b[] = {11, 22};
  ogi::uint64_t c[] = {11, 22};

  auto base = ogi::canonical_boundary_hash(
      1, 99, a, 2, ogi::boundary_order_mode::ordered);
  auto rank_changed = ogi::canonical_boundary_hash(
      2, 99, b, 2, ogi::boundary_order_mode::ordered);
  auto feature_changed = ogi::canonical_boundary_hash(
      1, 100, c, 2, ogi::boundary_order_mode::ordered);

  CHECK(base != rank_changed);
  CHECK(base != feature_changed);
  printf("  rank_and_feature_discriminate: ok\n");
}

static void test_order_modes() {
  ogi::uint64_t ab[] = {11, 22};
  ogi::uint64_t ba[] = {22, 11};
  ogi::uint64_t ab2[] = {11, 22};
  ogi::uint64_t ba2[] = {22, 11};
  ogi::uint64_t ab3[] = {11, 22};
  ogi::uint64_t ba3[] = {22, 11};

  auto unordered_ab = ogi::canonical_boundary_hash(
      1, 99, ab, 2, ogi::boundary_order_mode::unordered);
  auto unordered_ba = ogi::canonical_boundary_hash(
      1, 99, ba, 2, ogi::boundary_order_mode::unordered);
  auto ordered_ab = ogi::canonical_boundary_hash(
      1, 99, ab2, 2, ogi::boundary_order_mode::ordered);
  auto ordered_ba = ogi::canonical_boundary_hash(
      1, 99, ba2, 2, ogi::boundary_order_mode::ordered);
  auto oriented_ab = ogi::canonical_boundary_hash(
      1, 99, ab3, 2, ogi::boundary_order_mode::oriented);
  auto oriented_ba = ogi::canonical_boundary_hash(
      1, 99, ba3, 2, ogi::boundary_order_mode::oriented);

  CHECK(unordered_ab == unordered_ba);
  CHECK(ordered_ab != ordered_ba);
  CHECK(oriented_ab != oriented_ba);
  printf("  order_modes: ok\n");
}

static void test_duplicates_preserved() {
  ogi::uint64_t with_dup[] = {11, 11, 22};
  ogi::uint64_t without_dup[] = {11, 22};

  auto a = ogi::canonical_boundary_hash(
      1, 99, with_dup, 3, ogi::boundary_order_mode::unordered);
  auto b = ogi::canonical_boundary_hash(
      1, 99, without_dup, 2, ogi::boundary_order_mode::unordered);

  CHECK(a != b);
  printf("  duplicates_preserved: ok\n");
}

static void test_legacy_helpers_preserve_old_tuple_shape() {
  ogi::uint64_t sigs[] = {11, 22};

  auto h = ogi::canonical_legacy_boundary_hash(
      99, sigs, 2, ogi::boundary_order_mode::ordered);

  ogi::uint64_t expected = ogi::fnv1a_init();
  expected = ogi::fnv1a_fold(expected, ogi::uint64_t{99});
  expected = ogi::fnv1a_fold(expected, static_cast<ogi::uint8_t>(0xFF));
  expected = ogi::fnv1a_fold(expected, ogi::uint64_t{11});
  expected = ogi::fnv1a_fold(expected, static_cast<ogi::uint8_t>(0xFE));
  expected = ogi::fnv1a_fold(expected, ogi::uint64_t{22});

  CHECK(h == expected);
  printf("  legacy_helpers_preserve_old_tuple_shape: ok\n");
}

int main() {
  test_same_tuple_same_key();
  test_rank_and_feature_discriminate();
  test_order_modes();
  test_duplicates_preserved();
  test_legacy_helpers_preserve_old_tuple_shape();
  return ogi::test::report("test_canonical_key");
}
