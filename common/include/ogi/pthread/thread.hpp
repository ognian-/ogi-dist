#pragma once

#include <ogi/config.hpp>

#include <pthread.h>
#if OGI_PLATFORM_FREEBSD
#include <pthread_np.h>
#endif
#include <sched.h>
#include <signal.h>
#if OGI_PLATFORM_FREEBSD
#include <sys/cpuset.h>
#endif

#include <ogi/capi/callback.hpp>
#include <ogi/capi/error.hpp>
#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>

#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// ── enums ──────────────────────────────────────────────────────────

enum class detach_state : int {
  joinable = PTHREAD_CREATE_JOINABLE,
  detached = PTHREAD_CREATE_DETACHED,
};

enum class sched_policy : int {
  fifo = SCHED_FIFO,
  other = SCHED_OTHER,
  rr = SCHED_RR,
};

enum class sched_inherit : int {
  explicit_ = PTHREAD_EXPLICIT_SCHED,
  inherit = PTHREAD_INHERIT_SCHED,
};

enum class contention_scope : int {
  process = PTHREAD_SCOPE_PROCESS,
  system = PTHREAD_SCOPE_SYSTEM,
};

enum class cancel_state : int {
  enable = PTHREAD_CANCEL_ENABLE,
  disable = PTHREAD_CANCEL_DISABLE,
};

enum class cancel_type : int {
  deferred = PTHREAD_CANCEL_DEFERRED,
  asynchronous = PTHREAD_CANCEL_ASYNCHRONOUS,
};

enum class sigmask_op : int {
  block = SIG_BLOCK,
  unblock = SIG_UNBLOCK,
  setmask = SIG_SETMASK,
};

#if OGI_HAVE_CPU_SET
// ── cpu_set ────────────────────────────────────────────────────────

struct cpu_set {
#if OGI_PLATFORM_FREEBSD
  cpuset_t raw;
#else
  cpu_set_t raw;
#endif

  static cpu_set empty() noexcept {
    cpu_set s;
    CPU_ZERO(&s.raw);
    return s;
  }

  cpu_set& set(int cpu) noexcept {
    CPU_SET(cpu, &raw);
    return *this;
  }

  cpu_set& clear(int cpu) noexcept {
    CPU_CLR(cpu, &raw);
    return *this;
  }

  bool test(int cpu) const noexcept { return CPU_ISSET(cpu, &raw); }

  bool operator==(const cpu_set& other) const noexcept {
#if OGI_PLATFORM_FREEBSD
    return CPU_CMP(&raw, &other.raw) == 0;
#else
    return CPU_EQUAL(&raw, &other.raw) != 0;
#endif
  }
};
#endif

// ── thread start detail ────────────────────────────────────────────

namespace detail {

struct thread_start_info {
  capi::c_callback<void*()>* cb;
  bool started;
};

inline void* thread_start(void* arg) noexcept {
  auto* info = static_cast<thread_start_info*>(arg);
  capi::c_callback<void*()> local{ogi::move(*info->cb)};
  atomic_store(&info->started, true, memory_order::release);
  return local.fn_ptr()(local.context());
}

}  // namespace detail

// ── thread_attr ────────────────────────────────────────────────────

class thread_attr {
  pthread_attr_t attr_;

 public:
  static constexpr bool supports_stack_size() noexcept {
    return OGI_HAVE_PTHREAD_ATTR_SETSTACKSIZE != 0;
  }

  static constexpr bool supports_stack() noexcept {
    return OGI_HAVE_PTHREAD_ATTR_SETSTACK != 0;
  }

  static constexpr bool supports_stack_address() noexcept {
    return OGI_HAVE_PTHREAD_ATTR_SETSTACKADDR != 0;
  }

  static constexpr bool supports_guard_size() noexcept {
    return OGI_HAVE_PTHREAD_ATTR_SETGUARDSIZE != 0;
  }

  static constexpr bool supports_affinity() noexcept {
    return OGI_HAVE_PTHREAD_ATTR_SETAFFINITY_NP != 0;
  }

