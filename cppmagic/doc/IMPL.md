# cppmagic Implementation

This document describes the internal design and implementation of
cppmagic.  For user-facing documentation see `USAGE.md`.

## Overview

cppmagic is a header-only library that provides the minimal set of
C++ headers needed to compile freestanding C++26 code with GCC trunk's
`-freflection` flag, without depending on libstdc++ headers. It targets GCC
trunk with P2996 reflection support; the reference implementation in `ostd/`
targets Clang and served as the starting point for adaptation.

The library replaces libstdc++'s headers via `-nostdinc++` (exported to
consumers through the `ogi::cppmagic` CMake interface target) and provides its
own versions of the compiler-recognized types that GCC requires.

## Build integration

```cmake
add_library(ogi_cppmagic INTERFACE)
add_library(ogi::cppmagic ALIAS ogi_cppmagic)

target_compile_features(ogi_cppmagic INTERFACE cxx_std_26)

target_compile_options(ogi_cppmagic INTERFACE
  $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-freflection>
  $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-nostdinc++>
)

target_include_directories(ogi_cppmagic INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
```

cppmagic is modeled as a CMake `INTERFACE` library. No source files are
compiled and no archive is produced. The `-nostdinc++` and `-freflection` usage
requirements propagate transitively to all targets that link `ogi::cppmagic`
(directly or through `ogi::common`), stripping libstdc++ include paths and
replacing them with cppmagic's `include/` directory.

C system headers remain available because `-nostdinc++` only affects the C++
include search path, not the C path.

## Header organization

Headers are split into two groups based on namespace and include
conventions.

### `include/` — standard-namespace headers

These are extensionless files included with the standard spelling
(e.g. `#include <vector>`).  They define types in `namespace std`
that the compiler recognizes by name and mangled signature.  Each
file uses an `OGI_MAGIC_*` include guard.

### `include/ogi/magic/` — internal headers

These are `.hpp` files included as `#include <ogi/magic/cstddef.hpp>`.
They define types in `namespace ogi::magic` (fundamental types) or
provide Itanium C++ ABI declarations (`extern "C"` functions and
`__cxxabiv1` classes).

The standard-namespace headers include the internal headers as
needed.  Users typically include only the standard-namespace headers.

## Compiler-magic types

Several types must match exact layouts that GCC hardcodes:

### `std::initializer_list<E>`

The compiler generates objects of this type for brace-init-lists.
The layout is two fields: a pointer to the first element followed by
a size.  The private constructor `(const E*, size_type)` is called by
the compiler.

### `std::type_info`

Itanium ABI layout.  The protected `name_` member stores the mangled
type name.  The virtual destructor is declared but not defined — it
is provided by the ABI runtime (libsupc++).  The `__cxxabiv1` type
hierarchy in `abi_typeinfo.hpp` inherits from `std::type_info`.

### `std::source_location`

The nested `__impl` struct has members `_M_file_name`,
`_M_function_name`, `_M_line`, `_M_column` — the exact names GCC
expects.  The `current()` static function takes a default argument of
`__builtin_source_location()`, which the compiler evaluates at the
call site.

### Comparison types

`partial_ordering`, `weak_ordering`, and `strong_ordering` are
recognized by the compiler as return types for defaulted `operator<=>`.
They use a `signed char` storage representation (-1, 0, 1) with
`partial_ordering` adding a separate `is_ordered_` bool for the
`unordered` state.  The `common_comparison_category` template
computes the common category of a parameter pack.

## ABI name-mangling compatibility

GCC's P2996 reflection intrinsics are matched by mangled name.  When
user code calls `std::meta::nonstatic_data_members_of(...)`, the
compiler looks for a function with a specific mangled signature that
includes the full template parameters of the return type.

### `std::allocator<T>` and `std::char_traits<CharT>` stubs

Both stubs live in `ogi/magic/abi_stubs.hpp` and are included by
`<vector>`, `<string_view>`, and `<string>`.

The mangled name of `std::vector<std::meta::info>` includes the
default `std::allocator<std::meta::info>` template parameter.  If the
vector were declared as `template<class T> class vector` (one
parameter), the mangled name would not match and the compiler would
not provide the intrinsic implementation.

The `std::allocator<T>` stub is a minimal struct with only a
`value_type` alias — sufficient for the mangling to match.  It is
never instantiated at runtime.  Same pattern for `std::char_traits`.

## Consteval-only standard types

### `std::vector<T, Alloc>`

Uses `new[]` / `delete[]` for storage management.  In constant
expressions, the compiler manages this memory internally — there is
no actual heap allocation.  Fully functional at compile time
(push_back, copy, move, iteration). Constructors and destruction call a
constant-evaluation guard, so runtime instantiation is a compile error rather
than an unsupported convention.

