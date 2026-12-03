#include <ogi/sort.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

static bool is_sorted(const ogi::uint32_t* a, ogi::size_t n) {
  for (ogi::size_t i = 1; i < n; ++i)
    if (a[i] < a[i - 1]) return false;
  return true;
}

// ── sort: empty ─────────────────────────────────────────────────────

static void test_sort_empty() {
  ogi::uint32_t* p = nullptr;
  ogi::sort(p, p);  // must not crash
  printf("  sort_empty: ok\n");
}

// ── sort: single element ────────────────────────────────────────────

static void test_sort_single() {
  ogi::uint32_t a[] = {42};
  ogi::sort(a, a + 1);
  CHECK(a[0] == 42);
  printf("  sort_single: ok\n");
}

// ── sort: already sorted ────────────────────────────────────────────

static void test_sort_sorted() {
  ogi::uint32_t a[] = {1, 2, 3, 4, 5, 6, 7, 8};
  ogi::sort(a, a + 8);
  CHECK(is_sorted(a, 8));
  CHECK(a[0] == 1);
  CHECK(a[7] == 8);
  printf("  sort_sorted: ok\n");
}

// ── sort: reverse sorted ────────────────────────────────────────────

static void test_sort_reverse() {
  ogi::uint32_t a[] = {8, 7, 6, 5, 4, 3, 2, 1};
  ogi::sort(a, a + 8);
  CHECK(is_sorted(a, 8));
  CHECK(a[0] == 1);
  CHECK(a[7] == 8);
  printf("  sort_reverse: ok\n");
}

// ── sort: all duplicates ────────────────────────────────────────────

static void test_sort_duplicates() {
  ogi::uint32_t a[] = {5, 5, 5, 5, 5};
  ogi::sort(a, a + 5);
  for (int i = 0; i < 5; ++i) CHECK(a[i] == 5);
  printf("  sort_duplicates: ok\n");
}

// ── sort: small (insertion sort path, 15 elements) ──────────────────

static void test_sort_small() {
  ogi::uint32_t a[] = {15, 3, 11, 7, 1, 13, 9, 5, 14, 2, 10, 6, 0, 12, 8};
  ogi::sort(a, a + 15);
  CHECK(is_sorted(a, 15));
  CHECK(a[0] == 0);
  CHECK(a[14] == 15);
  printf("  sort_small: ok\n");
}

// ── sort: threshold boundary (16, 17 elements) ─────────────────────

static void test_sort_threshold() {
  ogi::uint32_t a[17];
  for (ogi::size_t i = 0; i < 17; ++i)
    a[i] = 17 - static_cast<ogi::uint32_t>(i);

  // 16 elements — exactly at insertion sort boundary.
  ogi::sort(a, a + 16);
  CHECK(is_sorted(a, 16));

  // Reset and sort 17 — triggers introsort.
  for (ogi::size_t i = 0; i < 17; ++i)
    a[i] = 17 - static_cast<ogi::uint32_t>(i);
  ogi::sort(a, a + 17);
  CHECK(is_sorted(a, 17));
  printf("  sort_threshold: ok\n");
}

// ── sort: large (1024 elements) ─────────────────────────────────────

static void test_sort_large() {
  constexpr ogi::size_t n = 1024;
  ogi::uint32_t a[n];

  // Pseudo-random fill using LCG.
  ogi::uint32_t seed = 0xDEADBEEF;
  for (ogi::size_t i = 0; i < n; ++i) {
    seed = seed * 1103515245 + 12345;
    a[i] = seed >> 16;
  }

  ogi::sort(a, a + n);
  CHECK(is_sorted(a, n));
  printf("  sort_large: ok\n");
}

// ── sort: adversarial (pipe organ) ──────────────────────────────────

static void test_sort_adversarial() {
  constexpr ogi::size_t n = 200;
  ogi::uint32_t a[n];

  // Pipe organ: 1,3,5,...,199,...,6,4,2
  ogi::size_t half = n / 2;
  for (ogi::size_t i = 0; i < half; ++i)
    a[i] = static_cast<ogi::uint32_t>(2 * i + 1);
  for (ogi::size_t i = 0; i < half; ++i)
    a[half + i] = static_cast<ogi::uint32_t>(2 * (half - 1 - i));

  ogi::sort(a, a + n);
  CHECK(is_sorted(a, n));
  printf("  sort_adversarial: ok\n");
}

// ── sort: custom comparator (reverse) ───────────────────────────────

