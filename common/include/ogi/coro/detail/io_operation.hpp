#pragma once

#include <ogi/coro/detail/reactor_metrics.hpp>

#include <ogi/config.hpp>

#if OGI_PLATFORM_FREEBSD && OGI_HAVE_FREEBSD_KQUEUE

#include <coroutine>
#include <errno.h>
#include <sys/event.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/socket.hpp>
#include <ogi/coro/detail/reactor_slot_pool.hpp>
#include <ogi/coro/stop_token.hpp>
#ifdef OGI_CORO_REACTOR_TEST_HOOKS
#include <ogi/detail/spin_wait.hpp>
#endif
#include <ogi/pthread/mutex.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {
class io_reactor_core;
}

namespace ogi::detail {

struct descriptor_state;
struct io_operation_base;

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
// Forces the republish/coalesce/drain generation crossing from C3.  Production
// builds contain neither the pointer nor the pauses.
struct io_operation_cancel_ref_pause_hook {
  io_operation_base* target = nullptr;
  size_t before_coalesce_increment = 0;
  size_t release_coalesce_increment = 0;
  size_t release_exchanges = 0;
};

inline io_operation_cancel_ref_pause_hook*
    io_operation_cancel_ref_pause_hook_ptr = nullptr;

inline void io_operation_maybe_pause_before_coalesce_increment(
    io_operation_base* op) noexcept {
  auto* hook = atomic_load(&io_operation_cancel_ref_pause_hook_ptr,
                           memory_order::acquire);
  if (!hook || hook->target != op) return;
  atomic_fetch_add(&hook->before_coalesce_increment, size_t{1},
                   memory_order::release);
  bounded_spin_until([hook] noexcept {
    return atomic_load(&hook->release_coalesce_increment,
                       memory_order::acquire) != 0;
  });
}

inline void io_operation_note_cancel_ref_exchange(
    io_operation_base* op) noexcept {
  auto* hook = atomic_load(&io_operation_cancel_ref_pause_hook_ptr,
                           memory_order::acquire);
  if (!hook || hook->target != op) return;
  atomic_fetch_add(&hook->release_exchanges, size_t{1}, memory_order::release);
}
#else
inline void io_operation_maybe_pause_before_coalesce_increment(
    io_operation_base*) noexcept {}
inline void io_operation_note_cancel_ref_exchange(io_operation_base*) noexcept {
}
#endif

struct io_operation_stop_callback {
  io_operation_base* op = nullptr;

  // operator() is part of the stop-callback no-block contract: request only
  // descriptor/reactor cancellation publication.  It may take short internal
  // publication mutexes (descriptor slot state and cancel-command queue) that
  // are never held across executor progress, I/O completion, or user code.  It
  // does not wait for I/O completion, stop an executor/reactor, resume a
  // coroutine, call user code, or invoke wait_* producer-backpressure APIs;
  // cancel-command publication uses try/coalescing paths.
  void operator()() const noexcept;
};

// ── io_operation_base ─────────────────────────────────────────────
//
// Plan-backed operation object for the FreeBSD reactor. kqueue udata points at
// this generation-owned state, never at an awaiter object living in a coroutine
// frame. The
// explicit reference kinds below document the ownership sources used by the
// reactor phases:
//
//   * awaiter:          held from allocation until await_resume()/awaiter dtor;
//   * descriptor_slot:  held while descriptor_state has a pending slot/ref;
//   * start_command:    held while a start command is queued;
//   * cancel_command:   held while a cancel command is queued;
//   * completion_delivery: held while a claimed completion is awaiting post;
//   * kqueue_event:     held while kqueue can still report this pointer.
//
// The race byte starts as race_state::idle before publication.  After an
// operation can be observed by another thread, callers must use race_claim(),
// race_value(), claim_completed(), or claim_cancelled(); no plain race loads or
// stores are exposed.

enum class io_operation_kind : uint8_t {
  none = 0,
  wait_readable,
  wait_writable,
  read_some,
  write_some,
  accept,
  connect,
  readv,
  writev,
  synthetic,
};

enum class io_operation_slot_key : uint8_t { none = 0, read, write };

enum class io_operation_ref_kind : uint8_t {
  awaiter = 0,
  descriptor_slot,
  start_command,
  cancel_command,
  completion_delivery,
  kqueue_event,
};

enum class io_operation_initial_ref : uint8_t { none = 0, awaiter = 1 };

enum class io_operation_command_queue_kind : uint8_t { start, cancel };

template <io_operation_command_queue_kind Kind>
class io_operation_command_queue;

inline io_operation_slot_key io_operation_slot_for_filter(
    int16_t filter) noexcept {
  if (filter == EVFILT_READ) return io_operation_slot_key::read;
  if (filter == EVFILT_WRITE) return io_operation_slot_key::write;
  return io_operation_slot_key::none;
}

struct io_operation_base {
  using destroy_fn_type = void (*)(io_operation_base*) noexcept;
  using completion_cleanup_fn_type = void (*)(io_operation_base*) noexcept;
  using stop_request_fn_type = void (*)(io_operation_base*) noexcept;

