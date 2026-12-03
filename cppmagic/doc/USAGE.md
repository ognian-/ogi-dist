# cppmagic Usage

cppmagic is a freestanding C++ header-only library that wraps GCC trunk
compiler builtins. It provides the minimal set of headers needed to replace
libstdc++ headers for C++26 freestanding code, including P2996 reflection
support via `<meta>`.

## Requirements

- GCC trunk with `-std=c++26 -freflection` support.
- CMake 3.31 or newer when consumed through this repository/package.

## Quick start with CMake

From an installed `libogi` package:

```cmake
find_package(Ogi REQUIRED CONFIG)

add_executable(my_tool main.cpp)
target_link_libraries(my_tool PRIVATE ogi::cppmagic)
```

When vendoring this repository:

```cmake
add_subdirectory(path/to/libogi)

add_executable(my_tool main.cpp)
target_link_libraries(my_tool PRIVATE ogi::cppmagic)
```

Configure with a GCC trunk compiler and, for installed packages, the install
prefix:

```sh
cmake -S . -B build/cppmagic-deb \
  -DCMAKE_CXX_COMPILER=$HOME/install/gcc-trunk/bin/g++ \
  -DCMAKE_PREFIX_PATH=/path/to/libogi-install \
  -DCMAKE_BUILD_TYPE=Debug
cmake --build build/cppmagic-deb
```

`ogi::cppmagic` is an interface/header-only target. Depending on it adds:

- `cppmagic/include` to the include path.
- the C++26 compile-feature requirement.
- `-freflection` for GNU C++ compilers.
- `-nostdinc++` for GNU C++ compilers.

No library archive is produced and no `-l` flags are added by `ogi::cppmagic`.
C system headers (`<stdio.h>`, `<stdlib.h>`, etc.) remain available.
This establishes header independence, not a final-link policy. Link
`ogi::strict` as well when the executable must use the audited no-hosted-C++
runtime boundary; link the mutually exclusive `ogi::hosted` policy only when
explicit compatibility APIs require the hosted C++ ABI.

## Headers

cppmagic provides 27 headers split into two groups.

### Standard-namespace headers (in `include/`)

These headers define types in `namespace std` that the compiler recognizes by
name. They have no file extension, matching the standard `#include` spelling.

| Header | Provides |
|---|---|
| `<initializer_list>` | `std::initializer_list<E>` |
| `<new>` | `std::nothrow_t`, `std::align_val_t`, `std::destroying_delete_t`, and inline scalar/array placement new/delete |
| `<typeinfo>` | Explicit compatibility declaration of `std::type_info` (Itanium ABI layout) |
| `<exception>` | Explicit compatibility declarations for the `std::exception` hierarchy, `std::exception_ptr`, `std::current_exception`, and `std::rethrow_exception`; no out-of-line runtime definitions |
| `<compare>` | `std::partial_ordering`, `std::weak_ordering`, `std::strong_ordering`, `std::common_comparison_category` |
| `<source_location>` | `std::source_location` via `__builtin_source_location()` |
| `<coroutine>` | `std::coroutine_traits`, `std::coroutine_handle`, `std::noop_coroutine`, `std::suspend_always`, `std::suspend_never` |
| `<string_view>` | `std::basic_string_view<CharT, Traits>` (minimal) |
| `<string>` | `std::basic_string<CharT, Traits, Alloc>` (consteval-only) |
| `<vector>` | `std::vector<T, Alloc>` (consteval-only) |
| `<optional>` | `std::optional<T>` (consteval-only) |
| `<span>` | `std::span<T, Extent>` (non-owning view) |
| `<ranges>` | `std::same_as`, `std::remove_cvref_t`, `std::ranges::{begin,end,range,input_range,range_value_t}` |
| `<memory>` | `std::addressof`, `std::forward` |
| `<meta>` | C++26 P2996 reflection (`std::meta::info`, query functions, type transformations, `data_member_spec`, `define_aggregate`, `define_static_string`, `define_static_array`, `define_static_object`) |

### Internal headers (in `include/ogi/magic/`)

These headers define types in `namespace ogi::magic` or provide Itanium C++ ABI
declarations. They use `.hpp` extensions and live under the `ogi/magic/` include
prefix.

