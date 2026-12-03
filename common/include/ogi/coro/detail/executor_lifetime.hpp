#pragma once

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/optional.hpp>
#include <ogi/type_traits.hpp>

namespace ogi::detail {

// Gate for short external submission critical sections.  A permit protects
// only publication into executor-owned queues and wake/command state; it must
// be released before any coroutine is resumed or other user code runs.  The
// single word uses the high bit as the closed flag and the remaining bits as
// the active permit count so close-and-wait can sleep on one futex/umtx
// address.  Closing the gate is the submission cut-off used by stop()/close():
// producers that fail to acquire a permit reject without touching executor
// storage, and producers that already hold one finish publication before
// teardown proceeds.
class submit_gate {
  static constexpr uint32_t closed_bit = uint32_t{1} << 31;
  static constexpr uint32_t active_mask = ~closed_bit;

  uint32_t state_;

  void release_permit() noexcept;

 public:
  class permit {
    submit_gate* gate_;

    friend class submit_gate;

    explicit permit(submit_gate* gate) noexcept : gate_{gate} {}

   public:
    permit() noexcept : gate_{nullptr} {}
    permit(permit const&) = delete;
    permit& operator=(permit const&) = delete;

    permit(permit&& other) noexcept : gate_{other.gate_} {
      other.gate_ = nullptr;
    }

    permit& operator=(permit&& other) noexcept {
      if (this != &other) {
        if (gate_) gate_->release_permit();
        gate_ = other.gate_;
        other.gate_ = nullptr;
      }
      return *this;
    }

    ~permit() noexcept {
      if (gate_) gate_->release_permit();
    }

    bool owns_permit() const noexcept { return gate_ != nullptr; }
    explicit operator bool() const noexcept { return owns_permit(); }

    void release() noexcept {
      if (!gate_) trap();
      auto* gate = gate_;
      gate_ = nullptr;
      gate->release_permit();
    }
  };

  submit_gate() noexcept : state_{0} {}
  submit_gate(submit_gate const&) = delete;
  submit_gate& operator=(submit_gate const&) = delete;

  ~submit_gate() noexcept { require_no_active(); }

  [[nodiscard]] optional<permit> try_acquire() noexcept;

  void close_and_wait() noexcept;

  bool closed() const noexcept {
    return (atomic_load(&state_, memory_order::acquire) & closed_bit) != 0;
  }

  uint32_t active_count() const noexcept {
    return atomic_load(&state_, memory_order::acquire) & active_mask;
  }

  void require_no_active() const noexcept {
    if (active_count() != 0) trap();
  }

  void require_held(permit const& p) const noexcept {
    if (p.gate_ != this) trap();
  }
};

inline optional<submit_gate::permit> submit_gate::try_acquire() noexcept {
  // The acquire load observes the closed bit published by close_and_wait(); the
  // successful acq_rel increment is the producer's linearized entry into the
  // publication critical section.
  auto observed = atomic_load(&state_, memory_order::acquire);
  for (;;) {
    if ((observed & closed_bit) != 0) return nullopt;

    auto const active = observed & active_mask;
    if (active == active_mask) trap();

    auto const desired = observed + uint32_t{1};
    if (atomic_compare_exchange_weak(&state_, &observed, desired,
                                     memory_order::acq_rel,
                                     memory_order::acquire)) {
      return optional<permit>{permit{this}};
    }
  }
}

inline void submit_gate::release_permit() noexcept {
  // Release pairs with close_and_wait()'s acquire load of the final zero active
  // count, making queue/wake writes done under the permit visible before
  // teardown continues.
  auto const old =
      atomic_fetch_sub(&state_, uint32_t{1}, memory_order::release);
  if ((old & active_mask) == 0) trap();

  if ((old & closed_bit) != 0 && (old & active_mask) == 1)
    futex_wake_all(&state_);
}

inline void submit_gate::close_and_wait() noexcept {
  // Idempotently publish the closed bit, then wait for every producer that
  // observed the pre-close state to release its publication permit.  Only after
  // this returns may an executor append poison, publish final wake/stop state,
  // join workers, or unmap queue storage.
  atomic_fetch_or(&state_, closed_bit, memory_order::acq_rel);

  for (;;) {
    auto const observed = atomic_load(&state_, memory_order::acquire);
    if ((observed & active_mask) == 0) return;
    wait_word_equal(&state_, observed);
  }
}

// Idempotent stop election.  The first caller that observes accepting becomes
// the stop owner; all other callers wait until the owner publishes stopped.
// Waiters deliberately do not return during teardown: a handle stop() that
// returned before worker join/final drain would let a caller assume queues were
// quiescent while the stop owner was still touching them.
class stop_latch {
 public:
  static constexpr uint32_t state_accepting = 0;
  static constexpr uint32_t state_stopping = 1;
  static constexpr uint32_t state_stopped = 2;