  // Intrusive queue/list links.  Start and cancel commands need distinct links
  // so a cancellation callback can publish a cancel command without allocating
  // and without corrupting a start queue linkage.
  io_operation_base* next_start_command = nullptr;
  io_operation_base* next_cancel_command = nullptr;
  io_operation_base* next_completion = nullptr;

  io_operation_kind kind = io_operation_kind::none;
  int16_t filter = 0;
  int fd = -1;
  descriptor_state* descriptor = nullptr;
  io_operation_slot_key slot_key = io_operation_slot_key::none;

  executor_ref completion_executor{};
  stop_token cancellation_token{};
  completion_cleanup_fn_type completion_cleanup = nullptr;
  stop_request_fn_type stop_request = nullptr;
  uint8_t completion_target_is_reactor = 0;

  int result_errno = 0;
  resource_errc result_resource = resource_errc::none;
  size_t byte_count = 0;
  void const* buffer_data = nullptr;
  size_t buffer_count = 0;
  native_io_operation_payload native_payload{};
  size_t vector_count = 0;
  ::socklen_t socket_address_length = 0;
  int accepted_native_fd = -1;
  io_reactor_core* accepted_descriptor_owner = nullptr;
  reactor_slot_lease accepted_descriptor_lease{};

  uint8_t owns_registry_entry = 0;
  uint8_t owns_registry_admission = 0;

 private:
  friend class ::ogi::io_reactor_core;
  template <io_operation_command_queue_kind Kind>
  friend class io_operation_command_queue;

  using stop_callback_type = ogi::stop_callback<io_operation_stop_callback>;

  alignas(stop_callback_type) unsigned char stop_callback_storage_[sizeof(
      stop_callback_type)]{};
  uint32_t ref_count_ = 0;
  uint8_t race_ = static_cast<uint8_t>(race_state::idle);
  uint8_t registered_ = 0;
  uint8_t retired_ = 0;
  uint32_t registration_generation_ = 0;
  uint8_t completion_recorded_ = 0;
  uint8_t stop_callback_engaged_ = 0;
  // 0 = await_suspend setup in progress, descriptor cancels are deferred;
  // 1 = a descriptor/stop-token cancel was requested during setup;
  // 2 = start/immediate command has been published and future cancels queue.
  uint8_t descriptor_cancellation_state_ = 0;
  uint8_t queued_start_command_ = 0;
  uint8_t queued_cancel_command_ = 0;
  // A popped cancel command can overlap a newly republished command for the
  // same operation.  A third publisher may then coalesce onto the new command
  // while the reactor is releasing references coalesced onto the old one.
  // Keep this transfer atomic: every adopted reference must be observed by
  // exactly one drain generation.
  uint32_t coalesced_cancel_command_refs_ = 0;
  std::coroutine_handle<> continuation_{};
  destroy_fn_type destroy_ = &destroy_base;
  io_reactor_core* allocation_owner_ = nullptr;
  reactor_slot_lease allocation_lease_{};

  static void destroy_base(io_operation_base*) noexcept { trap(); }

  void require_continuation() const noexcept {
    if (!continuation_) trap();
  }

  void mark_completion_recorded_once() noexcept {
    auto old = atomic_exchange(&completion_recorded_, uint8_t{1},
                               memory_order::acq_rel);
    if (old != 0) trap();
  }

  stop_callback_type* stop_callback_ptr() noexcept {
    return reinterpret_cast<stop_callback_type*>(stop_callback_storage_);
  }

  stop_callback_type const* stop_callback_ptr() const noexcept {
    return reinterpret_cast<stop_callback_type const*>(stop_callback_storage_);
  }