  thread_attr() noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_attr_init"}, ::pthread_attr_init, &attr_);
  }

  ~thread_attr() noexcept { ::pthread_attr_destroy(&attr_); }

  thread_attr(const thread_attr&) = delete;
  thread_attr& operator=(const thread_attr&) = delete;
  thread_attr(thread_attr&&) = delete;
  thread_attr& operator=(thread_attr&&) = delete;

  // ── stack ──────────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto set_stack_size(
      size_t size,
      capi::detail::call_site cs =
          {"pthread_attr_setstacksize"}) noexcept(!ogi::
                                                      is_same_v<
                                                          Policy,
                                                          capi::throw_policy>) {
#if OGI_HAVE_PTHREAD_ATTR_SETSTACKSIZE
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setstacksize, &attr_, size);
#else
    (void)size;
    return capi::error_result<Policy>(ENOTSUP, cs, 0);
#endif
  }

  template <class Policy = capi::trap_policy>
  auto set_stack(
      void* addr, size_t size,
      capi::detail::call_site cs =
          {"pthread_attr_setstack"}) noexcept(!ogi::is_same_v<
                                               Policy,
                                               capi::throw_policy>) {
#if OGI_HAVE_PTHREAD_ATTR_SETSTACK
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setstack, &attr_, addr,
                                   size);
#else
    (void)addr;
    (void)size;
    return capi::error_result<Policy>(ENOTSUP, cs, 0);
#endif
  }

  template <class Policy = capi::trap_policy>
  auto set_stack_addr(
      void* addr,
      capi::detail::call_site cs =
          {"pthread_attr_setstackaddr"}) noexcept(!ogi::
                                                      is_same_v<
                                                          Policy,
                                                          capi::throw_policy>) {
#if OGI_HAVE_PTHREAD_ATTR_SETSTACKADDR
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setstackaddr, &attr_, addr);
#else
    (void)addr;
    return capi::error_result<Policy>(ENOTSUP, cs, 0);
#endif
  }

  template <class Policy = capi::trap_policy>
  auto set_guard_size(
      size_t size,
      capi::detail::call_site cs =
          {"pthread_attr_setguardsize"}) noexcept(!ogi::
                                                      is_same_v<
                                                          Policy,
                                                          capi::throw_policy>) {
#if OGI_HAVE_PTHREAD_ATTR_SETGUARDSIZE
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setguardsize, &attr_, size);
#else
    (void)size;
    return capi::error_result<Policy>(ENOTSUP, cs, 0);
#endif
  }

  // ── detach state ───────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto set_detach_state(
      detach_state ds,
      capi::detail::call_site cs =
          {"pthread_attr_setdetachstate"}) noexcept(!ogi::
                                                        is_same_v<
                                                            Policy,
                                                            capi::
                                                                throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setdetachstate, &attr_,
                                   static_cast<int>(ds));
  }

  // ── scheduling ─────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto set_sched_policy(
      sched_policy pol,
      capi::detail::call_site cs =
          {"pthread_attr_setschedpolicy"}) noexcept(!ogi::
                                                        is_same_v<
                                                            Policy,
                                                            capi::
                                                                throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setschedpolicy, &attr_,
                                   static_cast<int>(pol));
  }

  template <class Policy = capi::trap_policy>
  auto set_sched_param(
      int priority,
      capi::detail::call_site cs = {
          "pthread_attr_"
          "setschedpara"
          "m"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    sched_param sp{.sched_priority = priority};
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setschedparam, &attr_, &sp);
  }

  template <class Policy = capi::trap_policy>
  auto set_inherit_sched(
      sched_inherit inh,
      capi::detail::call_site cs =
          {"pthread_attr_setinheritsched"}) noexcept(!ogi::
                                                         is_same_v<
                                                             Policy,
                                                             capi::
                                                                 throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setinheritsched, &attr_,
                                   static_cast<int>(inh));
  }

  template <class Policy = capi::trap_policy>
  auto set_scope(
      contention_scope scope,
      capi::detail::call_site cs =
          {"pthread_attr_setscope"}) noexcept(!ogi::
                                                  is_same_v<
                                                      Policy,
                                                      capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setscope, &attr_,
                                   static_cast<int>(scope));
  }

