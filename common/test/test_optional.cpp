#include <ogi/new.hpp>
#include <ogi/optional.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

// ── helpers ───────────────────────────────────────────────────────────

static int dtor_count = 0;
static int assign_count = 0;

struct tracked {
  int val;
  explicit tracked(int v) noexcept : val{v} {}
  tracked(const tracked& o) noexcept : val{o.val} {}
  tracked(tracked&& o) noexcept : val{o.val} { o.val = -1; }
  tracked& operator=(const tracked& o) noexcept {
    val = o.val;
    ++assign_count;
    return *this;
  }
  tracked& operator=(tracked&& o) noexcept {
    val = o.val;
    o.val = -1;
    ++assign_count;
    return *this;
  }
  ~tracked() { ++dtor_count; }
};

// ── tests ─────────────────────────────────────────────────────────────

static void test_default_construct() {
  ogi::optional<int> o;
  CHECK(!o.has_value());
  CHECK(!o);
  printf("  default_construct: ok\n");
}

static void test_nullopt_construct() {
  ogi::optional<int> o{ogi::nullopt};
  CHECK(!o.has_value());
  printf("  nullopt_construct: ok\n");
}

static void test_value_construct() {
  ogi::optional<int> o{42};
  CHECK(o.has_value());
  CHECK(*o == 42);
  CHECK(o.value() == 42);
  printf("  value_construct: ok\n");
}

static void test_copy_construct() {
  ogi::optional<int> a{7};
  ogi::optional<int> b{a};
  CHECK(b.has_value());
  CHECK(*b == 7);

  ogi::optional<int> empty;
  ogi::optional<int> c{empty};
  CHECK(!c.has_value());
  printf("  copy_construct: ok\n");
}

static void test_move_construct() {
  ogi::optional<tracked> a{tracked{99}};
  dtor_count = 0;
  ogi::optional<tracked> b{ogi::move(a)};
  CHECK(b.has_value());
  CHECK(b->val == 99);
  // source remains engaged but moved-from
  CHECK(a.has_value());
  CHECK(a->val == -1);
  printf("  move_construct: ok\n");
}

static void test_nullopt_assign_destroys() {
  dtor_count = 0;
  {
    ogi::optional<tracked> o{tracked{1}};
    dtor_count = 0;  // reset after construction temporaries
    o = ogi::nullopt;
    CHECK(!o.has_value());
    CHECK(dtor_count == 1);
  }
  printf("  nullopt_assign_destroys: ok\n");
}

static void test_copy_assign_engaged_to_engaged() {
  ogi::optional<tracked> a{tracked{10}};
  ogi::optional<tracked> b{tracked{20}};
  assign_count = 0;
  dtor_count = 0;
  a = b;
  CHECK(a.has_value());
  CHECK(a->val == 20);
  // Must use assignment, not destroy+reconstruct
  CHECK(assign_count == 1);
  CHECK(dtor_count == 0);
  printf("  copy_assign_engaged_to_engaged: ok\n");
}

static void test_move_assign_engaged_to_engaged() {
  ogi::optional<tracked> a{tracked{10}};
  ogi::optional<tracked> b{tracked{20}};
  assign_count = 0;
  dtor_count = 0;
  a = ogi::move(b);
  CHECK(a.has_value());
  CHECK(a->val == 20);
  CHECK(assign_count == 1);
  CHECK(dtor_count == 0);
  printf("  move_assign_engaged_to_engaged: ok\n");
}

static void test_copy_assign_disengaged_to_engaged() {
  ogi::optional<int> a;
  ogi::optional<int> b{5};
  a = b;
  CHECK(a.has_value());
  CHECK(*a == 5);
  printf("  copy_assign_disengaged_to_engaged: ok\n");
}

static void test_copy_assign_engaged_to_disengaged() {
  ogi::optional<int> a{5};
  ogi::optional<int> b;
  a = b;
  CHECK(!a.has_value());
  printf("  copy_assign_engaged_to_disengaged: ok\n");
}