  bool claim_finish(race_state desired, int ec, size_t bytes) noexcept {
    if (race_claim(&race_, desired)) {
      require_continuation();
      result_errno = ec;
      byte_count = bytes;
      mark_completion_recorded_once();
      return true;
    }

    auto observed = atomic_load(&race_, memory_order::acquire);
    if (desired == race_state::completed &&
        observed == static_cast<uint8_t>(race_state::completed))
      trap();

    return false;
  }

 public:
  explicit io_operation_base(
      destroy_fn_type destroy = &destroy_base,
      io_operation_initial_ref initial = io_operation_initial_ref::awaiter)
      : ref_count_{initial == io_operation_initial_ref::awaiter ? uint32_t{1}
                                                                : uint32_t{0}},
        race_{static_cast<uint8_t>(race_state::idle)},
        destroy_{destroy ? destroy : &destroy_base} {}

  ~io_operation_base() noexcept {
    uninstall_stop_callback();
    if (atomic_load(&coalesced_cancel_command_refs_, memory_order::relaxed) !=
        0)
      trap();
    if (atomic_load(&ref_count_, memory_order::relaxed) != 0) trap();
    if (owns_registry_entry != 0 || owns_registry_admission != 0) trap();
    if (accepted_native_fd >= 0 || accepted_descriptor_owner != nullptr ||
        accepted_descriptor_lease)
      trap();
  }

  io_operation_base(io_operation_base const&) = delete;
  io_operation_base& operator=(io_operation_base const&) = delete;

  uint32_t ref_count() const noexcept {
    return atomic_load(&ref_count_, memory_order::acquire);
  }

  void add_ref(
      io_operation_ref_kind = io_operation_ref_kind::awaiter) noexcept {
    auto old = atomic_load(&ref_count_, memory_order::acquire);
    for (;;) {
      if (old == 0 || old == UINT32_MAX) trap();
      auto desired = old + 1;
      if (atomic_compare_exchange_weak(&ref_count_, &old, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire))
        return;
    }
  }

  void release_ref(
      io_operation_ref_kind = io_operation_ref_kind::awaiter) noexcept {
    auto old = atomic_load(&ref_count_, memory_order::acquire);
    for (;;) {
      if (old == 0) trap();
      auto desired = old - 1;
      if (atomic_compare_exchange_weak(&ref_count_, &old, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire)) {
        if (desired == 0) destroy_(this);
        return;
      }
    }
  }

  void add_awaiter_ref() noexcept { add_ref(io_operation_ref_kind::awaiter); }
  void release_awaiter_ref() noexcept {
    release_ref(io_operation_ref_kind::awaiter);
  }
  void add_descriptor_slot_ref() noexcept {
    add_ref(io_operation_ref_kind::descriptor_slot);
  }
  void release_descriptor_slot_ref() noexcept {
    release_ref(io_operation_ref_kind::descriptor_slot);
  }
  void add_start_command_ref() noexcept {
    add_ref(io_operation_ref_kind::start_command);
  }
  void release_start_command_ref() noexcept {
    release_ref(io_operation_ref_kind::start_command);
  }
  void add_cancel_command_ref() noexcept {
    add_ref(io_operation_ref_kind::cancel_command);
  }
  void release_cancel_command_ref() noexcept {
    release_ref(io_operation_ref_kind::cancel_command);
  }
  void release_coalesced_cancel_command_refs() noexcept {
    auto n = atomic_exchange(&coalesced_cancel_command_refs_, uint32_t{0},
                             memory_order::acq_rel);
    io_operation_note_cancel_ref_exchange(this);
    while (n-- != 0) release_cancel_command_ref();
  }
  void add_completion_delivery_ref() noexcept {
    add_ref(io_operation_ref_kind::completion_delivery);
  }
  void release_completion_delivery_ref() noexcept {
    release_ref(io_operation_ref_kind::completion_delivery);
  }
  void add_kqueue_event_ref() noexcept {
    add_ref(io_operation_ref_kind::kqueue_event);
  }
  void release_kqueue_event_ref() noexcept {
    release_ref(io_operation_ref_kind::kqueue_event);
  }

  race_state race_value() const noexcept {
    return static_cast<race_state>(atomic_load(&race_, memory_order::acquire));
  }

  bool claim_completed(int ec = 0, size_t bytes = 0) noexcept {
    return claim_finish(race_state::completed, ec, bytes);
  }

  bool claim_cancelled(int ec = ECANCELED) noexcept {
    return claim_finish(race_state::cancelled, ec, 0);
  }