#if OGI_HAVE_CPU_SET
  // ── affinity ───────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto set_affinity(
      const cpu_set& cpus,
      capi::detail::call_site cs =
          {"pthread_attr_setaffinity_np"}) noexcept(!ogi::
                                                        is_same_v<
                                                            Policy,
                                                            capi::
                                                                throw_policy>) {
#if OGI_HAVE_PTHREAD_ATTR_SETAFFINITY_NP
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_attr_setaffinity_np, &attr_,
                                   sizeof(cpus.raw), &cpus.raw);
#else
    (void)cpus;
    return capi::error_result<Policy>(ENOTSUP, cs, 0);
#endif
  }
#endif

  const pthread_attr_t* native() const noexcept { return &attr_; }
};

// ── thread ─────────────────────────────────────────────────────────

class thread {
  pthread_t handle_{};
  bool joinable_{false};

  // Private constructor for factory
  thread(pthread_t h) noexcept : handle_{h}, joinable_{true} {}

  template <class F>
  static void spawn_impl(thread& t, const pthread_attr_t* attr, F&& fn,
                         capi::detail::call_site cs) {
    auto wrapper = [f = ogi::forward<F>(fn)]() mutable -> void* {
      f();
      return nullptr;
    };
    capi::c_callback<void*()> cb{ogi::move(wrapper)};
    detail::thread_start_info info{.cb = &cb, .started = false};
    capi::wrap_call<capi::trap_policy>(capi::retcode_zero, cs, ::pthread_create,
                                       &t.handle_, attr, &detail::thread_start,
                                       &info);
    while (!atomic_load(&info.started, memory_order::acquire)) {
      detail::cpu_relax();
    }
    t.joinable_ = true;
  }

 public:
  static constexpr bool supports_affinity() noexcept {
    return OGI_HAVE_PTHREAD_SETAFFINITY_NP != 0 &&
           OGI_HAVE_PTHREAD_GETAFFINITY_NP != 0;
  }

  static constexpr bool supports_naming() noexcept {
    return OGI_HAVE_PTHREAD_SETNAME_NP_2 != 0 ||
           OGI_HAVE_PTHREAD_SET_NAME_NP_2 != 0;
  }

  thread() noexcept = default;

  template <class F>
    requires(ogi::is_invocable_r_v<void, F>)
  explicit thread(F&& fn, capi::detail::call_site cs = {"pthread_create"}) {
    spawn_impl(*this, static_cast<const pthread_attr_t*>(nullptr),
               ogi::forward<F>(fn), cs);
  }

  template <class F>
    requires(ogi::is_invocable_r_v<void, F>)
  thread(const thread_attr& attr, F&& fn,
         capi::detail::call_site cs = {"pthread_create"}) {
    spawn_impl(*this, attr.native(), ogi::forward<F>(fn), cs);
  }

  ~thread() noexcept {
    if (joinable_) trap();
  }

  thread(thread&& other) noexcept
      : handle_{other.handle_}, joinable_{other.joinable_} {
    other.handle_ = {};
    other.joinable_ = false;
  }

  thread& operator=(thread&& other) noexcept {
    if (this != &other) {
      if (joinable_) trap();
      handle_ = other.handle_;
      joinable_ = other.joinable_;
      other.handle_ = {};
      other.joinable_ = false;
    }
    return *this;
  }

  thread(const thread&) = delete;
  thread& operator=(const thread&) = delete;

  // ── factory (fallible creation) ────────────────────────────────

