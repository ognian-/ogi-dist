#pragma once

#include <stdarg.h>

#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

#include <ogi/capi/error.hpp>

namespace ogi::capi {

// ── c_varargs_fn ────────────────────────────────────────────────────

template <class Ret, class... Fixed>
class c_varargs_fn {
  using fn_ptr_t = Ret (*)(Fixed..., ...);
  fn_ptr_t fn_;

 public:
  constexpr explicit c_varargs_fn(fn_ptr_t fn) noexcept : fn_{fn} {}

  template <class... Varargs>
  Ret operator()(Fixed... fixed, Varargs... varargs) const {
    return fn_(fixed..., varargs...);
  }

  constexpr fn_ptr_t get() const noexcept { return fn_; }
};

template <class Ret, class... Fixed>
c_varargs_fn(Ret (*)(Fixed..., ...)) -> c_varargs_fn<Ret, Fixed...>;

// ── checked_varargs_fn ─────────────────────────────────────────────

template <class Policy, class Source, class Ret, class... Fixed>
class checked_varargs_fn {
  using fn_ptr_t = Ret (*)(Fixed..., ...);
  fn_ptr_t fn_;
  [[no_unique_address]] Source src_;

 public:
  constexpr explicit checked_varargs_fn(fn_ptr_t fn, Source src = {}) noexcept
      : fn_{fn}, src_{src} {}

  template <class... Varargs>
  auto operator()(detail::call_site cs, Fixed... fixed,
                  Varargs... varargs) const {
    auto wrapper = [&]() -> Ret { return fn_(fixed..., varargs...); };
    return detail::wrap_call_impl<Policy>(src_, cs, wrapper);
  }

  constexpr fn_ptr_t get() const noexcept { return fn_; }
};

// ── va_forward ─────────────────────────────────────────────────────

namespace detail {

template <class VFn>
auto va_trampoline(VFn&& vfn, int sentinel, ...)
    -> decltype(vfn(ogi::declval<va_list&>())) {
  va_list vl;
  va_start(vl, sentinel);
  if constexpr (ogi::is_void_v<decltype(vfn(ogi::declval<va_list&>()))>) {
    vfn(vl);
    va_end(vl);
  } else {
    auto result = vfn(vl);
    va_end(vl);
    return result;
  }
}

}  // namespace detail

template <class VFn, class... Args>
auto va_forward(VFn&& vfn, Args... args) {
  return detail::va_trampoline(ogi::forward<VFn>(vfn), 0, args...);
}

// ── CAPI_VA_BODY ────────────────────────────────────────────────────

#define CAPI_VA_BODY(last_fixed, v_fn, ...)       \
  do {                                            \
    va_list capi_vl_;                             \
    va_start(capi_vl_, last_fixed);               \
    auto capi_ret_ = v_fn(__VA_ARGS__, capi_vl_); \
    va_end(capi_vl_);                             \
    return capi_ret_;                             \
  } while (0)

}  // namespace ogi::capi
