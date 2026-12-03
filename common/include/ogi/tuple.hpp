#pragma once

#include <ogi/index_sequence.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

#include <meta>

namespace ogi {

// ── tuple ───────────────────────────────────────────────────────────
//
// Heterogeneous flat storage via P2996 define_aggregate.
// No recursion, no head/tail — a single flat struct with one
// member per Ts, accessed by splicing the I-th reflected member.
//
// Storage is an aggregate generated at compile time.  tuple itself
// is an aggregate (one member: data), so brace-elided construction
// works: tuple<int, double>{1, 2.0}.

namespace detail {

consteval std::string tuple_field_name(size_t i) {
  std::string s = "_";
  if (i == 0) { s += '0'; return s; }
  char digits[20];
  int n = 0;
  size_t v = i;
  while (v > 0) {
    digits[n++] = static_cast<char>('0' + (v % 10));
    v /= 10;
  }
  for (int j = n - 1; j >= 0; --j) s += digits[j];
  return s;
}

template <typename... Ts>
consteval void define_tuple_storage(std::meta::info target) {
  std::vector<std::meta::info> specs;
  size_t i = 0;
  (specs.push_back(std::meta::data_member_spec(
      ^^Ts, {.name = tuple_field_name(i++)})), ...);
  std::meta::define_aggregate(target, specs);
}

consteval std::meta::info tuple_nth(std::meta::info r, size_t n) {
  return std::meta::nonstatic_data_members_of(
      r, std::meta::access_context::unchecked())[n];
}

}  // namespace detail

template <typename... Ts>
struct tuple {
  struct storage;
  consteval { detail::define_tuple_storage<Ts...>(^^storage); }
  storage data;

  constexpr bool operator==(tuple const& o) const {
    return [&]<size_t... Is>(index_sequence<Is...>) {
      return ((data.[:detail::tuple_nth(^^storage, Is):] ==
               o.data.[:detail::tuple_nth(^^storage, Is):]) && ...);
    }(make_index_sequence<sizeof...(Ts)>{});
  }
};

// ── get ─────────────────────────────────────────────────────────────

template <size_t I, typename... Ts>
constexpr auto& get(tuple<Ts...>& t) noexcept {
  return t.data.[:detail::tuple_nth(^^typename tuple<Ts...>::storage, I):];
}

template <size_t I, typename... Ts>
constexpr auto const& get(tuple<Ts...> const& t) noexcept {
  return t.data.[:detail::tuple_nth(^^typename tuple<Ts...>::storage, I):];
}

template <size_t I, typename... Ts>
constexpr auto&& get(tuple<Ts...>&& t) noexcept {
  return ogi::move(
      t.data.[:detail::tuple_nth(^^typename tuple<Ts...>::storage, I):]);
}

// ── tuple_size / tuple_element (project-local) ──────────────────────

template <typename T>
struct tuple_size;

template <typename... Ts>
struct tuple_size<tuple<Ts...>> {
  static constexpr size_t value = sizeof...(Ts);
};

template <size_t I, typename T>
struct tuple_element;

template <size_t I, typename... Ts>
struct tuple_element<I, tuple<Ts...>> {
  using type = Ts...[I];
};

template <size_t I, typename T>
using tuple_element_t = typename tuple_element<I, T>::type;

// ── CTAD ────────────────────────────────────────────────────────────

template <typename... Ts>
tuple(Ts...) -> tuple<Ts...>;

// ── make_tuple ──────────────────────────────────────────────────────

template <typename... Ts>
constexpr auto make_tuple(Ts&&... vs) -> tuple<remove_cvref_t<Ts>...> {
  return {ogi::forward<Ts>(vs)...};
}

}  // namespace ogi

// ── structured binding support (std tuple protocol) ─────────────────

namespace std {

template <class>
struct tuple_size;
template <decltype(sizeof(int)), class>
struct tuple_element;

template <class... Ts>
struct tuple_size<ogi::tuple<Ts...>> {
  static constexpr decltype(sizeof(int)) value = sizeof...(Ts);
};

template <class... Ts>
struct tuple_size<ogi::tuple<Ts...> const>
    : tuple_size<ogi::tuple<Ts...>> {};

template <decltype(sizeof(int)) I, class... Ts>
struct tuple_element<I, ogi::tuple<Ts...>> {
  using type = Ts...[I];
};

template <decltype(sizeof(int)) I, class... Ts>
struct tuple_element<I, ogi::tuple<Ts...> const> {
  using type = Ts...[I] const;
};

}  // namespace std
