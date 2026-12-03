#pragma once

#include <ogi/index_sequence.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// Forward declaration needed by task_result_t.
template <class T, CoroTraits Traits>
class task;

// ── task_result_t ────────────────────────────────────────────────

template <class T>
struct task_result;

template <class T, CoroTraits Traits>
struct task_result<task<T, Traits>> {
  using type = T;
};

template <class T>
using task_result_t = typename task_result<remove_cvref_t<T>>::type;

namespace detail {

// ── result_pack ──────────────────────────────────────────────────
//
// Recursive heterogeneous storage for when_all results.  Uses
// anonymous unions so default construction does not initialise
// values.  Fork coroutines activate the union member via placement
// new.  Each slot carries its own validity flag, so destruction and moves only
// touch values whose lifetime has begun.
//
// Supports move construction for returning from await_resume.
// After a move, the source elements are in a valid moved-from
// state and their destructors run safely.

template <class... Ts>
struct result_pack;

template <>
struct result_pack<> {
  result_pack() noexcept = default;
  result_pack(result_pack&&) noexcept = default;
  ~result_pack() = default;

  template <size_t I>
  void get() const noexcept {}

  constexpr bool all_valid() const noexcept { return true; }
};

template <class T, class... Rest>
struct result_pack<T, Rest...> {
  union {
    T value_;
  };
  bool has_value_ = false;
  [[no_unique_address]] result_pack<Rest...> rest_;

  result_pack() noexcept {}

  result_pack(result_pack&& o) noexcept : rest_(ogi::move(o.rest_)) {
    if (o.has_value_) {
      ::new (&value_) T(ogi::move(o.value_));
      has_value_ = true;
      o.value_.~T();
      o.has_value_ = false;
    }
  }

  ~result_pack() {
    if (has_value_) value_.~T();
  }

  result_pack(const result_pack&) = delete;
  result_pack& operator=(const result_pack&) = delete;
  result_pack& operator=(result_pack&&) = delete;

  T* ptr() noexcept { return &value_; }

  constexpr bool all_valid() const noexcept {
    return has_value_ && rest_.all_valid();
  }

  template <size_t I>
  constexpr bool valid() const noexcept {
    if constexpr (I == 0)
      return has_value_;
    else
      return rest_.template valid<I - 1>();
  }

  template <size_t I>
  auto& get() & noexcept {
    if constexpr (I == 0) {
      if (!has_value_) trap();
      return value_;
    } else {
      return rest_.template get<I - 1>();
    }
  }

  template <size_t I>
  const auto& get() const& noexcept {
    if constexpr (I == 0) {
      if (!has_value_) trap();
      return value_;
    } else {
      return rest_.template get<I - 1>();
    }
  }

  template <size_t I>
  auto&& get() && noexcept {
    if constexpr (I == 0) {
      if (!has_value_) trap();
      return ogi::move(value_);
    } else {
      return ogi::move(rest_).template get<I - 1>();
    }
  }

  // Slot access for fork_task — returns pointer to I-th element's
  // storage and its validity flag.
  template <size_t I>
  T* slot_ptr() noexcept
    requires(I == 0)
  {
    return &value_;
  }

  template <size_t I>
  auto* slot_ptr() noexcept
    requires(I > 0)
  {
    return rest_.template slot_ptr<I - 1>();
  }

  template <size_t I>
  bool* flag_ptr() noexcept
    requires(I == 0)
  {
    return &has_value_;
  }

  template <size_t I>
  auto* flag_ptr() noexcept
    requires(I > 0)
  {
    return rest_.template flag_ptr<I - 1>();
  }
};

}  // namespace detail
}  // namespace ogi

// ── structured binding support ───────────────────────────────────

namespace std {

// Forward declarations required in freestanding mode.
template <class>
struct tuple_size;
template <decltype(sizeof(int)), class>
struct tuple_element;

template <class... Ts>
struct tuple_size<ogi::detail::result_pack<Ts...>> {
  static constexpr decltype(sizeof(int)) value = sizeof...(Ts);
};

template <decltype(sizeof(int)) I, class... Ts>
struct tuple_element<I, ogi::detail::result_pack<Ts...>>;

template <decltype(sizeof(int)) I, class T, class... Rest>
struct tuple_element<I, ogi::detail::result_pack<T, Rest...>>
    : tuple_element<I - 1, ogi::detail::result_pack<Rest...>> {};

template <class T, class... Rest>
struct tuple_element<0, ogi::detail::result_pack<T, Rest...>> {
  using type = T;
};

}  // namespace std
