#include <ogi/magic/type_traits.hpp>

#include <stdio.h>
#include <stdlib.h>

using namespace ogi::magic;

struct Empty {};
struct WithData {
  int x;
};
struct Base {
  virtual void f() {}
};
struct Derived : Base {};
struct Unrelated {};
struct Abstract {
  virtual void f() = 0;
};
struct Concrete {};
struct Final final {};
struct Aggregate {
  int a;
  double b;
};
class PrivateCtor {
  PrivateCtor() {}

 public:
  static PrivateCtor make() { return PrivateCtor(); }
};
struct WithVirtualDtor {
  virtual ~WithVirtualDtor() {}
};
struct PlainDtor {};
union MyUnion {
  int i;
  float f;
};
enum MyEnum : int { A, B };
enum class ScopedEnum : unsigned char { X, Y };

struct UserCtor {
  UserCtor() {}
};
struct UserCopy {
  UserCopy(const UserCopy&) {}
  UserCopy() = default;
};
struct UserAssign {
  UserAssign& operator=(const UserAssign&) { return *this; }
};
struct UserDtor {
  ~UserDtor() {}
};

struct LayoutA {
  int x;
  double y;
};
struct LayoutB {
  int x;
  double y;
};
struct LayoutC {
  double x;
  int y;
};

struct ThrowCtor {
  ThrowCtor() noexcept(false) { throw 0; }
};
struct ThrowAssign {
  ThrowAssign& operator=(const ThrowAssign&) noexcept(false) { throw 0; }
};

// is_class_v
static_assert(is_class_v<Empty>);
static_assert(!is_class_v<int>);

// is_union_v
static_assert(is_union_v<MyUnion>);
static_assert(!is_union_v<Empty>);

// is_enum_v
static_assert(is_enum_v<MyEnum>);
static_assert(!is_enum_v<int>);

// is_abstract_v
static_assert(is_abstract_v<Abstract>);
static_assert(!is_abstract_v<Concrete>);

// is_polymorphic_v
static_assert(is_polymorphic_v<Base>);
static_assert(!is_polymorphic_v<Concrete>);

// is_aggregate_v
static_assert(is_aggregate_v<Aggregate>);
static_assert(!is_aggregate_v<PrivateCtor>);

// is_trivial_v
static_assert(is_trivial_v<int>);
static_assert(!is_trivial_v<UserCtor>);

// is_empty_v
static_assert(is_empty_v<Empty>);
static_assert(!is_empty_v<WithData>);

// is_final_v
static_assert(is_final_v<Final>);
static_assert(!is_final_v<Empty>);

// is_trivially_copyable_v
static_assert(is_trivially_copyable_v<int>);
static_assert(!is_trivially_copyable_v<UserCopy>);

// is_trivially_constructible_v
static_assert(is_trivially_constructible_v<int>);
static_assert(!is_trivially_constructible_v<UserCtor>);

// is_trivially_assignable_v
static_assert(is_trivially_assignable_v<int&, int>);
static_assert(!is_trivially_assignable_v<UserAssign&, const UserAssign&>);

// is_trivially_destructible_v
static_assert(is_trivially_destructible_v<int>);
static_assert(!is_trivially_destructible_v<UserDtor>);

// has_virtual_destructor_v
static_assert(has_virtual_destructor_v<WithVirtualDtor>);
static_assert(!has_virtual_destructor_v<PlainDtor>);

// is_base_of_v
static_assert(is_base_of_v<Base, Derived>);
static_assert(!is_base_of_v<Base, Unrelated>);

// is_layout_compatible_v
static_assert(is_layout_compatible_v<LayoutA, LayoutB>);
static_assert(!is_layout_compatible_v<LayoutA, LayoutC>);

// is_convertible_v
static_assert(is_convertible_v<int, long>);
static_assert(!is_convertible_v<int*, int>);

// is_nothrow_constructible_v
static_assert(is_nothrow_constructible_v<int>);
static_assert(!is_nothrow_constructible_v<ThrowCtor>);

// is_nothrow_assignable_v
static_assert(is_nothrow_assignable_v<int&, int>);
static_assert(!is_nothrow_assignable_v<ThrowAssign&, const ThrowAssign&>);

// underlying_type_t
static_assert(__is_same(underlying_type_t<ScopedEnum>, unsigned char));

int main() {
  printf("PASS: type_traits\n");
  return EXIT_SUCCESS;
}
