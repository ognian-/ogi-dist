#pragma once

#include <coroutine>

#include <ogi/coro/executor_ref.hpp>
#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/intrusive_stack.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/utility.hpp>

namespace ogi {

namespace detail {

// ── stop_callback_base ──────────────────────────────────────────
//
// Intrusive singly-linked list node with type-erased invoke.
// Each stop_callback<Callback> derives from this and sets invoke_
// to a static thunk that downcasts and calls the real callback.

enum class stop_callback_node_state : uint32_t {
  deregistered = 0,
  registered = 1,
  committed = 2,
  running = 3,
  done = 4,
};

struct stop_callback_base {
  stop_callback_base* next_;
  void (*invoke_)(stop_callback_base*) noexcept;
  // Per-node invocation lifetime.  Once this reaches done, a callback
  // destructor can return without dereferencing the stop_state; this permits
  // post-drain callback objects to outlive the stop_source.
  uint32_t state_;
};

inline uint32_t stop_callback_state_value(
    stop_callback_node_state state) noexcept {
  return static_cast<uint32_t>(state);
}

inline void store_stop_callback_state(
    stop_callback_base* node, stop_callback_node_state state) noexcept {
  atomic_store(&node->state_, stop_callback_state_value(state),
               memory_order::release);
}

inline stop_callback_node_state load_stop_callback_state(
    stop_callback_base* node) noexcept {
  return static_cast<stop_callback_node_state>(
      atomic_load(&node->state_, memory_order::acquire));
}

// ── stop_state ──────────────────────────────────────────────────
//
// Shared mutable state owned inline by stop_source.  Never
// heap-allocated.  A shared `ogi::spinlock` (defined in
// `common/include/ogi/spinlock.hpp`) protects the callback list;
// `acquire()` / `release()` are thin wrappers around its
// `lock()` / `unlock()` that preserve the stop_state API's naming
// so stop_source and stop_callback call sites read as "acquire /
// release the stop state" rather than "take the byte-lock".

struct stop_state {
  uint8_t stopped_{0};              // 0 or 1 (atomic)
  spinlock lock_;                   // protects the callback list
  intrusive_stack<stop_callback_base, &stop_callback_base::next_> callbacks_;

  void acquire() noexcept { lock_.lock(); }
  void release() noexcept { lock_.unlock(); }
};

}  // namespace detail

// ── stop_token ──────────────────────────────────────────────────
//
// Non-owning observer of a stop_state.  Cheap to copy (one pointer).
// sizeof(stop_token) == sizeof(void*).

class stop_token {
  detail::stop_state* state_ = nullptr;

 public:
  stop_token() noexcept = default;
  explicit stop_token(detail::stop_state* s) noexcept : state_{s} {}

  bool stop_requested() const noexcept {
    return state_ && atomic_load(&state_->stopped_, memory_order::acquire) != 0;
  }

  bool stop_possible() const noexcept { return state_ != nullptr; }

  friend bool operator==(stop_token a, stop_token b) noexcept {
    return a.state_ == b.state_;
  }

  friend bool operator!=(stop_token a, stop_token b) noexcept {
    return !(a == b);
  }

  template <class Callback>
  friend class stop_callback;
};

// ── stop_source ─────────────────────────────────────────────────
//
// Owns shared stop state inline.  Non-copyable, non-movable
// (tokens point to &state_).

class stop_source {
  detail::stop_state state_{};

 public:
  stop_source() noexcept = default;

  ~stop_source() noexcept {
    state_.acquire();
    bool has_registered_callbacks = !state_.callbacks_.empty();
    state_.release();
    if (has_registered_callbacks) trap();
  }

  stop_source(const stop_source&) = delete;
  stop_source& operator=(const stop_source&) = delete;
  stop_source(stop_source&&) = delete;
  stop_source& operator=(stop_source&&) = delete;

  bool request_stop() noexcept {
    state_.acquire();

    if (atomic_load(&state_.stopped_, memory_order::relaxed)) {
      state_.release();
      return false;
    }

    atomic_store(&state_.stopped_, uint8_t{1}, memory_order::release);

    auto* list = state_.callbacks_.drain();
    for (auto* node = list; node; node = node->next_) {
      detail::store_stop_callback_state(
          node, detail::stop_callback_node_state::committed);
    }
    state_.release();

    // Invoke callbacks outside the lock.  Every drained node was first marked
    // committed under the lock, so a racing destructor cannot return before a
    // later sequential invocation uses that node's inline callback storage.
    while (list) {
      auto* next = list->next_;
      detail::store_stop_callback_state(
          list, detail::stop_callback_node_state::running);
      list->invoke_(list);
      detail::store_stop_callback_state(list,
                                        detail::stop_callback_node_state::done);
      list = next;
    }

    return true;
  }

  bool stop_requested() const noexcept {
    return atomic_load(&state_.stopped_, memory_order::acquire) != 0;
  }

  stop_token get_token() noexcept { return stop_token{&state_}; }
};

// ── stop_callback ───────────────────────────────────────────────
//
// Zero-allocation RAII registration.  Intrusive singly-linked list
// node.  Constructor registers (or invokes immediately if already
// stopped).  Destructor deregisters, or waits only for this node's
// committed/running invocation to reach done.  Callback bodies are no-block
// contexts: they must not call wait_* producer-backpressure APIs.

template <class Callback>
class stop_callback : detail::stop_callback_base {
  Callback cb_;
  detail::stop_state* state_;