static void test_sort_custom_comp() {
  ogi::uint32_t a[] = {1, 5, 3, 4, 2};
  auto greater = [](ogi::uint32_t x, ogi::uint32_t y) { return x > y; };
  ogi::sort(a, a + 5, greater);
  CHECK(a[0] == 5);
  CHECK(a[1] == 4);
  CHECK(a[2] == 3);
  CHECK(a[3] == 2);
  CHECK(a[4] == 1);
  printf("  sort_custom_comp: ok\n");
}

// ── sort: two elements ──────────────────────────────────────────────

static void test_sort_two() {
  ogi::uint32_t a[] = {9, 1};
  ogi::sort(a, a + 2);
  CHECK(a[0] == 1);
  CHECK(a[1] == 9);
  printf("  sort_two: ok\n");
}

static void test_planned_in_place_contract() {
  auto required = ogi::sort_in_place_requirements(4);
  CHECK(required.has_value());
  CHECK(required->backing_bytes == 0);
  ogi::uint32_t values[]{4, 1, 3, 2};
  auto sorted = ogi::try_sort_in_place(values, values + 4);
  CHECK(sorted.has_value());
  for (ogi::uint32_t i = 0; i < 4; ++i) CHECK(values[i] == i + 1);

  ogi::uint32_t unchanged[]{3, 2, 1};
  auto invalid = ogi::try_sort_in_place(unchanged + 3, unchanged);
  CHECK(!invalid.has_value());
  CHECK(invalid.error() == ogi::resource_errc::invalid_region);
  CHECK(unchanged[0] == 3);
  CHECK(unchanged[1] == 2);
  CHECK(unchanged[2] == 1);
  printf("  planned_in_place_contract: ok\n");
}

// ── lower_bound: empty ──────────────────────────────────────────────

static void test_lb_empty() {
  ogi::uint32_t* p = nullptr;
  auto it = ogi::lower_bound(p, p, 5u);
  CHECK(it == p);
  printf("  lb_empty: ok\n");
}

// ── lower_bound: exact match ────────────────────────────────────────

static void test_lb_exact() {
  ogi::uint32_t a[] = {10, 20, 30, 40, 50};
  auto it = ogi::lower_bound(a, a + 5, 30u);
  CHECK(it == a + 2);
  CHECK(*it == 30);
  printf("  lb_exact: ok\n");
}

// ── lower_bound: missing value ──────────────────────────────────────

static void test_lb_missing() {
  ogi::uint32_t a[] = {10, 20, 30, 40, 50};
  auto it = ogi::lower_bound(a, a + 5, 25u);
  CHECK(it == a + 2);
  CHECK(*it == 30);
  printf("  lb_missing: ok\n");
}

// ── lower_bound: before all ─────────────────────────────────────────

static void test_lb_before_all() {
  ogi::uint32_t a[] = {10, 20, 30};
  auto it = ogi::lower_bound(a, a + 3, 1u);
  CHECK(it == a);
  printf("  lb_before_all: ok\n");
}

// ── lower_bound: after all ──────────────────────────────────────────

static void test_lb_after_all() {
  ogi::uint32_t a[] = {10, 20, 30};
  auto it = ogi::lower_bound(a, a + 3, 99u);
  CHECK(it == a + 3);
  printf("  lb_after_all: ok\n");
}

// ── lower_bound: duplicates (returns first) ─────────────────────────

static void test_lb_duplicates() {
  ogi::uint32_t a[] = {10, 20, 20, 20, 30};
  auto it = ogi::lower_bound(a, a + 5, 20u);
  CHECK(it == a + 1);
  CHECK(*it == 20);
  printf("  lb_duplicates: ok\n");
}

// ── lower_bound: custom comparator ──────────────────────────────────

static void test_lb_custom_comp() {
  // Reverse-sorted array.
  ogi::uint32_t a[] = {50, 40, 30, 20, 10};
  auto greater = [](ogi::uint32_t x, ogi::uint32_t y) { return x > y; };
  // lower_bound with greater: first element where !(element > value).
  auto it = ogi::lower_bound(a, a + 5, 30u, greater);
  CHECK(it == a + 2);
  CHECK(*it == 30);
  printf("  lb_custom_comp: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  printf("sort:\n");

  test_sort_empty();
  test_sort_single();
  test_sort_sorted();
  test_sort_reverse();
  test_sort_duplicates();
  test_sort_small();
  test_sort_threshold();
  test_sort_large();
  test_sort_adversarial();
  test_sort_custom_comp();
  test_sort_two();
  test_planned_in_place_contract();

  test_lb_empty();
  test_lb_exact();
  test_lb_missing();
  test_lb_before_all();
  test_lb_after_all();
  test_lb_duplicates();
  test_lb_custom_comp();

  return ::ogi::test::report("test_sort");
}
