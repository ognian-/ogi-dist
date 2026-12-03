#include <ogi/tuple.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

// ── helpers ──────────────────────────────────────────────────────────

static int ctor_count  = 0;
static int dtor_count  = 0;
static int copy_count  = 0;
static int move_count  = 0;

static void reset_counts() {
  ctor_count = copy_count = move_count = dtor_count = 0;
}

struct tracked {
  int val;
  explicit tracked(int v) noexcept : val{v} { ++ctor_count; }
  tracked(tracked const& o) noexcept : val{o.val} { ++copy_count; }
  tracked(tracked&& o) noexcept : val{o.val} { o.val = -1; ++move_count; }
  tracked& operator=(tracked const&) = default;
  tracked& operator=(tracked&& o) noexcept { val = o.val; o.val = -1; return *this; }
  bool operator==(tracked const& o) const noexcept { return val == o.val; }
  ~tracked() { ++dtor_count; }
};

// ── 1. basic construction and get ────────────────────────────────────

static void test_basic() {
  ogi::tuple<int, double> t{42, 3.14};
  CHECK(ogi::get<0>(t) == 42);
  CHECK(ogi::get<1>(t) == 3.14);
  printf("  basic: ok\n");
}

static void test_default_construct() {
  ogi::tuple<int, double> t{};
  CHECK(ogi::get<0>(t) == 0);
  CHECK(ogi::get<1>(t) == 0.0);
  printf("  default_construct: ok\n");
}

// ── 2. structured bindings ───────────────────────────────────────────

static void test_structured_bindings() {
  ogi::tuple<int, double, char> t{1, 2.5, 'a'};
  auto [a, b, c] = t;
  CHECK(a == 1);
  CHECK(b == 2.5);
  CHECK(c == 'a');
  printf("  structured_bindings: ok\n");
}

static void test_structured_bindings_ref() {
  ogi::tuple<int, double> t{10, 20.0};
  auto& [a, b] = t;
  a = 99;
  CHECK(ogi::get<0>(t) == 99);
  printf("  structured_bindings_ref: ok\n");
}

static void test_structured_bindings_const() {
  ogi::tuple<int, double> const t{5, 6.0};
  auto const& [a, b] = t;
  CHECK(a == 5);
  CHECK(b == 6.0);
  printf("  structured_bindings_const: ok\n");
}

// ── 3. const access ──────────────────────────────────────────────────

static void test_const_get() {
  ogi::tuple<int, double> const t{7, 8.0};
  CHECK(ogi::get<0>(t) == 7);
  CHECK(ogi::get<1>(t) == 8.0);
  printf("  const_get: ok\n");
}

// ── 4. rvalue get / move ─────────────────────────────────────────────

static void test_rvalue_get() {
  reset_counts();
  ogi::tuple<tracked, int> t{tracked{42}, 10};
  reset_counts();

  tracked val = ogi::get<0>(ogi::move(t));
  CHECK(val.val == 42);
  CHECK(move_count == 1);
  printf("  rvalue_get: ok\n");
}

// ── 5. make_tuple ────────────────────────────────────────────────────

static void test_make_tuple() {
  int x = 3;
  auto t = ogi::make_tuple(x, 4.0, 'z');
  CHECK(ogi::get<0>(t) == 3);
  CHECK(ogi::get<1>(t) == 4.0);
  CHECK(ogi::get<2>(t) == 'z');

  // Verify make_tuple copies (x is lvalue, should be int not int&)
  ogi::get<0>(t) = 99;
  CHECK(x == 3);
  printf("  make_tuple: ok\n");
}

// ── 6. CTAD ──────────────────────────────────────────────────────────

static void test_ctad() {
  ogi::tuple t{1, 2.0, 'x'};
  CHECK(ogi::get<0>(t) == 1);
  CHECK(ogi::get<1>(t) == 2.0);
  CHECK(ogi::get<2>(t) == 'x');
  printf("  ctad: ok\n");
}

// ── 7. empty tuple ───────────────────────────────────────────────────

static void test_empty() {
  ogi::tuple<> a{};
  ogi::tuple<> b{};
  CHECK(a == b);
  CHECK(ogi::tuple_size<ogi::tuple<>>::value == 0);
  printf("  empty: ok\n");
}

// ── 8. single element ────────────────────────────────────────────────

static void test_single() {
  ogi::tuple<int> t{42};
  CHECK(ogi::get<0>(t) == 42);
  auto [v] = t;
  CHECK(v == 42);
  printf("  single: ok\n");
}

// ── 9. nested tuple ──────────────────────────────────────────────────

static void test_nested() {
  ogi::tuple<int, int> inner{1, 2};
  ogi::tuple<ogi::tuple<int, int>, double> t{inner, 3.0};
  CHECK(ogi::get<0>(ogi::get<0>(t)) == 1);
  CHECK(ogi::get<1>(ogi::get<0>(t)) == 2);
  CHECK(ogi::get<1>(t) == 3.0);
  printf("  nested: ok\n");
}

// ── 10. equality ─────────────────────────────────────────────────────

static void test_equality() {
  ogi::tuple<int, double> a{1, 2.0};
  ogi::tuple<int, double> b{1, 2.0};
  ogi::tuple<int, double> c{1, 3.0};
  CHECK(a == b);
  CHECK(!(a == c));
  printf("  equality: ok\n");
}

// ── 11. tuple_size / tuple_element ───────────────────────────────────

static void test_traits() {
  using T = ogi::tuple<int, double, char>;
  CHECK(ogi::tuple_size<T>::value == 3);

  static_assert(ogi::is_same_v<ogi::tuple_element_t<0, T>, int>);
  static_assert(ogi::is_same_v<ogi::tuple_element_t<1, T>, double>);
  static_assert(ogi::is_same_v<ogi::tuple_element_t<2, T>, char>);
  printf("  traits: ok\n");
}

// ── 12. mutation via get ─────────────────────────────────────────────

static void test_mutate() {
  ogi::tuple<int, double> t{1, 2.0};
  ogi::get<0>(t) = 100;
  ogi::get<1>(t) = 200.0;
  CHECK(ogi::get<0>(t) == 100);
  CHECK(ogi::get<1>(t) == 200.0);
  printf("  mutate: ok\n");
}

// ── main ─────────────────────────────────────────────────────────────

int main() {
  printf("test_tuple:\n");
  test_basic();
  test_default_construct();
  test_structured_bindings();
  test_structured_bindings_ref();
  test_structured_bindings_const();
  test_const_get();
  test_rvalue_get();
  test_make_tuple();
  test_ctad();
  test_empty();
  test_single();
  test_nested();
  test_equality();
  test_traits();
  test_mutate();
  return ogi::test::report("test_tuple");
}
