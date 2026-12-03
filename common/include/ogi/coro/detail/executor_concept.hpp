#pragma once

#include <coroutine>

#include <ogi/concepts.hpp>

namespace ogi {

// ── Executor concept ──────────────────────────────────────────────
//
// Shutdown vocabulary used by all executor implementations:
//   accepting         external posts are accepted;
//   closing/stopping  external submit gates are closing/closed, future
//                     synchronized external posts are rejected, and the
//                     executor performs only the drain work documented by its
//                     concrete stop mode;
//   stopped/destroyed use is invalid except for explicitly documented,
//                     serialized idempotent stop()/close() calls.
//
// Direct wrapper calls may race stop()/close() only while object lifetime is
// otherwise guaranteed.  Shared executor_handle/lifetime-aware executor_ref
// paths retain the executor core and are the safe API for calls that may outlive
// the public wrapper.  Legacy/custom executors that do not opt in to the shared
// core ABI retain the old external-lifetime precondition.
//
// post(h)      : enqueue h for later execution while accepting; never runs h
//                inline.  It is a publication operation: short internal queue
//                locks are allowed, but it must not wait for queued work to
//                run, for executor progress, or for user code.  The chosen
//                after-stop policy for hardening phases is try_post(h) ->
//                false and post(h) -> trap on synchronized rejection, while
//                preserving post(h) for this concept.  post(h) is not a
//                blocking backpressure hook; component-specific wait_* APIs,
//                where present, remain opt-in and outside this concept/vtable.
// dispatch(h)  : return h iff the caller is already on this executor
//                (caller symmetric-transfers into h); otherwise call
//                post(h) and return std::noop_coroutine().  The
//                implementation never calls h.resume() itself.  This
//                shape enforces the resumption invariant: every
//                resume of a suspended coroutine is either a
//                symmetric transfer or a queued post, never an
//                inline h.resume() from an arbitrary thread.
// running_in_this_thread() : true iff caller is a worker of this executor.
// enqueue_destroy(h) : enqueue a final-suspended coroutine frame for destroy;
//                      this is part of the core concept because task
//                      final_suspend uses the owning executor to reclaim
//                      frames. External calls follow the same lifetime
//                      contract as post().
// drain_destroy(n)   : destroy up to n queued frames; return count drained.

template <class E>
concept Executor = requires(E& e, std::coroutine_handle<> h, size_t n) {
  { e.post(h) };
  { e.dispatch(h) } -> SameAs<std::coroutine_handle<>>;
  { e.running_in_this_thread() } -> SameAs<bool>;
  { e.enqueue_destroy(h) };
  { e.drain_destroy(n) } -> SameAs<size_t>;
};

}  // namespace ogi
