#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/sync_wake.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/type_traits.hpp>
namespace ogi {

// ── async_event ──────────────────────────────────────────────────
//
// One-shot coroutine-aware signal.  Lock-free waiter management.
// Zero allocation: the wait_awaiter IS the intrusive list node.
//
// Wake modes:
//   * async_event{} resumes waiters inline from set();
//   * async_event{executor_ref} posts every wakeup to that bound executor;
//   * async_event{capture_current_executor} captures each waiter's current
//     post-capable executor and wakes that waiter through its captured target.
//
// Capture mode requires a usable detail::current_owner() (non-empty and not
// the built-in inline/destroy-only owner).  Because async_event keeps its
// lock-free state word, capture happens on the enqueue-attempt path after
// await_ready() has observed not-set but before the publishing CAS.  It may
// therefore capture/trap even if a racing set() later makes await_suspend()
// return false without actually suspending.
//
// Destruction contract: no waiter node may still be queued/linked in the
// event.  Destroying a not-yet-set event with queued waiters is invalid and
// traps.  set() detaches the waiter list before waking/posting, so destruction
// after set() has returned is valid with respect to this primitive even if
// posted bound/captured waiters have not resumed yet.  Those waiters no longer
// touch the event, but their target executors must remain alive and accepting
// until they resume.  The destructor must not race with wait(), set(), or
// reset().
//
// State encoding (single atomic uintptr_t):
//   0     = not set, no waiters
//   1     = set  (all future waits return immediately)
//   ptr>1 = not set, head of singly-linked LIFO waiter stack

class async_event {
  uintptr_t state_{0};
  executor_ref post_exec_{};
  bool capture_waiter_executor_{false};

  static constexpr uintptr_t not_set = 0;
  static constexpr uintptr_t is_set = 1;

 public:
  async_event() noexcept = default;
  explicit async_event(executor_ref exec) noexcept : post_exec_{exec} {}
  explicit async_event(capture_current_executor_t) noexcept
      : capture_waiter_executor_{true} {}

  ~async_event() noexcept {
    if (atomic_load(&state_, memory_order::acquire) > is_set) trap();
  }

  async_event(const async_event&) = delete;
  async_event& operator=(const async_event&) = delete;

  struct wait_awaiter {
    async_event& evt_;
    std::coroutine_handle<> handle_;
    wait_awaiter* next_{nullptr};
    executor_ref resume_exec_{};

    bool await_ready() const noexcept {
      return atomic_load(&evt_.state_, memory_order::acquire) == is_set;
    }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
      handle_ = h;
      // async_event's lock-free path captures on the enqueue-attempt path:
      // after await_ready() observed not-set, but before any state recheck that
      // may discover a racing set() and return false without suspension.
      resume_exec_ = detail::sync_waiter_executor(
          evt_.post_exec_, evt_.capture_waiter_executor_);
      uintptr_t old = atomic_load(&evt_.state_, memory_order::relaxed);
      for (;;) {
        if (old == is_set) return false;  // set between ready and suspend
        next_ =
            (old == not_set) ? nullptr : reinterpret_cast<wait_awaiter*>(old);
        uintptr_t desired = reinterpret_cast<uintptr_t>(this);
        if (atomic_compare_exchange_strong(&evt_.state_, &old, desired,
                                           memory_order::release,
                                           memory_order::relaxed))
          return true;  // enqueued — suspend
        detail::cpu_relax();
      }
    }

    void await_resume() const noexcept {}
  };

  wait_awaiter wait() noexcept { return {*this}; }

  void set() noexcept {
    auto old = atomic_exchange(&state_, is_set, memory_order::acq_rel);
    if (old <= is_set) return;  // was not_set or already set
    // Walk the captured waiter list and wake each waiter through the target
    // stored in that waiter's node.
    auto* node = reinterpret_cast<wait_awaiter*>(old);
    while (node) {
      auto* next = node->next_;
      auto resume_exec = node->resume_exec_;
      auto handle = node->handle_;
      detail::resume_sync_waiter(resume_exec, handle);
      node = next;
    }
  }

  void reset() noexcept {
    uintptr_t expected = is_set;
    atomic_compare_exchange_strong(&state_, &expected, not_set,
                                   memory_order::release,
                                   memory_order::relaxed);
  }
};

}  // namespace ogi
