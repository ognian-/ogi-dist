#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/final_awaiter.hpp>
#include <ogi/coro/detail/sync_wake.hpp>
#include <ogi/intrusive_stack.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── async_latch ──────────────────────────────────────────────────
//
// Count-down latch for coroutine waiters.
//
// Wake modes:
//   * async_latch{count} resumes waiters inline from count_down();
//   * async_latch{count, executor_ref} posts every wakeup to that bound
//     executor;
//   * async_latch{count, capture_current_executor} captures each queued
//     waiter's current post-capable executor and wakes through that target.
//
// Capture mode requires a usable detail::current_owner() (non-empty and not
// the built-in inline/destroy-only owner) on the lock-protected enqueue path.
// Already-ready wait paths complete synchronously and do not consult
// current-owner TLS.
//
// Destruction contract: no waiter node may still be queued/linked in the
// latch.  Destroying a not-ready latch with queued waiters is invalid and
// traps.  Waiters already detached and posted by a completed count_down() may
// still be coroutine-suspended, but no longer touch the latch; their target
// executors must remain alive and accepting until they resume.  Callers must
// externally ensure no coroutine will call count_down() or wait() after
// destruction.  The destructor must not race with wait() or count_down().

class async_latch {
  struct waiter_node {
    std::coroutine_handle<> handle;
    waiter_node* next;
    executor_ref resume_exec;
  };

  size_t count_;
  spinlock lock_;
  intrusive_stack<waiter_node, &waiter_node::next> waiters_;
  executor_ref post_exec_;
  bool capture_waiter_executor_{false};

 public:
  explicit async_latch(size_t count) noexcept : count_{count} {}

  explicit async_latch(size_t count, executor_ref exec) noexcept
      : count_{count}, post_exec_{exec} {}

  explicit async_latch(size_t count, capture_current_executor_t) noexcept
      : count_{count}, capture_waiter_executor_{true} {}

  ~async_latch() noexcept {
    lock_.lock();
    if (!waiters_.empty()) trap();
    lock_.unlock();
  }

  async_latch(const async_latch&) = delete;
  async_latch& operator=(const async_latch&) = delete;

  struct wait_awaiter {
    async_latch& latch_;
    waiter_node node_;

    bool await_ready() noexcept {
      if (atomic_load(&latch_.count_, memory_order::acquire) == 0) return true;
      return false;
    }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
      node_.handle = h;
      latch_.lock_.lock();
      if (latch_.count_ == 0) {
        latch_.lock_.unlock();
        return false;
      }
      node_.resume_exec = detail::sync_waiter_executor(
          latch_.post_exec_, latch_.capture_waiter_executor_);
      latch_.waiters_.push(&node_);
      latch_.lock_.unlock();
      return true;
    }

    void await_resume() const noexcept {}
  };

  wait_awaiter wait() noexcept { return {*this}; }

  bool is_ready() noexcept {
    return atomic_load(&count_, memory_order::acquire) == 0;
  }

  void count_down(size_t n = 1) noexcept {
    waiter_node* list = nullptr;

    lock_.lock();
    if (n > count_) trap();
    size_t c = count_ - n;
    atomic_store(&count_, c, memory_order::release);
    if (c == 0) list = waiters_.drain();
    lock_.unlock();

    while (list) {
      auto* next = list->next;
      auto resume_exec = list->resume_exec;
      auto handle = list->handle;
      detail::resume_sync_waiter(resume_exec, handle);
      list = next;
    }
  }
};

namespace detail {

inline void async_latch_count_down_final(void* p) noexcept {
  static_cast<async_latch*>(p)->count_down();
}

}  // namespace detail

inline final_completion_awaiter count_down_on_final_suspend(
    async_latch& latch) noexcept {
  return {final_completion{&latch, detail::async_latch_count_down_final}};
}

}  // namespace ogi
