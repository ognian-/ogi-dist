#pragma once

#include <coroutine>
#include <ogi/new.hpp>

#include <ogi/coro/detail/cancel_point.hpp>
#include <ogi/coro/detail/exception_compat.hpp>
#include <ogi/coro/detail/final_awaiter.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/frame_domain.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/stream.hpp>

#include <ogi/atomic.hpp>
#include <ogi/optional.hpp>

#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// ── debug allocation counter ──────────────────────────────────────

#ifdef OGI_CORO_DEBUG_ALLOC
inline size_t coro_alloc_count = 0;
#endif

// ── return_mixin — result storage / return_value vs return_void ──

namespace detail {

#ifdef OGI_CORO_TASK_TEST_HOOKS
struct task_wait_test_hooks {
  void (*after_sleeper_registration)(void*) noexcept = nullptr;
  void* context = nullptr;
};

inline task_wait_test_hooks* active_task_wait_test_hooks = nullptr;

inline void task_after_sleeper_registration_test_hook() noexcept {
  auto* hooks =
      atomic_load(&active_task_wait_test_hooks, memory_order::acquire);
  if (hooks && hooks->after_sleeper_registration)
    hooks->after_sleeper_registration(hooks->context);
}
#else
inline void task_after_sleeper_registration_test_hook() noexcept {}
#endif

template <CoroTraits Traits, bool = Traits::frame_provider::planned>
struct frame_await_allocation_scope {
  frame_await_allocation_scope(frame_domain_ref,
                               frame_reservation_ref) noexcept {}
};

template <CoroTraits Traits>
struct frame_await_allocation_scope<Traits, true> {
  scoped_frame_domain scope_;

  frame_await_allocation_scope(frame_domain_ref domain,
                               frame_reservation_ref reservation) noexcept
      : scope_{domain, reservation} {}
};

template <CoroTraits Traits, bool = Traits::frame_provider::planned>
struct frame_context_clear_on_exit {};

template <CoroTraits Traits>
struct frame_context_clear_on_exit<Traits, true> {
  ~frame_context_clear_on_exit() noexcept {
    detail::clear_current_frame_context();
  }
};

// ── initial_awaiter ──────────────────────────────────────────────
//
// Replaces std::suspend_always for initial_suspend.  Captures
// the promise pointer and restores TLS from promise.env in
// await_resume() when context_kind is io_env or both.

template <CoroTraits Traits, class Promise>
struct initial_awaiter {
  Promise* self;

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<>) const noexcept {}

  void await_resume() const noexcept {
    self->restore_frame_domain();
    self->mark_started();
    if constexpr (Traits::context == context_kind::io_env ||
                  Traits::context == context_kind::both) {
      if (self->env) tls_io_env_key_.set(self->env);
    }
  }
};

// ── tls_restore_awaiter ──────────────────────────────────────────
//
// Wraps an awaiter and restores TLS from io_env in await_resume(). The
// templated suspend keeps the parent promise type visible to inner awaiters;
// task continuation policy must not be erased by context restoration.
// Inner can be a value type (resolved from operator co_await) or
// a reference type (direct awaitable, avoids moving non-movable
// types like when_any_awaitable with stop_source).

template <CoroTraits Traits, class Inner>
struct tls_restore_awaiter {
  Inner inner_;
  io_env const* env_;
  frame_domain_ref frame_domain_;
  frame_reservation_ref frame_reservation_;

  bool await_ready() noexcept(noexcept(inner_.await_ready())) {
    return inner_.await_ready();
  }

  template <class Promise>
  auto await_suspend(std::coroutine_handle<Promise> h) noexcept(
      noexcept(inner_.await_suspend(h))) {
    frame_context_clear_on_exit<Traits> clear_on_exit;
    frame_await_allocation_scope<Traits> allocation_scope{frame_domain_,
                                                          frame_reservation_};
    if constexpr (is_void_v<decltype(inner_.await_suspend(h))>) {
      inner_.await_suspend(h);
    } else {
      auto result = inner_.await_suspend(h);
      return result;
    }
  }

  auto await_resume() noexcept(noexcept(inner_.await_resume())) {
    if (frame_domain_)
      detail::restore_current_frame_context(frame_domain_, frame_reservation_);
    if (env_) tls_io_env_key_.set(env_);
    return inner_.await_resume();
  }
};