  static void invoke_thunk(detail::stop_callback_base* base) noexcept {
    static_cast<stop_callback*>(base)->cb_();
  }

 public:
  template <class C>
  explicit stop_callback(stop_token tok, C&& cb) noexcept
      : detail::stop_callback_base{
            nullptr, &invoke_thunk,
            detail::stop_callback_state_value(
                detail::stop_callback_node_state::deregistered)},
        cb_(static_cast<C&&>(cb)),
        state_{tok.state_} {
    if (!state_) return;

    state_->acquire();

    if (atomic_load(&state_->stopped_, memory_order::relaxed)) {
      state_->release();
      // Already-stopped tokens invoke synchronously and are never linked into
      // the source list.  The callback body is subject to the same non-blocking
      // contract as request_stop() invocation.
      cb_();
      detail::store_stop_callback_state(
          this, detail::stop_callback_node_state::done);
      state_ = nullptr;  // mark as "not registered"
      return;
    }

    // Link at head.
    detail::store_stop_callback_state(
        this, detail::stop_callback_node_state::registered);
    state_->callbacks_.push(this);
    state_->release();
  }

  ~stop_callback() noexcept {
    auto node_state = detail::load_stop_callback_state(this);
    if (node_state == detail::stop_callback_node_state::deregistered ||
        node_state == detail::stop_callback_node_state::done)
      return;

    if (node_state == detail::stop_callback_node_state::registered) {
      if (!state_) trap();
      state_->acquire();
      node_state = detail::load_stop_callback_state(this);
      if (node_state == detail::stop_callback_node_state::registered) {
        bool in_list = state_->callbacks_.erase(this);
        if (in_list) {
          detail::store_stop_callback_state(
              this, detail::stop_callback_node_state::deregistered);
          state_->release();
          return;
        }
      }
      state_->release();
    }

    // Drained by request_stop(); wait only for this node's committed/running
    // invocation to reach done.  Once done is visible, the destructor must not
    // consult stop_state because the source may already be gone.  Callbacks
    // must not block indefinitely: a wedged callback is a contract violation
    // and this bounded wait traps instead of spinning forever.
    detail::bounded_spin_until([this] noexcept {
      return detail::load_stop_callback_state(this) ==
             detail::stop_callback_node_state::done;
    });
  }

  stop_callback(const stop_callback&) = delete;
  stop_callback& operator=(const stop_callback&) = delete;
};

template <class C>
stop_callback(stop_token, C) -> stop_callback<C>;

// ── resume_via_post ─────────────────────────────────────────────
//
// Stop callback function object that posts a coroutine handle through an
// executor_ref.  Never resumes inline — prevents reentrancy and TLS
// corruption.  For opted-in shared executors the stored ref retains the core;
// for legacy/custom executors the ref is intentionally non-owning and keeps the
// old external-lifetime precondition.

template <Executor E = executor_ref>
struct resume_via_post {
  executor_ref ex;
  std::coroutine_handle<> h;

 private:
  static executor_ref ref_from_pointer(E* executor) noexcept {
    if (!executor) trap();
    return executor_ref{*executor};
  }

 public:
  resume_via_post(E& executor, std::coroutine_handle<> handle) noexcept
      : ex{executor}, h{handle} {}

  resume_via_post(E* executor, std::coroutine_handle<> handle) noexcept
      : ex{ref_from_pointer(executor)}, h{handle} {}

  resume_via_post(executor_ref executor, std::coroutine_handle<> handle) noexcept
      : ex{ogi::move(executor)}, h{handle} {}

  // operator() is part of the stop-callback no-block contract: publish only a
  // queued resume.  It never resumes inline, waits for queued work, calls a
  // wait_* backpressure API, or stops an executor.  It does call
  // Executor::post(); for legacy/custom executors that
  // dispatches to E::post(), so this relies on the Executor post contract being
  // enqueue-only/non-blocking and no-inline-resume.  post() remains fail-fast
  // here because a rejected resume has no callback-local error path and
  // indicates a shutdown/lifetime contract violation.
  void operator()() const noexcept { ex.post(h); }
};

template <Executor E>
resume_via_post(E&, std::coroutine_handle<>) -> resume_via_post<E>;

template <Executor E>
resume_via_post(E*, std::coroutine_handle<>) -> resume_via_post<E>;

resume_via_post(executor_ref, std::coroutine_handle<>)
    -> resume_via_post<executor_ref>;

// ── CAS race resolution ────────────────────────────────────────
//
// CAS gate for cancellable I/O awaiters.  io_thread remains blocking-work
// offload, not OS readiness/completion cancellation; io_reactor descriptor
// awaiters use this to make completion vs. cancellation a single winner.  Both
// normal completion and cancellation attempt CAS from idle; the loser becomes a
// no-op, preventing double-resume.

namespace detail {

enum class race_state : uint8_t { idle = 0, completed = 1, cancelled = 2 };

inline bool race_claim(uint8_t* state, race_state desired) noexcept {
  uint8_t expected = 0;
  return atomic_compare_exchange_strong(
      state, &expected, static_cast<uint8_t>(desired), memory_order::acq_rel,
      memory_order::relaxed);
}

}  // namespace detail

}  // namespace ogi