 private:
  uint32_t state_;

 public:
  stop_latch() noexcept : state_{state_accepting} {}
  stop_latch(stop_latch const&) = delete;
  stop_latch& operator=(stop_latch const&) = delete;

  ~stop_latch() noexcept {
    if (state() == state_stopping) trap();
  }

  [[nodiscard]] bool begin_stop() noexcept {
    auto expected = state_accepting;
    // The successful acq_rel CAS elects the sole teardown owner.  Failed
    // callers wait for finish_stop()'s release store instead of returning while
    // the owner is closing gates, joining workers, or draining destroy queues.
    if (atomic_compare_exchange_strong(&state_, &expected, state_stopping,
                                       memory_order::acq_rel,
                                       memory_order::acquire))
      return true;

    wait_stopped();
    return false;
  }

  void finish_stop() noexcept {
    // Publish stopped only after all executor-specific teardown steps complete;
    // wait_stopped() acquire-loads this state before returning to other stop()
    // callers or handle owners.
    auto const old =
        atomic_exchange(&state_, state_stopped, memory_order::release);
    if (old != state_stopping) trap();
    futex_wake_all(&state_);
  }

  void wait_stopped() noexcept {
    for (;;) {
      auto const observed = atomic_load(&state_, memory_order::acquire);
      if (observed == state_stopped) return;
      if (observed != state_accepting && observed != state_stopping) trap();
      wait_word_equal(&state_, observed);
    }
  }

  uint32_t state() const noexcept {
    return atomic_load(&state_, memory_order::acquire);
  }

  bool stopped() const noexcept { return state() == state_stopped; }

  void require_stopped() const noexcept {
    if (!stopped()) trap();
  }
};

// Serializes public/handle destroy-queue drains with stop-time final drains.
// This is deliberately not a submit gate: it protects maintenance drains, not
// publication of new work.  Executor helpers pass the guard down to the actual
// drain entry point and assert it is the guard for that core, so future code
// cannot accidentally bypass the per-core drain serialization primitive.
class destroy_drain_lock {
  uint32_t word_;  // 0 = unlocked, 1 = locked

  void lock_raw() noexcept {
    for (;;) {
      auto expected = uint32_t{0};
      if (atomic_compare_exchange_weak(&word_, &expected, uint32_t{1},
                                       memory_order::acq_rel,
                                       memory_order::acquire))
        return;

      while (atomic_load(&word_, memory_order::acquire) != 0)
        wait_word_equal(&word_, uint32_t{1});
    }
  }

  void unlock_raw() noexcept {
    auto const old =
        atomic_exchange(&word_, uint32_t{0}, memory_order::release);
    if (old != uint32_t{1}) trap();
    futex_wake_one(&word_);
  }

 public:
  class guard {
    destroy_drain_lock* lock_;

    friend class destroy_drain_lock;

    explicit guard(destroy_drain_lock* lock) noexcept : lock_{lock} {}

   public:
    guard() noexcept : lock_{nullptr} {}
    guard(guard const&) = delete;
    guard& operator=(guard const&) = delete;

    guard(guard&& other) noexcept : lock_{other.lock_} {
      other.lock_ = nullptr;
    }

    guard& operator=(guard&& other) noexcept {
      if (this != &other) {
        if (lock_) lock_->unlock_raw();
        lock_ = other.lock_;
        other.lock_ = nullptr;
      }
      return *this;
    }

    ~guard() noexcept {
      if (lock_) lock_->unlock_raw();
    }

    bool owns_lock() const noexcept { return lock_ != nullptr; }
    explicit operator bool() const noexcept { return owns_lock(); }

    void release() noexcept {
      if (!lock_) trap();
      auto* lock = lock_;
      lock_ = nullptr;
      lock->unlock_raw();
    }
  };

  destroy_drain_lock() noexcept : word_{0} {}
  destroy_drain_lock(destroy_drain_lock const&) = delete;
  destroy_drain_lock& operator=(destroy_drain_lock const&) = delete;

  ~destroy_drain_lock() noexcept {
    if (atomic_load(&word_, memory_order::acquire) != 0) trap();
  }