  void set_continuation(std::coroutine_handle<> h) noexcept {
    if (!h || continuation_) trap();
    continuation_ = h;
  }

  std::coroutine_handle<> continuation() const noexcept {
    require_continuation();
    return continuation_;
  }

  std::coroutine_handle<> take_continuation() noexcept {
    require_continuation();
    return exchange(continuation_, {});
  }

  bool has_continuation() const noexcept {
    return static_cast<bool>(continuation_);
  }

  void set_completion_target(executor_ref ex, bool reactor_internal) noexcept {
    if (!reactor_internal && !ex) trap();
    completion_executor = ex;
    completion_target_is_reactor = reactor_internal ? uint8_t{1} : uint8_t{0};
  }

  bool completion_targets_reactor() const noexcept {
    return completion_target_is_reactor != 0;
  }

  void install_stop_callback(stop_token token,
                             stop_request_fn_type request) noexcept {
    if (!token.stop_possible()) return;
    if (!request || stop_callback_engaged_ != 0) trap();
    cancellation_token = token;
    stop_request = request;
    ::new (static_cast<void*>(stop_callback_storage_))
        stop_callback_type{token, io_operation_stop_callback{this}};
    stop_callback_engaged_ = 1;
  }

  void uninstall_stop_callback() noexcept {
    if (stop_callback_engaged_ == 0) return;
    stop_callback_ptr()->~stop_callback_type();
    stop_callback_engaged_ = 0;
    stop_request = nullptr;
  }

  bool stop_callback_installed() const noexcept {
    return stop_callback_engaged_ != 0;
  }

  bool descriptor_cancellation_ready() const noexcept {
    return atomic_load(&descriptor_cancellation_state_,
                       memory_order::acquire) == uint8_t{2};
  }

  bool defer_descriptor_cancellation_unless_ready() noexcept {
    auto observed =
        atomic_load(&descriptor_cancellation_state_, memory_order::acquire);
    for (;;) {
      if (observed == uint8_t{2}) return false;
      if (observed == uint8_t{1}) return true;

      uint8_t desired = 1;
      if (atomic_compare_exchange_weak(
              &descriptor_cancellation_state_, &observed, desired,
              memory_order::acq_rel, memory_order::acquire))
        return true;
    }
  }

  bool arm_descriptor_cancellation_and_take_request() noexcept {
    auto old = atomic_exchange(&descriptor_cancellation_state_, uint8_t{2},
                               memory_order::acq_rel);
    return old == uint8_t{1};
  }

  void clear_descriptor_cancellation_state() noexcept {
    atomic_store(&descriptor_cancellation_state_, uint8_t{0},
                 memory_order::release);
  }

  void request_stop_cancellation() noexcept {
    if (stop_request) stop_request(this);
  }

  void run_completion_cleanup() noexcept {
    if (completion_cleanup) completion_cleanup(this);
  }

  void mark_registered() noexcept {
    if (atomic_load(&retired_, memory_order::acquire) != 0) trap();
    auto old = atomic_exchange(&registered_, uint8_t{1}, memory_order::acq_rel);
    if (old != 0) trap();
    if (registration_generation_ == UINT32_MAX) trap();
    ++registration_generation_;
  }

  void mark_unregistered() noexcept {
    auto old = atomic_exchange(&registered_, uint8_t{0}, memory_order::acq_rel);
    if (old == 0) trap();
  }

  void mark_retired() noexcept {
    auto old_retired =
        atomic_exchange(&retired_, uint8_t{1}, memory_order::acq_rel);
    if (old_retired != 0) trap();
    atomic_store(&registered_, uint8_t{0}, memory_order::release);
  }

  bool registered() const noexcept {
    return atomic_load(&registered_, memory_order::acquire) != 0;
  }

  uint32_t registration_generation() const noexcept {
    return registration_generation_;
  }

  bool retired() const noexcept {
    return atomic_load(&retired_, memory_order::acquire) != 0;
  }
};

inline void io_operation_stop_callback::operator()() const noexcept {
  if (!op) trap();
  op->request_stop_cancellation();
}

// Single-consumer intrusive completion list used by the reactor thread.  A
// completion list owns a completion_delivery reference for every operation it
// contains. The selected delivery lane retains that reference until immediately
// before invoking an executor post or resuming the continuation, while the
// suspended awaiter still protects the record.
class io_operation_completion_list {
  io_operation_base* head_ = nullptr;
  io_operation_base* tail_ = nullptr;

