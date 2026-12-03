#pragma once

#include <coroutine>

#include <ogi/coro/detail/sync_wake.hpp>
#include <ogi/intrusive_stack.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── async_semaphore ──────────────────────────────────────────────
//
// Counting semaphore with spinlock-protected waiter list.
// Zero allocation: acquire_awaiter embeds the waiter node.
// Wakeups are always performed outside the spinlock.
//
// Wake modes:
//   * async_semaphore{initial} resumes waiters inline from release();
//   * async_semaphore{initial, executor_ref} posts every wakeup to that bound
//     executor;
//   * async_semaphore{initial, capture_current_executor} captures each queued
//     waiter's current post-capable executor and wakes through that target.
//
// Capture mode requires a usable detail::current_owner() (non-empty and not
// the built-in inline/destroy-only owner) on the lock-protected enqueue path.
// Count-available acquire paths complete synchronously and do not consult
// current-owner TLS.
//
// Destruction contract: no acquire waiter node may still be queued/linked in
// the semaphore.  Destroying with queued acquire waiters is invalid and traps.
// Waiters already detached and posted by a completed release() may still be
// coroutine-suspended, but no longer touch the semaphore; their target
// executors must remain alive and accepting until they resume.  Acquired users
// are not tracked; callers must externally ensure no coroutine will touch the
// semaphore after destruction.  The destructor must not race with acquire() or
// release().

class async_semaphore {
  struct waiter_node {
    std::coroutine_handle<> handle;
    waiter_node* next;
    executor_ref resume_exec;
  };
  using waiter_stack = intrusive_stack<waiter_node, &waiter_node::next>;

  size_t count_;
  spinlock lock_;
  waiter_stack waiters_;
  executor_ref post_exec_{};
  bool capture_waiter_executor_{false};

 public:
  explicit async_semaphore(size_t initial) noexcept : count_{initial} {}
  async_semaphore(size_t initial, executor_ref exec) noexcept
      : count_{initial}, post_exec_{exec} {}
  async_semaphore(size_t initial, capture_current_executor_t) noexcept
      : count_{initial}, capture_waiter_executor_{true} {}

  ~async_semaphore() noexcept {
    lock_.lock();
    if (!waiters_.empty()) trap();
    lock_.unlock();
  }

  async_semaphore(const async_semaphore&) = delete;
  async_semaphore& operator=(const async_semaphore&) = delete;

  struct acquire_awaiter {
    async_semaphore& sem_;
    waiter_node node_;

    bool await_ready() noexcept {
      sem_.lock_.lock();
      if (sem_.count_ > 0) {
        --sem_.count_;
        sem_.lock_.unlock();
        return true;
      }
      sem_.lock_.unlock();
      return false;
    }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
      node_.handle = h;
      sem_.lock_.lock();
      if (sem_.count_ > 0) {
        --sem_.count_;
        sem_.lock_.unlock();
        return false;  // acquired — do not suspend
      }
      node_.resume_exec = detail::sync_waiter_executor(
          sem_.post_exec_, sem_.capture_waiter_executor_);
      sem_.waiters_.push(&node_);
      sem_.lock_.unlock();
      return true;
    }

    void await_resume() const noexcept {}
  };

  acquire_awaiter acquire() noexcept { return {*this}; }

  void release(size_t n = 1) noexcept {
    // Collect waiters to wake under the lock; wake outside.
    // Detach the satisfiable prefix of the waiter list in one pass
    // so there is no fixed-size batch limit.
    waiter_stack to_resume;

    lock_.lock();
    count_ += n;
    while (count_ > 0 && !waiters_.empty()) {
      to_resume.push(waiters_.pop());
      --count_;
    }
    lock_.unlock();

    while (!to_resume.empty()) {
      auto* node = to_resume.pop();
      auto resume_exec = node->resume_exec;
      auto handle = node->handle;
      detail::resume_sync_waiter(resume_exec, handle);
    }
  }
};

}  // namespace ogi