  [[nodiscard]] guard lock() noexcept {
    lock_raw();
    return guard{this};
  }

  void require_held(guard const& g) const noexcept {
    if (g.lock_ != this) trap();
  }
};

using destroy_drain_gate = destroy_drain_lock;

// Intrusive strong-reference base for shared executor cores. The public
// wrapper owns the initial reference and must release it with
// release_owner() after stopping/closing the core.  Handles and lifetime-aware
// refs use retain()/release().  release_owner() traps on double release, and
// the base destructor traps if a core is destroyed before the owner path has
// released that one owner reference.  Destruction is deliberately
// function-pointer based (no virtual destructor/RTTI) to match the rest of the
// type-erased coro infrastructure.
class executor_core_base {
 public:
  using destroy_fn = void (*)(executor_core_base*) noexcept;
  using reclaim_fn = void (*)(void*, size_t) noexcept;

 private:
  uint32_t strong_refs_;
  destroy_fn destroy_;
  uint32_t owner_released_;
  void* reclaim_base_;
  size_t reclaim_bytes_;
  reclaim_fn reclaim_;

 protected:
  explicit executor_core_base(destroy_fn destroy) noexcept
      : executor_core_base{destroy, nullptr, 0, nullptr} {}

  executor_core_base(destroy_fn destroy, void* reclaim_base,
                     size_t reclaim_bytes, reclaim_fn reclaim) noexcept
      : strong_refs_{1},
        destroy_{destroy},
        owner_released_{0},
        reclaim_base_{reclaim_base},
        reclaim_bytes_{reclaim_bytes},
        reclaim_{reclaim} {
    if (!destroy_) trap();
    if ((reclaim_ == nullptr) != (reclaim_base_ == nullptr) ||
        (reclaim_ == nullptr && reclaim_bytes_ != 0) ||
        (reclaim_ != nullptr && reclaim_bytes_ == 0))
      trap();
  }

  ~executor_core_base() noexcept {
    if (atomic_load(&strong_refs_, memory_order::acquire) != 0) trap();
    if (atomic_load(&owner_released_, memory_order::acquire) == 0) trap();
  }

 public:
  executor_core_base(executor_core_base const&) = delete;
  executor_core_base& operator=(executor_core_base const&) = delete;

  void retain() noexcept {
    auto observed = atomic_load(&strong_refs_, memory_order::acquire);
    for (;;) {
      if (observed == 0 || observed == UINT32_MAX) trap();
      auto const desired = observed + uint32_t{1};
      if (atomic_compare_exchange_weak(&strong_refs_, &observed, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire))
        return;
    }
  }

  void release() noexcept {
    auto observed = atomic_load(&strong_refs_, memory_order::acquire);
    for (;;) {
      if (observed == 0) trap();
      auto const desired = observed - uint32_t{1};
      if (atomic_compare_exchange_weak(&strong_refs_, &observed, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire)) {
        if (desired == 0) {
          auto const destroy = destroy_;
          destroy(this);
        }
        return;
      }
    }
  }

  void release_owner() noexcept {
    // The public wrapper owns exactly one initial strong reference.  Releasing
    // it twice would let two owner destructors race the same core lifetime.
    auto const old =
        atomic_exchange(&owner_released_, uint32_t{1}, memory_order::acq_rel);
    if (old != 0) trap();
    release();
  }

  bool owner_released() const noexcept {
    return atomic_load(&owner_released_, memory_order::acquire) != 0;
  }

  uint32_t strong_refs_for_test() const noexcept {
    return atomic_load(&strong_refs_, memory_order::acquire);
  }

  bool has_owned_backing() const noexcept { return reclaim_ != nullptr; }

  template <class Core>
  static void destroy_as(executor_core_base* base) noexcept {
    delete static_cast<Core*>(base);
  }

  // Planned cores are placement-constructed in a caller region. Borrowed
  // cores have no reclaim callback and merely end their object lifetime;
  // explicit owning adapters install a callback that releases the mapping
  // only after the last external handle releases the core.
  template <class Core>
  static void destroy_planned_as(executor_core_base* base) noexcept {
    auto* core = static_cast<Core*>(base);
    auto* reclaim_base = base->reclaim_base_;
    auto const reclaim_bytes = base->reclaim_bytes_;
    auto const reclaim = base->reclaim_;
    core->~Core();
    if (reclaim) reclaim(reclaim_base, reclaim_bytes);
  }
};

}  // namespace ogi::detail