static void test_self_copy_assign() {
  ogi::optional<int> a{42};
  auto& ref = a;
  a = ref;
  CHECK(a.has_value());
  CHECK(*a == 42);
  printf("  self_copy_assign: ok\n");
}

static void test_self_move_assign() {
  ogi::optional<int> a{42};
  a = ogi::move(a);
  CHECK(a.has_value());
  CHECK(*a == 42);
  printf("  self_move_assign: ok\n");
}

static void test_emplace_after_reset() {
  ogi::optional<int> o{1};
  o.reset();
  CHECK(!o.has_value());
  o.emplace(99);
  CHECK(o.has_value());
  CHECK(*o == 99);
  printf("  emplace_after_reset: ok\n");
}

static void test_emplace_while_engaged() {
  dtor_count = 0;
  ogi::optional<tracked> o{tracked{1}};
  dtor_count = 0;
  o.emplace(42);
  CHECK(o.has_value());
  CHECK(o->val == 42);
  // emplace calls reset first, which destroys old value
  CHECK(dtor_count == 1);
  printf("  emplace_while_engaged: ok\n");
}

static void test_value_or_engaged() {
  ogi::optional<int> o{42};
  CHECK(o.value_or(0) == 42);
  printf("  value_or_engaged: ok\n");
}

static void test_value_or_disengaged() {
  ogi::optional<int> o;
  CHECK(o.value_or(99) == 99);
  printf("  value_or_disengaged: ok\n");
}

static void test_value_rvalue() {
  ogi::optional<tracked> o{tracked{77}};
  tracked t = ogi::move(o).value();
  CHECK(t.val == 77);
  // source moved-from
  CHECK(o->val == -1);
  printf("  value_rvalue: ok\n");
}

static void test_value_or_rvalue() {
  ogi::optional<tracked> a{tracked{55}};
  tracked t = ogi::move(a).value_or(tracked{0});
  CHECK(t.val == 55);

  ogi::optional<tracked> b;
  tracked u = ogi::move(b).value_or(tracked{99});
  CHECK(u.val == 99);
  printf("  value_or_rvalue: ok\n");
}

static void test_deref_rvalue() {
  ogi::optional<tracked> o{tracked{33}};
  tracked t = *ogi::move(o);
  CHECK(t.val == 33);
  printf("  deref_rvalue: ok\n");
}

static void test_arrow() {
  struct point {
    int x, y;
  };
  ogi::optional<point> o{point{1, 2}};
  CHECK(o->x == 1);
  CHECK(o->y == 2);

  const ogi::optional<point> co{point{3, 4}};
  CHECK(co->x == 3);
  printf("  arrow: ok\n");
}

static void test_trivial_type() {
  // optional<int> should work without issues for trivially destructible T
  ogi::optional<int> a;
  CHECK(!a);
  a.emplace(10);
  CHECK(*a == 10);
  a.reset();
  CHECK(!a);
  a = ogi::optional<int>{20};
  CHECK(*a == 20);
  printf("  trivial_type: ok\n");
}

static void test_bool_conversion() {
  ogi::optional<int> a;
  CHECK(!a);
  a.emplace(0);
  CHECK(static_cast<bool>(a));  // engaged even if value is 0
  printf("  bool_conversion: ok\n");
}

// ── main ──────────────────────────────────────────────────────────────

int main() {
  printf("test_optional:\n");

  test_default_construct();
  test_nullopt_construct();
  test_value_construct();
  test_copy_construct();
  test_move_construct();
  test_nullopt_assign_destroys();
  test_copy_assign_engaged_to_engaged();
  test_move_assign_engaged_to_engaged();
  test_copy_assign_disengaged_to_engaged();
  test_copy_assign_engaged_to_disengaged();
  test_self_copy_assign();
  test_self_move_assign();
  test_emplace_after_reset();
  test_emplace_while_engaged();
  test_value_or_engaged();
  test_value_or_disengaged();
  test_value_rvalue();
  test_value_or_rvalue();
  test_deref_rvalue();
  test_arrow();
  test_trivial_type();
  test_bool_conversion();

  return ::ogi::test::report("test_optional");
}
