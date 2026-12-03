#pragma once

#include <ogi/magic/bit.hpp>
#include <ogi/magic/cstddef.hpp>
#include <ogi/magic/cstdint.hpp>
#include <ogi/magic/type_traits.hpp>

namespace ogi {

// ── Re-export magic type traits ─────────────────────────────────────

using magic::has_virtual_destructor_v;
using magic::is_abstract_v;
using magic::is_aggregate_v;
using magic::is_base_of_v;
using magic::is_class_v;
using magic::is_constructible_v;
using magic::is_convertible_v;
using magic::is_empty_v;
using magic::is_enum_v;
using magic::is_final_v;
using magic::is_layout_compatible_v;
using magic::is_nothrow_assignable_v;
using magic::is_nothrow_constructible_v;
using magic::is_polymorphic_v;
using magic::is_trivial_v;
using magic::is_trivially_assignable_v;
using magic::is_trivially_constructible_v;
using magic::is_trivially_copyable_v;
using magic::is_trivially_destructible_v;
using magic::is_union_v;
using magic::underlying_type_t;

// ── Re-export cstddef types ─────────────────────────────────────────

using magic::byte;
using magic::nullptr_t;
using magic::ptrdiff_t;
using magic::size_t;

// ── Re-export cstdint types ─────────────────────────────────────────

using magic::int16_t;
using magic::int32_t;
using magic::int64_t;
using magic::int8_t;
using magic::intmax_t;
using magic::intptr_t;
using magic::uint16_t;
using magic::uint32_t;
using magic::uint64_t;
using magic::uint8_t;
using magic::uintmax_t;
using magic::uintptr_t;

// ── Re-export cstdint constants ─────────────────────────────────────

// C limit macros are preserved. Re-export legacy namespace constants only
// while their identical macro names are absent at this header boundary.
#ifndef INT16_MAX
using magic::INT16_MAX;
#endif
#ifndef INT16_MIN
using magic::INT16_MIN;
#endif
#ifndef INT32_MAX
using magic::INT32_MAX;
#endif
#ifndef INT32_MIN
using magic::INT32_MIN;
#endif
#ifndef INT64_MAX
using magic::INT64_MAX;
#endif
#ifndef INT64_MIN
using magic::INT64_MIN;
#endif
#ifndef INT8_MAX
using magic::INT8_MAX;
#endif
#ifndef INT8_MIN
using magic::INT8_MIN;
#endif
#ifndef INTMAX_MAX
using magic::INTMAX_MAX;
#endif
#ifndef INTMAX_MIN
using magic::INTMAX_MIN;
#endif
#ifndef INTPTR_MAX
using magic::INTPTR_MAX;
#endif
#ifndef INTPTR_MIN
using magic::INTPTR_MIN;
#endif
#ifndef UINT16_MAX
using magic::UINT16_MAX;
#endif
#ifndef UINT32_MAX
using magic::UINT32_MAX;
#endif
#ifndef UINT64_MAX
using magic::UINT64_MAX;
#endif
#ifndef UINT8_MAX
using magic::UINT8_MAX;
#endif
#ifndef UINTMAX_MAX
using magic::UINTMAX_MAX;
#endif
#ifndef UINTPTR_MAX
using magic::UINTPTR_MAX;
#endif

// ── Re-export cstddef functions ─────────────────────────────────────

using magic::launder;
using magic::memcpy;
using magic::memmove;
using magic::memset;
using magic::trap;
using magic::unreachable;

// ── Re-export bit functions ─────────────────────────────────────────

using magic::bit_cast;
using magic::bit_width;
using magic::bswap;
using magic::countl_zero;
using magic::countr_zero;
using magic::find_first_set;
using magic::parity;
using magic::popcount;

// ── GCC builtins that work ──────────────────────────────────────────

template <class T, class U>
inline constexpr bool is_same_v = magic::is_same_v<T, U>;

// ── Type transformations ─────────────────────────────────────────────
// Use struct-based implementations: GCC rejects __remove_reference
// in function signatures ("use library traits instead").

namespace detail {

template <class T>
struct remove_reference {
  using type = T;
};
template <class T>
struct remove_reference<T&> {
  using type = T;
};
template <class T>
struct remove_reference<T&&> {
  using type = T;
};

template <class T>
struct remove_cv {
  using type = T;
};
template <class T>
struct remove_cv<const T> {
  using type = T;
};
template <class T>
struct remove_cv<volatile T> {
  using type = T;
};
template <class T>
struct remove_cv<const volatile T> {
  using type = T;
};

template <class T>
struct remove_pointer {
  using type = T;
};
template <class T>
struct remove_pointer<T*> {
  using type = T;
};
template <class T>
struct remove_pointer<T* const> {
  using type = T;
};
template <class T>
struct remove_pointer<T* volatile> {
  using type = T;
};
template <class T>
struct remove_pointer<T* const volatile> {
  using type = T;
};

}  // namespace detail

template <class T>
using remove_reference_t = typename detail::remove_reference<T>::type;

template <class T>
using remove_cv_t = typename detail::remove_cv<T>::type;

template <class T>
using remove_pointer_t = typename detail::remove_pointer<T>::type;

template <class T>
using remove_cvref_t = typename detail::remove_cv<
    typename detail::remove_reference<T>::type>::type;

// ── Array type traits ───────────────────────────────────────────────

namespace detail {

template <class T>
struct remove_extent {
  using type = T;
};
template <class T>
struct remove_extent<T[]> {
  using type = T;
};
template <class T, size_t N>
struct remove_extent<T[N]> {
  using type = T;
};

}  // namespace detail

template <class T>
using remove_extent_t = typename detail::remove_extent<T>::type;

template <class T>
inline constexpr bool is_unbounded_array_v = false;
template <class T>
inline constexpr bool is_unbounded_array_v<T[]> = true;

// ── Type categories (partial specializations) ───────────────────────

template <class T>
inline constexpr bool is_void_v = false;
template <>
inline constexpr bool is_void_v<void> = true;
template <>
inline constexpr bool is_void_v<const void> = true;
template <>
inline constexpr bool is_void_v<volatile void> = true;
template <>
inline constexpr bool is_void_v<const volatile void> = true;

template <class T>
inline constexpr bool is_pointer_v = false;
template <class T>
inline constexpr bool is_pointer_v<T*> = true;
template <class T>
inline constexpr bool is_pointer_v<T* const> = true;
template <class T>
inline constexpr bool is_pointer_v<T* volatile> = true;
template <class T>
inline constexpr bool is_pointer_v<T* const volatile> = true;

template <class T>
inline constexpr bool is_lvalue_reference_v = false;
template <class T>
inline constexpr bool is_lvalue_reference_v<T&> = true;

template <class T>
inline constexpr bool is_rvalue_reference_v = false;
template <class T>
inline constexpr bool is_rvalue_reference_v<T&&> = true;

template <class T>
inline constexpr bool is_reference_v =
    is_lvalue_reference_v<T> || is_rvalue_reference_v<T>;

template <class T>
inline constexpr bool is_const_v = false;
template <class T>
inline constexpr bool is_const_v<const T> = true;

template <class T>
inline constexpr bool is_array_v = false;
template <class T>
inline constexpr bool is_array_v<T[]> = true;
template <class T, size_t N>
inline constexpr bool is_array_v<T[N]> = true;

// is_function: a type T is a function if adding const has no effect
// and it is not a reference (only function types and references are
// immune to cv-qualification)
template <class T>
inline constexpr bool is_function_v =
    !is_const_v<const T> && !is_reference_v<T>;

template <class T>
inline constexpr bool is_object_v =
    !is_void_v<T> && !is_function_v<T> && !is_reference_v<T>;

// ── Signed / unsigned (explicit specializations) ────────────────────

namespace detail {

template <class T>
inline constexpr bool is_signed_impl = false;
template <>
inline constexpr bool is_signed_impl<signed char> = true;
template <>
inline constexpr bool is_signed_impl<short> = true;
template <>
inline constexpr bool is_signed_impl<int> = true;
template <>
inline constexpr bool is_signed_impl<long> = true;
template <>
inline constexpr bool is_signed_impl<long long> = true;
template <>
inline constexpr bool is_signed_impl<float> = true;
template <>
inline constexpr bool is_signed_impl<double> = true;
template <>
inline constexpr bool is_signed_impl<long double> = true;

template <class T>
inline constexpr bool is_unsigned_impl = false;
template <>
inline constexpr bool is_unsigned_impl<bool> = true;
template <>
inline constexpr bool is_unsigned_impl<unsigned char> = true;
template <>
inline constexpr bool is_unsigned_impl<unsigned short> = true;
template <>
inline constexpr bool is_unsigned_impl<unsigned int> = true;
template <>
inline constexpr bool is_unsigned_impl<unsigned long> = true;
template <>
inline constexpr bool is_unsigned_impl<unsigned long long> = true;
template <>
inline constexpr bool is_unsigned_impl<char8_t> = true;
template <>
inline constexpr bool is_unsigned_impl<char16_t> = true;
template <>
inline constexpr bool is_unsigned_impl<char32_t> = true;

template <class T>
inline constexpr bool is_integral_impl = false;
template <>
inline constexpr bool is_integral_impl<bool> = true;
template <>
inline constexpr bool is_integral_impl<char> = true;
template <>
inline constexpr bool is_integral_impl<signed char> = true;
template <>
inline constexpr bool is_integral_impl<unsigned char> = true;
template <>
inline constexpr bool is_integral_impl<short> = true;
template <>
inline constexpr bool is_integral_impl<unsigned short> = true;
template <>
inline constexpr bool is_integral_impl<int> = true;
template <>
inline constexpr bool is_integral_impl<unsigned int> = true;
template <>
inline constexpr bool is_integral_impl<long> = true;
template <>
inline constexpr bool is_integral_impl<unsigned long> = true;
template <>
inline constexpr bool is_integral_impl<long long> = true;
template <>
inline constexpr bool is_integral_impl<unsigned long long> = true;
template <>
inline constexpr bool is_integral_impl<wchar_t> = true;
template <>
inline constexpr bool is_integral_impl<char8_t> = true;
template <>
inline constexpr bool is_integral_impl<char16_t> = true;
template <>
inline constexpr bool is_integral_impl<char32_t> = true;

}  // namespace detail

template <class T>
inline constexpr bool is_signed_v = detail::is_signed_impl<remove_cv_t<T>>;

template <class T>
inline constexpr bool is_unsigned_v = detail::is_unsigned_impl<remove_cv_t<T>>;

template <class T>
inline constexpr bool is_integral_v = detail::is_integral_impl<remove_cv_t<T>>;

template <class T>
inline constexpr bool is_nothrow_move_constructible_v =
    is_nothrow_constructible_v<T, T&&>;

// ── make_unsigned / make_signed ─────────────────────────────────────

namespace detail {

template <class T>
struct make_unsigned_impl;
template <>
struct make_unsigned_impl<char> {
  using type = unsigned char;
};
template <>
struct make_unsigned_impl<signed char> {
  using type = unsigned char;
};
template <>
struct make_unsigned_impl<short> {
  using type = unsigned short;
};
template <>
struct make_unsigned_impl<int> {
  using type = unsigned int;
};
template <>
struct make_unsigned_impl<long> {
  using type = unsigned long;
};
template <>
struct make_unsigned_impl<long long> {
  using type = unsigned long long;
};
template <>
struct make_unsigned_impl<unsigned char> {
  using type = unsigned char;
};
template <>
struct make_unsigned_impl<unsigned short> {
  using type = unsigned short;
};
template <>
struct make_unsigned_impl<unsigned int> {
  using type = unsigned int;
};
template <>
struct make_unsigned_impl<unsigned long> {
  using type = unsigned long;
};
template <>
struct make_unsigned_impl<unsigned long long> {
  using type = unsigned long long;
};

template <class T>
struct make_signed_impl;
template <>
struct make_signed_impl<char> {
  using type = signed char;
};
template <>
struct make_signed_impl<signed char> {
  using type = signed char;
};
template <>
struct make_signed_impl<short> {
  using type = short;
};
template <>
struct make_signed_impl<int> {
  using type = int;
};
template <>
struct make_signed_impl<long> {
  using type = long;
};
template <>
struct make_signed_impl<long long> {
  using type = long long;
};
template <>
struct make_signed_impl<unsigned char> {
  using type = signed char;
};
template <>
struct make_signed_impl<unsigned short> {
  using type = short;
};
template <>
struct make_signed_impl<unsigned int> {
  using type = int;
};
template <>
struct make_signed_impl<unsigned long> {
  using type = long;
};
template <>
struct make_signed_impl<unsigned long long> {
  using type = long long;
};

}  // namespace detail

template <class T>
using make_unsigned_t =
    typename detail::make_unsigned_impl<remove_cv_t<T>>::type;

template <class T>
using make_signed_t = typename detail::make_signed_impl<remove_cv_t<T>>::type;

// ── conditional ─────────────────────────────────────────────────────

template <bool B, class T, class F>
struct conditional {
  using type = T;
};

template <class T, class F>
struct conditional<false, T, F> {
  using type = F;
};

template <bool B, class T, class F>
using conditional_t = typename conditional<B, T, F>::type;

// ── enable_if ───────────────────────────────────────────────────────

template <bool B, class T = void>
struct enable_if {};

template <class T>
struct enable_if<true, T> {
  using type = T;
};

template <bool B, class T = void>
using enable_if_t = typename enable_if<B, T>::type;

// ── integral_constant ───────────────────────────────────────────────

template <class T, T V>
struct integral_constant {
  static constexpr T value = V;
  using value_type = T;
  using type = integral_constant;
  constexpr operator value_type() const noexcept { return value; }
  constexpr value_type operator()() const noexcept { return value; }
};

using true_type = integral_constant<bool, true>;
using false_type = integral_constant<bool, false>;

// ── constant_wrapper ───────────────────────────────────────────────

template <auto V>
struct constant_wrapper {
  using type = decltype(V);
  static constexpr type value = V;
};

template <auto V>
using cw = constant_wrapper<V>;

// ── is_invocable_r_v ────────────────────────────────────────────────

namespace detail {

template <class R, class T>
concept converts_to_r = is_void_v<R> || is_convertible_v<T, R>;

}  // namespace detail

template <class R, class Fn, class... Args>
inline constexpr bool is_invocable_r_v = requires(Fn fn, Args... args) {
  requires detail::converts_to_r<R, decltype(static_cast<Fn&&>(fn)(
                                        static_cast<Args&&>(args)...))>;
};

// ── is_nothrow_invocable_r_v ────────────────────────────────────────
//
// Same shape as `is_invocable_r_v` plus a `noexcept(expr)` check on
// the call expression: true iff `Fn(Args...)` is a well-formed call
// whose result converts to `R` AND whose call expression is
// non-throwing.  Used by `function_ref<Ret(Args...) noexcept>` to
// constrain its constructor to callables that won't throw.
//
// Caveat: this checks that the call itself is `noexcept`, not that
// the implicit conversion from the call's result type to `R` is
// nothrow.  For primitive and pointer types the conversion is
// inherently nothrow; user-defined conversions that could throw
// would cause the `function_ref` trampoline to terminate at runtime
// rather than fail to compile.  Tighten here if that edge case ever
// surfaces.

template <class R, class Fn, class... Args>
inline constexpr bool is_nothrow_invocable_r_v = requires(Fn fn, Args... args) {
  requires detail::converts_to_r<R, decltype(static_cast<Fn&&>(fn)(
                                        static_cast<Args&&>(args)...))>;
  requires noexcept(static_cast<Fn&&>(fn)(static_cast<Args&&>(args)...));
};

}  // namespace ogi
