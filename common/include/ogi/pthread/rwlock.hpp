#pragma once

#include <errno.h>
#include <pthread.h>

#include <ogi/capi/error.hpp>
#include <ogi/pthread/mutex.hpp>
#include <ogi/time.hpp>

namespace ogi {

// ── rwlock_attr ────────────────────────────────────────────────────

class rwlock_attr {
  pthread_rwlockattr_t attr_;

 public:
  rwlock_attr() noexcept {
    capi::wrap_call<capi::trap_policy>(capi::retcode_zero,
                                       {"pthread_rwlockattr_init"},
                                       ::pthread_rwlockattr_init, &attr_);
  }

  ~rwlock_attr() noexcept { ::pthread_rwlockattr_destroy(&attr_); }

  rwlock_attr(const rwlock_attr&) = delete;
  rwlock_attr& operator=(const rwlock_attr&) = delete;
  rwlock_attr(rwlock_attr&&) = delete;
  rwlock_attr& operator=(rwlock_attr&&) = delete;

  template <class Policy = capi::trap_policy>
  auto set_pshared(
      process_shared ps,
      capi::detail::call_site cs = {
          "pthread_"
          "rwlockattr_"
          "setpshare"
          "d"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_rwlockattr_setpshared, &attr_,
                                   static_cast<int>(ps));
  }

  const pthread_rwlockattr_t* native() const noexcept { return &attr_; }
};

// ── rwlock ─────────────────────────────────────────────────────────

class rwlock {
  pthread_rwlock_t rw_ = PTHREAD_RWLOCK_INITIALIZER;

 public:
  rwlock() noexcept = default;

  explicit rwlock(const rwlock_attr& attr) noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_rwlock_init"}, ::pthread_rwlock_init,
        &rw_, attr.native());
  }

  ~rwlock() noexcept { ::pthread_rwlock_destroy(&rw_); }

  rwlock(const rwlock&) = delete;
  rwlock& operator=(const rwlock&) = delete;
  rwlock(rwlock&&) = delete;
  rwlock& operator=(rwlock&&) = delete;

  // ── read lock ──────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto rdlock(capi::detail::call_site cs = {"pthread_rwlock_rdlock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_rwlock_rdlock, &rw_);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy>
  tryrdlock(capi::detail::call_site cs = {"pthread_rwlock_tryrdlock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return detail::dispatch_try_result<Policy>(::pthread_rwlock_tryrdlock(&rw_),
                                               EBUSY, cs);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy> timedrdlock(
      ogi::timespec abs_time,
      capi::detail::call_site cs =
          {"pthread_rwlock_timedrdlock"}) noexcept(!ogi::
                                                       is_same_v<
                                                           Policy,
                                                           capi::
                                                               throw_policy>) {
    auto ts = abs_time.to_c();
    return detail::dispatch_try_result<Policy>(
        ::pthread_rwlock_timedrdlock(&rw_, &ts), ETIMEDOUT, cs);
  }

  // ── write lock ─────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto wrlock(capi::detail::call_site cs = {"pthread_rwlock_wrlock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_rwlock_wrlock, &rw_);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy>
  trywrlock(capi::detail::call_site cs = {"pthread_rwlock_trywrlock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return detail::dispatch_try_result<Policy>(::pthread_rwlock_trywrlock(&rw_),
                                               EBUSY, cs);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy> timedwrlock(
      ogi::timespec abs_time,
      capi::detail::call_site cs =
          {"pthread_rwlock_timedwrlock"}) noexcept(!ogi::
                                                       is_same_v<
                                                           Policy,
                                                           capi::
                                                               throw_policy>) {
    auto ts = abs_time.to_c();
    return detail::dispatch_try_result<Policy>(
        ::pthread_rwlock_timedwrlock(&rw_, &ts), ETIMEDOUT, cs);
  }

  // ── unlock ─────────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto unlock(capi::detail::call_site cs = {"pthread_rwlock_unlock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_rwlock_unlock, &rw_);
  }

  pthread_rwlock_t* native() noexcept { return &rw_; }
};

}  // namespace ogi