  template <class Policy = capi::trap_policy, class F>
    requires(ogi::is_invocable_r_v<void, F>)
  static capi::result_t<thread, Policy> create(F&& fn,
                                               capi::detail::call_site cs = {
                                                   "pthread_create"}) {
    auto wrapper = [f = ogi::forward<F>(fn)]() mutable -> void* {
      f();
      return nullptr;
    };
    capi::c_callback<void*()> cb{ogi::move(wrapper)};
    detail::thread_start_info info{.cb = &cb, .started = false};
    pthread_t h{};
    auto rc =
        capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_create, &h,
                                static_cast<const pthread_attr_t*>(nullptr),
                                &detail::thread_start, &info);
    if constexpr (ogi::is_same_v<Policy, capi::expected_policy>) {
      if (!rc) return ogi::unexpected{rc.error()};
    }
    while (!atomic_load(&info.started, memory_order::acquire)) {
      detail::cpu_relax();
    }
    return thread{h};
  }

  template <class Policy = capi::trap_policy, class F>
    requires(ogi::is_invocable_r_v<void, F>)
  static capi::result_t<thread, Policy> create(const thread_attr& attr, F&& fn,
                                               capi::detail::call_site cs = {
                                                   "pthread_create"}) {
    auto wrapper = [f = ogi::forward<F>(fn)]() mutable -> void* {
      f();
      return nullptr;
    };
    capi::c_callback<void*()> cb{ogi::move(wrapper)};
    detail::thread_start_info info{.cb = &cb, .started = false};
    pthread_t h{};
    auto rc =
        capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_create, &h,
                                attr.native(), &detail::thread_start, &info);
    if constexpr (ogi::is_same_v<Policy, capi::expected_policy>) {
      if (!rc) return ogi::unexpected{rc.error()};
    }
    while (!atomic_load(&info.started, memory_order::acquire)) {
      detail::cpu_relax();
    }
    return thread{h};
  }

  // ── observers ──────────────────────────────────────────────────

  bool joinable() const noexcept { return joinable_; }
  pthread_t native_handle() const noexcept { return handle_; }

  bool operator==(const thread& other) const noexcept {
    return ::pthread_equal(handle_, other.handle_) != 0;
  }

  // ── join / detach ──────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  capi::result_t<void*, Policy>
  join(capi::detail::call_site cs = {"pthread_join"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    void* retval{};
    auto rc = capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_join,
                                      handle_, &retval);
    if constexpr (ogi::is_same_v<Policy, capi::expected_policy>) {
      if (!rc) return ogi::unexpected{rc.error()};
    }
    joinable_ = false;
    return retval;
  }

  template <class Policy = capi::trap_policy>
  auto detach(capi::detail::call_site cs = {"pthread_detach"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    auto rc = capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_detach,
                                      handle_);
    joinable_ = false;
    return rc;
  }

  // ── cancellation ───────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto cancel(capi::detail::call_site cs = {"pthread_cancel"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_cancel,
                                   handle_);
  }

  // ── signals ────────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto kill(int sig, capi::detail::call_site cs = {"pthread_kill"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_kill,
                                   handle_, sig);
  }

  // ── scheduling (running thread) ────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto set_sched_param(
      sched_policy pol, int priority,
      capi::detail::call_site cs =
          {"pthread_setschedparam"}) noexcept(!ogi::
                                                  is_same_v<
                                                      Policy,
                                                      capi::throw_policy>) {
    sched_param sp{.sched_priority = priority};
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_setschedparam, handle_,
                                   static_cast<int>(pol), &sp);
  }

#if OGI_HAVE_CPU_SET
  // ── affinity ───────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto set_affinity(
      const cpu_set& cpus,
      capi::detail::call_site cs =
          {"pthread_setaffinity_np"}) noexcept(!ogi::
                                                   is_same_v<
                                                       Policy,
                                                       capi::throw_policy>) {
#if OGI_HAVE_PTHREAD_SETAFFINITY_NP
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_setaffinity_np, handle_,
                                   sizeof(cpus.raw), &cpus.raw);
#else
    (void)cpus;
    return capi::error_result<Policy>(ENOTSUP, cs, 0);
#endif
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<cpu_set, Policy> get_affinity(
      capi::detail::call_site cs = {
          "pthread_getaffinity_"
          "np"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    cpu_set result = cpu_set::empty();
#if OGI_HAVE_PTHREAD_GETAFFINITY_NP
    auto rc = capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                      ::pthread_getaffinity_np, handle_,
                                      sizeof(result.raw), &result.raw);
    if constexpr (ogi::is_same_v<Policy, capi::expected_policy>) {
      if (!rc) return ogi::unexpected{rc.error()};
    }
    return result;
#else
    return capi::error_result<Policy>(ENOTSUP, cs, result);
#endif
  }