### `std::basic_string<CharT, Traits, Alloc>`

Same storage pattern as `std::vector`: `new CharT[]` / `delete[]`
managed by the compiler during constant evaluation.  Null-terminated
(allocates `cap_ + 1` elements).  The 3-parameter template
`basic_string<CharT, char_traits<CharT>, allocator<CharT>>` matches
GCC's mangled `std::string`.  Provides constructors from
`const CharT*`, `basic_string_view`, copy/move, plus `push_back`,
`append`, `operator+=`, and implicit conversion to
`basic_string_view`.
Runtime construction is rejected by the same constant-evaluation guard.

### `std::optional<T>`

Uses `new T` / `delete` for storage (single heap allocation,
compiler-managed in consteval).  The `value()` method uses
`__builtin_constexpr_diag` to emit a compile-time error when accessing
an empty optional, rather than throwing `bad_optional_access`.
Runtime construction is rejected by the same constant-evaluation guard.

### `std::span<T, Extent>`

Non-owning view over a contiguous range.  Naturally constexpr, no
allocation needed.  Works at both compile time and runtime.  Uses
`__remove_cv(T)` GCC builtin for `value_type`.

## `<ranges>` and `<memory>` headers

### `<ranges>`

Provides the minimal subset needed by the `reflection_range` concept
and `define_static_*` functions:

- `std::same_as` concept via `__is_same` builtin
- `std::remove_cvref_t` via `__remove_cvref` builtin
- `std::ranges::begin` / `end` CPOs (member-function dispatch + array)
- `std::ranges::range`, `input_range` concepts
- `iterator_t`, `sentinel_t`, `range_value_t`, `range_reference_t`

All types passed through these concepts have member `.begin()` /
`.end()` returning raw pointers.

### `<memory>`

Provides `std::addressof` via `__builtin_addressof` and
`std::forward` via `static_cast<T&&>`.  Both are needed by the
`define_static_object` function in `<meta>`.

## `<meta>` header design

The `<meta>` header is adapted from GCC's
`/path/to/gcc/include/c++/16.0.1/meta` (668 lines in the original).
It declares all the `std::meta` consteval functions that GCC
implements as compiler intrinsics.

### What is kept

- `using info = decltype(^^int)` — the reflection type
- `is_string_literal()` overloads for all character types
- `operators` enum and `operator_of` / `symbol_of`
- ~90 `consteval bool` query functions (name queries, type queries,
  member queries, access queries)
- `type_of`, `object_of`, `constant_of`, `parent_of`, `dealias`
- `template_arguments_of`, `parameters_of` (return `vector<info>`)
- `members_of`, `bases_of`, `nonstatic_data_members_of`,
  `static_data_members_of`, `subobjects_of`, `enumerators_of`
  (return `vector<info>`, take `access_context`)
- `access_context` struct with `current()`, `unprivileged()`,
  `unchecked()`, `via()`
- `member_offset` struct, `offset_of`, `size_of`, `alignment_of`,
  `bit_size_of`
- `extract<T>`, `reflect_constant`, `reflect_object`,
  `reflect_function`
- Type transformations: `remove_const` through `unwrap_ref_decay`
- `tuple_size`, `tuple_element`, `variant_size`,
  `variant_alternative`, `type_order`
- `can_substitute`, `substitute`
- Templated type queries: `is_constructible_type`,
  `is_trivially_constructible_type`,
  `is_nothrow_constructible_type`, `is_invocable_type`, etc.
- `annotations_of`, `annotations_of_with_type`
- `meta::exception` class with UTF-8 conversion helpers
- `reflection_range` concept
- `reflect_constant_string`, `reflect_constant_array`
- `data_member_options`, `data_member_spec`, `is_data_member_spec`,
  `define_aggregate`
- `define_static_string`, `define_static_array`,
  `define_static_object`

### `meta::exception` class

Matches the GCC original.  Uses `std::string` and `std::u8string`
for storage.  The `_Name` template parameter constraints use
`__is_constructible` builtin instead of `constructible_from` concept.
The `_S_exception_cvt_to_utf8` and `_S_exception_cvt_from_utf8`
helpers are declared as compiler-intrinsic special template
metafunctions.

### `reflection_range` concept

```cpp
template <class Rg>
concept reflection_range = ranges::input_range<Rg>
    && same_as<ranges::range_value_t<Rg>, info>
    && same_as<remove_cvref_t<ranges::range_reference_t<Rg>>, info>;
```

All `template<class Rg = initializer_list<info>>` parameters now use
`template<reflection_range Rg = initializer_list<info>>`, matching
the GCC original.

