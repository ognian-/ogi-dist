#include <ogi/new.hpp>
#include <ogi/variant.hpp>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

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
  tracked& operator=(tracked const& o) noexcept { val = o.val; return *this; }
  tracked& operator=(tracked&& o) noexcept { val = o.val; o.val = -1; return *this; }
  bool operator==(tracked const& o) const noexcept { return val == o.val; }
  ~tracked() { ++dtor_count; }
};

// Returns true if `fn` traps (child receives a fatal signal).
template <class F>
static bool traps(F fn) {
  pid_t pid = fork();
  if (pid == 0) {
    fn();
    _exit(0);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  return WIFSIGNALED(status);
}

using var3 = ogi::variant<int, double, tracked>;

// ── 1. construction and observers ────────────────────────────────────

static void test_default_construct() {
  ogi::variant<int, double> v;
  CHECK(v.index() == 0);
  CHECK(!v.valueless());
  CHECK(v.get<0>() == 0);
  printf("  default_construct: ok\n");
}

static void test_converting_construct() {
  ogi::variant<int, double> vi{42};
  CHECK(vi.index() == 0);
  CHECK(vi.get<0>() == 42);

  ogi::variant<int, double> vd{3.14};
  CHECK(vd.index() == 1);
  CHECK(vd.get<1>() == 3.14);

  printf("  converting_construct: ok\n");
}

static void test_holds() {
  ogi::variant<int, double> v{2.71};
  CHECK(!v.holds<int>());
  CHECK(v.holds<double>());

  ogi::variant<int, double> vi{7};
  CHECK(vi.holds<int>());
  CHECK(!vi.holds<double>());

  printf("  holds: ok\n");
}

static void test_alternative_count() {
  CHECK(var3::alternative_count == 3);
  CHECK((ogi::variant<int>::alternative_count) == 1);
  printf("  alternative_count: ok\n");
}

// ── 2. get / get_if safety ───────────────────────────────────────────

static void test_get_by_index() {
  var3 v{42};
  CHECK(v.get<0>() == 42);

  var3 vd{3.14};
  CHECK(vd.get<1>() == 3.14);
  printf("  get_by_index: ok\n");
}

static void test_get_by_type() {
  var3 v{42};
  CHECK(v.get<int>() == 42);

  var3 vd{3.14};
  CHECK(vd.get<double>() == 3.14);
  printf("  get_by_type: ok\n");
}

static void test_get_wrong_index_traps() {
  CHECK(traps([] {
    var3 v{42};
    (void)v.get<1>();
  }));
  printf("  get_wrong_index_traps: ok\n");
}

static void test_get_if_active() {
  var3 v{42};
  int* p = v.get_if<0>();
  CHECK(p != nullptr);
  CHECK(*p == 42);

  int* pt = v.get_if<int>();
  CHECK(pt != nullptr);
  CHECK(*pt == 42);
  printf("  get_if_active: ok\n");
}

static void test_get_if_inactive() {
  var3 v{42};
  CHECK(v.get_if<1>() == nullptr);
  CHECK(v.get_if<double>() == nullptr);
  printf("  get_if_inactive: ok\n");
}

static void test_const_get() {
  var3 const v{3.14};
  CHECK(v.get<1>() == 3.14);
  CHECK(v.get<double>() == 3.14);

  double const* p = v.get_if<1>();
  CHECK(p != nullptr && *p == 3.14);
  CHECK(v.get_if<0>() == nullptr);
  printf("  const_get: ok\n");
}

// ── 3. copy and move semantics ───────────────────────────────────────

static void test_copy_construct() {
  var3 a{3.14};
  var3 b{a};
  CHECK(b.index() == 1);
  CHECK(b.get<1>() == 3.14);
  // original unchanged
  CHECK(a.get<1>() == 3.14);
  printf("  copy_construct: ok\n");
}

static void test_move_construct() {
  reset_counts();
  var3 a{tracked{99}};
  reset_counts();

  var3 b{ogi::move(a)};
  CHECK(b.index() == 2);
  CHECK(b.get<2>().val == 99);
  CHECK(move_count == 1);
  printf("  move_construct: ok\n");
}

static void test_copy_assign_different_alt() {
  var3 a{42};
  var3 b{3.14};
  a = b;
  CHECK(a.index() == 1);
  CHECK(a.get<1>() == 3.14);
  printf("  copy_assign_different_alt: ok\n");
}

static void test_self_assign() {
  var3 a{42};
  auto& ref = a;
  a = ref;
  CHECK(a.index() == 0);
  CHECK(a.get<0>() == 42);
  printf("  self_assign: ok\n");
}

static void test_move_assign_different_alt() {
  reset_counts();
  var3 a{42};
  var3 b{tracked{7}};
  reset_counts();

  a = ogi::move(b);
  CHECK(a.index() == 2);
  CHECK(a.get<2>().val == 7);
  CHECK(move_count == 1);
  printf("  move_assign_different_alt: ok\n");
}

static void test_self_move_assign() {
  var3 a{42};
  auto& ref = a;
  a = ogi::move(ref);
  CHECK(a.index() == 0);
  CHECK(a.get<0>() == 42);
  printf("  self_move_assign: ok\n");
}

static void test_swap() {
  var3 a{42};
  var3 b{3.14};
  a.swap(b);
  CHECK(a.index() == 1);
  CHECK(a.get<1>() == 3.14);
  CHECK(b.index() == 0);
  CHECK(b.get<0>() == 42);

  // free function via ADL
  swap(a, b);
  CHECK(a.index() == 0);
  CHECK(a.get<0>() == 42);
  CHECK(b.index() == 1);
  CHECK(b.get<1>() == 3.14);
  printf("  swap: ok\n");
}

static void test_equality() {
  var3 a{42};
  var3 b{42};
  var3 c{99};
  var3 d{3.14};
  CHECK(a == b);
  CHECK(!(a == c));
  CHECK(!(a == d));

  ogi::variant<int, double> x{3.14};
  ogi::variant<int, double> y{3.14};
  CHECK(x == y);
  printf("  equality: ok\n");
}

// ── 4. emplace ───────────────────────────────────────────────────────

static void test_emplace() {
  reset_counts();
  var3 v{tracked{1}};
  reset_counts();

  auto& ref = v.emplace<2>(tracked{42});
  // old tracked destroyed (1), temporary destroyed (1)
  CHECK(dtor_count == 2);
  CHECK(v.index() == 2);
  CHECK(ref.val == 42);
  CHECK(v.get<2>().val == 42);
  printf("  emplace: ok\n");
}

static void test_emplace_changes_alternative() {
  var3 v{42};
  CHECK(v.index() == 0);

  v.emplace<1>(2.71);
  CHECK(v.index() == 1);
  CHECK(v.get<1>() == 2.71);
  printf("  emplace_changes_alternative: ok\n");
}

static void test_emplace_ctor_dtor_counts() {
  reset_counts();
  var3 v{tracked{10}};
  reset_counts();

  v.emplace<2>(tracked{20});
  // Previous tracked destroyed (1), temporary destroyed (1)
  CHECK(dtor_count == 2);
  CHECK(v.get<2>().val == 20);
  printf("  emplace_ctor_dtor_counts: ok\n");
}

// ── 5. visit ─────────────────────────────────────────────────────────

static void test_visit_dispatch() {
  ogi::variant<int, double> vi{42};
  int which = vi.visit([](auto& val) -> int {
    if constexpr (ogi::is_same_v<ogi::remove_cvref_t<decltype(val)>, int>)
      return 0;
    else
      return 1;
  });
  CHECK(which == 0);

  ogi::variant<int, double> vd{3.14};
  which = vd.visit([](auto& val) -> int {
    if constexpr (ogi::is_same_v<ogi::remove_cvref_t<decltype(val)>, int>)
      return 0;
    else
      return 1;
  });
  CHECK(which == 1);
  printf("  visit_dispatch: ok\n");
}

static void test_visit_return_value() {
  ogi::variant<int, double> v{42};
  int result = v.visit([](auto& val) -> int {
    if constexpr (ogi::is_same_v<ogi::remove_cvref_t<decltype(val)>, int>)
      return val * 2;
    else
      return static_cast<int>(val);
  });
  CHECK(result == 84);
  printf("  visit_return_value: ok\n");
}

static void test_visit_const() {
  ogi::variant<int, double> const v{3.14};
  double result = v.visit([](auto const& val) -> double {
    return static_cast<double>(val);
  });
  CHECK(result == 3.14);
  printf("  visit_const: ok\n");
}

static void test_free_visit() {
  ogi::variant<int, double> v{42};
  int result = ogi::visit([](auto& val) -> int {
    return static_cast<int>(val);
  }, v);
  CHECK(result == 42);
  printf("  free_visit: ok\n");
}

static void test_visit_valueless_traps() {
  // Construct then force valueless via move internals is hard;
  // variant visit checks index_ < 0.  We can't easily create a
  // valueless variant through the public API since default-construct
  // always sets index 0.  Skip if no way to produce one.
  printf("  visit_valueless_traps: skipped (no public API to create valueless)\n");
}

// ── 6. destruction order ─────────────────────────────────────────────

static void test_assign_destroys_old_before_new() {
  reset_counts();
  var3 v{tracked{1}};
  reset_counts();

  // Assign a different alternative — old tracked must be destroyed.
  v = 42;
  CHECK(dtor_count == 1);
  CHECK(v.index() == 0);
  CHECK(v.get<0>() == 42);
  printf("  assign_destroys_old_before_new: ok\n");
}

static void test_destruction_on_scope_exit() {
  reset_counts();
  {
    var3 v{tracked{5}};
    reset_counts();
  }
  CHECK(dtor_count == 1);
  printf("  destruction_on_scope_exit: ok\n");
}

// ── 7. charclass integration ─────────────────────────────────────────
//
// Mirror the charclass.hpp layout (named_class / setop_class) so that
// this test lives in common/ without a compiler dependency.

struct named_class {
  ogi::uint32_t range_start;
  ogi::uint32_t range_count;
};

enum class set_op : ogi::uint8_t { set_union, set_except, set_intersect };

struct setop_class {
  set_op op;
  ogi::uint16_t a;
  ogi::uint16_t b;
};

using class_def = ogi::variant<named_class, setop_class>;

static void test_class_def_named() {
  class_def def{named_class{10, 5}};
  CHECK(def.holds<named_class>());
  CHECK(!def.holds<setop_class>());
  CHECK(def.index() == 0);

  auto const& nc = def.get<named_class>();
  CHECK(nc.range_start == 10);
  CHECK(nc.range_count == 5);
  printf("  class_def_named: ok\n");
}

static void test_class_def_setop() {
  class_def def{setop_class{set_op::set_union, 1, 2}};
  CHECK(def.holds<setop_class>());
  CHECK(!def.holds<named_class>());
  CHECK(def.index() == 1);

  auto const& sc = def.get<setop_class>();
  CHECK(sc.op == set_op::set_union);
  CHECK(sc.a == 1);
  CHECK(sc.b == 2);
  printf("  class_def_setop: ok\n");
}

static void test_class_def_reassign() {
  class_def def{named_class{0, 0}};
  CHECK(def.holds<named_class>());

  def = setop_class{set_op::set_except, 3, 4};
  CHECK(def.holds<setop_class>());
  CHECK(def.get<setop_class>().a == 3);

  def = named_class{20, 10};
  CHECK(def.holds<named_class>());
  CHECK(def.get<named_class>().range_start == 20);
  printf("  class_def_reassign: ok\n");
}

// ── main ─────────────────────────────────────────────────────────────

int main() {
  printf("test_variant:\n");

  // 1. construction and observers
  test_default_construct();
  test_converting_construct();
  test_holds();
  test_alternative_count();

  // 2. get / get_if safety
  test_get_by_index();
  test_get_by_type();
  test_get_wrong_index_traps();
  test_get_if_active();
  test_get_if_inactive();
  test_const_get();

  // 3. copy and move semantics
  test_copy_construct();
  test_move_construct();
  test_copy_assign_different_alt();
  test_move_assign_different_alt();
  test_self_assign();
  test_self_move_assign();
  test_swap();
  test_equality();

  // 4. emplace
  test_emplace();
  test_emplace_changes_alternative();
  test_emplace_ctor_dtor_counts();

  // 5. visit
  test_visit_dispatch();
  test_visit_return_value();
  test_visit_const();
  test_free_visit();
  test_visit_valueless_traps();

  // 6. destruction order
  test_assign_destroys_old_before_new();
  test_destruction_on_scope_exit();

  // 7. charclass integration
  test_class_def_named();
  test_class_def_setop();
  test_class_def_reassign();

  return ::ogi::test::report("test_variant");
}