#endif

  // ── naming ─────────────────────────────────────────────────────

  template <class Policy = capi::trap_policy>
  auto set_name(
      const char* name,
      capi::detail::call_site cs =
          {"pthread_setname_np"}) noexcept(!ogi::
                                               is_same_v<Policy,
                                                         capi::throw_policy>) {
#if OGI_HAVE_PTHREAD_SETNAME_NP_2
    return capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_setname_np,
                                   handle_, name);
#elif OGI_HAVE_PTHREAD_SET_NAME_NP_2
    auto set_name = [](pthread_t handle, const char* value) noexcept {
      ::pthread_set_name_np(handle, value);
      return 0;
    };
    return capi::wrap_call<Policy>(capi::retcode_zero, cs, set_name, handle_,
                                   name);
#else
    (void)name;
    return capi::error_result<Policy>(ENOTSUP, cs, 0);
#endif
  }

  // ── static: current-thread operations ──────────────────────────

  static pthread_t self() noexcept { return ::pthread_self(); }

  static void test_cancel() noexcept { ::pthread_testcancel(); }

  [[noreturn]] static void exit(void* retval = nullptr) noexcept {
    ::pthread_exit(retval);
  }

  template <class Policy = capi::trap_policy>
  static capi::result_t<cancel_state, Policy> set_cancel_state(
      cancel_state st,
      capi::detail::call_site cs =
          {"pthread_setcancelstate"}) noexcept(!ogi::
                                                   is_same_v<
                                                       Policy,
                                                       capi::throw_policy>) {
    int old{};
    auto rc = capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                      ::pthread_setcancelstate,
                                      static_cast<int>(st), &old);
    if constexpr (ogi::is_same_v<Policy, capi::expected_policy>) {
      if (!rc) return ogi::unexpected{rc.error()};
    }
    return static_cast<cancel_state>(old);
  }

  template <class Policy = capi::trap_policy>
  static capi::result_t<cancel_type, Policy> set_cancel_type(
      cancel_type ty,
      capi::detail::call_site cs =
          {"pthread_setcanceltype"}) noexcept(!ogi::
                                                  is_same_v<
                                                      Policy,
                                                      capi::throw_policy>) {
    int old{};
    auto rc =
        capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_setcanceltype,
                                static_cast<int>(ty), &old);
    if constexpr (ogi::is_same_v<Policy, capi::expected_policy>) {
      if (!rc) return ogi::unexpected{rc.error()};
    }
    return static_cast<cancel_type>(old);
  }

  template <class Policy = capi::trap_policy>
  static auto signal_mask(
      sigmask_op how, const sigset_t* set, sigset_t* oldset,
      capi::detail::call_site cs =
          {"pthread_sigmask"}) noexcept(!ogi::is_same_v<Policy,
                                                        capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs, ::pthread_sigmask,
                                   static_cast<int>(how), set, oldset);
  }
};

#if OGI_PLATFORM_FREEBSD
// ── cleanup_guard ──────────────────────────────────────────────────

class cleanup_guard {
  struct _pthread_cleanup_info info_;
  bool execute_;

 public:
  cleanup_guard(void (*routine)(void*), void* arg, bool exec = true) noexcept
      : execute_{exec} {
    __pthread_cleanup_push_imp(routine, arg, &info_);
  }

  ~cleanup_guard() noexcept { __pthread_cleanup_pop_imp(execute_ ? 1 : 0); }

  cleanup_guard(const cleanup_guard&) = delete;
  cleanup_guard& operator=(const cleanup_guard&) = delete;
  cleanup_guard(cleanup_guard&&) = delete;
  cleanup_guard& operator=(cleanup_guard&&) = delete;

  void release() noexcept { execute_ = false; }
};
#endif

}  // namespace ogi
