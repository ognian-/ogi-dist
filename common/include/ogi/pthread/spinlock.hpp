#pragma once

#include <errno.h>
#include <pthread.h>

#include <ogi/capi/error.hpp>
#include <ogi/pthread/mutex.hpp>

namespace ogi::pthread {

// ── spinlock ───────────────────────────────────────────────────────
//
// Kernel-backed pthread spinlock wrapper.  Sits in the `ogi::pthread`
// sub-namespace alongside the directory it lives in, leaving the
// unqualified name `ogi::spinlock` (see `common/include/ogi/spinlock.hpp`)
// for the lightweight atomic CAS variant used by the coro primitives.
// Non-trivially destructible (the destructor calls
// `pthread_spin_destroy`), so inappropriate for inline storage inside
// small primitives that want a zero-cost cleanup path; use
// `ogi::spinlock` for those.  Defined but not currently consumed in
// tree — kept because the FRICTION #24 extraction (session 18)
// established the naming distinction and a future consumer of the
// pthread flavor should not have to re-derive it.

class spinlock {
  pthread_spinlock_t spin_;

 public:
  explicit spinlock(process_shared ps = process_shared::private_) noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_spin_init"}, ::pthread_spin_init, &spin_,
        static_cast<int>(ps));
  }

  ~spinlock() noexcept { ::pthread_spin_destroy(&spin_); }

  spinlock(const spinlock&) = delete;
  spinlock& operator=(const spinlock&) = delete;
  spinlock(spinlock&&) = delete;
  spinlock& operator=(spinlock&&) = delete;

  template <class Policy = capi::trap_policy>
  auto lock(capi::detail::call_site cs = {"pthread_spin_lock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_spin_lock,
                                   &spin_);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy>
  trylock(capi::detail::call_site cs = {"pthread_spin_trylock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return detail::dispatch_try_result<Policy>(::pthread_spin_trylock(&spin_),
                                               EBUSY, cs);
  }

  template <class Policy = capi::trap_policy>
  auto unlock(capi::detail::call_site cs = {"pthread_spin_unlock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_spin_unlock, &spin_);
  }

  pthread_spinlock_t* native() noexcept { return &spin_; }
};

}  // namespace ogi::pthread
