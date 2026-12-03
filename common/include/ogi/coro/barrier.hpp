#pragma once

#include <coroutine>

#include <ogi/coro/detail/sync_wake.hpp>
#include <ogi/intrusive_stack.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── async_barrier ────────────────────────────────────────────────
//
// N-party barrier.  The Nth arriver resumes all N-1 waiters and
// itself continues without suspending.  The barrier auto-resets
// for the next phase.  Spinlock-protected, zero allocation.
//
// Wake modes:
//   * async_barrier{expected} resumes prior arrivers inline from the last
//     arriver;
//   * async_barrier{expected, executor_ref} posts those wakeups to that bound
//     executor;
//   * async_barrier{expected, capture_current_executor} captures each queued
//     prior arriver's current post-capable executor and wakes through that
//     target.
//
// Capture mode requires a usable detail::current_owner() (non-empty and not
// the built-in inline/destroy-only owner) on the lock-protected prior-arriver
// enqueue path.  The last arriver completes synchronously, does not suspend,
// and is not posted through any wake target.
//
// Destruction contract: no phase may be partially complete with prior-arriver
// waiter nodes still queued/linked in the barrier.  Destroying with such queued
// waiters is invalid and traps.  Waiters already detached and posted by a
// completed last arrival may still be coroutine-suspended, but no longer touch
// the barrier; their target executors must remain alive and accepting until
// they resume.  The destructor must not race with arrive_and_wait().

class async_barrier {
  struct waiter_node {
    std::coroutine_handle<> handle;
    waiter_node* next;
    executor_ref resume_exec;
  };

  size_t expected_;
  size_t arrived_{0};
  spinlock lock_;
  intrusive_stack<waiter_node, &waiter_node::next> waiters_;
  executor_ref post_exec_{};
  bool capture_waiter_executor_{false};

  static size_t checked_expected(size_t expected) noexcept {
    if (expected == 0) trap();
    return expected;
  }

 public:
  explicit async_barrier(size_t expected) noexcept
      : expected_{checked_expected(expected)} {}
  async_barrier(size_t expected, executor_ref exec) noexcept
      : expected_{checked_expected(expected)}, post_exec_{exec} {}
  async_barrier(size_t expected, capture_current_executor_t) noexcept
      : expected_{checked_expected(expected)}, capture_waiter_executor_{true} {}

  ~async_barrier() noexcept {
    lock_.lock();
    if (arrived_ != 0 || !waiters_.empty()) trap();
    lock_.unlock();
  }

  async_barrier(const async_barrier&) = delete;
  async_barrier& operator=(const async_barrier&) = delete;

  struct arrive_and_wait_awaiter {
    async_barrier& bar_;
    waiter_node node_;

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
      node_.handle = h;
      bar_.lock_.lock();
      ++bar_.arrived_;
      if (bar_.arrived_ == bar_.expected_) {
        // Last arriver: reset and collect all waiters.
        bar_.arrived_ = 0;
        auto* list = bar_.waiters_.drain();
        bar_.lock_.unlock();
        // Wake all prior arrivers.
        while (list) {
          auto* next = list->next;
          auto resume_exec = list->resume_exec;
          auto handle = list->handle;
          detail::resume_sync_waiter(resume_exec, handle);
          list = next;
        }
        return false;  // last arriver does not suspend
      }
      // Not the last: enqueue and suspend.
      node_.resume_exec = detail::sync_waiter_executor(
          bar_.post_exec_, bar_.capture_waiter_executor_);
      bar_.waiters_.push(&node_);
      bar_.lock_.unlock();
      return true;
    }

    void await_resume() const noexcept {}
  };

  arrive_and_wait_awaiter arrive_and_wait() noexcept { return {*this}; }
};

}  // namespace ogi
