#include <ogi/function_ref.hpp>

#include <ogi/type_traits.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

using ogi::function_ref;

// ── triviality + size ──────────────────────────────────────────────

static_assert(sizeof(function_ref<void()>) == 2 * sizeof(void*));
static_assert(ogi::is_trivially_copyable_v<function_ref<void()>>);
static_assert(ogi::is_trivially_destructible_v<function_ref<void()>>);

// ── default construction ───────────────────────────────────────────

static void test_default_constructed_is_falsy() {
  function_ref<void()> fr;
  CHECK(!fr);
  CHECK(!static_cast<bool>(fr));
  printf("  default_constructed_is_falsy: ok\n");
}

// ── lambda binding ─────────────────────────────────────────────────

static void test_non_capturing_lambda() {
  auto lam = [](int x) { return x * 2; };
  function_ref<int(int)> fr{lam};
  CHECK(fr);
  CHECK(fr(21) == 42);
  CHECK(fr(0) == 0);
  CHECK(fr(-3) == -6);
  printf("  non_capturing_lambda: ok\n");
}

static void test_capturing_lambda() {
  int multiplier = 7;
  auto lam = [&multiplier](int x) { return x * multiplier; };
  function_ref<int(int)> fr{lam};
  CHECK(fr(3) == 21);
  multiplier = 10;
  CHECK(fr(3) == 30);  // captures by reference, sees the update
  printf("  capturing_lambda: ok\n");
}

static void test_mutable_lambda() {
  auto lam = [n = 0]() mutable { return ++n; };
  function_ref<int()> fr{lam};
  CHECK(fr() == 1);
  CHECK(fr() == 2);
  CHECK(fr() == 3);
  printf("  mutable_lambda: ok\n");
}

// ── functor binding ────────────────────────────────────────────────

struct functor {
  int seed;
  int operator()(int x) const { return seed + x; }
};

static void test_functor_const() {
  functor f{.seed = 100};
  function_ref<int(int)> fr{f};
  CHECK(fr(5) == 105);
  CHECK(fr(0) == 100);
  printf("  functor_const: ok\n");
}

// ── free function binding ──────────────────────────────────────────

static int free_add(int a, int b) { return a + b; }

static void test_free_function_via_pointer_variable() {
  int (*fp)(int, int) = &free_add;
  function_ref<int(int, int)> fr{fp};
  CHECK(fr(3, 4) == 7);
  CHECK(fr(-1, 1) == 0);
  printf("  free_function_via_pointer_variable: ok\n");
}

static void test_free_function_via_function_name() {
  function_ref<int(int, int)> fr{free_add};
  CHECK(fr(10, 20) == 30);
  printf("  free_function_via_function_name: ok\n");
}

// ── void return ────────────────────────────────────────────────────

static int side_effect_counter = 0;
static void test_void_return() {
  side_effect_counter = 0;
  auto lam = []() { ++side_effect_counter; };
  function_ref<void()> fr{lam};
  fr();
  fr();
  fr();
  CHECK(side_effect_counter == 3);
  printf("  void_return: ok\n");
}

// ── multiple args of mixed types ───────────────────────────────────

static void test_multi_arg() {
  auto lam = [](int a, double b, char c) {
    return static_cast<int>(a + b) + (c - '0');
  };
  function_ref<int(int, double, char)> fr{lam};
  CHECK(fr(1, 2.5, '3') == 6);  // 1 + 2 + 3
  printf("  multi_arg: ok\n");
}

// ── reference args ─────────────────────────────────────────────────

static void test_lvalue_ref_arg() {
  auto lam = [](int& x) { x *= 2; };
  function_ref<void(int&)> fr{lam};
  int v = 21;
  fr(v);
  CHECK(v == 42);
  printf("  lvalue_ref_arg: ok\n");
}

static void test_const_ref_arg() {
  auto lam = [](int const& x) { return x + 1; };
  function_ref<int(int const&)> fr{lam};
  int v = 41;
  CHECK(fr(v) == 42);
  printf("  const_ref_arg: ok\n");
}

// ── pass-as-parameter pattern ──────────────────────────────────────
//
// The most common production usage: a function takes a
// `function_ref` parameter and the caller passes a temporary lambda.
// The temporary lives to the end of the full expression so the
// function_ref is valid for the duration of the call.

static int apply_twice(function_ref<int(int)> fn, int x) {
  return fn(fn(x));
}

static void test_temporary_lambda_as_parameter() {
  int result = apply_twice([](int x) { return x + 1; }, 40);
  CHECK(result == 42);

  int result2 = apply_twice([](int x) { return x * x; }, 3);
  CHECK(result2 == 81);  // (3*3)*(3*3) = 81

  printf("  temporary_lambda_as_parameter: ok\n");
}

// ── copy construction ──────────────────────────────────────────────

static void test_copy_construction() {
  auto lam = [](int x) { return x + 100; };
  function_ref<int(int)> a{lam};
  function_ref<int(int)> b{a};  // copy
  CHECK(a(1) == 101);
  CHECK(b(1) == 101);
  CHECK(a(5) == b(5));
  printf("  copy_construction: ok\n");
}

static void test_copy_assignment() {
  auto lam1 = [](int x) { return x + 1; };
  auto lam2 = [](int x) { return x * 2; };
  function_ref<int(int)> a{lam1};
  function_ref<int(int)> b{lam2};
  CHECK(a(10) == 11);
  CHECK(b(10) == 20);
  a = b;
  CHECK(a(10) == 20);  // a now invokes lam2
  printf("  copy_assignment: ok\n");
}

