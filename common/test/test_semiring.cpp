#include <ogi/semiring.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

// ── generic axiom checker ───────────────────────────────────────────

template <ogi::Semiring W>
static void check_axioms(W a, W b, W c) {
  // associativity of +
  CHECK((a + b) + c == a + (b + c));

  // associativity of *
  CHECK((a * b) * c == a * (b * c));

  // commutativity of +
  CHECK(a + b == b + a);

  // left distributivity: a * (b + c) == (a * b) + (a * c)
  CHECK(a * (b + c) == (a * b) + (a * c));

  // right distributivity: (a + b) * c == (a * c) + (b * c)
  CHECK((a + b) * c == (a * c) + (b * c));

  // additive identity
  CHECK(a + W::zero() == a);
  CHECK(W::zero() + a == a);

  // multiplicative identity
  CHECK(a * W::one() == a);
  CHECK(W::one() * a == a);

  // annihilation
  CHECK(a * W::zero() == W::zero());
  CHECK(W::zero() * a == W::zero());
}

// ── tropical semiring ───────────────────────────────────────────────

static void test_tropical_axioms() {
  using T = ogi::tropical_semiring;
  check_axioms(T{3}, T{5}, T{7});
  check_axioms(T{0}, T{1}, T{100});
  check_axioms(T{0}, T{0}, T{0});
  printf("  tropical_axioms: ok\n");
}

static void test_tropical_operations() {
  using T = ogi::tropical_semiring;

  // direct-sum is min
  CHECK((T{3} + T{5}) == T{3});
  CHECK((T{5} + T{3}) == T{3});

  // tensor is addition
  CHECK((T{3} * T{5}) == T{8});

  // zero is infinity
  CHECK(T::zero().val == ogi::UINT32_MAX);
  CHECK(T{42} + T::zero() == T{42});

  // one is 0
  CHECK(T::one().val == 0);
  CHECK(T{42} * T::one() == T{42});

  // infinity absorbs in tensor
  CHECK(T::zero() * T{42} == T::zero());
  CHECK(T{42} * T::zero() == T::zero());

  // overflow saturates to infinity
  CHECK((T{ogi::UINT32_MAX - 1} * T{2}) == T::zero());

  // ordering
  CHECK(T{3} <= T{5});
  CHECK(T{3} <= T{3});
  CHECK(!(T{5} <= T{3}));

  printf("  tropical_operations: ok\n");
}

// ── boolean semiring ────────────────────────────────────────────────

static void test_boolean_axioms() {
  using B = ogi::boolean_semiring;
  check_axioms(B{false}, B{false}, B{false});
  check_axioms(B{true}, B{true}, B{true});
  check_axioms(B{true}, B{false}, B{true});
  check_axioms(B{false}, B{true}, B{false});
  printf("  boolean_axioms: ok\n");
}

static void test_boolean_operations() {
  using B = ogi::boolean_semiring;

  // direct-sum is OR
  CHECK((B{false} + B{false}) == B{false});
  CHECK((B{true} + B{false}) == B{true});
  CHECK((B{false} + B{true}) == B{true});
  CHECK((B{true} + B{true}) == B{true});

  // tensor is AND
  CHECK((B{false} * B{false}) == B{false});
  CHECK((B{true} * B{false}) == B{false});
  CHECK((B{false} * B{true}) == B{false});
  CHECK((B{true} * B{true}) == B{true});

  // identity elements
  CHECK(B::zero() == B{false});
  CHECK(B::one() == B{true});

  printf("  boolean_operations: ok\n");
}

// ── probabilistic semiring ──────────────────────────────────────────

static void test_probabilistic_axioms() {
  using P = ogi::probabilistic_semiring;
  check_axioms(P{0.5}, P{0.25}, P{0.125});
  check_axioms(P{0.0}, P{1.0}, P{0.5});
  check_axioms(P{1.0}, P{1.0}, P{1.0});
  printf("  probabilistic_axioms: ok\n");
}

static void test_probabilistic_operations() {
  using P = ogi::probabilistic_semiring;

  // direct-sum is addition
  CHECK((P{0.25} + P{0.75}) == P{1.0});

  // tensor is multiplication
  CHECK((P{0.5} * P{0.5}) == P{0.25});

  // identity elements
  CHECK(P::zero() == P{0.0});
  CHECK(P::one() == P{1.0});

  // annihilation
  CHECK(P{0.5} * P::zero() == P::zero());

  printf("  probabilistic_operations: ok\n");
}

// ── product semiring ────────────────────────────────────────────────

static void test_product_axioms() {
  using Prod =
      ogi::product_semiring<ogi::tropical_semiring, ogi::boolean_semiring>;
  using T = ogi::tropical_semiring;
  using B = ogi::boolean_semiring;

  Prod a{{T{3}, B{true}}};
  Prod b{{T{5}, B{false}}};
  Prod c{{T{7}, B{true}}};
  check_axioms(a, b, c);
  printf("  product_axioms: ok\n");
}

static void test_product_operations() {
  using Prod =
      ogi::product_semiring<ogi::tropical_semiring, ogi::boolean_semiring>;
  using T = ogi::tropical_semiring;
  using B = ogi::boolean_semiring;

  Prod a{{T{3}, B{true}}};
  Prod b{{T{5}, B{false}}};

  // direct-sum is componentwise
  auto sum = a + b;
  CHECK(sum.val.first == T{3});
  CHECK(sum.val.second == B{true});

  // tensor is componentwise
  auto prod = a * b;
  CHECK(prod.val.first == T{8});
  CHECK(prod.val.second == B{false});

  // identity elements
  CHECK(Prod::zero().val.first == T::zero());
  CHECK(Prod::zero().val.second == B::zero());
  CHECK(Prod::one().val.first == T::one());
  CHECK(Prod::one().val.second == B::one());

  printf("  product_operations: ok\n");
}

static void test_product_nested() {
  using Inner =
      ogi::product_semiring<ogi::tropical_semiring, ogi::boolean_semiring>;
  using Outer = ogi::product_semiring<Inner, ogi::probabilistic_semiring>;
  using T = ogi::tropical_semiring;
  using B = ogi::boolean_semiring;
  using P = ogi::probabilistic_semiring;

  Outer a{{{T{1}, B{true}}, P{0.5}}};
  Outer b{{{T{2}, B{false}}, P{0.25}}};
  Outer c{{{T{3}, B{true}}, P{0.125}}};
  check_axioms(a, b, c);

  printf("  product_nested: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  printf("semiring:\n");

  test_tropical_axioms();
  test_tropical_operations();
  test_boolean_axioms();
  test_boolean_operations();
  test_probabilistic_axioms();
  test_probabilistic_operations();
  test_product_axioms();
  test_product_operations();
  test_product_nested();

  return ::ogi::test::report("test_semiring");
}