| Header | Provides |
|---|---|
| `ogi/magic/cstddef.hpp` | `size_t`, `ptrdiff_t`, `nullptr_t`, `max_align_t`, `byte` |
| `ogi/magic/cstdint.hpp` | Fixed-width integers (`int8_t` .. `int64_t`, `uint8_t` .. `uint64_t`) and limits |
| `ogi/magic/abi_stubs.hpp` | `std::allocator<T>`, `std::char_traits<CharT>` ABI name-mangling stubs |
| `ogi/magic/abi_exception_base.hpp` | Minimal exception base needed by constant-evaluation diagnostics without pulling full runtime exception ABI declarations transitively |
| `ogi/magic/abi_exception.hpp` | Explicit compatibility declarations for the `std::exception` hierarchy, `exception_ptr`, `nested_exception`, and `__cxa_*` ABI functions |
| `ogi/magic/abi_global.hpp` | Explicit compatibility declarations for allocating global `operator new/delete`, `__cxa_guard_*`, `__cxa_pure_virtual`, and `__cxa_atexit` |
| `ogi/magic/abi_typeinfo.hpp` | `std::bad_cast`, `std::bad_typeid`, `__cxxabiv1::__class_type_info` hierarchy, `__dynamic_cast` |
| `ogi/magic/atomic.hpp` | Thin wrappers around GCC `__atomic_*` builtins |
| `ogi/magic/bit.hpp` | Bit operations backed by GCC builtins (`popcount`, `bit_cast`, byte swap, etc.) |
| `ogi/magic/consteval_only.hpp` | Runtime-use diagnostics for reflection-only replacement types |
| `ogi/magic/type_traits.hpp` | Minimal trait aliases backed by GCC type-trait builtins |
| `ogi/magic/runtime_mode.hpp` | Mutually exclusive strict and hosted C++ source-policy definitions |

## Using reflection

Include `<meta>` to access P2996 reflection:

```cpp
#include <meta>

struct point { double x; double y; double z; };

template <class T>
consteval auto field_count() -> int {
    return static_cast<int>(
        std::meta::nonstatic_data_members_of(
            ^^T, std::meta::access_context::unchecked())
            .size());
}

static_assert(field_count<point>() == 3);
```

Reflection is entirely consteval — it runs at compile time and produces no
runtime overhead.

## Interaction with system headers

The `ogi::cppmagic` interface target exports `-nostdinc++`. This strips
libstdc++ include paths from the compiler's search order, so standard C++
headers like `<iostream>` are unavailable unless cppmagic provides a replacement
header. C headers from the system (`<stdio.h>`, `<stdlib.h>`, `<string.h>`,
etc.) remain available because `-nostdinc++` only affects C++ include paths.

Use `printf` / `fprintf` instead of `std::cout` / `std::cerr` for I/O.

## What is NOT provided

cppmagic deliberately omits standard library facilities that require a runtime
implementation or heavy dependencies:

- `<iostream>`, `<algorithm>`, `<map>`, `<set>`, `<unordered_map>`
- Type traits (`<type_traits>`) — use `std::meta` query functions instead
  (e.g. `std::meta::is_integral_type(^^int)`) or `ogi/magic/type_traits.hpp`
  for the small builtin-backed internal subset.

## ABI stubs

The `ogi/magic/abi_stubs.hpp` header provides `std::allocator<T>` and
`std::char_traits<CharT>` stubs shared by `<vector>`, `<string_view>`, and
`<string>`. These exist solely for ABI name-mangling compatibility — GCC's
`std::meta` intrinsics match functions by mangled name, and the mangled name of
`std::vector<std::meta::info>` includes the allocator template parameter. The
stubs are never instantiated at runtime.

The `std::vector`, `std::basic_string`, and `std::optional` provided here are
consteval-only. They work in constant expressions (where the compiler manages
memory), and attempts to instantiate them at runtime fail compilation with a
targeted diagnostic. `std::span` is a non-owning view that works at both
compile time and runtime. Runtime APIs use project-owned bounded/value types,
such as `ogi::optional`, rather than these compiler-facing replacements.
