#pragma once

#include <errno.h>
#include <pthread.h>

#include <ogi/capi/error.hpp>
#include <ogi/lock_guard.hpp>
#include <ogi/time.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── shared enums ───────────────────────────────────────────────────

enum class process_shared : int {
  private_ = PTHREAD_PROCESS_PRIVATE,
  shared = PTHREAD_PROCESS_SHARED,
};

// ── mutex enums ────────────────────────────────────────────────────

enum class mutex_type : int {
  errorcheck = PTHREAD_MUTEX_ERRORCHECK,
  recursive = PTHREAD_MUTEX_RECURSIVE,
  normal = PTHREAD_MUTEX_NORMAL,
  default_ = PTHREAD_MUTEX_DEFAULT,
};

enum class mutex_protocol : int {
  none = PTHREAD_PRIO_NONE,
  inherit = PTHREAD_PRIO_INHERIT,
  protect = PTHREAD_PRIO_PROTECT,
};

enum class mutex_robust : int {
  stalled = PTHREAD_MUTEX_STALLED,
  robust = PTHREAD_MUTEX_ROBUST,
};

// ── detail::dispatch_try_result ────────────────────────────────────

namespace detail {

template <class Policy>
capi::result_t<bool, Policy> dispatch_try_result(
    int rc, int benign_code,
    capi::detail::call_site
        cs) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
  if (rc == 0) return true;
  if (rc == benign_code) return false;
  return capi::error_result<Policy, bool>(rc, cs, false);
}

}  // namespace detail

// ── mutex_attr ─────────────────────────────────────────────────────

class mutex_attr {
  pthread_mutexattr_t attr_;

 public:
  mutex_attr() noexcept {
    capi::wrap_call<capi::trap_policy>(capi::retcode_zero,
                                       {"pthread_mutexattr_init"},
                                       ::pthread_mutexattr_init, &attr_);
  }

  ~mutex_attr() noexcept { ::pthread_mutexattr_destroy(&attr_); }

  mutex_attr(const mutex_attr&) = delete;
  mutex_attr& operator=(const mutex_attr&) = delete;
  mutex_attr(mutex_attr&&) = delete;
  mutex_attr& operator=(mutex_attr&&) = delete;

  template <class Policy = capi::trap_policy>
  auto set_type(
      mutex_type t,
      capi::detail::call_site cs = {
          "pthread_mutexattr_"
          "settype"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_mutexattr_settype, &attr_,
                                   static_cast<int>(t));
  }

  template <class Policy = capi::trap_policy>
  auto set_pshared(
      process_shared ps,
      capi::detail::call_site cs = {
          "pthread_"
          "mutexattr_"
          "setpshare"
          "d"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_mutexattr_setpshared, &attr_,
                                   static_cast<int>(ps));
  }

  template <class Policy = capi::trap_policy>
  auto set_protocol(
      mutex_protocol p,
      capi::detail::call_site cs = {
          "pthread_"
          "mutexattr_"
          "setprotoco"
          "l"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_mutexattr_setprotocol, &attr_,
                                   static_cast<int>(p));
  }

  template <class Policy = capi::trap_policy>
  auto set_prioceiling(
      int ceiling,
      capi::detail::call_site cs = {
          "pthread_"
          "mutexattr_"
          "setprioceilin"
          "g"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_mutexattr_setprioceiling, &attr_,
                                   ceiling);
  }

  template <class Policy = capi::trap_policy>
  auto set_robust(
      mutex_robust r,
      capi::detail::call_site cs = {
          "pthread_mutexattr_"
          "setrobus"
          "t"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_mutexattr_setrobust, &attr_,
                                   static_cast<int>(r));
  }

  const pthread_mutexattr_t* native() const noexcept { return &attr_; }
};

// ── mutex ──────────────────────────────────────────────────────────

class mutex {
  pthread_mutex_t mtx_ = PTHREAD_MUTEX_INITIALIZER;

