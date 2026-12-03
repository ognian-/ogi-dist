#pragma once

#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/atomic.hpp>
#include <ogi/pthread/key.hpp>
#include <ogi/type_traits.hpp>

namespace ogi::detail {

// ── current coroutine owner TLS ────────────────────────────────────
//
// Executor workers install an executor_ref for the duration of their worker
// entry point.  Later Cluster-A milestones use this to stamp task promises
// with their creation-time destroy owner.  M0 intentionally traps for the
// off-thread path; spawn_detached will provide the explicit off-thread API.

inline process_thread_key<executor_ref> tls_current_owner_key_{};

class inline_destroy_owner {
  size_t destroyed_count_ = 0;

 public:
  void post(std::coroutine_handle<>) noexcept { trap(); }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return h;
  }

  bool running_in_this_thread() const noexcept { return true; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (h) {
      atomic_fetch_add(&destroyed_count_, size_t{1}, memory_order::relaxed);
      h.destroy();
    }
  }

  size_t drain_destroy(size_t) noexcept { return 0; }

  size_t destroyed_count() const noexcept {
    return atomic_load(&destroyed_count_, memory_order::relaxed);
  }
  void reset_destroyed_count() noexcept {
    atomic_store(&destroyed_count_, size_t{0}, memory_order::relaxed);
  }
};

inline inline_destroy_owner& inline_owner() noexcept {
  static inline_destroy_owner owner;
  return owner;
}

class current_owner_guard {
  executor_ref owner_;
  executor_ref* previous_;

 public:
  explicit current_owner_guard(executor_ref owner) noexcept
      : owner_{owner}, previous_{tls_current_owner_key_.get()} {
    tls_current_owner_key_.set(&owner_);
  }

  current_owner_guard(const current_owner_guard&) = delete;
  current_owner_guard& operator=(const current_owner_guard&) = delete;

  ~current_owner_guard() noexcept { tls_current_owner_key_.set(previous_); }
};

inline executor_ref current_owner() noexcept {
  auto* owner = tls_current_owner_key_.get();
  return owner ? *owner : executor_ref{};
}

template <CoroTraits Traits>
executor_ref current_owner_for_traits() noexcept {
  if constexpr (Traits::scheduler == scheduler_kind::inline_only) {
    return executor_ref{inline_owner()};
  }

  auto owner = current_owner();
  if (!owner) trap();
  return owner;
}

}  // namespace ogi::detail
