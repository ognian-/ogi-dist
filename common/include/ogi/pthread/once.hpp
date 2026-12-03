#pragma once

#include <pthread.h>

#include <ogi/capi/error.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── once_flag ──────────────────────────────────────────────────────

class once_flag {
  pthread_once_t flag_ = PTHREAD_ONCE_INIT;

 public:
  once_flag() noexcept = default;

  once_flag(const once_flag&) = delete;
  once_flag& operator=(const once_flag&) = delete;
  once_flag(once_flag&&) = delete;
  once_flag& operator=(once_flag&&) = delete;

  pthread_once_t* native() noexcept { return &flag_; }
};

// ── call_once ──────────────────────────────────────────────────────

namespace detail {

template <class Fn>
struct once_trampoline {
  static thread_local Fn* fn_ptr;
  static void invoke() { (*fn_ptr)(); }
};

template <class Fn>
thread_local Fn* once_trampoline<Fn>::fn_ptr = nullptr;

}  // namespace detail

template <class Policy = capi::trap_policy, class Fn>
auto call_once(
    once_flag& flag, Fn&& fn,
    capi::detail::call_site cs = {
        "pthread_once"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
  using fn_t = ogi::remove_cvref_t<Fn>;
  detail::once_trampoline<fn_t>::fn_ptr = &fn;
  return capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_once,
                                 flag.native(),
                                 &detail::once_trampoline<fn_t>::invoke);
}

}  // namespace ogi