 public:
  mutex() noexcept = default;

  explicit mutex(const mutex_attr& attr) noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_mutex_init"}, ::pthread_mutex_init, &mtx_,
        attr.native());
  }

  ~mutex() noexcept { ::pthread_mutex_destroy(&mtx_); }

  mutex(const mutex&) = delete;
  mutex& operator=(const mutex&) = delete;
  mutex(mutex&&) = delete;
  mutex& operator=(mutex&&) = delete;

  template <class Policy = capi::trap_policy>
  auto lock(capi::detail::call_site cs = {"pthread_mutex_lock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_mutex_lock,
                                   &mtx_);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy>
  trylock(capi::detail::call_site cs = {"pthread_mutex_trylock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return detail::dispatch_try_result<Policy>(::pthread_mutex_trylock(&mtx_),
                                               EBUSY, cs);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<bool, Policy> timedlock(
      ogi::timespec abs_time,
      capi::detail::call_site cs =
          {"pthread_mutex_timedlock"}) noexcept(!ogi::
                                                    is_same_v<
                                                        Policy,
                                                        capi::throw_policy>) {
    auto ts = abs_time.to_c();
    return detail::dispatch_try_result<Policy>(
        ::pthread_mutex_timedlock(&mtx_, &ts), ETIMEDOUT, cs);
  }

  template <class Policy = capi::trap_policy>
  auto unlock(capi::detail::call_site cs = {"pthread_mutex_unlock"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_mutex_unlock, &mtx_);
  }

  template <class Policy = capi::trap_policy>
  auto consistent(
      capi::detail::call_site cs = {
          "pthread_mutex_"
          "consistent"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_mutex_consistent, &mtx_);
  }

  pthread_mutex_t* native() noexcept { return &mtx_; }
};

// ── unique_lock ────────────────────────────────────────────────────

struct adopt_lock_t {};
struct defer_lock_t {};

inline constexpr adopt_lock_t adopt_lock{};
inline constexpr defer_lock_t defer_lock{};

template <class Mutex>
class unique_lock {
  Mutex* mtx_{nullptr};
  bool owned_{false};

 public:
  unique_lock() noexcept = default;

  explicit unique_lock(Mutex& m) noexcept : mtx_{&m}, owned_{true} {
    mtx_->lock();
  }

  unique_lock(Mutex& m, adopt_lock_t) noexcept : mtx_{&m}, owned_{true} {}

  unique_lock(Mutex& m, defer_lock_t) noexcept : mtx_{&m}, owned_{false} {}

  ~unique_lock() noexcept {
    if (owned_) mtx_->unlock();
  }

  unique_lock(unique_lock&& other) noexcept
      : mtx_{other.mtx_}, owned_{other.owned_} {
    other.mtx_ = nullptr;
    other.owned_ = false;
  }

  unique_lock& operator=(unique_lock&& other) noexcept {
    if (this != &other) {
      if (owned_) mtx_->unlock();
      mtx_ = other.mtx_;
      owned_ = other.owned_;
      other.mtx_ = nullptr;
      other.owned_ = false;
    }
    return *this;
  }

  unique_lock(const unique_lock&) = delete;
  unique_lock& operator=(const unique_lock&) = delete;

  void lock() noexcept {
    mtx_->lock();
    owned_ = true;
  }

  bool try_lock() noexcept {
    owned_ = mtx_->trylock();
    return owned_;
  }

  void unlock() noexcept {
    mtx_->unlock();
    owned_ = false;
  }

  bool owns_lock() const noexcept { return owned_; }
  explicit operator bool() const noexcept { return owned_; }
  Mutex* mutex() const noexcept { return mtx_; }

  Mutex* release() noexcept {
    Mutex* m{mtx_};
    mtx_ = nullptr;
    owned_ = false;
    return m;
  }
};

}  // namespace ogi