// ── io_transform_awaiter ─────────────────────────────────────────
//
// Wraps an IoAwaitable: passes io_env to the two-argument
// await_suspend and restores TLS in await_resume. The templated suspend keeps
// the parent promise type visible to inner awaiters. Stop-token tasks pass the
// promise-local effective token to I/O; when it differs from the TLS env token,
// the awaiter receives a frame-local io_env copy with the same executors but
// the promise token, while TLS restoration still uses the original env.

template <CoroTraits Traits, class Inner>
struct io_transform_awaiter {
  Inner inner_;
  io_env const* restore_env_;
  frame_domain_ref frame_domain_;
  frame_reservation_ref frame_reservation_;
  io_env operation_env_{};
  bool use_operation_env_ = false;

  io_transform_awaiter(Inner&& inner, io_env const* env,
                       stop_token effective_token,
                       frame_domain_ref frame_domain,
                       frame_reservation_ref frame_reservation)
      : inner_{static_cast<Inner&&>(inner)},
        restore_env_{env},
        frame_domain_{frame_domain},
        frame_reservation_{frame_reservation} {
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (env && env->token != effective_token) {
        operation_env_ = *env;
        operation_env_.token = effective_token;
        use_operation_env_ = true;
      } else if (!env && effective_token.stop_possible()) {
        operation_env_.token = effective_token;
        use_operation_env_ = true;
      }
    }
  }

  io_env const* operation_env() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      return use_operation_env_ ? &operation_env_ : restore_env_;
    else
      return restore_env_;
  }

  bool await_ready() noexcept(noexcept(inner_.await_ready())) {
    return inner_.await_ready();
  }

  template <class Promise>
  auto await_suspend(std::coroutine_handle<Promise> h) noexcept(
      noexcept(inner_.await_suspend(h, static_cast<io_env const*>(nullptr)))) {
    frame_context_clear_on_exit<Traits> clear_on_exit;
    frame_await_allocation_scope<Traits> allocation_scope{frame_domain_,
                                                          frame_reservation_};
    if constexpr (is_void_v<decltype(inner_.await_suspend(h,
                                                          operation_env()))>) {
      inner_.await_suspend(h, operation_env());
    } else {
      auto result = inner_.await_suspend(h, operation_env());
      return result;
    }
  }

  auto await_resume() noexcept(noexcept(inner_.await_resume())) {
    if (frame_domain_)
      detail::restore_current_frame_context(frame_domain_, frame_reservation_);
    if (restore_env_) tls_io_env_key_.set(restore_env_);
    return inner_.await_resume();
  }
};

// ── return_mixin ─────────────────────────────────────────────────

template <class T>
struct return_mixin {
  optional<T> result_;

  void return_value(T v) noexcept { result_.emplace(ogi::move(v)); }

  T& result() noexcept {
    if (!result_) trap();
    return *result_;
  }
};

template <>
struct return_mixin<void> {
  void return_void() noexcept {}
};

// ── await_transform_mixin ──────────────────────────────────────

// Base case: no await_transform when cancellation is disabled
// AND context is tls_only.
template <CoroTraits Traits, class Promise>
struct await_transform_mixin {};

// Active when stop_token is enabled OR context is not tls_only.
// Handles cancel_point interception, token bridging, IoAwaitable
// detection, and TLS restoration wrapping.  Cancellation-enabled promises own
// a local stop_source; parent/env tokens request that source, while
// promise.token remains the effective local token passed to cancel_point and
// I/O awaiters.
template <CoroTraits Traits, class Promise>
  requires(Traits::cancellation == cancel_kind::stop_token ||
           Traits::context != context_kind::tls_only ||
           Traits::frame_provider::planned)
struct await_transform_mixin<Traits, Promise> {
  final_completion_awaiter await_transform(
      final_completion_awaiter a) noexcept {
    return a;
  }

