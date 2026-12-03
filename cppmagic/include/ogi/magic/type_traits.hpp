#ifndef OGI_MAGIC_TYPE_TRAITS_HPP
#define OGI_MAGIC_TYPE_TRAITS_HPP

namespace ogi::magic {

// Boolean trait builtins

template <class T, class U>
inline constexpr bool is_same_v = __is_same(T, U);

template <class T, class... Args>
inline constexpr bool is_constructible_v = __is_constructible(T, Args...);

template <class B, class D>
inline constexpr bool is_base_of_v = __is_base_of(B, D);

template <class T>
inline constexpr bool is_class_v = __is_class(T);

template <class T>
inline constexpr bool is_union_v = __is_union(T);

template <class T>
inline constexpr bool is_enum_v = __is_enum(T);

template <class T>
inline constexpr bool is_abstract_v = __is_abstract(T);

template <class T>
inline constexpr bool is_polymorphic_v = __is_polymorphic(T);

template <class T>
inline constexpr bool is_aggregate_v = __is_aggregate(T);

template <class T>
inline constexpr bool is_trivial_v = __is_trivial(T);

template <class T>
inline constexpr bool is_empty_v = __is_empty(T);

template <class T>
inline constexpr bool is_final_v = __is_final(T);

template <class T>
inline constexpr bool is_trivially_copyable_v = __is_trivially_copyable(T);

template <class T, class... Args>
inline constexpr bool is_trivially_constructible_v =
    __is_trivially_constructible(T, Args...);

template <class T, class U>
inline constexpr bool is_trivially_assignable_v =
    __is_trivially_assignable(T, U);

template <class T>
inline constexpr bool is_trivially_destructible_v =
    __is_trivially_destructible(T);

template <class T>
inline constexpr bool has_virtual_destructor_v = __has_virtual_destructor(T);

template <class T, class U>
inline constexpr bool is_layout_compatible_v = __is_layout_compatible(T, U);

template <class From, class To>
inline constexpr bool is_convertible_v = __is_convertible(From, To);

template <class T, class... Args>
inline constexpr bool is_nothrow_constructible_v =
    __is_nothrow_constructible(T, Args...);

template <class T, class U>
inline constexpr bool is_nothrow_assignable_v = __is_nothrow_assignable(T, U);

// Type transformation builtins

template <class T>
struct underlying_type {
  using type = __underlying_type(T);
};

template <class T>
using underlying_type_t = typename underlying_type<T>::type;

}  // namespace ogi::magic

#endif  // OGI_MAGIC_TYPE_TRAITS_HPP
