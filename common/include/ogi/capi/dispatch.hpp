#pragma once

#if __has_include(<meta>)
#include <meta>

#include <ogi/type_traits.hpp>

namespace ogi::capi {

namespace detail {

template <class Table>
consteval auto dispatch_members() {
  return std::meta::nonstatic_data_members_of(
      ^^Table, std::meta::access_context::unchecked());
}

template <class Table>
consteval size_t dispatch_member_count() {
  return dispatch_members<Table>().size();
}

template <class Table, size_t I>
consteval std::meta::info dispatch_member() {
  return dispatch_members<Table>()[I];
}

}  // namespace detail

// clang-format off
template <class Table, class Loader>
void load_dispatch(Table& table, Loader&& loader) noexcept {
  constexpr auto count = detail::dispatch_member_count<Table>();
  [&]<size_t... I>() {
    ((table.[:detail::dispatch_member<Table, I>():] =
          reinterpret_cast<[:std::meta::type_of(detail::dispatch_member<Table, I>()):] >(
              loader(std::meta::identifier_of(detail::dispatch_member<Table, I>()).data()))),
     ...);
  }.template operator()<__integer_pack(count)...>();
}
// clang-format on

}  // namespace ogi::capi

#endif  // __has_include(<meta>)