  // cancel_point: exact overload, only when stop_token is active.
  cancel_point_awaiter await_transform(cancel_point) noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    return {static_cast<Promise&>(*this).effective_stop_token()};
  }

  // General awaitable: token bridging + io_env wrapping.
  template <class Aw>
  decltype(auto) await_transform(Aw&& a) noexcept {
    // Token bridging (when stop_token active).
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if constexpr (requires(remove_reference_t<Aw>& x) {
                      x.set_parent_token(stop_token{});
                    }) {
        a.set_parent_token(static_cast<Promise&>(*this).effective_stop_token());
      }
    }

    if constexpr (Traits::context != context_kind::tls_only ||
                  Traits::frame_provider::planned) {
      auto& promise = static_cast<Promise&>(*this);
      io_env const* env_ptr = nullptr;
      if constexpr (Traits::context != context_kind::tls_only)
        env_ptr = promise.env;
      frame_domain_ref frame_domain{};
      frame_reservation_ref frame_reservation{};
      if constexpr (Traits::frame_provider::planned) {
        frame_domain = promise.frame_domain;
        frame_reservation = promise.frame_reservation;
      }
      stop_token effective_token{};
      if constexpr (Traits::cancellation == cancel_kind::stop_token)
        effective_token = promise.effective_stop_token();

      // Resolve awaiter: standard lookup order — member operator
      // co_await first, then non-member (ADL), then use directly.
      if constexpr (requires { static_cast<Aw&&>(a).operator co_await(); }) {
        auto awaiter = static_cast<Aw&&>(a).operator co_await();
        if constexpr (Traits::context != context_kind::tls_only &&
                      IoAwaitable<decltype(awaiter)>)
          return io_transform_awaiter<Traits, decltype(awaiter)>{
              ogi::move(awaiter), env_ptr, effective_token, frame_domain,
              frame_reservation};
        else
          return tls_restore_awaiter<Traits, decltype(awaiter)>{
              ogi::move(awaiter), env_ptr, frame_domain, frame_reservation};
      } else if constexpr (requires {
                             operator co_await(static_cast<Aw&&>(a));
                           }) {
        auto awaiter = operator co_await(static_cast<Aw&&>(a));
        if constexpr (Traits::context != context_kind::tls_only &&
                      IoAwaitable<decltype(awaiter)>)
          return io_transform_awaiter<Traits, decltype(awaiter)>{
              ogi::move(awaiter), env_ptr, effective_token, frame_domain,
              frame_reservation};
        else
          return tls_restore_awaiter<Traits, decltype(awaiter)>{
              ogi::move(awaiter), env_ptr, frame_domain, frame_reservation};
      } else if constexpr (Traits::context != context_kind::tls_only &&
                           IoAwaitable<remove_reference_t<Aw>>) {
        // Direct IoAwaitable: store by value (move).  Storing by
        // reference would dangle after the coroutine suspends, since
        // the temporary's storage may be reclaimed before the async
        // operation completes.
        return io_transform_awaiter<Traits, remove_reference_t<Aw>>{
            static_cast<Aw&&>(a), env_ptr, effective_token, frame_domain,
            frame_reservation};
      } else {
        // Direct awaitable: store by reference, add TLS restoration.
        return tls_restore_awaiter<Traits, Aw&&>{
            static_cast<Aw&&>(a), env_ptr, frame_domain, frame_reservation};
      }
    } else {
      // tls_only context (with stop_token): passthrough.
      return static_cast<Aw&&>(a);
    }
  }
};

}  // namespace detail

// ── task ──────────────────────────────────────────────────────────
//
// Lifetime/shutdown contract: task is a single-owner handle to a coroutine
// frame.  Destroying a never-started task destroys the frame immediately.
// Destroying a started but unfinished task is a contract violation and traps;
// the ordinary owner never waits, detaches, leaks, or destroys a live frame.
// Callers that deliberately need the legacy cancel-and-join-on-destruction
// policy must opt into the explicitly named joining_task compatibility owner.
// Therefore the owning executor (and any continuation executor selected by the
// task) must remain alive and making progress until the task reaches final
// suspend and its destroy queue is drained.  Posting a continuation requires an
// accepting executor; concrete drain-stop executors may separately allow
// internal final-suspend destroy enqueueing during their stop drain window,
// including from a foreign worker.  Detached/root scheduling must transfer
// handle ownership with release() (normally via spawn_detached()); retaining a
// no-waiter async task after its owner drains the final-suspend destroy queue
// leaves a dangling handle.  Do not race task destruction or task final_suspend
// with executor stop/destruction beyond the owning executor's documented drain
// contract.

#if __has_cpp_attribute(clang::coro_await_elidable)
#define OGI_CORO_AWAIT_ELIDABLE [[clang::coro_await_elidable]]
#else
#define OGI_CORO_AWAIT_ELIDABLE
#endif

template <class T, CoroTraits Traits = cpu_trait>
class OGI_CORO_AWAIT_ELIDABLE task {
 public:
  // ── promise_type ──────────────────────────────────────────────

