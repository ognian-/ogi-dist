#pragma once

#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── spinlock ───────────────────────────────────────────────────────
//
// One-byte atomic test-and-set spinlock.  Zero metadata overhead
// beyond the `uint8_t` state itself; trivially destructible; default-
// constructed to the free state.  `lock()` spins with acquire
// ordering on `atomic_exchange` and an architecture pause/yield hint;
// `unlock()` does a release-ordered `atomic_store(0)`.  No backoff, no
// fairness guarantees — intended
// for critical sections measured in a handful of instructions, not
// for contested locks.
//
// Intended for inline storage inside small coroutine primitives —
// `async_semaphore`, `async_barrier`, `async_latch`, `channel<T>`,
// and the internal `stop_state` — where the pthread-backed
// `ogi::pthread::spinlock` would be too heavy (non-trivial
// destructor, pthread_spinlock_t dependency) and an `ogi::mutex`
// would force kernel involvement for what is a sub-microsecond
// critical section at best.  The previous incarnation was the same
// six-line `spin_acquire()` / `spin_release()` pair copy-pasted into
// four coroutine primitives plus a near-duplicate under different
// names on `stop_state`; this header is the single-point-of-change
// replacement.  See FRICTION.md item #24.
//
// Exposes `lock()` / `unlock()`, so `ogi::lock_guard<ogi::spinlock>`
// from `ogi/pthread/mutex.hpp` works — but consuming that header
// just to get `lock_guard` would pull pthread into translation units
// that don't otherwise need it, so the coro-primitive call sites
// prefer direct `lock_.lock()` / `lock_.unlock()` calls.  The
// `lock_guard` compatibility is preserved as an option for future
// users who already include the pthread header for other reasons.
//
// Non-copyable, non-movable: a spinlock's state is bound to its
// storage location (waiters would see the wrong byte after a move)
// and there is no reasonable semantics for copying a held lock.

class spinlock {
  uint8_t state_{0};  // 0=free, 1=held (atomic)

 public:
  spinlock() noexcept = default;

  spinlock(const spinlock&) = delete;
  spinlock& operator=(const spinlock&) = delete;
  spinlock(spinlock&&) = delete;
  spinlock& operator=(spinlock&&) = delete;

  void lock() noexcept {
    while (atomic_exchange(&state_, uint8_t{1}, memory_order::acquire))
      detail::cpu_relax();
  }

  void unlock() noexcept {
    atomic_store(&state_, uint8_t{0}, memory_order::release);
  }
};

}  // namespace ogi
