#pragma once

#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// ── variant ──────────────────────────────────────────────────────────
//
// Discriminated union.  Aligned char buffer + int discriminant.
// No recursive templates for storage — just placement new / destroy.

namespace detail {

template <typename... Ts>
inline constexpr size_t var_max_size = [] {
  size_t m = 1;
  ((sizeof(Ts) > m ? m = sizeof(Ts) : 0), ...);
  return m;
}();

template <typename... Ts>
inline constexpr size_t var_max_align = [] {
  size_t m = 1;
  ((alignof(Ts) > m ? m = alignof(Ts) : 0), ...);
  return m;
}();

template <size_t I, typename... Ts>
struct var_nth;

template <typename First, typename... Rest>
struct var_nth<0, First, Rest...> {
  using type = First;
};

template <size_t I, typename First, typename... Rest>
struct var_nth<I, First, Rest...> : var_nth<I - 1, Rest...> {};

template <typename T, typename... Ts>
inline constexpr int var_index_of = [] {
  static_assert((is_same_v<T, Ts> || ...), "type not in variant alternatives");
  int i = 0;
  bool found = false;
  ((is_same_v<T, Ts> ? (found = true, false)
                      : (!found ? (++i, true) : false)),
   ...);
  return i;
}();

// ── tagged visit dispatch ─────────────────────────────────────────
//
// Generic visitor dispatch for types with .tag() and .get<I>().
// Used by cell_ref; variant uses its own private member version.

template <size_t I, size_t N, typename Ref, typename Visitor>
constexpr auto visit_impl(Ref& ref, Visitor&& v) {
  if constexpr (I + 1 >= N) {
    if (ref.tag() != static_cast<int>(I)) trap();
    return static_cast<Visitor&&>(v)(ref.template get<I>());
  } else {
    if (ref.tag() == static_cast<int>(I))
      return static_cast<Visitor&&>(v)(ref.template get<I>());
    else
      return visit_impl<I + 1, N>(ref, static_cast<Visitor&&>(v));
  }
}

}  // namespace detail

template <typename... Ts>
class variant {
  static_assert(sizeof...(Ts) > 0, "variant requires at least one alternative");

  // ── storage ─────────────────────────────────────────────────────

  alignas(detail::var_max_align<Ts...>)
      char storage_[detail::var_max_size<Ts...>];
  int index_ = -1;

  // ── nth type ────────────────────────────────────────────────────

  template <size_t I>
  using nth_t = typename detail::var_nth<I, Ts...>::type;

  // ── typed pointer into storage ──────────────────────────────────

  template <size_t I>
  constexpr nth_t<I>* ptr() noexcept {
    return launder(reinterpret_cast<nth_t<I>*>(storage_));
  }

  template <size_t I>
  constexpr nth_t<I> const* ptr() const noexcept {
    return launder(reinterpret_cast<nth_t<I> const*>(storage_));
  }

  // ── destroy active member ───────────────────────────────────────

  constexpr void destroy() noexcept {
    if (index_ >= 0) destroy_impl<0>(index_);
    index_ = -1;
  }

  template <size_t I>
  constexpr void destroy_impl(int idx) noexcept {
    if constexpr (I < sizeof...(Ts)) {
      if (idx == static_cast<int>(I))
        ptr<I>()->~nth_t<I>();
      else
        destroy_impl<I + 1>(idx);
    } else {
      trap();
    }
  }

  // ── copy from another variant ───────────────────────────────────

  template <size_t I>
  constexpr void copy_from(int idx, char const* src) noexcept {
    if constexpr (I < sizeof...(Ts)) {
      if (idx == static_cast<int>(I)) {
        new (storage_) nth_t<I>(
            *launder(reinterpret_cast<nth_t<I> const*>(src)));
      } else {
        copy_from<I + 1>(idx, src);
      }
    } else {
      trap();
    }
  }

  // ── move from another variant ───────────────────────────────────

  template <size_t I>
  constexpr void move_from(int idx, char* src) noexcept {
    if constexpr (I < sizeof...(Ts)) {
      if (idx == static_cast<int>(I)) {
        new (storage_) nth_t<I>(static_cast<nth_t<I>&&>(
            *launder(reinterpret_cast<nth_t<I>*>(src))));
      } else {
        move_from<I + 1>(idx, src);
      }
    } else {
      trap();
    }
  }

  // ── equality dispatch ─────────────────────────────────────────

  template <size_t I>
  constexpr bool eq_impl(variant const& o) const noexcept {
    if constexpr (I < sizeof...(Ts)) {
      if (index_ == static_cast<int>(I))
        return *ptr<I>() == *o.template ptr<I>();
      return eq_impl<I + 1>(o);
    } else {
      return false;
    }
  }

  // ── visit dispatch ──────────────────────────────────────────────

  template <size_t I, class Self, class F>
  static constexpr decltype(auto) visit_impl(Self& self, F&& f) {
    if constexpr (I + 1 >= sizeof...(Ts)) {
      if (self.index_ != static_cast<int>(I)) trap();
      return static_cast<F&&>(f)(*self.template ptr<I>());
    } else {
      if (self.index_ == static_cast<int>(I))
        return static_cast<F&&>(f)(*self.template ptr<I>());
      else
        return visit_impl<I + 1>(self, static_cast<F&&>(f));
    }
  }

 public:
  static constexpr size_t alternative_count = sizeof...(Ts);