  struct promise_type : promise_fields<Traits>,
                        detail::return_mixin<T>,
                        detail::await_transform_mixin<Traits, promise_type> {
    using coro_traits = Traits;

    promise_type() noexcept {
      this->capture_frame_domain();
      this->owner = detail::current_owner_for_traits<Traits>();
    }

    task get_return_object() noexcept {
      if constexpr (Traits::context == context_kind::io_env ||
                    Traits::context == context_kind::both) {
        this->env = detail::tls_io_env_key_.get();
        if (this->env) {
          if constexpr (Traits::cancellation == cancel_kind::stop_token)
            this->set_parent_token(this->env->token);
          this->continuation_executor = this->env->compute_executor;
        }
      }
      return task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    static task get_return_object_on_allocation_failure() noexcept {
      return task{};
    }

    detail::initial_awaiter<Traits, promise_type> initial_suspend() noexcept {
      return {this};
    }

    final_awaiter<Traits> final_suspend() noexcept { return {}; }

    final_completion final_completion_{};

    [[no_unique_address]] conditional_field_t<
        Traits::scheduler == scheduler_kind::inline_only, void*, 10>
        inline_completion_object_{};

    [[no_unique_address]] conditional_field_t<
        Traits::scheduler == scheduler_kind::inline_only,
        void (*)(void*, promise_type*) noexcept, 11> inline_completion_{};

    bool inline_consume_before_destroy() noexcept
      requires(Traits::scheduler == scheduler_kind::inline_only)
    {
      if (!inline_completion_) return false;
      inline_completion_(inline_completion_object_, this);
      return true;
    }

    void unhandled_exception() noexcept {
      if constexpr (Traits::error_mode == error_kind::fail_fast) {
        trap();
      } else if constexpr (Traits::error_mode ==
                           error_kind::exception_capture) {
        this->exception = detail::capture_current_exception();
      } else {
        static_assert(Traits::error_mode == error_kind::io_result);
        // io_result represents expected operational failures as values.  A
        // C++ exception is not an io_result and no result object was produced,
        // so continuing would expose inactive promise storage.
        trap();
      }
    }

    // ── frame allocator ───────────────────────────────────────

    static void* operator new(size_t size) noexcept {
#ifdef OGI_CORO_DEBUG_ALLOC
      atomic_fetch_add(&coro_alloc_count, size_t{1}, memory_order::relaxed);
#endif
      using provider = typename Traits::frame_provider;
      static_assert(FrameProvider<provider>);
      auto* result = provider::try_allocate(size);
#ifdef OGI_CORO_DEBUG_ALLOC
      if (!result)
        atomic_fetch_sub(&coro_alloc_count, size_t{1}, memory_order::relaxed);
#endif
      return result;
    }

    static void operator delete(void* ptr, size_t size) noexcept {
#ifdef OGI_CORO_DEBUG_ALLOC
      atomic_fetch_sub(&coro_alloc_count, size_t{1}, memory_order::relaxed);
#endif
      using provider = typename Traits::frame_provider;
      static_assert(FrameProvider<provider>);
      provider::deallocate(ptr, size);
    }
  };

 private:
  std::coroutine_handle<promise_type> handle_;

  static void request_cancel_if_supported(promise_type& promise) noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      (void)promise.request_stop();
  }

  // Join with final_suspend after the caller has installed or observed the
  // final-state waiter protocol.  This wait deliberately has no timeout: under
  // the no-implicit-abandonment policy a task/awaiter cleanup path must not
  // detach from, leak, or destroy an in-flight frame merely because its
  // coroutine or executor is slow/stuck.  If progress never reaches final
  // suspend, the owner remains responsible and this join may block forever.
  static void wait_until_done_unbounded_join(uint32_t* word) noexcept {
    for (;;) {
      auto const observed =
          atomic_fetch_or(word, uint32_t{4}, memory_order::seq_cst);
      if ((observed & uint32_t{2}) != 0) {
        atomic_fetch_and(word, ~uint32_t{4}, memory_order::release);
        return;
      }
      if ((observed & uint32_t{1}) == 0 || (observed & ~uint32_t{1}) != 0)
        trap();
      detail::task_after_sleeper_registration_test_hook();
      detail::wait_word_equal(word, observed | uint32_t{4});
      auto const before_clear =
          atomic_fetch_and(word, ~uint32_t{4}, memory_order::acq_rel);
      if ((before_clear & uint32_t{2}) != 0) return;
    }
  }

