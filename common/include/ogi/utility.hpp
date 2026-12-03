#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// ── move ────────────────────────────────────────────────────────────

template <class T>
constexpr remove_reference_t<T>&& move(T&& t) noexcept {
  return static_cast<remove_reference_t<T>&&>(t);
}

// ── forward ─────────────────────────────────────────────────────────

template <class T>
constexpr T&& forward(remove_reference_t<T>& t) noexcept {
  return static_cast<T&&>(t);
}

template <class T>
constexpr T&& forward(remove_reference_t<T>&& t) noexcept {
  static_assert(!is_lvalue_reference_v<T>, "cannot forward rvalue as lvalue");
  return static_cast<T&&>(t);
}

// ── swap ────────────────────────────────────────────────────────────

template <class T>
constexpr void swap(T& a, T& b) noexcept {
  T tmp = move(a);
  a = move(b);
  b = move(tmp);
}

template <class T, size_t N>
constexpr void swap(T (&a)[N], T (&b)[N]) noexcept {
  for (size_t i = 0; i < N; ++i) swap(a[i], b[i]);
}

// ── exchange ────────────────────────────────────────────────────────

template <class T, class U = T>
constexpr T exchange(T& obj, U&& new_val) noexcept {
  T old = move(obj);
  obj = static_cast<U&&>(new_val);
  return old;
}

// ── declval (declaration only) ──────────────────────────────────────

template <class T>
remove_reference_t<T>&& declval() noexcept;

}  // namespace ogi