  // ── constructors ────────────────────────────────────────────────

  constexpr variant() noexcept : index_{0} {
    new (storage_) nth_t<0>{};
  }

  template <class T>
    requires((is_same_v<remove_cvref_t<T>, Ts> || ...) &&
             !is_same_v<remove_cvref_t<T>, variant>)
  constexpr variant(T&& val) noexcept {
    using U = remove_cvref_t<T>;
    constexpr int idx = detail::var_index_of<U, Ts...>;
    new (storage_) U(static_cast<T&&>(val));
    index_ = idx;
  }

  constexpr variant(variant const& o) noexcept : index_{o.index_} {
    if (index_ >= 0) copy_from<0>(index_, o.storage_);
  }

  constexpr variant(variant&& o) noexcept : index_{o.index_} {
    if (index_ >= 0) move_from<0>(index_, o.storage_);
  }

  // ── assignment ──────────────────────────────────────────────────

  constexpr variant& operator=(variant const& o) noexcept {
    if (this != &o) {
      destroy();
      index_ = o.index_;
      if (index_ >= 0) copy_from<0>(index_, o.storage_);
    }
    return *this;
  }

  constexpr variant& operator=(variant&& o) noexcept {
    if (this != &o) {
      destroy();
      index_ = o.index_;
      if (index_ >= 0) move_from<0>(index_, o.storage_);
    }
    return *this;
  }

  template <class T>
    requires((is_same_v<remove_cvref_t<T>, Ts> || ...) &&
             !is_same_v<remove_cvref_t<T>, variant>)
  constexpr variant& operator=(T&& val) noexcept {
    using U = remove_cvref_t<T>;
    destroy();
    constexpr int idx = detail::var_index_of<U, Ts...>;
    new (storage_) U(static_cast<T&&>(val));
    index_ = idx;
    return *this;
  }

  // ── destructor ──────────────────────────────────────────────────

  constexpr ~variant() { destroy(); }

  // ── observers ───────────────────────────────────────────────────

  constexpr int index() const noexcept { return index_; }
  constexpr bool valueless() const noexcept { return index_ < 0; }

  template <size_t I>
  constexpr nth_t<I>& get() noexcept {
    if (index_ != static_cast<int>(I)) trap();
    return *ptr<I>();
  }

  template <size_t I>
  constexpr nth_t<I> const& get() const noexcept {
    if (index_ != static_cast<int>(I)) trap();
    return *ptr<I>();
  }

  template <class T>
  constexpr T& get() noexcept {
    if (index_ != detail::var_index_of<T, Ts...>) trap();
    return *ptr<detail::var_index_of<T, Ts...>>();
  }

  template <class T>
  constexpr T const& get() const noexcept {
    if (index_ != detail::var_index_of<T, Ts...>) trap();
    return *ptr<detail::var_index_of<T, Ts...>>();
  }

  template <class T>
  constexpr bool holds() const noexcept {
    return index_ == detail::var_index_of<T, Ts...>;
  }

  template <size_t I>
  constexpr nth_t<I>* get_if() noexcept {
    return index_ == static_cast<int>(I) ? ptr<I>() : nullptr;
  }

  template <size_t I>
  constexpr nth_t<I> const* get_if() const noexcept {
    return index_ == static_cast<int>(I) ? ptr<I>() : nullptr;
  }

  template <class T>
  constexpr T* get_if() noexcept {
    constexpr int idx = detail::var_index_of<T, Ts...>;
    return index_ == idx ? ptr<idx>() : nullptr;
  }

  template <class T>
  constexpr T const* get_if() const noexcept {
    constexpr int idx = detail::var_index_of<T, Ts...>;
    return index_ == idx ? ptr<idx>() : nullptr;
  }

  // ── comparison ───────────────────────────────────────────────────

  constexpr bool operator==(variant const& o) const noexcept {
    if (index_ != o.index_) return false;
    if (index_ < 0) return true;
    return eq_impl<0>(o);
  }

  // ── swap ────────────────────────────────────────────────────────

  constexpr void swap(variant& o) noexcept {
    variant tmp = ogi::move(*this);
    *this = ogi::move(o);
    o = ogi::move(tmp);
  }

  friend constexpr void swap(variant& a, variant& b) noexcept {
    a.swap(b);
  }

  // ── emplace ─────────────────────────────────────────────────────

  template <size_t I, class... Args>
  constexpr nth_t<I>& emplace(Args&&... args) noexcept {
    destroy();
    new (storage_) nth_t<I>(static_cast<Args&&>(args)...);
    index_ = static_cast<int>(I);
    return *ptr<I>();
  }

  // ── visit ───────────────────────────────────────────────────────

  template <class F>
  constexpr decltype(auto) visit(F&& f) {
    if (index_ < 0) trap();
    return visit_impl<0>(*this, static_cast<F&&>(f));
  }

  template <class F>
  constexpr decltype(auto) visit(F&& f) const {
    if (index_ < 0) trap();
    return visit_impl<0>(*this, static_cast<F&&>(f));
  }
};

// ── free visit ──────────────────────────────────────────────────────

template <class F, class... Ts>
constexpr decltype(auto) visit(F&& f, variant<Ts...>& v) {
  return v.visit(static_cast<F&&>(f));
}

template <class F, class... Ts>
constexpr decltype(auto) visit(F&& f, variant<Ts...> const& v) {
  return v.visit(static_cast<F&&>(f));
}

}  // namespace ogi
