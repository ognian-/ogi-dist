#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/sync_wake.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>
namespace ogi {

// ── async_mutex ──────────────────────────────────────────────────
//
// Coroutine-aware fair FIFO mutex.
// Zero allocation: the lock_awaiter (on the coroutine frame) is the intrusive
// FIFO waiter node.
//
// Wake modes:
//   * async_mutex{} resumes the next owner inline from unlock();
//   * async_mutex{executor_ref} posts ownership-transfer wakeups to that bound
//     executor while preserving the logical lock transfer;
//   * async_mutex{capture_current_executor} captures each queued waiter's
//     current post-capable executor and transfers ownership through that target.
//
// Capture mode requires a usable detail::current_owner() (non-empty and not
// the built-in inline/destroy-only owner) on the contended FIFO enqueue path.
// Uncontended fast-path and lock-recheck acquisitions complete synchronously
// and do not consult current-owner TLS.
//
// Destruction contract: the mutex must be unlocked and have no suspended
// waiters or posted-but-not-yet-resumed owner.  Destroying a locked mutex or a
// mutex with waiters is invalid and traps.  A posted bound/captured owner keeps
// the mutex logically locked until it resumes and later unlocks; its target
// executor must remain alive and accepting until then.  The destructor must not
// race with lock() or unlock().
//
// State representation:
//   locked_    = atomic byte, 0 unlocked / 1 logically locked
//   wait_head_ = oldest queued waiter, protected by queue_lock_
//   wait_tail_ = newest queued waiter, protected by queue_lock_
//
// Once a waiter is queued, later contended arrivals append behind it.  unlock()
// pops only the oldest waiter and leaves locked_ set until that posted/inline
// owner eventually unlocks.  A release/acquire handoff word in the waiter node
// publishes the previous owner's critical-section writes to the resumed owner.

class async_mutex {
 public:
  struct [[nodiscard]] lock_awaiter;

 private:
  uint8_t locked_{0};
  spinlock queue_lock_;
  lock_awaiter* wait_head_{nullptr};
  lock_awaiter* wait_tail_{nullptr};
  executor_ref post_exec_{};
  bool capture_waiter_executor_{false};

  static constexpr uint8_t unlocked = 0;
  static constexpr uint8_t locked = 1;

 public:
  async_mutex() noexcept = default;
  explicit async_mutex(executor_ref exec) noexcept : post_exec_{exec} {}
  explicit async_mutex(capture_current_executor_t) noexcept
      : capture_waiter_executor_{true} {}

  ~async_mutex() noexcept {
    queue_lock_.lock();
    auto is_locked = atomic_load(&locked_, memory_order::acquire) != unlocked;
    auto has_waiters = wait_head_ != nullptr || wait_tail_ != nullptr;
    if (is_locked || has_waiters) trap();
    queue_lock_.unlock();
  }

  async_mutex(const async_mutex&) = delete;
  async_mutex& operator=(const async_mutex&) = delete;

  struct [[nodiscard]] lock_awaiter {
    async_mutex& mtx_;
    std::coroutine_handle<> handle_;
    lock_awaiter* next_{nullptr};
    uint8_t handoff_ready_{0};
    executor_ref resume_exec_{};
    bool did_suspend_{false};

    bool await_ready() noexcept {
      // Fast path: try to acquire uncontended.
      uint8_t expected = unlocked;
      return atomic_compare_exchange_strong(
          &mtx_.locked_, &expected, locked, memory_order::acquire,
          memory_order::relaxed);
    }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
      handle_ = h;
      next_ = nullptr;
      handoff_ready_ = 0;
      did_suspend_ = false;

      mtx_.queue_lock_.lock();
      if ((mtx_.wait_head_ == nullptr) != (mtx_.wait_tail_ == nullptr)) trap();

      if (mtx_.wait_head_ == nullptr) {
        // Mutex may have become free between await_ready() and
        // await_suspend().  Acquire it without suspending when possible.
        uint8_t expected = unlocked;
        if (atomic_compare_exchange_strong(
                &mtx_.locked_, &expected, locked, memory_order::acquire,
                memory_order::relaxed)) {
          mtx_.queue_lock_.unlock();
          return false;
        }
      } else if (atomic_load(&mtx_.locked_, memory_order::acquire) ==
                 unlocked) {
        trap();
      }

      // Contended path: append at the FIFO tail after storing this waiter's
      // wake target.  Capture mode resolves the current owner only on this
      // enqueue-and-suspend path.
      resume_exec_ = detail::sync_waiter_executor(
          mtx_.post_exec_, mtx_.capture_waiter_executor_);
      if (mtx_.wait_tail_) {
        mtx_.wait_tail_->next_ = this;
      } else {
        mtx_.wait_head_ = this;
      }
      mtx_.wait_tail_ = this;
      did_suspend_ = true;
      mtx_.queue_lock_.unlock();
      return true;
    }

    void await_resume() const noexcept {
      if (!did_suspend_) return;
      if (atomic_load(&handoff_ready_, memory_order::acquire) != uint8_t{1})
        trap();
    }
  };

  lock_awaiter lock() noexcept { return {*this}; }

  void unlock() noexcept {
    queue_lock_.lock();
    if (atomic_load(&locked_, memory_order::acquire) == unlocked) trap();
    if ((wait_head_ == nullptr) != (wait_tail_ == nullptr)) trap();

    auto* winner = wait_head_;
    if (!winner) {
      atomic_store(&locked_, unlocked, memory_order::release);
      queue_lock_.unlock();
      return;
    }

    wait_head_ = winner->next_;
    if (!wait_head_) wait_tail_ = nullptr;
    winner->next_ = nullptr;

    atomic_store(&winner->handoff_ready_, uint8_t{1}, memory_order::release);
    auto resume_exec = winner->resume_exec_;
    auto handle = winner->handle_;

    queue_lock_.unlock();
    detail::resume_sync_waiter(resume_exec, handle);
  }
};

}  // namespace ogi