// ── returns and stores ─────────────────────────────────────────────
//
// A function_ref bound to a long-lived callable can be returned and
// invoked later.  The bound lambda must outlive the function_ref's
// usage; here we keep both alive in the same scope.

static void test_returned_function_ref() {
  static int (*static_fn)(int) = +[](int x) { return x + 7; };
  function_ref<int(int)> fr{static_fn};
  CHECK(fr(3) == 10);
  CHECK(fr(0) == 7);
  printf("  returned_function_ref: ok\n");
}

// ── noexcept specialization ────────────────────────────────────────
//
// `function_ref<Ret(Args...) noexcept>` is a separate partial
// specialization whose trampoline, invoke helper, and operator() are
// all themselves `noexcept`.  Its constructor is constrained on
// `is_nothrow_invocable_r_v` instead of `is_invocable_r_v`, rejecting
// callables whose call expression is potentially throwing.

static_assert(sizeof(function_ref<void() noexcept>) == 2 * sizeof(void*));
static_assert(ogi::is_trivially_copyable_v<function_ref<void() noexcept>>);
static_assert(ogi::is_trivially_destructible_v<function_ref<void() noexcept>>);

// The noexcept and non-noexcept forms are distinct types.
static_assert(
    !ogi::is_same_v<function_ref<int(int)>, function_ref<int(int) noexcept>>);

// SFINAE test: a non-noexcept lambda must not be bindable to the
// noexcept form.  `is_constructible_v` short-circuits through the
// constructor's requires-clause, so a throwing lambda is rejected at
// overload-resolution time rather than hard-erroring in the body.
static_assert(ogi::is_constructible_v<function_ref<int(int) noexcept>,
                                      int (*)(int) noexcept>);
static_assert(
    !ogi::is_constructible_v<function_ref<int(int) noexcept>, int (*)(int)>);

static void test_noexcept_default_constructed_is_falsy() {
  function_ref<void() noexcept> fr;
  CHECK(!fr);
  CHECK(!static_cast<bool>(fr));
  printf("  noexcept_default_constructed_is_falsy: ok\n");
}

static void test_noexcept_non_capturing_lambda() {
  auto lam = [](int x) noexcept { return x * 2; };
  function_ref<int(int) noexcept> fr{lam};
  CHECK(fr);
  CHECK(fr(21) == 42);
  CHECK(fr(-3) == -6);
  // Verify the call expression itself is noexcept.
  static_assert(noexcept(fr(0)));
  printf("  noexcept_non_capturing_lambda: ok\n");
}

static void test_noexcept_capturing_lambda() {
  int offset = 100;
  auto lam = [&offset](int x) noexcept { return x + offset; };
  function_ref<int(int) noexcept> fr{lam};
  CHECK(fr(5) == 105);
  offset = 200;
  CHECK(fr(5) == 205);
  static_assert(noexcept(fr(0)));
  printf("  noexcept_capturing_lambda: ok\n");
}

struct noexcept_functor {
  int seed;
  int operator()(int x) const noexcept { return seed * x; }
};

static void test_noexcept_functor() {
  noexcept_functor f{.seed = 6};
  function_ref<int(int) noexcept> fr{f};
  CHECK(fr(7) == 42);
  CHECK(fr(0) == 0);
  printf("  noexcept_functor: ok\n");
}

static int noexcept_free_mul(int a, int b) noexcept { return a * b; }

static void test_noexcept_free_function() {
  function_ref<int(int, int) noexcept> fr{noexcept_free_mul};
  CHECK(fr(6, 7) == 42);
  CHECK(fr(0, 99) == 0);
  static_assert(noexcept(fr(1, 2)));
  printf("  noexcept_free_function: ok\n");
}

static void test_noexcept_void_return() {
  int touched = 0;
  auto lam = [&touched]() noexcept { ++touched; };
  function_ref<void() noexcept> fr{lam};
  fr();
  fr();
  CHECK(touched == 2);
  printf("  noexcept_void_return: ok\n");
}

// Pass-as-parameter pattern for the noexcept form: a function
// itself marked noexcept can take a `function_ref<...noexcept>`
// parameter and invoke it without needing to relax its own exception
// specification.

static int apply_noexcept(function_ref<int(int) noexcept> fn, int x) noexcept {
  return fn(fn(x));
}

static void test_noexcept_pass_as_parameter() {
  int r = apply_noexcept([](int x) noexcept { return x + 1; }, 40);
  CHECK(r == 42);
  static_assert(noexcept(apply_noexcept({}, 0)));
  printf("  noexcept_pass_as_parameter: ok\n");
}

// ── main ───────────────────────────────────────────────────────────

int main() {
  test_default_constructed_is_falsy();

  test_non_capturing_lambda();
  test_capturing_lambda();
  test_mutable_lambda();

  test_functor_const();

  test_free_function_via_pointer_variable();
  test_free_function_via_function_name();

  test_void_return();
  test_multi_arg();

  test_lvalue_ref_arg();
  test_const_ref_arg();

  test_temporary_lambda_as_parameter();

  test_copy_construction();
  test_copy_assignment();

  test_returned_function_ref();

  test_noexcept_default_constructed_is_falsy();
  test_noexcept_non_capturing_lambda();
  test_noexcept_capturing_lambda();
  test_noexcept_functor();
  test_noexcept_free_function();
  test_noexcept_void_return();
  test_noexcept_pass_as_parameter();

  return ::ogi::test::report("test_function_ref");
}