  static void enqueue_after_waiter(std::coroutine_handle<promise_type> h,
                                   executor_ref owner) noexcept {
    if (!h) return;
    if (!owner) trap();
    // Explicit compatibility cleanup may intentionally join final_suspend
    // above, but the frame reclamation publication itself stays on ordinary
    // enqueue_destroy().  Do not switch this cleanup path to wait_enqueue_*;
    // it can run from final-suspend-adjacent/no-block contexts and may target
    // the executor that must drain the queue.
    owner.enqueue_destroy(h);
  }

  static bool install_waiter(std::coroutine_handle<promise_type> h) noexcept {
    auto& promise = h.promise();
    uint32_t expected = 0;
    if (atomic_compare_exchange_strong(&promise.final_state.word, &expected,
                                       uint32_t{1}, memory_order::acq_rel,
                                       memory_order::acquire))
      return true;
    if (expected == 2) return false;
    if (expected == 1 || expected == 3) return true;
    trap();
  }

  static void join_and_release_after_waiter_protocol(
      std::coroutine_handle<promise_type> h) noexcept {
    if (!h) return;

    auto& promise = h.promise();
    if (atomic_load(&promise.started, memory_order::acquire) == 0) {
      h.destroy();
      return;
    }

    auto owner = promise.owner;
    uint32_t expected = 0;
    if (atomic_compare_exchange_strong(&promise.final_state.word, &expected,
                                       uint32_t{1}, memory_order::acq_rel,
                                       memory_order::acquire)) {
      // We installed the waiter, so this release path owns the eventual destroy
      // enqueue.  Request cooperative cancellation if available, then perform
      // the intentional unbounded join; timing out here would abandon a live
      // frame with this object still responsible for final-state cleanup.
      request_cancel_if_supported(promise);
      wait_until_done_unbounded_join(&promise.final_state.word);
      enqueue_after_waiter(h, owner);
      return;
    }

    if (expected == 1) {
      // A waiter state was already installed.  The handle owner still cannot
      // abandon the handle, so it requests cancellation and waits unboundedly
      // for done before enqueueing destruction exactly once.
      request_cancel_if_supported(promise);
      wait_until_done_unbounded_join(&promise.final_state.word);
      enqueue_after_waiter(h, owner);
      return;
    }

    if (expected == 2) {
      if constexpr (Traits::scheduler == scheduler_kind::inline_only)
        enqueue_after_waiter(h, owner);
      return;
    }

    if (expected == 3) {
      enqueue_after_waiter(h, owner);
      return;
    }

    trap();
  }

  // Ordinary task and awaiter destruction is deliberately non-blocking.  A
  // live started frame still owned by either object means the caller failed to
  // transfer it to an await, task_scope, detached root, or explicit joining
  // owner.  Trapping keeps that lifetime error local instead of hiding an
  // unbounded wait in a destructor.
  static void release_without_waiting(
      std::coroutine_handle<promise_type> h) noexcept {
    if (!h) return;

    auto& promise = h.promise();
    if (atomic_load(&promise.started, memory_order::acquire) == 0) {
      h.destroy();
      return;
    }

    auto const state =
        atomic_load(&promise.final_state.word, memory_order::acquire);
    if ((state & uint32_t{2}) == 0) trap();

    if (state == 2) {
      // Async no-waiter roots enqueue themselves from final_suspend.  An
      // inline root has no scheduling owner, so its still-owning task performs
      // the synchronous inline-owner enqueue here.
      if constexpr (Traits::scheduler == scheduler_kind::inline_only)
        enqueue_after_waiter(h, promise.owner);
      return;
    }
    if (state == 3) {
      enqueue_after_waiter(h, promise.owner);
      return;
    }
    trap();
  }

  template <class ParentPromise>
  static executor_ref continuation_owner_for(
      std::coroutine_handle<ParentPromise> parent,
      executor_ref child_owner) noexcept {
    if constexpr (is_void_v<ParentPromise>) {
      return child_owner;
    } else if constexpr (requires(ParentPromise& p) { p.owner; }) {
      auto parent_owner = parent.promise().owner;
      return parent_owner ? parent_owner : child_owner;
    } else {
      return child_owner;
    }
  }

