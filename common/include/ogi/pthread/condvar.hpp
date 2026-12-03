#pragma once

#include <errno.h>
#include <pthread.h>

#include <ogi/capi/error.hpp>
#include <ogi/pthread/mutex.hpp>
#include <ogi/time.hpp>

namespace ogi {

// ── condvar_attr ───────────────────────────────────────────────────

class condvar_attr {
  pthread_condattr_t attr_;

 public:
  condvar_attr() noexcept {
    capi::wrap_call<capi::trap_policy>(capi::retcode_zero,
                                       {"pthread_condattr_init"},
                                       ::pthread_condattr_init, &attr_);
  }

  ~condvar_attr() noexcept { ::pthread_condattr_destroy(&attr_); }

  condvar_attr(const condvar_attr&) = delete;
  condvar_attr& operator=(const condvar_attr&) = delete;
  condvar_attr(condvar_attr&&) = delete;
  condvar_attr& operator=(condvar_attr&&) = delete;

  template <class Policy = capi::trap_policy>
  auto set_pshared(
      process_shared ps,
      capi::detail::call_site cs =
          {"pthread_condattr_setpshared"}) noexcept(!ogi::
                                                        is_same_v<
                                                            Policy,
                                                            capi::
                                                                throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_condattr_setpshared, &attr_,
                                   static_cast<int>(ps));
  }

  template <class Policy = capi::trap_policy>
  auto set_clock(
      clock_id id,
      capi::detail::call_site cs = {
          "pthread_condattr_"
          "setclock"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_condattr_setclock, &attr_,
                                   static_cast<clockid_t>(id));
  }

  const pthread_condattr_t* native() const noexcept { return &attr_; }
};

// ── condvar ────────────────────────────────────────────────────────

class condvar {
  pthread_cond_t cond_ = PTHREAD_COND_INITIALIZER;

 public:
  condvar() noexcept = default;

  explicit condvar(const condvar_attr& attr) noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_cond_init"}, ::pthread_cond_init, &cond_,
        attr.native());
  }

  ~condvar() noexcept { ::pthread_cond_destroy(&cond_); }

  condvar(const condvar&) = delete;
  condvar& operator=(const condvar&) = delete;
  condvar(condvar&&) = delete;
  condvar& operator=(condvar&&) = delete;

  template <class Policy = capi::trap_policy>
  auto
  wait(mutex& mtx, capi::detail::call_site cs = {"pthread_cond_wait"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_cond_wait,
                                   &cond_, mtx.native());
  }

  template <class Policy = capi::trap_policy, class Pred>
  void wait(
      mutex& mtx, Pred pred,
      capi::detail::call_site cs =
          {"pthread_cond_wait"}) noexcept(!ogi::is_same_v<Policy,
                                                          capi::throw_policy>) {
    while (!pred()) wait<Policy>(mtx, cs);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy> timedwait(
      mutex& mtx, ogi::timespec abs_time,
      capi::detail::call_site cs =
          {"pthread_cond_timedwait"}) noexcept(!ogi::
                                                   is_same_v<
                                                       Policy,
                                                       capi::throw_policy>) {
    auto ts = abs_time.to_c();
    return detail::dispatch_try_result<Policy>(
        ::pthread_cond_timedwait(&cond_, mtx.native(), &ts), ETIMEDOUT, cs);
  }

  template <class Policy = capi::trap_policy, class Pred>
  capi::result_t<bool, Policy> timedwait(
      mutex& mtx, ogi::timespec abs_time, Pred pred,
      capi::detail::call_site cs =
          {"pthread_cond_timedwait"}) noexcept(!ogi::
                                                   is_same_v<
                                                       Policy,
                                                       capi::throw_policy>) {
    while (!pred()) {
      auto r = timedwait<Policy>(mtx, abs_time, cs);
      if constexpr (ogi::is_same_v<Policy, capi::expected_policy>) {
        if (!r) return r;
        if (!*r) return false;
      } else {
        if (!r) return false;
      }
    }
    return true;
  }

  template <class Policy = capi::trap_policy>
  auto signal(capi::detail::call_site cs = {"pthread_cond_signal"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_cond_signal, &cond_);
  }

  template <class Policy = capi::trap_policy>
  auto
  broadcast(capi::detail::call_site cs = {"pthread_cond_broadcast"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_cond_broadcast, &cond_);
  }

  pthread_cond_t* native() noexcept { return &cond_; }
};

}  // namespace ogi