### `data_member_options` and `define_aggregate`

`data_member_options` stores optional name, alignment, bit width,
and `no_unique_address` flag.  The `_Name` member class uses
`__is_constructible` builtin for SFINAE instead of
`constructible_from`.  `define_aggregate` takes a `reflection_range`
of `data_member_spec` results to define a class at compile time.

### `define_static_string`, `define_static_array`, `define_static_object`

These live in `namespace std` (not `meta`) and promote consteval
values to static storage.  They use `meta::reflect_constant_string`,
`meta::reflect_constant_array`, `meta::reflect_constant`,
`std::addressof`, and `std::forward`.

### `access_context::via()` body

The `via()` body has three paths:

1. When `__cpp_exceptions` is defined, throws `std::meta::exception`
   (matching GCC's behavior with exceptions enabled)
2. When `__builtin_constexpr_diag` is available, emits a compile-time
   diagnostic
3. Fallback: `__asm__("")` to force a non-constant expression

### `reflect_constant` / `reflect_object` / `reflect_function`

Constrained with GCC builtins directly:

```cpp
template <class T>
    requires(__is_constructible(T, T))          // replaces is_copy_constructible_v<T>
consteval info reflect_constant(T);

template <class T>
    requires(!__is_function(__remove_reference(T)))  // replaces !is_function_v<remove_reference_t<T>>
consteval info reflect_object(T&);
```

## Exception and ABI headers

The three full `abi_*.hpp` headers declare types and `extern "C"` functions
from the Itanium C++ ABI. They are explicit compatibility vocabulary, not a
runtime implementation. Strict production headers do not include them
transitively, and the strict artifact gate rejects any emitted dependency on
their allocating, exception, RTTI, unwind, guard, or atexit symbols.

`abi_exception_base.hpp` is a smaller fourth ABI-shaped header used by
constant-evaluation reflection diagnostics. It declares only the language-
facing `std::exception` base. That declaration produces no strict runtime
reference in the audited instantiations; full exception-pointer and
capture/rethrow declarations remain in `abi_exception.hpp`.

The ABI headers mostly declare functions; small inline member functions are
provided where the C++ ABI expects header-defined wrappers (for example
`std::exception_ptr` copy/move/destruction). Out-of-line definitions, when an
explicit compatibility consumer uses them, must be provided by that
consumer's hosted C++ ABI/runtime. libogi does not provide a partial exception
or RTTI runtime.

### Exception hierarchy

`abi_exception.hpp` declares:

- `std::exception`, `bad_exception`, `bad_alloc`,
  `bad_array_new_length` — the standard exception classes with
  virtual destructors (defined by the ABI library)
- `std::exception_ptr` — opaque handle with ABI refcount
  management via copy/move/dtor
- `std::nested_exception` — stores an `exception_ptr` captured at
  construction
- `std::terminate`, `set_terminate`, `get_terminate`,
  `uncaught_exceptions`
- `__cxa_*` ABI functions for throw/catch machinery

### Global operators

`abi_global.hpp` declares:

- Replaceable `operator new` / `operator delete` (scalar and array,
  aligned and nothrow variants)
- `__cxa_guard_acquire` / `_release` / `_abort` for thread-safe
  static local initialization
- `__cxa_pure_virtual`, `__cxa_deleted_virtual`
- `__cxa_atexit`, `__cxa_thread_atexit`

The inline, nonallocating scalar and array placement new/delete definitions
live directly in `<new>`. Placement construction therefore does not make
allocating global ABI declarations reachable from strict transitive headers.

### Type info hierarchy

`abi_typeinfo.hpp` declares the `__cxxabiv1` RTTI class hierarchy:

- `__fundamental_type_info` — for `void`, `int`, `float`, etc.
- `__class_type_info` — classes with no bases
- `__si_class_type_info` — single public non-virtual base
- `__vmi_class_type_info` — complex inheritance
- `__pbase_type_info`, `__pointer_type_info`,
  `__pointer_to_member_type_info` — pointer types
- `__enum_type_info` — enum types
- `__dynamic_cast` ABI function

## Fundamental types

`cstddef.hpp` derives `size_t`, `ptrdiff_t`, and `nullptr_t` from
compiler expressions (`decltype(sizeof(0))`, etc.) rather than
including any system header.  `max_align_t` is a union of
`long long` and `long double`, matching the maximum fundamental
alignment.  `byte` is a `enum class : unsigned char` with all
bitwise operators defined.

`cstdint.hpp` uses GCC's predefined macros (`__INT8_TYPE__`,
`__INT8_MAX__`, etc.) to define fixed-width integer types and their
limits.  This is target-independent — the compiler provides the
correct types for each architecture.