  template <class ParentPromise>
  static bool may_dispatch_continuation(
      std::coroutine_handle<ParentPromise> parent,
      promise_type& child_promise) noexcept {
    if constexpr (coro_continuation_policy<Traits>() !=
                  continuation_policy::same_executor_dispatch) {
      return false;
    } else if constexpr (is_void_v<ParentPromise>) {
      return false;
    } else if constexpr (requires(ParentPromise& promise) {
                           typename ParentPromise::coro_traits;
                           promise.owner;
                         }) {
      using parent_traits = typename ParentPromise::coro_traits;
      if constexpr (coro_continuation_policy<parent_traits>() !=
                        continuation_policy::same_executor_dispatch ||
                    Traits::priority > 1 || parent_traits::priority > 1) {
        return false;
      } else {
        auto parent_owner = parent.promise().owner;
        return parent_owner && same_executor(parent_owner, child_promise.owner);
      }
    } else {
      return false;
    }
  }

  // ── awaiter (returned by operator co_await) ───────────────────

  struct awaiter {
    std::coroutine_handle<promise_type> child_;
    bool waiter_installed_ = false;
    bool destroy_inline_ = false;
    [[no_unique_address]] conditional_field_t<!is_void_v<T>, optional<T>, 12>
        inline_result_;
    [[no_unique_address]] conditional_field_t<
        Traits::error_mode == error_kind::exception_capture,
        detail::captured_exception,
        13> inline_exception_;

    awaiter(std::coroutine_handle<promise_type> h) noexcept : child_(h) {}
    awaiter(awaiter&& o) noexcept
        : child_(ogi::exchange(o.child_, {})),
          waiter_installed_{ogi::exchange(o.waiter_installed_, false)},
          destroy_inline_{ogi::exchange(o.destroy_inline_, false)} {
      if constexpr (Traits::error_mode == error_kind::exception_capture)
        inline_exception_ = ogi::move(o.inline_exception_);
    }
    awaiter& operator=(awaiter&&) = delete;

    bool await_ready() const noexcept { return false; }

    static void inline_complete(void* object, promise_type* promise) noexcept
      requires(Traits::scheduler == scheduler_kind::inline_only)
    {
      auto& self = *static_cast<awaiter*>(object);
      if constexpr (Traits::error_mode == error_kind::exception_capture) {
        self.inline_exception_ = promise->exception;
        if (self.inline_exception_) {
          self.child_ = {};
          return;
        }
      }
      if constexpr (!is_void_v<T>)
        self.inline_result_.emplace(ogi::move(promise->result()));
      self.child_ = {};
    }

    template <class ParentPromise>
    std::coroutine_handle<> await_suspend(
        std::coroutine_handle<ParentPromise> parent) noexcept {
      auto& child_promise = child_.promise();
      child_promise.continuation = parent;
      if constexpr (Traits::scheduler == scheduler_kind::inline_only) {
        child_promise.inline_completion_object_ = this;
        child_promise.inline_completion_ = &awaiter::inline_complete;
      } else {
        child_promise.continuation_executor =
            continuation_owner_for(parent, child_promise.owner);
        child_promise.continuation_dispatch =
            may_dispatch_continuation(parent, child_promise) ? uint8_t{1}
                                                             : uint8_t{0};
        destroy_inline_ = child_promise.continuation_dispatch != 0;
        waiter_installed_ = install_waiter(child_);
      }
      return child_;  // symmetric transfer into the child body
    }

    auto await_resume() noexcept(Traits::error_mode !=
                                 error_kind::exception_capture) {
      if constexpr (Traits::scheduler == scheduler_kind::inline_only) {
        if constexpr (Traits::error_mode == error_kind::exception_capture) {
          if (inline_exception_)
            detail::rethrow_captured_exception(inline_exception_);
        }
        if constexpr (!is_void_v<T>) {
          if (!inline_result_) trap();
          return ogi::move(*inline_result_);
        }
      } else {
        if (waiter_installed_) {
          // final_awaiter publishes done before it posts this continuation.
          // Await-resume is therefore an acquire check, never a hidden wait.
          if ((atomic_load(&child_.promise().final_state.word,
                           memory_order::acquire) &
               uint32_t{2}) == 0)
            trap();
        } else {
          atomic_load(&child_.promise().final_state.word,
                      memory_order::acquire);
        }
        if constexpr (Traits::error_mode == error_kind::exception_capture) {
          auto& promise = child_.promise();
          if (promise.exception)
            detail::rethrow_captured_exception(promise.exception);
        }
        if constexpr (!is_void_v<T>)
          return ogi::move(child_.promise().result());
      }
    }

