#pragma once

#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// ── spawn_detached ───────────────────────────────────────────────
//
// Callable-only fire-and-forget entry point.  The callable is invoked while
// the target executor is installed as the current coroutine owner, so any
// task<> frame it constructs records the right destroy owner at promise
// construction time.  The returned task is released immediately and scheduled
// with ordinary Executor::post(); spawn_detached does not hide a blocking
// wait_post()/wait_* backpressure policy inside generic scheduling.  Completion
// cleanup is handled by the executor destroy queue.

template <Executor E, class Callable>
void spawn_detached(E& exec, Callable&& callable) {
  detail::current_owner_guard owner_guard{executor_ref{exec}};
  auto task = static_cast<Callable&&>(callable)();
  if constexpr (requires { static_cast<bool>(task); })
    if (!static_cast<bool>(task)) trap();
  exec.post(task.release());
}

// Owning handles are safe API-boundary roots and may be passed as temporaries,
// e.g. spawn_detached(ex.share(), ...).  The temporary handle only has to live
// until the root coroutine is posted; the promise owner is an executor_ref that
// retains the underlying core.
template <class Callable>
void spawn_detached(executor_handle const& exec, Callable&& callable) {
  detail::current_owner_guard owner_guard{executor_ref{exec}};
  auto task = static_cast<Callable&&>(callable)();
  if constexpr (requires { static_cast<bool>(task); })
    if (!static_cast<bool>(task)) trap();
  exec.post(task.release());
}

// I/O-context fire-and-forget entry point.  The io_env object is installed by
// pointer, so the object and token storage must outlive every task and awaiter
// that observes it.  Its executor_ref fields may be lifetime-aware when built
// from shared handles.  The environment is installed only while constructing
// the root task; later initial/resume points restore TLS from the
// promise-captured env.  The destroy owner is the env compute executor when
// present; otherwise the initial scheduling executor is used as the
// compute/destroy owner.
template <Executor E, class Callable>
void spawn_detached(E& exec, io_env const& env, Callable&& callable) {
  executor_ref owner = env.compute_executor;
  if (!owner) owner = executor_ref{exec};
  detail::current_owner_guard owner_guard{owner};
  scoped_io_env env_guard{env};
  auto task = static_cast<Callable&&>(callable)();
  if constexpr (requires { static_cast<bool>(task); })
    if (!static_cast<bool>(task)) trap();
  exec.post(task.release());
}

template <class Callable>
void spawn_detached(executor_handle const& exec, io_env const& env,
                    Callable&& callable) {
  executor_ref owner = env.compute_executor;
  if (!owner) owner = executor_ref{exec};
  detail::current_owner_guard owner_guard{owner};
  scoped_io_env env_guard{env};
  auto task = static_cast<Callable&&>(callable)();
  if constexpr (requires { static_cast<bool>(task); })
    if (!static_cast<bool>(task)) trap();
  exec.post(task.release());
}

// Planned detached admission. The caller reserves the root frame before this
// function; allocation failure is a value and no coroutine is posted. For an
// executor with try_post(), queue rejection also restores task ownership and
// destroys the never-consumed frame before returning.
template <Executor E, class Callable>
[[nodiscard]] expected<void, resource_errc> try_spawn_detached(
    E& exec, frame_reservation& reservation, Callable&& callable) {
  detail::current_owner_guard owner_guard{executor_ref{exec}};
  scoped_frame_reservation frame_guard{reservation};
  auto task = static_cast<Callable&&>(callable)();
  if (!task)
    return unexpected{frame_guard.failed() ? frame_guard.error()
                                           : resource_errc::capacity_exhausted};
  auto h = task.release();
  if constexpr (requires(E& target, std::coroutine_handle<> handle) {
                  { target.try_post(handle) } -> SameAs<bool>;
                }) {
    if (!exec.try_post(h)) {
      decltype(task) reclaim{h};
      return unexpected{resource_errc::base_rejected};
    }
  } else {
    exec.post(h);
  }
  return {};
}

// Planned I/O-context root admission. The environment and its typed frame
// domain are installed before the reservation so the promise captures both the
// I/O context and the stable group budget. The same no-partial-post contract as
// the non-I/O overload applies.
template <Executor E, class Callable>
[[nodiscard]] expected<void, resource_errc> try_spawn_detached(
    E& exec, io_env const& env, frame_reservation& reservation,
    Callable&& callable) {
  executor_ref owner = env.compute_executor;
  if (!owner) owner = executor_ref{exec};
  detail::current_owner_guard owner_guard{owner};
  scoped_io_env env_guard{env};
  scoped_frame_reservation frame_guard{reservation};
  auto task = static_cast<Callable&&>(callable)();
  if (!task)
    return unexpected{frame_guard.failed() ? frame_guard.error()
                                           : resource_errc::capacity_exhausted};
  auto h = task.release();
  if constexpr (requires(E& target, std::coroutine_handle<> handle) {
                  { target.try_post(handle) } -> SameAs<bool>;
                }) {
    if (!exec.try_post(h)) {
      decltype(task) reclaim{h};
      return unexpected{resource_errc::base_rejected};
    }
  } else {
    exec.post(h);
  }
  return {};
}

}  // namespace ogi
