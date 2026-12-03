#pragma once

#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── io_result ────────────────────────────────────────────────────
//
// Error-carrying result for I/O operations.  Plain errno-style
// int error code (freestanding).  Variadic inline value storage.

namespace detail {

template <size_t I, class... Ts>
struct io_result_storage;

template <size_t I>
struct io_result_storage<I> {};

template <size_t I, class T, class... Rest>
struct io_result_storage<I, T, Rest...> {
  T value_;
  [[no_unique_address]] io_result_storage<I + 1, Rest...> rest_;

  template <size_t J>
  auto& get() noexcept {
    if constexpr (J == I)
      return value_;
    else
      return rest_.template get<J>();
  }

  template <size_t J>
  auto const& get() const noexcept {
    if constexpr (J == I)
      return value_;
    else
      return rest_.template get<J>();
  }
};

}  // namespace detail

template <class... Ts>
struct io_result {
  int ec;
  [[no_unique_address]] detail::io_result_storage<0, Ts...> storage_;
  resource_errc resource{resource_errc::none};

  explicit operator bool() const noexcept {
    return ec == 0 && resource == resource_errc::none;
  }

  template <size_t I>
  auto& get() noexcept {
    return storage_.template get<I>();
  }

  template <size_t I>
  auto const& get() const noexcept {
    return storage_.template get<I>();
  }
};

template <>
struct io_result<> {
  int ec;
  resource_errc resource{resource_errc::none};
  explicit operator bool() const noexcept {
    return ec == 0 && resource == resource_errc::none;
  }
};

}  // namespace ogi
