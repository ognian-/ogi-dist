#pragma once

#include <coroutine>

#include <ogi/coro/detail/executor_concept.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// ── schedule_on_awaitable ─────────────────────────────────────────
//
// Always-post suspension.  The current coroutine is posted to ex and resumes
// on one of its workers.  Use when the intent is "move this coroutine to ex,"
// regardless of where the caller runs now.  This generic scheduling awaitable
// deliberately uses Executor::post() only; component-specific blocking wait_*
// APIs are never hidden behind schedule_on().
//
// Shared-lifetime overloads (executor_handle, executor_ref, and executors that
// opt in via executor_core_traits) store an executor_ref in the awaiter.  That
// ref retains the shared core while the coroutine is suspended, so temporary
// handles and destroyed public wrappers cannot leave the posted continuation
// with only a dangling wrapper address.  The legacy E& overload remains for
// non-opted-in executors and keeps the old requirement that the executor object
// outlive the awaiter and posted continuation.

struct schedule_on_ref_awaitable {
  executor_ref executor;

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) { executor.post(h); }
  void await_resume() const noexcept {}
};

inline schedule_on_ref_awaitable schedule_on(executor_ref ex) noexcept {
  return {ogi::move(ex)};
}

inline schedule_on_ref_awaitable schedule_on(
    executor_handle const& ex) noexcept {
  return {executor_ref{ex}};
}

template <Executor E>
  requires(SharedExecutorCore<E> && !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
schedule_on_ref_awaitable schedule_on(E& ex) noexcept {
  return {executor_ref{ex}};
}

template <Executor E>
struct schedule_on_awaitable {
  E& executor;

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) { executor.post(h); }
  void await_resume() const noexcept {}
};

template <Executor E>
  requires(!SharedExecutorCore<E> && !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
schedule_on_awaitable<E> schedule_on(E& ex) noexcept {
  return {ex};
}

// ── dispatch_awaitable ────────────────────────────────────────────
//
// Symmetric-transfer dispatch.  If the current coroutine already runs on ex,
// resume inline via symmetric transfer (no queue round-trip).  Otherwise post
// to ex and resume when a worker picks up the handle.  The return value of the
// underlying dispatch is fed directly to await_suspend's return, which makes the
// inline path branchless in generated code.  Shared-lifetime overloads retain
// the target core exactly like schedule_on(); the legacy overload stores E& and
// preserves the old external-lifetime precondition for non-opted-in executors.

struct dispatch_ref_awaitable {
  executor_ref executor;

  bool await_ready() const noexcept { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> h) noexcept {
    return executor.dispatch(h);
  }
  void await_resume() const noexcept {}
};

inline dispatch_ref_awaitable dispatch_on(executor_ref ex) noexcept {
  return {ogi::move(ex)};
}

inline dispatch_ref_awaitable dispatch_on(
    executor_handle const& ex) noexcept {
  return {executor_ref{ex}};
}

template <Executor E>
  requires(SharedExecutorCore<E> && !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
dispatch_ref_awaitable dispatch_on(E& ex) noexcept {
  return {executor_ref{ex}};
}

template <Executor E>
struct dispatch_awaitable {
  E& executor;

  bool await_ready() const noexcept { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> h) noexcept {
    return executor.dispatch(h);
  }
  void await_resume() const noexcept {}
};

template <Executor E>
  requires(!SharedExecutorCore<E> && !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
dispatch_awaitable<E> dispatch_on(E& ex) noexcept {
  return {ex};
}

}  // namespace ogi
