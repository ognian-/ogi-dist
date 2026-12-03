#pragma once

#include <coroutine>

#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/sync_wake.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>

namespace ogi::detail {

// Select the wake target that a synchronisation primitive should store in an
// embedded waiter node.  Inline/bound mode returns the primitive-wide executor
// unchanged.  Capture mode uses the executor currently running this enqueue
// path via current_owner_guard-installed TLS.  It deliberately traps instead
// of falling back to inline wakeup when no usable post-capable owner is
// installed, and rejects the built-in inline/destroy-only owner.
inline executor_ref sync_waiter_executor(executor_ref const& bound,
                                         bool capture_current) noexcept {
  if (!capture_current) return bound;
  if (bound) trap();

  auto owner = current_owner();
  if (!owner || same_executor(owner, inline_owner())) trap();
  return owner;
}

// Final publication helper for sync waiters.  A null target resumes inline;
// a non-null target posts using normal executor_ref::post() semantics only.
inline void resume_sync_waiter(executor_ref target,
                               std::coroutine_handle<> h) noexcept {
  resume_inline_or_post_ref(target, h);
}

}  // namespace ogi::detail