 public:
  io_operation_completion_list() noexcept = default;
  io_operation_completion_list(io_operation_completion_list const&) = delete;
  io_operation_completion_list& operator=(io_operation_completion_list const&) =
      delete;

  bool empty() const noexcept { return head_ == nullptr; }

  void push_back(io_operation_base* op) noexcept {
    if (!op || op->next_completion || op == tail_) trap();
    op->add_completion_delivery_ref();
    op->next_completion = nullptr;
    if (tail_)
      tail_->next_completion = op;
    else
      head_ = op;
    tail_ = op;
  }

  io_operation_base* pop_front() noexcept {
    auto* op = head_;
    if (!op) return nullptr;
    head_ = op->next_completion;
    if (!head_) tail_ = nullptr;
    op->next_completion = nullptr;
    return op;
  }
};

// Locked intrusive MPSC command queue.  Producers provide the command reference
// before calling push_adopt_ref(); the reactor thread releases that reference
// after processing the popped command.  For cancel queues, push_adopt_ref()
// returns false when it coalesces a duplicate queued cancel; the caller still
// owns the not-adopted command reference and must release it.  Stop-token
// callbacks use the adopted-ref coalescing variant so any reference they take
// is released later by the reactor command drain, never by the callback itself.
// The queue itself performs no allocation, so cancellation callbacks can
// publish commands without heap traffic.
template <io_operation_command_queue_kind Kind>
class io_operation_command_queue {
  mutex lock_;
  io_operation_base* head_ = nullptr;
  io_operation_base* tail_ = nullptr;

  static io_operation_base*& next_of(io_operation_base& op) noexcept {
    if constexpr (Kind == io_operation_command_queue_kind::start)
      return op.next_start_command;
    else
      return op.next_cancel_command;
  }

  static uint8_t& queued_of(io_operation_base& op) noexcept {
    if constexpr (Kind == io_operation_command_queue_kind::start)
      return op.queued_start_command_;
    else
      return op.queued_cancel_command_;
  }

 public:
  io_operation_command_queue() noexcept = default;
  io_operation_command_queue(io_operation_command_queue const&) = delete;
  io_operation_command_queue& operator=(io_operation_command_queue const&) =
      delete;

  bool push_adopt_ref(io_operation_base* op) noexcept {
    if (!op) trap();
    lock_guard<mutex> guard{lock_};

    if (queued_of(*op) != 0) {
      if constexpr (Kind == io_operation_command_queue_kind::cancel) {
        return false;
      } else {
        trap();
      }
    }
    if (next_of(*op) != nullptr) trap();

    queued_of(*op) = 1;
    next_of(*op) = nullptr;
    if (tail_)
      next_of(*tail_) = op;
    else
      head_ = op;
    tail_ = op;
    return true;
  }

  bool push_adopt_ref_or_coalesce_adopted_ref(io_operation_base* op) noexcept
    requires(Kind == io_operation_command_queue_kind::cancel)
  {
    if (!op) trap();
    lock_guard<mutex> guard{lock_};

    if (queued_of(*op) != 0) {
      auto old = atomic_load(&op->coalesced_cancel_command_refs_,
                             memory_order::acquire);
      io_operation_maybe_pause_before_coalesce_increment(op);
      for (;;) {
        if (old == UINT32_MAX) trap();
        if (atomic_compare_exchange_weak(&op->coalesced_cancel_command_refs_,
                                         &old, old + 1, memory_order::acq_rel,
                                         memory_order::acquire))
          break;
      }
      return false;
    }
    if (next_of(*op) != nullptr) trap();

    queued_of(*op) = 1;
    next_of(*op) = nullptr;
    if (tail_)
      next_of(*tail_) = op;
    else
      head_ = op;
    tail_ = op;
    return true;
  }

  io_operation_base* try_pop() noexcept {
    lock_guard<mutex> guard{lock_};
    auto* op = head_;
    if (!op) return nullptr;

    head_ = next_of(*op);
    if (!head_) tail_ = nullptr;
    next_of(*op) = nullptr;
    if (queued_of(*op) == 0) trap();
    queued_of(*op) = 0;
    return op;
  }

  bool empty() noexcept {
    lock_guard<mutex> guard{lock_};
    return head_ == nullptr;
  }
};

}  // namespace ogi::detail

#endif  // configured FreeBSD kqueue backend
