#pragma once

#include <pthread.h>

#include <ogi/capi/error.hpp>
#include <ogi/pthread/mutex.hpp>

namespace ogi {

// ── barrier_attr ───────────────────────────────────────────────────

class barrier_attr {
  pthread_barrierattr_t attr_;

 public:
  barrier_attr() noexcept {
    capi::wrap_call<capi::trap_policy>(capi::retcode_zero,
                                       {"pthread_barrierattr_init"},
                                       ::pthread_barrierattr_init, &attr_);
  }

  ~barrier_attr() noexcept { ::pthread_barrierattr_destroy(&attr_); }

  barrier_attr(const barrier_attr&) = delete;
  barrier_attr& operator=(const barrier_attr&) = delete;
  barrier_attr(barrier_attr&&) = delete;
  barrier_attr& operator=(barrier_attr&&) = delete;

  template <class Policy = capi::trap_policy>
  auto set_pshared(
      process_shared ps,
      capi::detail::call_site cs = {
          "pthread_"
          "barrierattr_"
          "setpshare"
          "d"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_barrierattr_setpshared, &attr_,
                                   static_cast<int>(ps));
  }

  const pthread_barrierattr_t* native() const noexcept { return &attr_; }
};

// ── barrier ────────────────────────────────────────────────────────

class barrier {
  pthread_barrier_t bar_;

 public:
  explicit barrier(unsigned count) noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_barrier_init"}, ::pthread_barrier_init,
        &bar_, static_cast<const pthread_barrierattr_t*>(nullptr), count);
  }

  barrier(unsigned count, const barrier_attr& attr) noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_barrier_init"}, ::pthread_barrier_init,
        &bar_, attr.native(), count);
  }

  ~barrier() noexcept { ::pthread_barrier_destroy(&bar_); }

  barrier(const barrier&) = delete;
  barrier& operator=(const barrier&) = delete;
  barrier(barrier&&) = delete;
  barrier& operator=(barrier&&) = delete;

  // Returns true if this thread is the serial thread.
  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy>
  wait(capi::detail::call_site cs = {"pthread_barrier_wait"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    int rc = ::pthread_barrier_wait(&bar_);
    if (rc == 0) return false;
    if (rc == PTHREAD_BARRIER_SERIAL_THREAD) return true;
    return capi::error_result<Policy, bool>(rc, cs, false);
  }

  pthread_barrier_t* native() noexcept { return &bar_; }
};

}  // namespace ogi