    ~awaiter() {
      if (!child_) return;
      if (waiter_installed_) {
        auto& promise = child_.promise();
        auto owner = promise.owner;
        if ((atomic_load(&promise.final_state.word, memory_order::acquire) &
             uint32_t{2}) == 0)
          trap();
        if (destroy_inline_)
          child_.destroy();
        else
          enqueue_after_waiter(child_, owner);
      } else {
        release_without_waiting(child_);
      }
    }
  };

 public:
  // ── lifecycle ─────────────────────────────────────────────────

  task() noexcept : handle_{} {}

  explicit task(std::coroutine_handle<promise_type> h) noexcept : handle_(h) {}

  task(task&& o) noexcept : handle_(ogi::exchange(o.handle_, {})) {}

  task& operator=(task&& o) noexcept {
    if (this != &o) {
      release_without_waiting(handle_);
      handle_ = ogi::exchange(o.handle_, {});
    }
    return *this;
  }

  // Never waits. A started unfinished task must already have transferred its
  // ownership to an await, task_scope, detached root, or joining_task.
  ~task() { release_without_waiting(handle_); }

  task(const task&) = delete;
  task& operator=(const task&) = delete;

  // ── access ────────────────────────────────────────────────────

  std::coroutine_handle<promise_type> handle() const noexcept {
    return handle_;
  }

  explicit operator bool() const noexcept { return bool(handle_); }

  std::coroutine_handle<promise_type> release() noexcept {
    return ogi::exchange(handle_, {});
  }

  // Explicit compatibility join. This may wait forever for non-cooperative
  // work or a stopped executor. Prefer task_scope's observable joins for new
  // code; joining_task exists only when destructor-based compatibility is
  // genuinely required.
  void join_and_destroy() noexcept {
    auto h = ogi::exchange(handle_, {});
    join_and_release_after_waiter_protocol(h);
  }

  // Install a non-owning completion notification before the task starts.
  // task_scope uses this after reserving a child record and before transferring
  // the raw handle to its executor.
  void set_final_completion(final_completion completion) noexcept {
    if (!handle_ || !completion.complete) trap();
    auto& promise = handle_.promise();
    if (atomic_load(&promise.started, memory_order::acquire) != 0 ||
        promise.final_completion_.complete)
      trap();
    promise.final_completion_ = completion;
  }

  void set_parent_token(stop_token tok) noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    if (!handle_) return;
    handle_.promise().set_parent_token(tok);
  }

  bool request_cancel() noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    if (!handle_) return false;
    return handle_.promise().request_stop();
  }

  // ── co_await ──────────────────────────────────────────────────

  awaiter operator co_await() && noexcept {
    return awaiter{ogi::exchange(handle_, {})};
  }
};

// Explicit legacy compatibility owner. Unlike ordinary task, destruction may
// request cooperative cancellation and wait without a deadline. Its name is
// intentionally loud so blocking destruction cannot enter planned code by
// accident.
template <class T, CoroTraits Traits = cpu_trait>
class joining_task {
  task<T, Traits> task_;

 public:
  joining_task() noexcept = default;
  explicit joining_task(task<T, Traits>&& value) noexcept
      : task_{ogi::move(value)} {}

  joining_task(joining_task const&) = delete;
  joining_task& operator=(joining_task const&) = delete;
  joining_task(joining_task&& other) noexcept : task_{ogi::move(other.task_)} {}
  joining_task& operator=(joining_task&& other) noexcept {
    if (this != &other) {
      task_.join_and_destroy();
      task_ = ogi::move(other.task_);
    }
    return *this;
  }

  ~joining_task() { task_.join_and_destroy(); }

  [[nodiscard]] task<T, Traits>& get() noexcept { return task_; }
  [[nodiscard]] const task<T, Traits>& get() const noexcept { return task_; }
  [[nodiscard]] task<T, Traits>* operator->() noexcept { return &task_; }
  [[nodiscard]] const task<T, Traits>* operator->() const noexcept {
    return &task_;
  }

  [[nodiscard]] task<T, Traits> release_task() noexcept {
    return ogi::move(task_);
  }
};

}  // namespace ogi
