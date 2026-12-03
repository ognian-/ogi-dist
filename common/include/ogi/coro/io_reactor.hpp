#pragma once

#include <ogi/config.hpp>
#include <ogi/coro/detail/reactor_metrics.hpp>

#if OGI_PLATFORM_FREEBSD && OGI_HAVE_FREEBSD_KQUEUE

#include <coroutine>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/active_io_registry.hpp>
#include <ogi/coro/detail/destroy_queue.hpp>
#include <ogi/coro/detail/executor_lifetime.hpp>
#include <ogi/coro/detail/executor_queue_capacity.hpp>
#include <ogi/coro/detail/freebsd_kqueue.hpp>
#include <ogi/coro/detail/io_operation.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/detail/reactor_slot_pool.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_plan.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/socket.hpp>
#include <ogi/coro/timer.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/memory.hpp>
#include <ogi/mman.hpp>
#include <ogi/pthread/key.hpp>
#include <ogi/pthread/mutex.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/queue.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/unique_ptr.hpp>
#include <ogi/utility.hpp>

namespace ogi {

class async_file_descriptor;
class io_reactor_core;
class io_reactor;

template <>
struct executor_core_traits<io_reactor_core> {
  static constexpr bool enabled = true;
  using core_type = io_reactor_core;
  static core_type* core(core_type& ex) noexcept;
  static executor_core_vtable const* vtable() noexcept;
};

template <>
struct executor_core_traits<io_reactor> {
  static constexpr bool enabled = true;
  using core_type = io_reactor_core;
  static core_type* core(io_reactor& ex) noexcept;
  static executor_core_vtable const* vtable() noexcept;
};

namespace detail {
struct io_reactor_test_access;

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
// Test-only pause hook used by reactor stress tests to widen the tiny window
// between kqueue returning an fd event and the reactor claiming its completion.
// It is compiled only when OGI_CORO_REACTOR_TEST_HOOKS is explicitly enabled.
struct io_reactor_event_pause_hook {
  int fd = -1;
  int16_t filter = 0;
  size_t entered = 0;
  size_t release = 0;
  size_t exited = 0;
};

struct io_reactor_stop_pause_hook {
  size_t after_live_validation_entered = 0;
  size_t release_after_live_validation = 0;
};
#endif
}  // namespace detail

// ── io_reactor_options ────────────────────────────────────────────
//
// FreeBSD kqueue reactor executor options.  post_queue_capacity bounds only
// the public Executor post() queue; reactor-targeted I/O completions use the
// separate internal ready list and therefore are not rejected merely because
// this public queue is full.  It defaults to a 64 MiB virtual reservation; the
// historical 4 GiB reservation remains available as legacy_post_queue_capacity.
// speculative_io is an explicit latency/transaction policy: when selected,
// scalar, vectored, and accept operations attempt one nonblocking syscall
// before installing backend readiness.  The conservative default installs
// readiness first.
// thread_name is optional; nullptr or an empty string leaves the reactor
// pthread unnamed.

struct io_reactor_options {
  size_t post_queue_capacity = detail::default_executor_queue_capacity;
  size_t event_batch_size = 64;
  size_t descriptor_capacity = 256;
  size_t operation_capacity = 1024;
  size_t debug_max_pending_operations = 0;
  bool speculative_io = false;
  timer_service_options timers{};
  char const* thread_name = nullptr;
  executor_thread_options threads{};
  executor_shutdown_options shutdown{};
  executor_queue_routing routing = executor_queue_routing::reactor_commands;
  bool collect_metrics = false;
};

struct io_reactor_storage_tag {};
struct io_reactor_descriptor_pool_storage_tag {};
struct io_reactor_operation_pool_storage_tag {};
struct io_reactor_active_registry_storage_tag {};

struct io_reactor_resource_plan {
  size_t event_records{};
  size_t descriptor_states{};
  size_t operation_records{};
  size_t operation_record_bytes{};
  size_t socket_operation_records{};
  size_t scatter_gather_vectors_per_operation{};
  size_t socket_address_bytes_per_operation{};
  size_t duplicated_descriptors{};
  size_t start_commands{};
  size_t cancellation_commands{};
  size_t backend_registry_entries{};
  size_t active_registry_slots{};
  size_t completion_records{};
  size_t timer_slots{};
  size_t timer_heap_entries{};
  size_t timer_expiry_batch_records{};
  size_t timer_wake_handles{};

  constexpr bool operator==(const io_reactor_resource_plan&) const noexcept =
      default;
};

struct io_reactor_snapshot {
  resource_snapshot post_queue{};
  resource_snapshot destroy_queue{};
  resource_snapshot descriptors{};
  resource_snapshot operations{};
  resource_snapshot timers{};
  resource_snapshot duplicated_descriptors{};
  resource_snapshot backend_registry{};
  timer_service_metrics timer_activity{};
  io_reactor_metrics metrics{};
  bool metrics_enabled{};

  constexpr bool operator==(const io_reactor_snapshot&) const noexcept =
      default;
};

// ── io_reactor ────────────────────────────────────────────────────
//
// Single-thread FreeBSD kqueue event loop and coroutine Executor.  In addition
// to normal Executor posts, the reactor owns the internal ready lane and
// command queues used by async_file_descriptor one-shot readiness, scalar,
// vectored, accept, and connect operations.
//
// Shutdown is a serialized drain stop.  Direct wrapper calls may race stop()
// only while the public io_reactor object's lifetime is externally guaranteed;
// io_reactor::share(), io_reactor::reactor_executor(), descriptor state, and
// lifetime-aware executor_ref retain the planned io_reactor_core and may
// outlive that wrapper. The static try_prepare path borrows the aggregate root;
// the compatibility constructor maps one root and is named by owned_io_reactor.
// Public executor submissions are permit-gated:
// try_post() and public enqueue_destroy() acquire the public submit gate before
// touching the post/destroy queues or waking kqueue.  The elected stop owner
// closes and waits both public and operation gates before validating I/O
// liveness and publishing the stopping state/final wake; concurrent stop()
// callers wait for that owner to finish.  Producers that entered before close
// publish completely and producers after close reject without touching reactor
// queues or wake state.
//
// Descriptor operations inherit the first-pass reactor shutdown precondition:
// stop()/destruction require no live I/O operations, including
// completed-but-not-yet-resumed operations.  I/O operation starts are protected
// by the operation submit gate: await_suspend() acquires a permit before it
// takes continuation/operation ownership, increments live counts, reserves
// descriptor/registry state, installs callbacks, or publishes a start command.
// stop() closes and waits this gate before validating the live-operation
// precondition, so a racing start either fully publishes before validation or
// traps before touching reactor-visible operation state.  Descriptor
// cancellation and stop-token callback commands are protected by the same
// operation gate: after stop closes it they release any temporary operation ref
// and return/no-op without touching command queues or waking kqueue.
// Operations whose completion target is an external
// env.compute_executor/env.executor are tracked separately for diagnostics.
// executor_ref retains opted-in shared cores and remains legacy non-owning for
// custom targets that do not specialize executor_core_traits; legacy targets
// must stay alive and accepting until the continuation has resumed.
// Descriptor-operation submissions after the stopped transition are contract
// violations and trap rather than completing through a stopped reactor.
// async_file_descriptor::reactor()
// remains only as a nullable compatibility shim; reactor_executor() is the
// lifetime-safe access path.

class io_reactor_core : public detail::executor_core_base {
  friend class async_file_descriptor;
  friend class io_reactor;
  friend struct detail::io_reactor_test_access;
  friend struct detail::descriptor_state;
  friend class detail::executor_core_base;

  using post_queue_type = queue<std::coroutine_handle<>, 14>;
  using start_command_queue_type = detail::io_operation_command_queue<
      detail::io_operation_command_queue_kind::start>;
  using cancel_command_queue_type = detail::io_operation_command_queue<
      detail::io_operation_command_queue_kind::cancel>;
  using destroy_queue_type = detail::shared_destroy_queue<>;
  using event_storage_type = event_batch_storage<struct kevent>;
  using descriptor_pool_type =
      detail::reactor_slot_pool<io_reactor_descriptor_pool_storage_tag>;
  using operation_pool_type =
      detail::reactor_slot_pool<io_reactor_operation_pool_storage_tag>;
  using active_registry_storage_type =
      event_batch_storage<detail::active_io_registry_entry>;

 public:
  using storage_tag = io_reactor_storage_tag;

  struct prepared_storage {
    byte* core_slot{};
    typename post_queue_type::prepared_storage post_queue{};
    typename destroy_queue_type::prepared_storage destroy_queue{};
    event_storage_type events{};
    typename descriptor_pool_type::prepared_storage descriptor_pool{};
    typename operation_pool_type::prepared_storage operation_pool{};
    active_registry_storage_type active_registry{};
    detail::timer_service::prepared_storage timers{};
    thread_record_storage<thread> thread_record{};
    thread_stack_storage thread_stack{};
    executor_plan_descriptor descriptor{};
    io_reactor_options options{};
  };

  static constexpr size_t default_post_queue_capacity =
      detail::default_executor_queue_capacity;
  static constexpr size_t legacy_post_queue_capacity =
      detail::legacy_executor_queue_capacity;
  static constexpr size_t default_queue_capacity = default_post_queue_capacity;
  static constexpr size_t legacy_queue_capacity = legacy_post_queue_capacity;
  static constexpr size_t descriptor_slot_bytes = 512;
  static constexpr size_t operation_slot_bytes = 768;
  static constexpr size_t reactor_slot_alignment = 64;

  static_assert(sizeof(detail::io_operation_base) <= operation_slot_bytes);
  static_assert(alignof(detail::io_operation_base) <= reactor_slot_alignment);

  static size_t minimum_post_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return detail::minimum_executor_queue_capacity<post_queue_type>(
        required_slots);
  }

  static size_t minimum_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return minimum_post_queue_capacity(required_slots);
  }

 private:
  static constexpr uint32_t state_accepting = 0;
  static constexpr uint32_t state_stopping = 1;
  static constexpr uint32_t state_destroy_closed = 2;
  static constexpr size_t post_drain_budget = 64;
  static constexpr size_t ready_drain_budget = 64;
  static constexpr size_t command_drain_budget = 64;
  static constexpr uint32_t destroy_closed_bit = uint32_t{1};
  static constexpr uint32_t destroy_active_increment = uint32_t{2};
  static constexpr uint32_t destroy_active_mask = ~destroy_closed_bit;

 public:
  void enqueue_destroy(std::coroutine_handle<> h) noexcept;
  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept;
  size_t drain_destroy(size_t n) noexcept;

 private:
  size_t post_queue_capacity_;
  size_t event_batch_size_;
  size_t debug_max_pending_operations_;
  bool speculative_io_;
  char const* thread_name_;
  detail::freebsd_kqueue kqueue_;
  struct kevent* events_;
  post_queue_type post_queue_;
  descriptor_pool_type descriptor_pool_;
  operation_pool_type operation_pool_;
  detail::timer_service timers_;
  resource_counters backend_registry_counters_;
  detail::reactor_metric_counters runtime_metrics_;
  detail::io_operation_completion_list internal_ready_operations_;
  start_command_queue_type start_commands_;
  cancel_command_queue_type cancel_commands_;
  detail::active_io_registry active_fd_filters_;
  destroy_queue_type destroy_q_;
  detail::destroy_drain_lock destroy_drain_lock_;
  detail::submit_gate public_submit_gate_;
  detail::submit_gate operation_submit_gate_;
  detail::stop_latch stop_latch_;
  size_t live_io_operations_;
  size_t live_external_completion_io_operations_;
  size_t readiness_delete_enoent_count_;
#ifdef OGI_CORO_REACTOR_TEST_HOOKS
  detail::io_reactor_event_pause_hook* test_event_pause_hook_;
  detail::io_reactor_stop_pause_hook* test_stop_pause_hook_;
#endif
  uint32_t stop_state_;
  uint32_t destroy_enqueue_active_;
  uint8_t wake_pending_;
  thread* reactor_thread_;
  thread_stack_storage thread_stack_;
  executor_thread_options thread_options_;
  executor_shutdown_bounds shutdown_;
  bool thread_started_;

  static inline process_thread_key<io_reactor_core> tls_key_{};

  static size_t checked_post_queue_capacity(size_t capacity) noexcept {
    return detail::validate_executor_queue_capacity<post_queue_type>(capacity);
  }

  static size_t checked_event_batch_size(size_t size) noexcept {
    if (size == 0 || size > static_cast<size_t>(INT_MAX)) trap();
    return size;
  }

  static char const* checked_thread_name(char const* name) noexcept {
    if (!name || name[0] == '\0') return nullptr;
    return name;
  }

  static detail::freebsd_kqueue make_kqueue_or_trap() {
    auto created = detail::freebsd_kqueue::create();
    if (!created) trap();

    auto kq = ogi::move(*created);
    auto add = detail::make_freebsd_kqueue_wake_add_event();
    auto added = kq.apply_one(add);
    if (!added) trap();
    return kq;
  }

  static void block_sigpipe_on_current_thread() noexcept {
    sigset_t set;
    if (::sigemptyset(&set) != 0) trap();
    if (::sigaddset(&set, SIGPIPE) != 0) trap();
    thread::signal_mask<capi::trap_policy>(sigmask_op::block, &set, nullptr);
  }

  bool try_push_post(std::coroutine_handle<> h) {
    return post_queue_.try_push_reserved(0, h);
  }

  void note_reactor_call(detail::reactor_test_call call,
                         size_t count = 1) noexcept {
    runtime_metrics_.note(call, count);
    detail::note_reactor_test_call(call, count);
  }

  void wake() noexcept {
    note_reactor_call(detail::reactor_test_call::wake_request);
    if (atomic_exchange(&wake_pending_, uint8_t{1}, memory_order::acq_rel) !=
        0)
      return;
    auto trigger = detail::make_freebsd_kqueue_wake_trigger_event();
    note_reactor_call(detail::reactor_test_call::wake_syscall);
    auto result = kqueue_.apply_one(trigger);
    if (!result) trap();
  }

  [[nodiscard]] expected<void, int> try_apply_thread_name() noexcept {
    if (!thread_name_) return {};
    auto named = reactor_thread_->set_name<capi::expected_policy>(thread_name_);
    if (!named) return unexpected{named.error()};
    thread_name_ = nullptr;
    return {};
  }

  void enqueue_internal_ready(detail::io_operation_base* op) {
    if (!op) trap();
    internal_ready_operations_.push_back(op);
  }

  size_t drain_destroy_with_lock(
      size_t n, detail::destroy_drain_lock::guard const& guard) noexcept {
    destroy_drain_lock_.require_held(guard);
    return destroy_q_.drain_destroy(n);
  }

  size_t drain_destroy_locked(size_t n) noexcept {
    auto guard = destroy_drain_lock_.lock();
    return drain_destroy_with_lock(n, guard);
  }

  void drain_destroy_all_locked() noexcept {
    auto guard = destroy_drain_lock_.lock();
    while (drain_destroy_with_lock(shutdown_.destroy_batch, guard) != 0) {
      detail::cpu_relax();
    }
  }

  void publish_start_command_unchecked(detail::io_operation_base* op) {
    if (!op) trap();
    if (atomic_load(&stop_state_, memory_order::acquire) != state_accepting)
      trap();
    op->add_start_command_ref();
    if (!start_commands_.push_adopt_ref(op)) trap();
    wake();
  }

  void publish_start_command(
      detail::io_operation_base* op,
      detail::submit_gate::permit const& operation_permit) {
    // Descriptor await_suspend() must already hold the operation submit permit.
    // The gate's closed bit may race to set after acquisition, but close() will
    // wait for this permit before validating live I/O or waking the reactor for
    // final exit, so this publication is still part of the accepted operation.
    operation_submit_gate_.require_held(operation_permit);
    publish_start_command_unchecked(op);
  }

  void publish_start_command(detail::io_operation_base* op) {
    // Test/synthetic command helper.  Real descriptor starts use the overload
    // above so command publication is tied to an accepted operation permit.
    publish_start_command_unchecked(op);
  }

  bool try_publish_cancel_command_adopt_ref(
      detail::io_operation_base* op) noexcept {
    if (!op) trap();

    // Cancellation commands are also operation-gated, but unlike starts they
    // are best-effort: after close they drop the temporary command reference
    // and do not touch reactor queues or wake state.
    auto permit = operation_submit_gate_.try_acquire();
    if (!permit) {
      op->release_cancel_command_ref();
      return false;
    }

    if (atomic_load(&stop_state_, memory_order::acquire) != state_accepting) {
      op->release_cancel_command_ref();
      return false;
    }

    if (cancel_commands_.push_adopt_ref_or_coalesce_adopted_ref(op)) wake();
    return true;
  }

  bool try_publish_cancel_command(detail::io_operation_base* op) noexcept {
    if (!op) trap();

    auto permit = operation_submit_gate_.try_acquire();
    if (!permit) return false;

    if (atomic_load(&stop_state_, memory_order::acquire) != state_accepting)
      return false;

    op->add_cancel_command_ref();
    if (cancel_commands_.push_adopt_ref(op))
      wake();
    else
      op->release_cancel_command_ref();
    return true;
  }

  void publish_cancel_command(detail::io_operation_base* op) noexcept {
    (void)try_publish_cancel_command(op);
  }

  void publish_cancel_command_adopt_ref(
      detail::io_operation_base* op) noexcept {
    (void)try_publish_cancel_command_adopt_ref(op);
  }

  bool command_queues_empty() noexcept {
    return start_commands_.empty() && cancel_commands_.empty();
  }

  bool work_remains_for_wake() noexcept {
    return !post_queue_.empty() || !internal_ready_operations_.empty() ||
           !command_queues_empty();
  }

  void wake_if_work_remains() noexcept {
    if (work_remains_for_wake()) wake();
  }

  void increment_live_io_operation(
      bool external_completion_target = false) noexcept {
    auto old = atomic_fetch_add(&live_io_operations_, size_t{1},
                                memory_order::acq_rel);
    if (old == ~size_t{0}) trap();

    if (external_completion_target) {
      auto external_old =
          atomic_fetch_add(&live_external_completion_io_operations_, size_t{1},
                           memory_order::acq_rel);
      if (external_old == ~size_t{0}) trap();
    }

    auto now = old + 1;
    if (debug_max_pending_operations_ != 0 &&
        now > debug_max_pending_operations_)
      trap();
  }

  void decrement_live_io_operation(
      bool external_completion_target = false) noexcept {
    if (external_completion_target) {
      auto external_old =
          atomic_fetch_sub(&live_external_completion_io_operations_, size_t{1},
                           memory_order::acq_rel);
      if (external_old == 0) trap();
    }

    auto old = atomic_fetch_sub(&live_io_operations_, size_t{1},
                                memory_order::acq_rel);
    if (old == 0) trap();
  }

  static void trap_stop_with_live_io_operations(
      size_t live, size_t external_completion_targets) noexcept {
    (void)::fprintf(
        stderr,
        "ogi::io_reactor::stop(): live I/O operations remain "
        "(total=%zu, external_completion_targets=%zu); cancel/complete "
        "them and let their continuations resume before stopping the "
        "reactor, and keep any io_env.compute_executor target alive and "
        "accepting until then\n",
        live, external_completion_targets);
    trap();
  }

  static void trap_operation_start_after_stop() noexcept {
    (void)::fprintf(stderr,
                    "ogi::io_reactor: I/O operation start after stop/close\n");
    trap();
  }

  detail::submit_gate::permit acquire_operation_submit_permit() noexcept {
    auto permit = operation_submit_gate_.try_acquire();
    if (!permit) trap_operation_start_after_stop();
    return ogi::move(*permit);
  }

  bool operation_command_gate_closed() const noexcept {
    return operation_submit_gate_.closed();
  }

  static uint8_t active_registry_direction(int16_t filter) noexcept {
    if (filter == EVFILT_READ) return uint8_t{1};
    if (filter == EVFILT_WRITE) return uint8_t{2};
    trap();
  }

  bool try_reserve_active_fd_filter(detail::io_operation_base* op) noexcept {
    if (!op || op->owns_registry_entry != 0 || !op->allocation_lease_) trap();
    if (!active_fd_filters_.try_reserve(
            op->fd, active_registry_direction(op->filter),
            op->allocation_lease_))
      return false;
    op->owns_registry_entry = 1;
    return true;
  }

  void release_active_fd_filter(detail::io_operation_base* op) noexcept {
    if (!op || op->owns_registry_entry == 0 || !op->allocation_lease_) trap();
    active_fd_filters_.release(op->fd, active_registry_direction(op->filter),
                               op->allocation_lease_);
    op->owns_registry_entry = 0;
  }

  bool active_fd_filter_registered(int fd, int16_t filter) noexcept {
    return active_fd_filters_.contains(fd, active_registry_direction(filter));
  }

  size_t active_fd_filter_count() noexcept { return active_fd_filters_.size(); }

  [[nodiscard]] expected<detail::reactor_slot_lease, resource_errc>
  try_acquire_descriptor_state_slot() noexcept {
    return descriptor_pool_.try_acquire(descriptor_slot_bytes,
                                        reactor_slot_alignment);
  }

  void release_descriptor_state_slot(
      const detail::reactor_slot_lease& lease) noexcept {
    descriptor_pool_.release(lease);
  }

  void record_descriptor_state_failure() noexcept {
    descriptor_pool_.record_failure();
  }

  [[nodiscard]] expected<detail::reactor_slot_lease, resource_errc>
  try_acquire_operation_slot() noexcept {
    return operation_pool_.try_acquire(sizeof(detail::io_operation_base),
                                       alignof(detail::io_operation_base));
  }

  void release_operation_slot(
      const detail::reactor_slot_lease& lease) noexcept {
    operation_pool_.release(lease);
  }

  template <class Operation>
  static void destroy_planned_operation_as(
      detail::io_operation_base* base) noexcept {
    auto* op = static_cast<Operation*>(base);
    if (!op || !op->allocation_owner_ || !op->allocation_lease_) trap();
    auto* owner = op->allocation_owner_;
    auto lease = op->allocation_lease_;
    op->allocation_owner_ = nullptr;
    op->allocation_lease_ = {};
    op->destroy_ = nullptr;
    op->~Operation();
    owner->release_operation_slot(lease);
    owner->release();
  }

  template <class Operation, class... Args>
  [[nodiscard]] expected<Operation*, resource_errc> try_create_operation_as(
      Args&&... args) noexcept {
    auto lease =
        operation_pool_.try_acquire(sizeof(Operation), alignof(Operation));
    if (!lease) return unexpected{lease.error()};
    retain();
    auto* op = ::new (lease->data) Operation(static_cast<Args&&>(args)...);
    auto* base = static_cast<detail::io_operation_base*>(op);
    base->allocation_owner_ = this;
    base->allocation_lease_ = *lease;
    base->destroy_ = &destroy_planned_operation_as<Operation>;
    return op;
  }

  [[nodiscard]] expected<detail::io_operation_base*, resource_errc>
  try_create_operation(
      detail::io_operation_kind kind = detail::io_operation_kind::synthetic,
      int fd = -1, int16_t filter = 0,
      detail::io_operation_slot_key slot =
          detail::io_operation_slot_key::none) noexcept {
    auto created = try_create_operation_as<detail::io_operation_base>();
    if (!created) return unexpected{created.error()};
    auto* op = *created;
    op->kind = kind;
    op->fd = fd;
    op->filter = filter;
    op->slot_key = slot;
    return op;
  }

  size_t drain_posted(size_t budget = post_drain_budget) noexcept {
    if (budget > post_drain_budget) budget = post_drain_budget;
    std::coroutine_handle<> handles[post_drain_budget];
    auto const drained = post_queue_.try_pop_batch(handles, budget);
    for (size_t i = 0; i < drained; ++i) {
      if (handles[i]) handles[i].resume();
      drain_destroy_locked(shutdown_.destroy_batch);
    }
    return drained;
  }

  size_t drain_internal_ready(size_t budget = ready_drain_budget) noexcept {
    size_t drained = 0;
    while (drained < budget) {
      auto* op = internal_ready_operations_.pop_front();
      if (!op) break;
      auto h = op->take_continuation();
      op->release_completion_delivery_ref();
      if (h) h.resume();
      ++drained;
      drain_destroy_locked(shutdown_.destroy_batch);
    }
    return drained;
  }

  bool append_completed_operation(
      detail::io_operation_base* op, int ec, size_t bytes,
      detail::io_operation_completion_list& out) noexcept {
    // Descriptor pending slots are cleared at completion time.  Registry
    // entries and descriptor live counts intentionally remain held until
    // await_resume().
    if (op->claim_completed(ec, bytes)) {
      op->run_completion_cleanup();
      out.push_back(op);
      return true;
    }
    return false;
  }

  void append_cancelled_operation(
      detail::io_operation_base* op,
      detail::io_operation_completion_list& out) noexcept {
    // Descriptor pending slots are cleared at completion time; stale
    // same-batch readiness events lose the race and do not post a second
    // continuation.
    if (op->claim_cancelled(ECANCELED)) {
      op->run_completion_cleanup();
      out.push_back(op);
    }
  }

  static bool is_readiness_operation(
      detail::io_operation_base const& op) noexcept {
    return ((op.kind == detail::io_operation_kind::wait_readable ||
             op.kind == detail::io_operation_kind::read_some ||
             op.kind == detail::io_operation_kind::accept ||
             op.kind == detail::io_operation_kind::readv) &&
            op.filter == EVFILT_READ) ||
           ((op.kind == detail::io_operation_kind::wait_writable ||
             op.kind == detail::io_operation_kind::write_some ||
             op.kind == detail::io_operation_kind::connect ||
             op.kind == detail::io_operation_kind::writev) &&
            op.filter == EVFILT_WRITE);
  }

  static bool uses_persistent_readiness(
      detail::io_operation_base const& op) noexcept {
    return op.kind == detail::io_operation_kind::read_some ||
           op.kind == detail::io_operation_kind::write_some ||
           op.kind == detail::io_operation_kind::accept ||
           op.kind == detail::io_operation_kind::readv ||
           op.kind == detail::io_operation_kind::writev;
  }

  static bool would_block_errno(int ec) noexcept {
    return ec == EAGAIN || ec == EWOULDBLOCK;
  }

  static bool connect_in_progress_errno(int ec) noexcept {
    return ec == EINPROGRESS || ec == EALREADY || ec == EWOULDBLOCK ||
           ec == EINTR;
  }

  bool start_connect_operation(
      detail::io_operation_base* op,
      detail::io_operation_completion_list& out,
      bool defer_registration = false) noexcept {
    if (!op || op->kind != detail::io_operation_kind::connect || op->fd < 0 ||
        op->socket_address_length == 0 ||
        static_cast<size_t>(op->socket_address_length) >
            sizeof(op->native_payload.address)) {
      append_completed_operation(op, EINVAL, 0, out);
      return false;
    }

    errno = 0;
    note_reactor_call(
        detail::reactor_test_call::data_write_syscall);
    int connected = ::connect(
        op->fd,
        reinterpret_cast<::sockaddr const*>(&op->native_payload.address),
        op->socket_address_length);
    if (connected == 0) {
      append_completed_operation(op, 0, 0, out);
      return false;
    }

    int ec = errno != 0 ? errno : EIO;
    if (ec == EISCONN) {
      append_completed_operation(op, 0, 0, out);
      return false;
    }
    if (connect_in_progress_errno(ec)) {
      if (defer_registration) return true;
      register_readiness_operation(op, out);
      return false;
    }
    append_completed_operation(op, ec, 0, out);
    return false;
  }

  bool try_speculative_io(
      detail::io_operation_base* op,
      detail::io_operation_completion_list& out) noexcept {
    if (!speculative_io_ || !op) return false;
    bool eligible = op->kind == detail::io_operation_kind::read_some ||
                    op->kind == detail::io_operation_kind::write_some ||
                    op->kind == detail::io_operation_kind::accept ||
                    op->kind == detail::io_operation_kind::readv ||
                    op->kind == detail::io_operation_kind::writev;
    if (!eligible) return false;

    note_reactor_call(
        detail::reactor_test_call::speculative_attempt);
    for (;;) {
      errno = 0;
      ssize_t transferred = -1;
      if (op->kind == detail::io_operation_kind::read_some) {
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        transferred =
            ::read(op->fd, const_cast<void*>(op->buffer_data), op->buffer_count);
      } else if (op->kind == detail::io_operation_kind::write_some) {
        note_reactor_call(
            detail::reactor_test_call::data_write_syscall);
        transferred = ::write(op->fd, op->buffer_data, op->buffer_count);
      } else if (op->kind == detail::io_operation_kind::readv) {
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        transferred = ::readv(op->fd, op->native_payload.vectors,
                              static_cast<int>(op->vector_count));
      } else if (op->kind == detail::io_operation_kind::writev) {
        note_reactor_call(
            detail::reactor_test_call::data_write_syscall);
        transferred = ::writev(op->fd, op->native_payload.vectors,
                               static_cast<int>(op->vector_count));
      } else {
        ::socklen_t address_length = sizeof(op->native_payload.address);
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        int accepted = ::accept4(
            op->fd,
            reinterpret_cast<::sockaddr*>(&op->native_payload.address),
            &address_length, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (accepted >= 0) {
          op->socket_address_length = address_length;
          op->accepted_native_fd = accepted;
          note_reactor_call(
              detail::reactor_test_call::speculative_hit);
          if (!append_completed_operation(op, 0, 0, out))
            (void)::close(exchange(op->accepted_native_fd, -1));
          return true;
        }
      }

      if (transferred >= 0) {
        note_reactor_call(
            detail::reactor_test_call::speculative_hit);
        append_completed_operation(op, 0, static_cast<size_t>(transferred),
                                   out);
        return true;
      }

      int ec = errno != 0 ? errno : EIO;
      if (ec == EINTR) continue;
      if (would_block_errno(ec)) {
        note_reactor_call(
            detail::reactor_test_call::speculative_miss);
        return false;
      }
      note_reactor_call(
          detail::reactor_test_call::speculative_hit);
      append_completed_operation(op, ec, 0, out);
      return true;
    }
  }

  void release_registry_admission(detail::io_operation_base* op) noexcept {
    if (!op || op->owns_registry_admission == 0) trap();
    op->owns_registry_admission = 0;
    backend_registry_counters_.release();
  }

  void mark_registration_retired(detail::io_operation_base* op) noexcept {
    if (!op || !op->registered()) trap();
    op->mark_retired();
    release_registry_admission(op);
  }

  void mark_registration_unregistered(detail::io_operation_base* op) noexcept {
    if (!op || !op->registered()) trap();
    op->mark_unregistered();
    release_registry_admission(op);
  }

  static void mark_unregistered_operation_retired(
      detail::io_operation_base* op) noexcept {
    if (!op || op->registered() || op->owns_registry_admission != 0) trap();
    op->mark_retired();
  }

  void register_readiness_operation(
      detail::io_operation_base* op,
      detail::io_operation_completion_list& out) noexcept {
    if (!is_readiness_operation(*op) || op->fd < 0) {
      append_completed_operation(op, EBADF, 0, out);
      return;
    }

    // A cancellation command can win before a queued start command is drained.
    // In that case the start command must not inspect descriptor-owned slot
    // state that completion cleanup may already have detached, and must not
    // leave a kernel registration for an already-completed operation.
    if (op->race_value() != detail::race_state::idle) return;

    if (op->slot_key != detail::io_operation_slot_for_filter(op->filter))
      trap();

    if (!backend_registry_counters_.try_acquire()) {
      op->result_resource = resource_errc::capacity_exhausted;
      append_completed_operation(op, EAGAIN, 0, out);
      return;
    }
    op->owns_registry_admission = 1;
    op->add_kqueue_event_ref();
    auto add = uses_persistent_readiness(*op)
                   ? detail::make_freebsd_kqueue_persistent_readiness_add_event(
                         op->fd, op->filter, op)
                   : detail::make_freebsd_kqueue_readiness_add_event(
                         op->fd, op->filter, op);
    note_reactor_call(
        detail::reactor_test_call::registry_change_syscall);
    note_reactor_call(
        detail::reactor_test_call::registry_add_record);
    auto added = kqueue_.apply_one(add);
    if (!added) {
      op->release_kqueue_event_ref();
      release_registry_admission(op);
      append_completed_operation(op, added.error(), 0, out);
      return;
    }

    op->mark_registered();
  }

  void retire_registered_operation(detail::io_operation_base* op) noexcept {
    if (!op->registered()) return;
    mark_registration_retired(op);
    op->release_kqueue_event_ref();
  }

  bool drain_pending_events_until_retired(
      detail::io_operation_base* target,
      detail::io_operation_completion_list& out) noexcept {
    struct ::timespec timeout{0, 0};

    for (;;) {
      note_reactor_call(
          detail::reactor_test_call::backend_wait_syscall);
      auto waited = kqueue_.wait(events_, event_batch_size_, &timeout);
      if (!waited) trap();
      if (waited->interrupted()) continue;
      if (waited->count == 0) return !target->registered();

      for (int i = 0; i < waited->count; ++i) process_event(events_[i], out);
      if (!target->registered()) return true;
    }
  }

  void delete_registered_operation(
      detail::io_operation_base* op,
      detail::io_operation_completion_list& out) noexcept {
    for (;;) {
      if (!op->registered()) return;

      auto const generation = op->registration_generation();
      auto del = detail::make_freebsd_kqueue_readiness_delete_event(op->fd,
                                                                    op->filter);
      note_reactor_call(
          detail::reactor_test_call::registry_change_syscall);
      note_reactor_call(
          detail::reactor_test_call::registry_delete_record);
      auto deleted = kqueue_.apply_one(del);
      if (!deleted) {
        if (deleted.error() != ENOENT) trap();
        atomic_fetch_add(&readiness_delete_enoent_count_, size_t{1},
                         memory_order::release);

        // EV_ONESHOT filters can race cancellation after the event has fired.
        // If the knote is already gone, there may still be an event carrying
        // this udata pending in kqueue.  Drain currently pending events before
        // releasing the kqueue_event reference; if the fired event is observed,
        // process_event() retires and releases it, and the normal race gate
        // below makes cancellation the loser. One-shot readiness/connect can
        // install a later generation; persistent data registrations remain
        // installed across EAGAIN. The generation check prevents retiring a
        // newly installed one-shot knote without EV_DELETE.
        if (drain_pending_events_until_retired(op, out)) return;
        if (op->registered() && op->registration_generation() != generation)
          continue;
      }

      // Successful EV_DELETE, or ENOENT with no pending event observed by the
      // nonblocking drain for this same registration, means no future kqueue
      // event can carry this udata.
      retire_registered_operation(op);
      return;
    }
  }

  void retire_persistent_registration_after_event(
      detail::io_operation_base* op) noexcept {
    if (!op || !op->registered() || !uses_persistent_readiness(*op)) trap();
    auto del =
        detail::make_freebsd_kqueue_readiness_delete_event(op->fd, op->filter);
    note_reactor_call(
        detail::reactor_test_call::registry_change_syscall);
    note_reactor_call(
        detail::reactor_test_call::registry_delete_record);
    auto deleted = kqueue_.apply_one(del);
    if (!deleted && deleted.error() != ENOENT) trap();
    if (!deleted)
      atomic_fetch_add(&readiness_delete_enoent_count_, size_t{1},
                       memory_order::release);
    retire_registered_operation(op);
  }

  enum class registry_change_kind : uint8_t { add, delete_ };

  struct pending_registry_change {
    detail::io_operation_base* operation{};
    registry_change_kind kind{registry_change_kind::add};
    uint32_t registration_generation{};
  };

  bool prepare_registration_change(
      detail::io_operation_base* op,
      detail::io_operation_completion_list& out, struct kevent& change,
      pending_registry_change& pending) noexcept {
    if (!is_readiness_operation(*op) || op->fd < 0) {
      append_completed_operation(op, EBADF, 0, out);
      return false;
    }
    if (op->race_value() != detail::race_state::idle) return false;
    if (op->slot_key != detail::io_operation_slot_for_filter(op->filter))
      trap();
    if (!backend_registry_counters_.try_acquire()) {
      op->result_resource = resource_errc::capacity_exhausted;
      append_completed_operation(op, EAGAIN, 0, out);
      return false;
    }

    op->owns_registry_admission = 1;
    op->add_kqueue_event_ref();
    change = uses_persistent_readiness(*op)
                 ? detail::make_freebsd_kqueue_persistent_readiness_add_event(
                       op->fd, op->filter, op)
                 : detail::make_freebsd_kqueue_readiness_add_event(
                       op->fd, op->filter, op);
    change.flags |= EV_RECEIPT;
    pending = {op, registry_change_kind::add, 0};
    note_reactor_call(
        detail::reactor_test_call::registry_add_record);
    return true;
  }

  bool prepare_cancel_change(
      detail::io_operation_base* op,
      detail::io_operation_completion_list& out, struct kevent& change,
      pending_registry_change& pending) noexcept {
    append_cancelled_operation(op, out);
    if (!op->registered()) return false;
    change =
        detail::make_freebsd_kqueue_readiness_delete_event(op->fd, op->filter);
    change.flags |= EV_RECEIPT;
    pending = {op, registry_change_kind::delete_,
               op->registration_generation()};
    note_reactor_call(
        detail::reactor_test_call::registry_delete_record);
    return true;
  }

  bool prepare_start_change(
      detail::io_operation_base* op,
      detail::io_operation_completion_list& out, struct kevent& change,
      pending_registry_change& pending) noexcept {
    switch (op->kind) {
      case detail::io_operation_kind::synthetic:
        append_completed_operation(op, op->result_errno, op->byte_count, out);
        return false;
      case detail::io_operation_kind::wait_readable:
      case detail::io_operation_kind::wait_writable:
      case detail::io_operation_kind::read_some:
      case detail::io_operation_kind::write_some:
      case detail::io_operation_kind::accept:
      case detail::io_operation_kind::readv:
      case detail::io_operation_kind::writev:
        if (try_speculative_io(op, out)) return false;
        return prepare_registration_change(op, out, change, pending);
      case detail::io_operation_kind::connect:
        if (!start_connect_operation(op, out, true)) return false;
        return prepare_registration_change(op, out, change, pending);
      default:
        trap();
    }
  }

  void finish_registry_change(
      pending_registry_change const& pending,
      struct kevent const& receipt,
      detail::io_operation_completion_list& out) noexcept {
    auto* op = pending.operation;
    if (!op || (receipt.flags & EV_ERROR) == 0 ||
        static_cast<int>(receipt.ident) != op->fd ||
        receipt.filter != op->filter)
      trap();
    auto ec = static_cast<int>(receipt.data);
    if (pending.kind == registry_change_kind::add) {
      if (ec == 0) {
        op->mark_registered();
        return;
      }
      op->release_kqueue_event_ref();
      release_registry_admission(op);
      append_completed_operation(op, ec, 0, out);
      return;
    }

    if (ec != 0 && ec != ENOENT) trap();
    if (ec == ENOENT) {
      atomic_fetch_add(&readiness_delete_enoent_count_, size_t{1},
                       memory_order::release);
      if (drain_pending_events_until_retired(op, out)) return;
      if (!op->registered()) return;
      if (op->registration_generation() !=
          pending.registration_generation)
        trap();
    }
    retire_registered_operation(op);
  }

  size_t drain_command_queues(detail::io_operation_completion_list& out,
                              size_t budget = command_drain_budget) noexcept {
    struct kevent changes[command_drain_budget]{};
    struct kevent receipts[command_drain_budget]{};
    pending_registry_change pending[command_drain_budget]{};
    size_t drained = 0;
    size_t change_count = 0;
    if (budget > command_drain_budget) budget = command_drain_budget;

    // Claim cancellations first.  A queued start for the same operation then
    // observes the completed race state and cannot contribute a stale add to
    // this changelist.
    while (drained < budget) {
      auto* op = cancel_commands_.try_pop();
      if (!op) break;
      if (prepare_cancel_change(op, out, changes[change_count],
                                pending[change_count]))
        ++change_count;
      op->release_coalesced_cancel_command_refs();
      op->release_cancel_command_ref();
      ++drained;
    }

    while (drained < budget) {
      auto* op = start_commands_.try_pop();
      if (!op) break;
      if (prepare_start_change(op, out, changes[change_count],
                               pending[change_count]))
        ++change_count;
      op->release_start_command_ref();
      ++drained;
    }

    if (change_count != 0) {
      note_reactor_call(
          detail::reactor_test_call::registry_change_syscall);
      auto applied =
          kqueue_.apply_receipts(changes, change_count, receipts, change_count);
      if (!applied || *applied != static_cast<int>(change_count)) trap();
      for (size_t i = 0; i < change_count; ++i)
        finish_registry_change(pending[i], receipts[i], out);
    }
    return drained;
  }

  size_t drain_available_work() noexcept {
    size_t drained = 0;
    drained += drain_posted(post_drain_budget);
    drained += drain_internal_ready(ready_drain_budget);
    auto destroyed = drain_destroy_locked(shutdown_.destroy_batch);
    drained += destroyed;
    if (destroyed == shutdown_.destroy_batch) wake();
    return drained;
  }

  void deliver_completion(detail::io_operation_base* op) {
    if (op->completion_targets_reactor()) {
      enqueue_internal_ready(op);
    } else {
      auto h = op->take_continuation();
      auto completion_executor = op->completion_executor;
      op->release_completion_delivery_ref();
      // Reactor completion delivery is a no-block callback path.  External
      // completions use ordinary Executor::post() and rely on its fail-fast
      // rejection policy; they must not call strand::wait_post() or any other
      // blocking producer wait from the reactor thread.
      // No operation access is permitted after post(): the continuation may
      // release its awaiter reference and recycle this pool slot immediately.
      note_reactor_call(
          detail::reactor_test_call::completion_post);
      completion_executor.post(h);
    }
  }

  size_t deliver_completions(detail::io_operation_completion_list& list) {
    size_t delivered = 0;
    while (auto* op = list.pop_front()) {
      deliver_completion(op);
      ++delivered;
    }
    return delivered;
  }

  bool queues_empty_for_stop() noexcept {
    return post_queue_.empty() && internal_ready_operations_.empty() &&
           command_queues_empty() && timers_.empty_for_stop();
  }

  void process_event(struct kevent const& ev,
                     detail::io_operation_completion_list& out) noexcept {
    if (ev.ident == detail::freebsd_kqueue_wake_ident &&
        ev.filter == EVFILT_USER) {
      if (detail::freebsd_kqueue_event_is_error(ev)) trap();
      atomic_store(&wake_pending_, uint8_t{0}, memory_order::release);
      return;
    }

    if (ev.filter != EVFILT_READ && ev.filter != EVFILT_WRITE) return;

    auto* op = static_cast<detail::io_operation_base*>(ev.udata);
    if (!op) trap();
    if (op->filter != ev.filter || op->fd != static_cast<int>(ev.ident)) trap();

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
    if (auto* hook =
            atomic_load(&test_event_pause_hook_, memory_order::acquire)) {
      if (hook->fd == op->fd && hook->filter == ev.filter) {
        atomic_fetch_add(&hook->entered, size_t{1}, memory_order::release);
        detail::bounded_spin_until([hook] noexcept {
          return atomic_load(&hook->release, memory_order::acquire) != 0;
        });
        atomic_fetch_add(&hook->exited, size_t{1}, memory_order::release);
      }
    }
#endif

    auto const was_registered = op->registered();

    // EV_ERROR is the only kqueue-side errno source.  EV_EOF is deliberately
    // not mapped here: reads still need their ordinary zero-byte EOF result,
    // while writes/connects obtain the precise socket error from their native
    // syscall or SO_ERROR.
    if (detail::freebsd_kqueue_event_is_error(ev)) {
      if (was_registered) mark_registration_retired(op);
      append_completed_operation(op, detail::freebsd_kqueue_event_error(ev), 0,
                                 out);
      if (was_registered) op->release_kqueue_event_ref();
      return;
    }

    bool syscall_operation =
        op->kind == detail::io_operation_kind::read_some ||
        op->kind == detail::io_operation_kind::write_some ||
        op->kind == detail::io_operation_kind::accept ||
        op->kind == detail::io_operation_kind::connect ||
        op->kind == detail::io_operation_kind::readv ||
        op->kind == detail::io_operation_kind::writev;
    if (syscall_operation) {
      bool persistent_readiness = uses_persistent_readiness(*op);
      if (op->race_value() != detail::race_state::idle) {
        if (was_registered) {
          if (persistent_readiness)
            retire_persistent_registration_after_event(op);
          else {
            mark_registration_retired(op);
            op->release_kqueue_event_ref();
          }
        }
        return;
      }

      if (was_registered && !persistent_readiness)
        mark_registration_unregistered(op);

      if (op->kind == detail::io_operation_kind::connect) {
        int socket_error = 0;
        ::socklen_t error_length = sizeof(socket_error);
        int result = -1;
        do {
          errno = 0;
          note_reactor_call(
              detail::reactor_test_call::validation_syscall);
          result = ::getsockopt(op->fd, SOL_SOCKET, SO_ERROR, &socket_error,
                                &error_length);
        } while (result != 0 && errno == EINTR);

        int ec = result == 0 ? socket_error : (errno != 0 ? errno : EIO);
        if (ec == EISCONN) ec = 0;
        if (connect_in_progress_errno(ec)) {
          if (was_registered) op->release_kqueue_event_ref();
          if (op->race_value() == detail::race_state::idle)
            register_readiness_operation(op, out);
          return;
        }

        if (was_registered) mark_unregistered_operation_retired(op);
        append_completed_operation(op, ec, 0, out);
        if (was_registered) op->release_kqueue_event_ref();
        return;
      }

      if (op->kind == detail::io_operation_kind::accept) {
        for (;;) {
          ::socklen_t address_length = sizeof(op->native_payload.address);
          errno = 0;
          note_reactor_call(
              detail::reactor_test_call::data_read_syscall);
          int accepted = ::accept4(
              op->fd,
              reinterpret_cast<::sockaddr*>(&op->native_payload.address),
              &address_length, SOCK_NONBLOCK | SOCK_CLOEXEC);
          if (accepted >= 0) {
            op->socket_address_length = address_length;
            op->accepted_native_fd = accepted;
            if (was_registered) {
              if (persistent_readiness)
                retire_persistent_registration_after_event(op);
              else
                mark_unregistered_operation_retired(op);
            }
            if (!append_completed_operation(op, 0, 0, out)) {
              (void)::close(exchange(op->accepted_native_fd, -1));
            }
            if (was_registered && !persistent_readiness)
              op->release_kqueue_event_ref();
            return;
          }

          int ec = errno != 0 ? errno : EIO;
          if (ec == EINTR) continue;
          if (would_block_errno(ec)) {
            if (persistent_readiness) return;
            if (was_registered) op->release_kqueue_event_ref();
            if (op->race_value() == detail::race_state::idle)
              register_readiness_operation(op, out);
            return;
          }

          if (was_registered) {
            if (persistent_readiness)
              retire_persistent_registration_after_event(op);
            else
              mark_unregistered_operation_retired(op);
          }
          append_completed_operation(op, ec, 0, out);
          if (was_registered && !persistent_readiness)
            op->release_kqueue_event_ref();
          return;
        }
      }

      for (;;) {
        errno = 0;
        ssize_t n = -1;
        if (op->kind == detail::io_operation_kind::read_some) {
          note_reactor_call(
              detail::reactor_test_call::data_read_syscall);
          n = ::read(op->fd, const_cast<void*>(op->buffer_data),
                     op->buffer_count);
        } else if (op->kind == detail::io_operation_kind::write_some) {
          note_reactor_call(
              detail::reactor_test_call::data_write_syscall);
          n = ::write(op->fd, op->buffer_data, op->buffer_count);
        } else if (op->kind == detail::io_operation_kind::readv) {
          note_reactor_call(
              detail::reactor_test_call::data_read_syscall);
          n = ::readv(op->fd, op->native_payload.vectors,
                      static_cast<int>(op->vector_count));
        } else if (op->kind == detail::io_operation_kind::writev) {
          note_reactor_call(
              detail::reactor_test_call::data_write_syscall);
          n = ::writev(op->fd, op->native_payload.vectors,
                       static_cast<int>(op->vector_count));
        } else {
          trap();
        }

        if (n >= 0) {
          // A zero-byte scalar/vector read is normal EOF.  Every successful
          // transfer completes after this one syscall, including partial I/O.
          if (was_registered) {
            if (persistent_readiness)
              retire_persistent_registration_after_event(op);
            else
              mark_unregistered_operation_retired(op);
          }
          append_completed_operation(op, 0, static_cast<size_t>(n), out);
          if (was_registered && !persistent_readiness)
            op->release_kqueue_event_ref();
          return;
        }

        int ec = errno != 0 ? errno : EIO;
        if (ec == EINTR) continue;

        if (would_block_errno(ec)) {
          if (persistent_readiness) return;
          if (was_registered) op->release_kqueue_event_ref();
          if (op->race_value() == detail::race_state::idle)
            register_readiness_operation(op, out);
          return;
        }

        if (was_registered) {
          if (persistent_readiness)
            retire_persistent_registration_after_event(op);
          else
            mark_unregistered_operation_retired(op);
        }
        append_completed_operation(op, ec, 0, out);
        if (was_registered && !persistent_readiness)
          op->release_kqueue_event_ref();
        return;
      }
    }

    if (was_registered) mark_registration_retired(op);
    append_completed_operation(op, 0, 0, out);
    if (was_registered) op->release_kqueue_event_ref();
  }

  void run() noexcept {
    tls_key_.set(this);
    if (tls_key_.get() != this) trap();
    detail::current_owner_guard owner_guard{executor_ref{*this}};
    block_sigpipe_on_current_thread();

    for (;;) {
      (void)timers_.process_current();
      drain_available_work();
      wake_if_work_remains();
      if (atomic_load(&stop_state_, memory_order::acquire) != state_accepting &&
          queues_empty_for_stop()) {
        drain_destroy_all_locked();
        break;
      }

      struct ::timespec timer_timeout{};
      auto finite_timer_wait = timers_.freebsd_wait_timespec(timer_timeout);
      timers_.record_backend_wait(finite_timer_wait &&
                                  timer_timeout.tv_sec == 0 &&
                                  timer_timeout.tv_nsec == 0);
      note_reactor_call(
          detail::reactor_test_call::backend_wait_syscall);
      auto waited = kqueue_.wait(events_, event_batch_size_,
                                 finite_timer_wait ? &timer_timeout : nullptr);
      if (!waited) trap();
      if (waited->interrupted()) continue;

      detail::io_operation_completion_list event_completions;
      for (int i = 0; i < waited->count; ++i)
        process_event(events_[i], event_completions);
      drain_command_queues(event_completions, command_drain_budget);
      deliver_completions(event_completions);
      (void)timers_.process_current();
      // Any public/operation submit permit was released by the producer before
      // this consumer loop resumes posted work or I/O continuations.
      drain_available_work();
      wake_if_work_remains();
    }

    if (tls_key_.get() != this) trap();
    tls_key_.set(nullptr);
  }

 private:
  explicit io_reactor_core(
      const prepared_storage& prepared, detail::freebsd_kqueue kqueue,
      void* reclaim_base = nullptr, size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept
      : detail::executor_core_base{
            &detail::executor_core_base::destroy_planned_as<io_reactor_core>,
            reclaim_base, reclaim_bytes, reclaim},
        post_queue_capacity_{prepared.post_queue.bytes},
        event_batch_size_{prepared.events.capacity()},
        debug_max_pending_operations_{
            prepared.options.debug_max_pending_operations},
        speculative_io_{prepared.options.speculative_io},
        thread_name_{checked_thread_name(prepared.options.thread_name)},
        kqueue_{ogi::move(kqueue)},
        events_{prepared.events.data()},
        post_queue_{prepared.post_queue},
        descriptor_pool_{prepared.descriptor_pool},
        operation_pool_{prepared.operation_pool},
        timers_{prepared.timers, this,
                [](void* context) noexcept {
                  auto* core = static_cast<io_reactor_core*>(context);
                  if (!core->running_in_this_thread()) core->wake();
                }},
        backend_registry_counters_{prepared.options.operation_capacity},
        runtime_metrics_{prepared.options.collect_metrics},
        internal_ready_operations_{},
        start_commands_{},
        cancel_commands_{},
        active_fd_filters_{prepared.active_registry.data(),
                           prepared.active_registry.capacity(),
                           prepared.options.operation_capacity,
                           &runtime_metrics_},
        destroy_q_{prepared.destroy_queue},
        destroy_drain_lock_{},
        public_submit_gate_{},
        operation_submit_gate_{},
        stop_latch_{},
        live_io_operations_{0},
        live_external_completion_io_operations_{0},
        readiness_delete_enoent_count_{0},
#ifdef OGI_CORO_REACTOR_TEST_HOOKS
        test_event_pause_hook_{nullptr},
        test_stop_pause_hook_{nullptr},
#endif
        stop_state_{state_accepting},
        destroy_enqueue_active_{0},
        wake_pending_{0},
        reactor_thread_{prepared.thread_record.data()},
        thread_stack_{prepared.thread_stack},
        thread_options_{prepared.options.threads},
        shutdown_{prepared.descriptor.shutdown},
        thread_started_{false} {
  }

  ~io_reactor_core() noexcept {
    stop();
    stop_latch_.require_stopped();
    public_submit_gate_.require_no_active();
    operation_submit_gate_.require_no_active();
    if (thread_started_) reactor_thread_->~thread();
  }

 public:
  io_reactor_core(io_reactor_core const&) = delete;
  io_reactor_core& operator=(io_reactor_core const&) = delete;

 private:
  struct plan_parts {
    resource_requirements post{};
    resource_requirements destroy{};
    resource_requirements events{};
    resource_requirements descriptors{};
    resource_requirements operations{};
    resource_requirements active_registry{};
    resource_requirements timers{};
    resource_requirements thread_record{};
    resource_requirements thread_stack{};
    size_t post_slots{};
  };

  [[nodiscard]] static constexpr expected<plan_parts, resource_errc>
  build_plan_parts(io_reactor_options options) noexcept {
    if (options.routing != executor_queue_routing::reactor_commands)
      return unexpected{resource_errc::policy_mismatch};
    if (options.event_batch_size == 0 ||
        options.event_batch_size > static_cast<size_t>(INT_MAX))
      return unexpected{resource_errc::insufficient_slots};
    if (options.descriptor_capacity == 0 || options.operation_capacity == 0)
      return unexpected{resource_errc::insufficient_slots};
    if (options.debug_max_pending_operations != 0 &&
        options.debug_max_pending_operations > options.operation_capacity)
      return unexpected{resource_errc::policy_mismatch};
    if (options.post_queue_capacity > detail::max_executor_queue_capacity)
      return unexpected{resource_errc::insufficient_bytes};
    auto const slots =
        post_queue_type::slot_capacity_for_bytes(options.post_queue_capacity);
    if (slots < detail::minimum_executor_queue_slots ||
        options.post_queue_capacity < minimum_post_queue_capacity())
      return unexpected{resource_errc::insufficient_slots};
    auto post = post_queue_type::requirements(slots);
    auto destroy = destroy_queue_type::requirements();
    auto events = event_storage_type::requirements(options.event_batch_size);
    auto descriptors = descriptor_pool_type::requirements(
        {options.descriptor_capacity, descriptor_slot_bytes,
         reactor_slot_alignment});
    auto operations = operation_pool_type::requirements(
        {options.operation_capacity, operation_slot_bytes,
         reactor_slot_alignment});
    auto active_registry =
        detail::active_io_registry::requirements(options.operation_capacity);
    auto timers = detail::timer_service::requirements(options.timers);
    auto record = thread_record_storage<thread>::requirements(1);
    auto stack = thread_stack_storage::requirements(
        {1, options.threads.stack_bytes, options.threads.stack_alignment});
    if (!post) return unexpected{post.error()};
    if (!destroy) return unexpected{destroy.error()};
    if (!events) return unexpected{events.error()};
    if (!descriptors) return unexpected{descriptors.error()};
    if (!operations) return unexpected{operations.error()};
    if (!active_registry) return unexpected{active_registry.error()};
    if (!timers) return unexpected{timers.error()};
    if (!record) return unexpected{record.error()};
    if (!stack) return unexpected{stack.error()};
    return plan_parts{*post,   *destroy,         *events,
                      *descriptors, *operations, *active_registry,
                      *timers, *record,          *stack,
                      slots};
  }

  [[nodiscard]] static constexpr expected<resource_layout<10>, resource_errc>
  make_layout(io_reactor_options options) noexcept {
    auto parts = build_plan_parts(options);
    if (!parts) return unexpected{parts.error()};
    resource_layout<10> layout{};
    auto core =
        layout.try_append(1, resource_memory_kind::metadata,
                          sizeof(io_reactor_core), alignof(io_reactor_core));
    if (!core) return unexpected{core.error()};
    auto post =
        layout.try_append(2, resource_memory_kind::virtual_address,
                          parts->post.backing_bytes, parts->post.alignment);
    if (!post) return unexpected{post.error()};
    auto destroy = layout.try_append(3, resource_memory_kind::committed,
                                     parts->destroy.backing_bytes,
                                     parts->destroy.alignment);
    if (!destroy) return unexpected{destroy.error()};
    auto events =
        layout.try_append(4, resource_memory_kind::committed,
                          parts->events.backing_bytes, parts->events.alignment);
    if (!events) return unexpected{events.error()};
    auto descriptors = layout.try_append(5, resource_memory_kind::committed,
                                         parts->descriptors.backing_bytes,
                                         parts->descriptors.alignment);
    if (!descriptors) return unexpected{descriptors.error()};
    auto operations = layout.try_append(6, resource_memory_kind::committed,
                                        parts->operations.backing_bytes,
                                        parts->operations.alignment);
    if (!operations) return unexpected{operations.error()};
    auto active_registry = layout.try_append(
        7, resource_memory_kind::metadata,
        parts->active_registry.backing_bytes,
        parts->active_registry.alignment);
    if (!active_registry) return unexpected{active_registry.error()};
    auto timers = layout.try_append_subplan(8, parts->timers);
    if (!timers) return unexpected{timers.error()};
    auto record = layout.try_append(9, resource_memory_kind::metadata,
                                    parts->thread_record.backing_bytes,
                                    parts->thread_record.alignment);
    if (!record) return unexpected{record.error()};
    auto stack = layout.try_append(10, resource_memory_kind::stack,
                                   parts->thread_stack.backing_bytes,
                                   parts->thread_stack.alignment);
    if (!stack) return unexpected{stack.error()};
    return layout;
  }

  [[nodiscard]] expected<void, executor_prepare_error> try_start() noexcept {
    auto created = detail::try_create_plan_thread(
        thread_stack_, thread_options_, 0, [this] { run(); });
    if (!created) {
      stop();
      return unexpected{created.error()};
    }
    ::new (static_cast<void*>(reactor_thread_)) thread{ogi::move(*created)};
    thread_started_ = true;
    auto named = try_apply_thread_name();
    if (!named) {
      executor_prepare_error error{};
      error.resource = resource_errc::unsupported_resource;
      error.system_error = named.error();
      error.stage = executor_prepare_stage::prepare_platform;
      stop();
      return unexpected{error};
    }
    return {};
  }

 public:
  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(io_reactor_options options = {}) noexcept {
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::reactor, executor_queue_routing::reactor_commands, 1,
        options.threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error().resource};
    if (options.thread_name && options.thread_name[0] != '\0' &&
        !thread::supports_naming())
      return unexpected{resource_errc::unsupported_resource};
    auto parts = build_plan_parts(options);
    if (!parts) return unexpected{parts.error()};
    resource_requirements total{};
    total.backing_bytes = sizeof(io_reactor_core);
    total.metadata_bytes = total.backing_bytes;
    total.object_count = 1;
    total.alignment = alignof(io_reactor_core);
    auto compose = [&total](const resource_requirements& part) constexpr
        -> expected<void, resource_errc> {
      auto next = total.try_compose(part);
      if (!next) return unexpected{next.error()};
      total = *next;
      return {};
    };
    if (auto r = compose(parts->post); !r) return unexpected{r.error()};
    if (auto r = compose(parts->destroy); !r) return unexpected{r.error()};
    if (auto r = compose(parts->events); !r) return unexpected{r.error()};
    if (auto r = compose(parts->descriptors); !r) return unexpected{r.error()};
    if (auto r = compose(parts->operations); !r) return unexpected{r.error()};
    if (auto r = compose(parts->active_registry); !r)
      return unexpected{r.error()};
    if (auto r = compose(parts->timers); !r) return unexpected{r.error()};
    if (auto r = compose(parts->thread_record); !r)
      return unexpected{r.error()};
    if (auto r = compose(parts->thread_stack); !r) return unexpected{r.error()};
    total.internal_kernel_handles = 1;
    total.external_kernel_admissions = options.operation_capacity;
    return total;
  }

  [[nodiscard]] static expected<prepared_storage, executor_prepare_error>
  try_prepare(borrowed_region<storage_tag> region,
              io_reactor_options options = {}) noexcept {
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::reactor, executor_queue_routing::reactor_commands, 1,
        options.threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error()};
    executor_prepare_error error{};
    if (options.thread_name && options.thread_name[0] != '\0' &&
        !thread::supports_naming()) {
      error.resource = resource_errc::unsupported_resource;
      error.system_error = ENOTSUP;
      error.stage = executor_prepare_stage::prepare_platform;
      return unexpected{error};
    }
    auto parts = build_plan_parts(options);
    if (!parts) {
      error.resource = parts.error();
      return unexpected{error};
    }
    auto layout = make_layout(options);
    if (!layout) {
      error.resource = layout.error();
      return unexpected{error};
    }
    auto bound = layout->try_bind(region);
    if (!bound) {
      error.resource = bound.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto post_region =
        borrowed_region<queue_storage_tag<std::coroutine_handle<>, 14>>::
            try_make((*bound)[1].data(), (*bound)[1].size(),
                     (*bound)[1].alignment(), (*bound)[1].provenance());
    auto destroy_region =
        borrowed_region<typename destroy_queue_type::storage_tag>::try_make(
            (*bound)[2].data(), (*bound)[2].size(), (*bound)[2].alignment(),
            (*bound)[2].provenance());
    auto event_region =
        borrowed_region<event_batch_storage_tag<struct kevent>>::try_make(
            (*bound)[3].data(), (*bound)[3].size(), (*bound)[3].alignment(),
            (*bound)[3].provenance());
    auto descriptor_region =
        borrowed_region<io_reactor_descriptor_pool_storage_tag>::try_make(
            (*bound)[4].data(), (*bound)[4].size(), (*bound)[4].alignment(),
            (*bound)[4].provenance());
    auto operation_region =
        borrowed_region<io_reactor_operation_pool_storage_tag>::try_make(
            (*bound)[5].data(), (*bound)[5].size(), (*bound)[5].alignment(),
            (*bound)[5].provenance());
    auto active_registry_region =
        borrowed_region<event_batch_storage_tag<
            detail::active_io_registry_entry>>::try_make(
            (*bound)[6].data(), (*bound)[6].size(), (*bound)[6].alignment(),
            (*bound)[6].provenance());
    auto timer_region = borrowed_region<timer_service_storage_tag>::try_make(
        (*bound)[7].data(), (*bound)[7].size(), (*bound)[7].alignment(),
        (*bound)[7].provenance());
    auto record_region = borrowed_region<thread_record_storage_tag>::try_make(
        (*bound)[8].data(), (*bound)[8].size(), (*bound)[8].alignment(),
        (*bound)[8].provenance());
    auto stack_region = borrowed_region<thread_stack_storage_tag>::try_make(
        (*bound)[9].data(), (*bound)[9].size(), (*bound)[9].alignment(),
        (*bound)[9].provenance());
    if (!post_region || !destroy_region || !event_region ||
        !descriptor_region || !operation_region || !active_registry_region ||
        !timer_region || !record_region || !stack_region) {
      error.resource = resource_errc::invalid_region;
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto post = post_queue_type::try_prepare(*post_region, parts->post_slots);
    auto destroy = destroy_queue_type::try_prepare(*destroy_region);
    auto descriptors = descriptor_pool_type::try_prepare(
        *descriptor_region, {options.descriptor_capacity, descriptor_slot_bytes,
                             reactor_slot_alignment});
    auto operations = operation_pool_type::try_prepare(
        *operation_region, {options.operation_capacity, operation_slot_bytes,
                            reactor_slot_alignment});
    auto active_registry_capacity =
        detail::active_io_registry::slot_capacity(options.operation_capacity);
    if (!active_registry_capacity) {
      error.resource = active_registry_capacity.error();
      return unexpected{error};
    }
    auto active_registry = active_registry_storage_type::try_prepare(
        *active_registry_region, *active_registry_capacity);
    auto timers =
        detail::timer_service::try_prepare(*timer_region, options.timers);
    auto record = thread_record_storage<thread>::try_prepare(*record_region, 1);
    auto stack =
        thread_stack_storage::try_prepare(*stack_region, descriptor->stacks);
    if (!post || !destroy || !descriptors || !operations ||
        !active_registry || !timers || !record || !stack) {
      error.resource = !post          ? post.error()
                       : !destroy     ? destroy.error()
                       : !descriptors ? descriptors.error()
                       : !operations  ? operations.error()
                       : !active_registry ? active_registry.error()
                       : !timers      ? timers.error()
                       : !record      ? record.error()
                                      : stack.error();
      error.stage = !post    ? executor_prepare_stage::prepare_queue
                    : !stack ? executor_prepare_stage::prepare_stacks
                             : executor_prepare_stage::prepare_metadata;
      return unexpected{error};
    }
    // Event lifetimes begin only after every other validation has passed.
    auto events = event_storage_type::try_prepare(*event_region,
                                                  options.event_batch_size);
    if (!events) {
      error.resource = events.error();
      error.stage = executor_prepare_stage::prepare_metadata;
      return unexpected{error};
    }
    return prepared_storage{(*bound)[0].data(),
                            *post,
                            *destroy,
                            *events,
                            *descriptors,
                            *operations,
                            *active_registry,
                            *timers,
                            *record,
                            *stack,
                            *descriptor,
                            options};
  }

  [[nodiscard]] static expected<io_reactor_core*, executor_prepare_error>
  try_construct(
      const prepared_storage& prepared, void* reclaim_base = nullptr,
      size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept {
    executor_prepare_error error{};
    error.resource = resource_errc::unsupported_resource;
    error.stage = executor_prepare_stage::create_kernel_state;
    auto created_kqueue = detail::freebsd_kqueue::create();
    if (!created_kqueue) {
      error.system_error = created_kqueue.error();
      if (reclaim) reclaim(reclaim_base, reclaim_bytes);
      return unexpected{error};
    }
    auto kqueue = ogi::move(*created_kqueue);
    auto wake_add = detail::make_freebsd_kqueue_wake_add_event();
    auto added = kqueue.apply_one(wake_add);
    if (!added) {
      error.system_error = added.error();
      if (reclaim) reclaim(reclaim_base, reclaim_bytes);
      return unexpected{error};
    }
    auto* core = ::new (prepared.core_slot) io_reactor_core{
        prepared, ogi::move(kqueue), reclaim_base, reclaim_bytes, reclaim};
    auto started = core->try_start();
    if (!started) {
      auto start_error = started.error();
      core->release_owner();
      return unexpected{start_error};
    }
    return core;
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return {
        executor_topology::reactor,
        executor_queue_routing::reactor_commands,
        1,
        {1, thread_stack_.bytes_per_stack(), thread_options_.stack_alignment},
        thread_options_.affinity,
        shutdown_};
  }

  static executor_core_vtable const* vtable() noexcept {
    static constexpr executor_core_vtable table{
        [](void* p) noexcept { static_cast<io_reactor_core*>(p)->retain(); },
        [](void* p) noexcept { static_cast<io_reactor_core*>(p)->release(); },
        [](void const* p) noexcept -> void const* { return p; },
        [](void const*) noexcept -> void const* { return nullptr; },
        [](void* p, std::coroutine_handle<> h) noexcept -> bool {
          return static_cast<io_reactor_core*>(p)->try_post(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_reactor_core*>(p)->post(h);
        },
        [](void* p,
           std::coroutine_handle<> h) noexcept -> std::coroutine_handle<> {
          return static_cast<io_reactor_core*>(p)->dispatch(h);
        },
        [](void const* p) noexcept -> bool {
          return static_cast<io_reactor_core const*>(p)
              ->running_in_this_thread();
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_reactor_core*>(p)->enqueue_destroy(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_reactor_core*>(p)->enqueue_destroy_from_final_suspend(
              h);
        },
        [](void* p, size_t n) noexcept -> size_t {
          return static_cast<io_reactor_core*>(p)->drain_destroy(n);
        },
        [](void* p) noexcept { static_cast<io_reactor_core*>(p)->stop(); },
    };
    return &table;
  }

  executor_handle share() noexcept { return executor_handle{*this}; }

  void stop() noexcept {
    // Waitable, idempotent reactor stop.  The elected stop owner closes both
    // external gates before validating the no-live-I/O precondition, so public
    // posts, operation starts, and cancel commands either publish completely
    // before validation or reject without touching reactor queues/wake state.
    // Self-stop is unsupported in this pass: the reactor thread must not try
    // to join itself.
    if (running_in_this_thread()) trap();

    if (!stop_latch_.begin_stop()) return;

    public_submit_gate_.close_and_wait();
    operation_submit_gate_.close_and_wait();
    public_submit_gate_.require_no_active();
    operation_submit_gate_.require_no_active();

    auto live = atomic_load(&live_io_operations_, memory_order::acquire);
    auto external = atomic_load(&live_external_completion_io_operations_,
                                memory_order::acquire);
    if (live != 0 || external != 0)
      trap_stop_with_live_io_operations(live, external);

    timers_.stop();

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
    if (auto* hook =
            atomic_load(&test_stop_pause_hook_, memory_order::acquire)) {
      atomic_fetch_add(&hook->after_live_validation_entered, size_t{1},
                       memory_order::release);
      detail::bounded_spin_until([hook] noexcept {
        return atomic_load(&hook->release_after_live_validation,
                           memory_order::acquire) != 0;
      });
    }
#endif

    atomic_store(&stop_state_, state_stopping, memory_order::release);

    if (thread_started_) {
      wake();
      reactor_thread_->join();
    }

    // Final-suspend destruction is executor-internal and can be produced by
    // already-accepted continuations after public and operation gates have
    // closed.  Close this separate gate only after the reactor thread has
    // exited, then wait for in-flight final-suspend enqueues before the final
    // serialized drain.
    atomic_fetch_or(&destroy_enqueue_active_, destroy_closed_bit,
                    memory_order::acq_rel);
    detail::bounded_spin_until([this] {
      return (atomic_load(&destroy_enqueue_active_, memory_order::acquire) &
              destroy_active_mask) == 0;
    });

    drain_destroy_all_locked();

    atomic_store(&stop_state_, state_destroy_closed, memory_order::release);
    stop_latch_.finish_stop();
  }

  bool try_post(std::coroutine_handle<> h) {
    // Public post permits protect post_queue_ publication and the kqueue wake.
    // Closed-handle calls reject here before touching either.
    auto permit = public_submit_gate_.try_acquire();
    if (!permit) return false;
    if (!try_push_post(h)) return false;
    wake();
    return true;
  }

  void post(std::coroutine_handle<> h) {
    if (!try_post(h)) trap();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) {
    if (running_in_this_thread()) return h;
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept {
    return tls_key_.get() == this;
  }

  size_t post_queue_capacity() const noexcept { return post_queue_capacity_; }
  size_t queue_capacity() const noexcept { return post_queue_capacity_; }
  size_t event_batch_size() const noexcept { return event_batch_size_; }
  bool speculative_io_enabled() const noexcept { return speculative_io_; }
  [[nodiscard]] timer_awaitable sleep_until(
      monotonic_deadline deadline) noexcept {
    return timers_.sleep_until(deadline, executor_ref{*this});
  }
  [[nodiscard]] timer_awaitable sleep_for(timer_duration duration) noexcept {
    return timers_.sleep_for(duration, executor_ref{*this});
  }
  [[nodiscard]] io_reactor_resource_plan resource_plan() const noexcept {
    auto descriptors = descriptor_pool_.capacity();
    auto operations = operation_pool_.capacity();
    return {event_batch_size_,
            descriptors,
            operations,
            operation_slot_bytes,
            operations,
            maximum_io_vectors_per_operation,
            sizeof(::sockaddr_storage),
            0,
            operations,
            operations,
            operations,
            active_fd_filters_.capacity(),
            operations,
            timers_.capacity(),
            timers_.capacity(),
            timers_.expiry_batch_size(),
            0};
  }
  [[nodiscard]] resource_snapshot descriptor_pool_snapshot() const noexcept {
    return descriptor_pool_.snapshot();
  }
  [[nodiscard]] resource_snapshot operation_pool_snapshot() const noexcept {
    return operation_pool_.snapshot();
  }
  [[nodiscard]] resource_snapshot timer_snapshot() const noexcept {
    return timers_.snapshot();
  }
  [[nodiscard]] timer_service_metrics timer_metrics() const noexcept {
    return timers_.metrics();
  }
  [[nodiscard]] static constexpr resource_snapshot
  duplicated_descriptor_snapshot() noexcept {
    return {};
  }
  [[nodiscard]] resource_snapshot backend_registry_snapshot() const noexcept {
    return backend_registry_counters_.snapshot();
  }
  [[nodiscard]] io_reactor_snapshot snapshot() const noexcept {
    return {
        post_queue_.snapshot(),
        destroy_q_.snapshot(),
        descriptor_pool_.snapshot(),
        operation_pool_.snapshot(),
        timers_.snapshot(),
        duplicated_descriptor_snapshot(),
        backend_registry_counters_.snapshot(),
        timers_.metrics(),
        runtime_metrics_.snapshot(),
        runtime_metrics_.enabled(),
    };
  }
  size_t debug_max_pending_operations() const noexcept {
    return debug_max_pending_operations_;
  }
};

inline void io_reactor_core::enqueue_destroy(
    std::coroutine_handle<> h) noexcept {
  if (!h) return;
  auto permit = public_submit_gate_.try_acquire();
  if (!permit) trap();

  auto const on_reactor = running_in_this_thread();
  destroy_q_.enqueue_destroy(h);
  // Hold the public permit through the optional kqueue wake so stop cannot
  // close gates, send the final wake, and join while a public destroy enqueue
  // is still publishing reactor-visible state.
  if (!on_reactor) wake();
}

inline void io_reactor_core::enqueue_destroy_from_final_suspend(
    std::coroutine_handle<> h) noexcept {
  if (!h) return;

  auto const destroy_state =
      atomic_fetch_add(&destroy_enqueue_active_, destroy_active_increment,
                       memory_order::acq_rel);
  if (destroy_state & destroy_closed_bit) {
    atomic_fetch_sub(&destroy_enqueue_active_, destroy_active_increment,
                     memory_order::release);
    trap();
  }

  auto const on_reactor = running_in_this_thread();
  auto const state = atomic_load(&stop_state_, memory_order::acquire);
  // Final-suspend cleanup is a no-block path.  Use the bounded/trapping
  // destroy enqueue wrapper; wait_enqueue_destroy() would hide unbounded
  // producer backpressure in the reactor's reclamation path.
  destroy_q_.enqueue_destroy(h);

  // Internal final-suspend enqueues use destroy_enqueue_active_, not the public
  // submit gate, so already-accepted operations can dispose frames during the
  // documented drain window.  The active count is held through this optional
  // wake touch so core teardown cannot unmap kqueue/destroy state first.
  if (!on_reactor && state == state_accepting) wake();

  atomic_fetch_sub(&destroy_enqueue_active_, destroy_active_increment,
                   memory_order::release);
}

inline size_t io_reactor_core::drain_destroy(size_t n) noexcept {
  return drain_destroy_locked(n);
}

// Public reactor wrapper. The wrapper owns one strong reference to the planned
// core; share()/reactor_executor() and lifetime-aware executor_ref copies
// retain that same core and may outlive the wrapper. Destruction stops the core
// and releases only the owner reference, so handle calls and descriptor state
// that already retained the core reject through closed gates instead of
// touching wrapper storage. An owning adapter reclaims its root only after the
// final retained reference releases.
class io_reactor {
  using core_type = io_reactor_core;

  core_type* core_;

  friend struct executor_core_traits<io_reactor>;
  friend struct detail::io_reactor_test_access;
  friend struct detail::descriptor_state;

  struct adopt_core_t {};

  explicit io_reactor(adopt_core_t, core_type* core) noexcept : core_{core} {
    if (!core_) trap();
  }

  static core_type* make_owned_core(io_reactor_options options) noexcept {
    auto required = core_type::requirements(options);
    if (!required) trap();
    size_t mapped_bytes{};
    if (!resource_detail::checked_add(required->backing_bytes,
                                      required->alignment - 1, mapped_bytes))
      trap();
    auto* mapped = mmap<capi::trap_policy>(
        nullptr, mapped_bytes, {prot::read, prot::write},
        {map_flag::private_, map_flag::anon}, -1, 0);
    size_t aligned{};
    if (!resource_detail::checked_align_up(reinterpret_cast<size_t>(mapped),
                                           required->alignment, aligned))
      trap();
    auto region = borrowed_region<typename core_type::storage_tag>::try_make(
        reinterpret_cast<void*>(aligned), required->backing_bytes,
        required->alignment);
    if (!region) {
      munmap<capi::ignore_policy>(mapped, mapped_bytes);
      trap();
    }
    auto prepared = core_type::try_prepare(*region, options);
    if (!prepared) {
      munmap<capi::ignore_policy>(mapped, mapped_bytes);
      trap();
    }
    auto core =
        core_type::try_construct(*prepared, mapped, mapped_bytes,
                                 &detail::reclaim_mapped_executor_backing);
    if (!core) trap();
    return *core;
  }

 public:
  using storage_tag = typename core_type::storage_tag;
  static constexpr size_t default_post_queue_capacity =
      core_type::default_post_queue_capacity;
  static constexpr size_t legacy_post_queue_capacity =
      core_type::legacy_post_queue_capacity;
  static constexpr size_t default_queue_capacity =
      core_type::default_queue_capacity;
  static constexpr size_t legacy_queue_capacity =
      core_type::legacy_queue_capacity;

  static size_t minimum_post_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return core_type::minimum_post_queue_capacity(required_slots);
  }

  static size_t minimum_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return core_type::minimum_queue_capacity(required_slots);
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(io_reactor_options options = {}) noexcept {
    return core_type::requirements(options);
  }

  explicit io_reactor(io_reactor_options options = {})
      : core_{make_owned_core(options)} {}

  [[nodiscard]] static expected<io_reactor, executor_prepare_error> try_prepare(
      borrowed_region<storage_tag> region,
      io_reactor_options options = {}) noexcept {
    auto prepared = core_type::try_prepare(region, options);
    if (!prepared) return unexpected{prepared.error()};
    auto core = core_type::try_construct(*prepared);
    if (!core) return unexpected{core.error()};
    return io_reactor{adopt_core_t{}, *core};
  }

  ~io_reactor() noexcept {
    if (!core_) return;
    core_->stop();
    core_->release_owner();
    core_ = nullptr;
  }

  io_reactor(io_reactor const&) = delete;
  io_reactor& operator=(io_reactor const&) = delete;

  io_reactor(io_reactor&& other) noexcept : core_{other.core_} {
    other.core_ = nullptr;
  }

  io_reactor& operator=(io_reactor&& other) noexcept {
    if (this != &other) {
      if (core_) {
        core_->stop();
        core_->release_owner();
      }
      core_ = other.core_;
      other.core_ = nullptr;
    }
    return *this;
  }

  executor_handle share() noexcept { return executor_handle{*this}; }
  executor_handle reactor_executor() noexcept { return share(); }

  void stop() noexcept { core_->stop(); }

  bool try_post(std::coroutine_handle<> h) { return core_->try_post(h); }
  [[nodiscard]] resource_snapshot duplicated_descriptor_snapshot()
      const noexcept {
    return core_->duplicated_descriptor_snapshot();
  }
  [[nodiscard]] resource_snapshot backend_registry_snapshot() const noexcept {
    return core_->backend_registry_snapshot();
  }
  void post(std::coroutine_handle<> h) { core_->post(h); }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) {
    return core_->dispatch(h);
  }

  bool running_in_this_thread() const noexcept {
    return core_->running_in_this_thread();
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy(h);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy_from_final_suspend(h);
  }

  size_t drain_destroy(size_t n) noexcept { return core_->drain_destroy(n); }

  size_t post_queue_capacity() const noexcept {
    return core_->post_queue_capacity();
  }
  size_t queue_capacity() const noexcept { return core_->queue_capacity(); }
  size_t event_batch_size() const noexcept { return core_->event_batch_size(); }
  bool speculative_io_enabled() const noexcept {
    return core_->speculative_io_enabled();
  }
  [[nodiscard]] timer_awaitable sleep_until(
      monotonic_deadline deadline) noexcept {
    return core_->sleep_until(deadline);
  }
  [[nodiscard]] timer_awaitable sleep_for(timer_duration duration) noexcept {
    return core_->sleep_for(duration);
  }
  [[nodiscard]] io_reactor_resource_plan resource_plan() const noexcept {
    return core_->resource_plan();
  }
  [[nodiscard]] resource_snapshot descriptor_pool_snapshot() const noexcept {
    return core_->descriptor_pool_snapshot();
  }
  [[nodiscard]] resource_snapshot operation_pool_snapshot() const noexcept {
    return core_->operation_pool_snapshot();
  }
  [[nodiscard]] resource_snapshot timer_snapshot() const noexcept {
    return core_->timer_snapshot();
  }
  [[nodiscard]] timer_service_metrics timer_metrics() const noexcept {
    return core_->timer_metrics();
  }
  [[nodiscard]] io_reactor_snapshot snapshot() const noexcept {
    return core_->snapshot();
  }
  size_t debug_max_pending_operations() const noexcept {
    return core_->debug_max_pending_operations();
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return core_->plan_descriptor();
  }

  [[nodiscard]] bool uses_owned_backing() const noexcept {
    return core_->has_owned_backing();
  }
};

using owned_io_reactor = io_reactor;

namespace detail {

struct io_reactor_test_access {
  static io_reactor_core& core(io_reactor& reactor) noexcept {
    auto* c = executor_core_traits<io_reactor>::core(reactor);
    if (!c) trap();
    return *c;
  }

  static io_operation_base* try_create_operation(
      io_reactor& reactor,
      io_operation_kind kind = io_operation_kind::synthetic, int fd = -1,
      int16_t filter = 0,
      io_operation_slot_key slot = io_operation_slot_key::none) noexcept {
    auto result = core(reactor).try_create_operation(kind, fd, filter, slot);
    return result ? *result : nullptr;
  }

  template <class Operation, class... Args>
  static Operation* try_create_operation_as(io_reactor& reactor,
                                            Args&&... args) noexcept {
    auto result = core(reactor).template try_create_operation_as<Operation>(
        static_cast<Args&&>(args)...);
    return result ? *result : nullptr;
  }

  static void publish_start(io_reactor& reactor,
                            io_operation_base* op) noexcept {
    core(reactor).publish_start_command(op);
  }

  static void publish_cancel(io_reactor& reactor,
                             io_operation_base* op) noexcept {
    core(reactor).publish_cancel_command(op);
  }

  static bool command_queues_empty(io_reactor& reactor) noexcept {
    return core(reactor).command_queues_empty();
  }

  static bool public_submit_gate_closed(io_reactor& reactor) noexcept {
    return core(reactor).public_submit_gate_.closed();
  }

  static uint32_t public_submit_gate_active_count(
      io_reactor& reactor) noexcept {
    return core(reactor).public_submit_gate_.active_count();
  }

  static bool operation_submit_gate_closed(io_reactor& reactor) noexcept {
    return core(reactor).operation_submit_gate_.closed();
  }

  static uint32_t operation_submit_gate_active_count(
      io_reactor& reactor) noexcept {
    return core(reactor).operation_submit_gate_.active_count();
  }

  static size_t readiness_delete_enoent_count(io_reactor& reactor) noexcept {
    return atomic_load(&core(reactor).readiness_delete_enoent_count_,
                       memory_order::acquire);
  }

  static size_t live_io_operations(io_reactor& reactor) noexcept {
    return atomic_load(&core(reactor).live_io_operations_,
                       memory_order::acquire);
  }

  static size_t live_external_completion_io_operations(
      io_reactor& reactor) noexcept {
    return atomic_load(&core(reactor).live_external_completion_io_operations_,
                       memory_order::acquire);
  }

  static bool reserve_active_fd_filter(io_reactor& reactor,
                                       io_operation_base* op) noexcept {
    return core(reactor).try_reserve_active_fd_filter(op);
  }

  static void release_active_fd_filter(io_reactor& reactor,
                                       io_operation_base* op) noexcept {
    core(reactor).release_active_fd_filter(op);
  }

  static bool active_fd_filter_registered(io_reactor& reactor, int fd,
                                          int16_t filter) noexcept {
    return core(reactor).active_fd_filter_registered(fd, filter);
  }

  static size_t post_drain_budget() noexcept {
    return io_reactor_core::post_drain_budget;
  }

  static size_t active_fd_filter_count(io_reactor& reactor) noexcept {
    return core(reactor).active_fd_filter_count();
  }

  static void register_readiness_direct(io_reactor& reactor,
                                        io_operation_base* op) noexcept {
    io_operation_completion_list out;
    core(reactor).register_readiness_operation(op, out);
    if (!out.empty()) trap();
  }

  static bool discard_one_event_for(io_reactor& reactor,
                                    io_operation_base* target) noexcept {
    if (!target) trap();
    auto& c = core(reactor);

    for (;;) {
      struct ::timespec timeout{1, 0};
      auto waited = c.kqueue_.wait(c.events_, c.event_batch_size_, &timeout);
      if (!waited) trap();
      if (waited->interrupted()) continue;
      if (waited->count == 0) return false;

      for (int i = 0; i < waited->count; ++i) {
        auto const& ev = c.events_[i];
        if (ev.filter == target->filter &&
            ev.ident == static_cast<decltype(ev.ident)>(target->fd) &&
            ev.udata == target)
          return true;
      }
    }
  }

  static void delete_registered_direct(io_reactor& reactor,
                                       io_operation_base* op) noexcept {
    io_operation_completion_list out;
    core(reactor).delete_registered_operation(op, out);
    if (!out.empty()) trap();
  }

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
  static void set_event_pause_hook(io_reactor& reactor,
                                   io_reactor_event_pause_hook* hook) noexcept {
    atomic_store(&core(reactor).test_event_pause_hook_, hook,
                 memory_order::release);
  }

  static void set_stop_pause_hook(io_reactor& reactor,
                                  io_reactor_stop_pause_hook* hook) noexcept {
    atomic_store(&core(reactor).test_stop_pause_hook_, hook,
                 memory_order::release);
  }
#endif
};

}  // namespace detail

inline io_reactor_core* executor_core_traits<io_reactor_core>::core(
    io_reactor_core& ex) noexcept {
  return &ex;
}

inline executor_core_vtable const*
executor_core_traits<io_reactor_core>::vtable() noexcept {
  return io_reactor_core::vtable();
}

inline io_reactor_core* executor_core_traits<io_reactor>::core(
    io_reactor& ex) noexcept {
  return ex.core_;
}

inline executor_core_vtable const*
executor_core_traits<io_reactor>::vtable() noexcept {
  return io_reactor_core::vtable();
}

static_assert(Executor<io_reactor_core>);
static_assert(Executor<io_reactor>);
static_assert(SharedExecutorCore<io_reactor_core>);
static_assert(SharedExecutorCore<io_reactor>);

}  // namespace ogi

#elif OGI_PLATFORM_LINUX && OGI_HAVE_LINUX_EPOLL_EVENTFD

#include <coroutine>

#include <ogi/type_traits.hpp>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/active_io_registry.hpp>
#include <ogi/coro/detail/destroy_queue.hpp>
#include <ogi/coro/detail/executor_lifetime.hpp>
#include <ogi/coro/detail/executor_queue_capacity.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/detail/reactor_slot_pool.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_handle.hpp>
#include <ogi/coro/executor_plan.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/socket.hpp>
#include <ogi/coro/timer.hpp>
#include <ogi/coro/stop_token.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/mman.hpp>
#include <ogi/pthread/key.hpp>
#include <ogi/pthread/mutex.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/queue.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/utility.hpp>

namespace ogi {

class async_file_descriptor;
class io_reactor_core;
class io_reactor;

template <>
struct executor_core_traits<io_reactor_core> {
  static constexpr bool enabled = true;
  using core_type = io_reactor_core;
  static core_type* core(core_type& ex) noexcept;
  static executor_core_vtable const* vtable() noexcept;
};

template <>
struct executor_core_traits<io_reactor> {
  static constexpr bool enabled = true;
  using core_type = io_reactor_core;
  static core_type* core(io_reactor& ex) noexcept;
  static executor_core_vtable const* vtable() noexcept;
};

// speculative_io is opt-in: scalar, vectored, and accept operations attempt
// one nonblocking syscall before installing epoll readiness. The default keeps
// the conservative readiness-first transaction.
struct io_reactor_options {
  size_t post_queue_capacity = detail::default_executor_queue_capacity;
  size_t event_batch_size = 64;
  size_t descriptor_capacity = 256;
  size_t operation_capacity = 1024;
  size_t debug_max_pending_operations = 0;
  bool speculative_io = false;
  timer_service_options timers{};
  char const* thread_name = nullptr;
  executor_thread_options threads{};
  executor_shutdown_options shutdown{};
  executor_queue_routing routing = executor_queue_routing::reactor_commands;
  bool collect_metrics = false;
};

struct io_reactor_storage_tag {};
struct io_reactor_descriptor_pool_storage_tag {};
struct io_reactor_operation_pool_storage_tag {};
struct io_reactor_active_registry_storage_tag {};

struct io_reactor_resource_plan {
  size_t event_records{};
  size_t descriptor_states{};
  size_t operation_records{};
  size_t operation_record_bytes{};
  size_t socket_operation_records{};
  size_t scatter_gather_vectors_per_operation{};
  size_t socket_address_bytes_per_operation{};
  size_t duplicated_descriptors{};
  size_t start_commands{};
  size_t cancellation_commands{};
  size_t backend_registry_entries{};
  size_t active_registry_slots{};
  size_t completion_records{};
  size_t timer_slots{};
  size_t timer_heap_entries{};
  size_t timer_expiry_batch_records{};
  size_t timer_wake_handles{};

  constexpr bool operator==(const io_reactor_resource_plan&) const noexcept =
      default;
};

struct io_reactor_snapshot {
  resource_snapshot post_queue{};
  resource_snapshot destroy_queue{};
  resource_snapshot descriptors{};
  resource_snapshot operations{};
  resource_snapshot timers{};
  resource_snapshot duplicated_descriptors{};
  resource_snapshot backend_registry{};
  timer_service_metrics timer_activity{};
  io_reactor_metrics metrics{};
  bool metrics_enabled{};

  constexpr bool operator==(const io_reactor_snapshot&) const noexcept =
      default;
};

namespace detail {

struct descriptor_state;
struct io_reactor_test_access;
struct linux_io_operation;

struct linux_io_operation_stop_callback {
  linux_io_operation* op = nullptr;
  void operator()() const noexcept;
};

enum class linux_io_operation_kind : uint8_t {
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

enum class linux_io_operation_slot_key : uint8_t {
  none = 0,
  read,
  write,
};

struct linux_io_operation {
  using stop_request_fn_type = void (*)(linux_io_operation*) noexcept;
  using destroy_fn_type = void (*)(linux_io_operation*) noexcept;
  using stop_callback_type =
      ogi::stop_callback<linux_io_operation_stop_callback>;

  linux_io_operation_kind kind = linux_io_operation_kind::none;
  linux_io_operation_slot_key slot_key = linux_io_operation_slot_key::none;
  descriptor_state* descriptor = nullptr;
  linux_io_operation* next_cancel = nullptr;
  linux_io_operation* next_retired_registration = nullptr;
  linux_io_operation* next_internal_ready = nullptr;
  int fd = -1;
  int poll_fd = -1;
  uint32_t epoll_events = 0;
  void const* buffer_data = nullptr;
  size_t buffer_count = 0;
  native_io_operation_payload native_payload{};
  size_t vector_count = 0;
  ::socklen_t socket_address_length = 0;
  int accepted_native_fd = -1;
  io_reactor_core* accepted_descriptor_owner = nullptr;
  reactor_slot_lease accepted_descriptor_lease{};
  int result_errno = 0;
  resource_errc result_resource = resource_errc::none;
  size_t byte_count = 0;
  std::coroutine_handle<> continuation{};
  executor_ref completion_executor{};
  void (*completion_cleanup)(linux_io_operation*) noexcept = nullptr;
  stop_request_fn_type stop_request = nullptr;
  stop_token cancellation_token{};
  alignas(stop_callback_type) unsigned char stop_callback_storage[sizeof(
      stop_callback_type)]{};
  uint8_t registered = 0;
  uint8_t owns_active_slot = 0;
  uint8_t active_direction = 0;
  uint8_t external_completion_target = 0;
  uint8_t queued_cancel = 0;
  uint8_t stop_callback_engaged = 0;
  uint8_t owns_duplicate_admission = 0;
  uint8_t owns_registry_admission = 0;
  uint8_t completion_deferred_until_retire = 0;
  // 0 = await_suspend setup in progress, descriptor cancels are deferred;
  // 1 = a descriptor/stop-token cancel was requested during setup;
  // 2 = start/immediate path has been published and future cancels queue.
  uint8_t descriptor_cancellation_state = 0;
  uint8_t race = static_cast<uint8_t>(race_state::idle);
  uint32_t ref_count = 1;
  io_reactor_core* allocation_owner = nullptr;
  reactor_slot_lease allocation_lease{};
  destroy_fn_type destroy = nullptr;

  ~linux_io_operation() noexcept {
    uninstall_stop_callback();
    if (atomic_load(&ref_count, memory_order::relaxed) != 0) trap();
    if (owns_active_slot != 0 || active_direction != 0 ||
        owns_duplicate_admission != 0 ||
        owns_registry_admission != 0 ||
        completion_deferred_until_retire != 0 ||
        next_retired_registration != nullptr || next_internal_ready != nullptr)
      trap();
    if (accepted_native_fd >= 0 || accepted_descriptor_owner != nullptr ||
        accepted_descriptor_lease)
      trap();
  }

  void add_ref() noexcept {
    auto old = atomic_load(&ref_count, memory_order::acquire);
    for (;;) {
      if (old == 0 || old == ~uint32_t{0}) trap();
      auto desired = old + 1;
      if (atomic_compare_exchange_weak(&ref_count, &old, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire))
        return;
    }
  }

  void release_ref() noexcept {
    auto old = atomic_load(&ref_count, memory_order::acquire);
    for (;;) {
      if (old == 0) trap();
      auto desired = old - 1;
      if (atomic_compare_exchange_weak(&ref_count, &old, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire)) {
        if (desired == 0) {
          if (!destroy) trap();
          destroy(this);
        }
        return;
      }
    }
  }

  race_state race_value() const noexcept {
    return static_cast<race_state>(atomic_load(&race, memory_order::acquire));
  }

  bool claim_finish(race_state desired, int ec, size_t bytes) noexcept {
    if (race_claim(&race, desired)) {
      if (!continuation) trap();
      result_errno = ec;
      byte_count = bytes;
      return true;
    }

    auto observed = atomic_load(&race, memory_order::acquire);
    if (desired == race_state::completed &&
        observed == static_cast<uint8_t>(race_state::completed))
      trap();
    return false;
  }

  bool claim_completed(int ec = 0, size_t bytes = 0) noexcept {
    return claim_finish(race_state::completed, ec, bytes);
  }

  bool claim_cancelled(int ec = ECANCELED) noexcept {
    return claim_finish(race_state::cancelled, ec, 0);
  }

  bool defer_descriptor_cancellation_unless_ready() noexcept {
    auto observed =
        atomic_load(&descriptor_cancellation_state, memory_order::acquire);
    for (;;) {
      if (observed == uint8_t{2}) return false;
      if (observed == uint8_t{1}) return true;

      uint8_t desired = 1;
      if (atomic_compare_exchange_weak(
              &descriptor_cancellation_state, &observed, desired,
              memory_order::acq_rel, memory_order::acquire))
        return true;
    }
  }

  bool arm_descriptor_cancellation_and_take_request() noexcept {
    auto old = atomic_exchange(&descriptor_cancellation_state, uint8_t{2},
                               memory_order::acq_rel);
    return old == uint8_t{1};
  }

  void clear_descriptor_cancellation_state() noexcept {
    atomic_store(&descriptor_cancellation_state, uint8_t{0},
                 memory_order::release);
  }

  stop_callback_type* stop_callback_ptr() noexcept {
    return reinterpret_cast<stop_callback_type*>(stop_callback_storage);
  }

  void install_stop_callback(stop_token token,
                             stop_request_fn_type request) noexcept {
    if (!token.stop_possible()) return;
    if (!request || stop_callback_engaged != 0) trap();
    cancellation_token = token;
    stop_request = request;
    ::new (static_cast<void*>(stop_callback_storage))
        stop_callback_type{token, linux_io_operation_stop_callback{this}};
    stop_callback_engaged = 1;
  }

  void uninstall_stop_callback() noexcept {
    if (stop_callback_engaged == 0) return;
    stop_callback_ptr()->~stop_callback_type();
    stop_callback_engaged = 0;
    stop_request = nullptr;
  }

  void request_stop_cancellation() noexcept {
    auto* request = stop_request;
    if (request) request(this);
  }
};

inline void linux_io_operation_stop_callback::operator()() const noexcept {
  if (!op) trap();
  op->request_stop_cancellation();
}

inline int linux_errno_or_ebadf() noexcept {
  return errno != 0 ? errno : EBADF;
}

inline bool linux_eventfd_proc_target(
    int fd, reactor_metric_counters* runtime_metrics = nullptr) noexcept {
  char path[64];
  int n = ::snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof(path)) return false;

  char target[128];
  errno = 0;
  if (runtime_metrics)
    runtime_metrics->note(reactor_test_call::validation_syscall);
  note_reactor_test_call(reactor_test_call::validation_syscall);
  auto len = ::readlink(path, target, sizeof(target) - 1);
  if (len < 0) return false;
  target[len] = '\0';

  char const prefix[] = "anon_inode:[eventfd";
  for (size_t i = 0; i < sizeof(prefix) - 1; ++i) {
    if (target[i] != prefix[i]) return false;
  }
  return true;
}

inline bool linux_supported_descriptor_mode(
    int fd, mode_t mode,
    reactor_metric_counters* runtime_metrics = nullptr) noexcept {
  return S_ISFIFO(mode) || S_ISSOCK(mode) ||
         linux_eventfd_proc_target(fd, runtime_metrics);
}

inline int linux_descriptor_validation_error(
    int fd, reactor_metric_counters* runtime_metrics = nullptr) noexcept {
  if (fd < 0) return EBADF;

  struct stat st{};
  errno = 0;
  if (runtime_metrics)
    runtime_metrics->note(reactor_test_call::validation_syscall);
  note_reactor_test_call(reactor_test_call::validation_syscall);
  if (::fstat(fd, &st) != 0) return linux_errno_or_ebadf();

  errno = 0;
  if (runtime_metrics)
    runtime_metrics->note(reactor_test_call::validation_syscall);
  note_reactor_test_call(reactor_test_call::validation_syscall);
  int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) return linux_errno_or_ebadf();
  if ((flags & O_NONBLOCK) == 0) return EINVAL;
  if (!linux_supported_descriptor_mode(fd, st.st_mode, runtime_metrics))
    return EOPNOTSUPP;
  return 0;
}

}  // namespace detail

// Single-thread Linux epoll reactor executor for nonblocking descriptor
// readiness, cancellation, and stale-event-safe fd reuse.
class io_reactor_core : public detail::executor_core_base {
  using post_queue_type = queue<std::coroutine_handle<>, 14>;
  using destroy_queue_type = detail::shared_destroy_queue<>;
  using event_storage_type = event_batch_storage<struct epoll_event>;
  using descriptor_pool_type =
      detail::reactor_slot_pool<io_reactor_descriptor_pool_storage_tag>;
  using operation_pool_type =
      detail::reactor_slot_pool<io_reactor_operation_pool_storage_tag>;
  using active_registry_storage_type =
      event_batch_storage<detail::active_io_registry_entry>;

  friend class async_file_descriptor;
  friend class io_reactor;
  friend struct detail::descriptor_state;
  friend struct detail::io_reactor_test_access;
  friend class detail::executor_core_base;

  static constexpr uint32_t state_accepting = 0;
  static constexpr uint32_t state_stopping = 1;
  static constexpr uint32_t state_destroy_closed = 2;
  static constexpr size_t post_drain_budget = 64;
  static constexpr uint32_t destroy_closed_bit = uint32_t{1};
  static constexpr uint32_t destroy_active_increment = uint32_t{2};
  static constexpr uint32_t destroy_active_mask = ~destroy_closed_bit;

 public:
  using storage_tag = io_reactor_storage_tag;

  struct prepared_storage {
    byte* core_slot{};
    typename post_queue_type::prepared_storage post_queue{};
    typename destroy_queue_type::prepared_storage destroy_queue{};
    event_storage_type events{};
    typename descriptor_pool_type::prepared_storage descriptor_pool{};
    typename operation_pool_type::prepared_storage operation_pool{};
    active_registry_storage_type active_registry{};
    detail::timer_service::prepared_storage timers{};
    thread_record_storage<thread> thread_record{};
    thread_stack_storage thread_stack{};
    executor_plan_descriptor descriptor{};
    io_reactor_options options{};
  };

 private:
  size_t post_queue_capacity_;
  size_t event_batch_size_;
  size_t debug_max_pending_operations_;
  bool speculative_io_;
  char const* thread_name_;
  int epoll_fd_;
  int wake_fd_;
  struct epoll_event* events_;
  post_queue_type post_queue_;
  detail::linux_io_operation* internal_ready_head_;
  detail::linux_io_operation* internal_ready_tail_;
  descriptor_pool_type descriptor_pool_;
  operation_pool_type operation_pool_;
  detail::timer_service timers_;
  resource_counters duplicated_descriptor_counters_;
  resource_counters backend_registry_counters_;
  detail::reactor_metric_counters runtime_metrics_;
  destroy_queue_type destroy_q_;
  detail::destroy_drain_lock destroy_drain_lock_;
  detail::submit_gate public_submit_gate_;
  detail::submit_gate operation_submit_gate_;
  detail::stop_latch stop_latch_;
  mutex cancel_queue_lock_;
  detail::linux_io_operation* cancel_head_;
  detail::linux_io_operation* cancel_tail_;
  mutex retired_registration_lock_;
  detail::linux_io_operation* retired_registration_head_;
  detail::linux_io_operation* retired_registration_tail_;
  size_t live_io_operations_;
  size_t live_external_completion_io_operations_;
  uint32_t stop_state_;
  uint32_t destroy_enqueue_active_;
  uint8_t wake_pending_;
  detail::active_io_registry active_operations_;
  thread* reactor_thread_;
  thread_stack_storage thread_stack_;
  executor_thread_options thread_options_;
  executor_shutdown_bounds shutdown_;
  bool thread_started_;

  static inline process_thread_key<io_reactor_core> tls_key_{};

 public:
  static constexpr size_t default_post_queue_capacity =
      detail::default_executor_queue_capacity;
  static constexpr size_t legacy_post_queue_capacity =
      detail::legacy_executor_queue_capacity;
  static constexpr size_t default_queue_capacity = default_post_queue_capacity;
  static constexpr size_t legacy_queue_capacity = legacy_post_queue_capacity;
  static constexpr size_t descriptor_slot_bytes = 512;
  static constexpr size_t operation_slot_bytes = 768;
  static constexpr size_t reactor_slot_alignment = 64;

  static_assert(sizeof(detail::linux_io_operation) <= operation_slot_bytes);
  static_assert(alignof(detail::linux_io_operation) <= reactor_slot_alignment);

  static size_t minimum_post_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return detail::minimum_executor_queue_capacity<post_queue_type>(
        required_slots);
  }

  static size_t minimum_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return minimum_post_queue_capacity(required_slots);
  }

 private:
  static size_t checked_post_queue_capacity(size_t capacity) noexcept {
    return detail::validate_executor_queue_capacity<post_queue_type>(capacity);
  }

  static size_t checked_event_batch_size(size_t size) noexcept {
    if (size == 0 || size > static_cast<size_t>(INT_MAX)) trap();
    return size;
  }

  static char const* checked_thread_name(char const* name) noexcept {
    if (!name || name[0] == '\0') return nullptr;
    return name;
  }

  static int errno_or_eio() noexcept { return errno != 0 ? errno : EIO; }

  static int make_epoll_or_trap() noexcept {
    errno = 0;
    int fd = ::epoll_create1(EPOLL_CLOEXEC);
    if (fd < 0) trap();
    return fd;
  }

  static int make_eventfd_or_trap() noexcept {
    errno = 0;
    int fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) trap();
    return fd;
  }

  static void block_sigpipe_on_current_thread() noexcept {
    sigset_t set;
    if (::sigemptyset(&set) != 0) trap();
    if (::sigaddset(&set, SIGPIPE) != 0) trap();
    thread::signal_mask<capi::trap_policy>(sigmask_op::block, &set, nullptr);
  }

  void add_wake_fd_or_trap() noexcept {
    struct epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.ptr = nullptr;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &ev) != 0) trap();
  }

  [[nodiscard]] expected<void, int> try_apply_thread_name() noexcept {
    if (!thread_name_) return {};
    auto named = reactor_thread_->set_name<capi::expected_policy>(thread_name_);
    if (!named) return unexpected{named.error()};
    thread_name_ = nullptr;
    return {};
  }

  bool try_push_post(std::coroutine_handle<> h) noexcept {
    return post_queue_.try_push_reserved(0, h);
  }

  void note_reactor_call(detail::reactor_test_call call,
                         size_t count = 1) noexcept {
    runtime_metrics_.note(call, count);
    detail::note_reactor_test_call(call, count);
  }

  void wake() noexcept {
    note_reactor_call(detail::reactor_test_call::wake_request);
    if (atomic_exchange(&wake_pending_, uint8_t{1}, memory_order::acq_rel) !=
        0)
      return;
    uint64_t value = 1;
    for (;;) {
      errno = 0;
      note_reactor_call(
          detail::reactor_test_call::wake_syscall);
      auto n = ::write(wake_fd_, &value, sizeof(value));
      if (n == static_cast<ssize_t>(sizeof(value))) return;
      int ec = errno_or_eio();
      if (ec == EINTR) continue;
      if (ec == EAGAIN) return;
      trap();
    }
  }

  void drain_wake_fd() noexcept {
    uint64_t value = 0;
    for (;;) {
      errno = 0;
      note_reactor_call(
          detail::reactor_test_call::wake_drain_syscall);
      auto n = ::read(wake_fd_, &value, sizeof(value));
      if (n == static_cast<ssize_t>(sizeof(value))) continue;
      int ec = errno_or_eio();
      if (ec == EINTR) continue;
      if (ec == EAGAIN) {
        atomic_store(&wake_pending_, uint8_t{0}, memory_order::release);
        return;
      }
      trap();
    }
  }

  void release_duplicate_admission(detail::linux_io_operation* op) noexcept {
    if (!op || op->owns_duplicate_admission == 0) trap();
    op->owns_duplicate_admission = 0;
    duplicated_descriptor_counters_.release();
  }

  void release_registry_admission(detail::linux_io_operation* op) noexcept {
    if (!op || op->owns_registry_admission == 0) trap();
    op->owns_registry_admission = 0;
    backend_registry_counters_.release();
  }

  bool close_poll_fd(detail::linux_io_operation* op,
                     bool defer_completion = false) noexcept {
    if (!op || op->poll_fd < 0) return false;
    int fd = exchange(op->poll_fd, -1);
    bool release_registered_ref = false;
    if (atomic_load(&op->registered, memory_order::acquire) != 0) {
      note_reactor_call(
          detail::reactor_test_call::registry_change_syscall);
      note_reactor_call(
          detail::reactor_test_call::registry_delete_record);
      (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
      atomic_store(&op->registered, uint8_t{0}, memory_order::release);
      release_registry_admission(op);
      release_registered_ref = true;
    }
    note_reactor_call(
        detail::reactor_test_call::duplicate_close_syscall);
    (void)::close(fd);
    release_duplicate_admission(op);
    if (release_registered_ref) {
      op->completion_deferred_until_retire =
          defer_completion ? uint8_t{1} : uint8_t{0};
      push_retired_registration_adopt_ref(op);
    }
    return release_registered_ref;
  }

  size_t drain_destroy_with_lock(
      size_t n, detail::destroy_drain_lock::guard const& guard) noexcept {
    destroy_drain_lock_.require_held(guard);
    return destroy_q_.drain_destroy(n);
  }

  size_t drain_destroy_locked(size_t n) noexcept {
    auto guard = destroy_drain_lock_.lock();
    return drain_destroy_with_lock(n, guard);
  }

  void drain_destroy_all_locked() noexcept {
    auto guard = destroy_drain_lock_.lock();
    while (drain_destroy_with_lock(shutdown_.destroy_batch, guard) != 0) {
      detail::cpu_relax();
    }
  }

  size_t drain_posted(size_t budget = post_drain_budget) noexcept {
    if (budget > post_drain_budget) budget = post_drain_budget;
    std::coroutine_handle<> handles[post_drain_budget];
    auto const drained = post_queue_.try_pop_batch(handles, budget);
    for (size_t i = 0; i < drained; ++i) {
      if (handles[i]) handles[i].resume();
      drain_destroy_locked(shutdown_.destroy_batch);
    }
    return drained;
  }

  void enqueue_internal_ready(detail::linux_io_operation* op) noexcept {
    if (!op || op->next_internal_ready || op == internal_ready_tail_) trap();
    op->add_ref();
    if (internal_ready_tail_)
      internal_ready_tail_->next_internal_ready = op;
    else
      internal_ready_head_ = op;
    internal_ready_tail_ = op;
  }

  size_t drain_internal_ready(size_t budget = post_drain_budget) noexcept {
    if (budget > post_drain_budget) budget = post_drain_budget;
    size_t drained = 0;
    while (drained < budget) {
      auto* op = internal_ready_head_;
      if (!op) break;
      internal_ready_head_ = op->next_internal_ready;
      if (!internal_ready_head_) internal_ready_tail_ = nullptr;
      op->next_internal_ready = nullptr;
      auto h = exchange(op->continuation, std::coroutine_handle<>{});
      if (!h) trap();
      op->release_ref();
      h.resume();
      ++drained;
      drain_destroy_locked(shutdown_.destroy_batch);
    }
    return drained;
  }

  size_t drain_available_work() noexcept {
    size_t drained = drain_posted(post_drain_budget);
    drained += drain_internal_ready(post_drain_budget);
    auto destroyed = drain_destroy_locked(shutdown_.destroy_batch);
    drained += destroyed;
    if (destroyed == shutdown_.destroy_batch) wake();
    return drained;
  }

  bool cancel_queue_empty() noexcept {
    lock_guard<mutex> guard{cancel_queue_lock_};
    return cancel_head_ == nullptr;
  }

  bool retired_registration_queue_empty() noexcept {
    lock_guard<mutex> guard{retired_registration_lock_};
    return retired_registration_head_ == nullptr;
  }

  bool queues_empty_for_stop() noexcept {
    return post_queue_.empty() && internal_ready_head_ == nullptr &&
           cancel_queue_empty() &&
           retired_registration_queue_empty() && timers_.empty_for_stop();
  }

  bool push_cancel_adopt_ref(detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    {
      lock_guard<mutex> guard{cancel_queue_lock_};
      if (op->queued_cancel) {
        op->release_ref();
        return false;
      }
      if (op->next_cancel) trap();
      op->queued_cancel = 1;
      if (cancel_tail_)
        cancel_tail_->next_cancel = op;
      else
        cancel_head_ = op;
      cancel_tail_ = op;
    }
    wake();
    return true;
  }

  detail::linux_io_operation* pop_cancel() noexcept {
    lock_guard<mutex> guard{cancel_queue_lock_};
    auto* op = cancel_head_;
    if (!op) return nullptr;
    cancel_head_ = op->next_cancel;
    if (!cancel_head_) cancel_tail_ = nullptr;
    op->next_cancel = nullptr;
    op->queued_cancel = 0;
    return op;
  }

  void push_retired_registration_adopt_ref(
      detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    {
      lock_guard<mutex> guard{retired_registration_lock_};
      if (op->next_retired_registration) trap();
      if (retired_registration_tail_)
        retired_registration_tail_->next_retired_registration = op;
      else
        retired_registration_head_ = op;
      retired_registration_tail_ = op;
    }
    if (!running_in_this_thread()) wake();
  }

  detail::linux_io_operation* take_retired_registrations() noexcept {
    lock_guard<mutex> guard{retired_registration_lock_};
    auto* op = retired_registration_head_;
    retired_registration_head_ = nullptr;
    retired_registration_tail_ = nullptr;
    return op;
  }

  static void trap_stop_with_live_io_operations(
      size_t live, size_t external_completion_targets) noexcept {
    (void)::fprintf(
        stderr,
        "ogi::io_reactor::stop(): live Linux I/O operations remain "
        "(total=%zu, external_completion_targets=%zu); complete them and "
        "let their continuations resume before stopping the reactor\n",
        live, external_completion_targets);
    trap();
  }

  static void trap_operation_start_after_stop() noexcept {
    (void)::fprintf(stderr,
                    "ogi::io_reactor: Linux I/O operation start after stop\n");
    trap();
  }

  detail::submit_gate::permit acquire_operation_submit_permit() noexcept {
    auto permit = operation_submit_gate_.try_acquire();
    if (!permit) trap_operation_start_after_stop();
    return ogi::move(*permit);
  }

  bool accepting_operations() const noexcept {
    return atomic_load(&stop_state_, memory_order::acquire) == state_accepting;
  }

  bool try_reserve_active_operation(detail::linux_io_operation* op) noexcept {
    if (!op || op->owns_active_slot || !op->allocation_lease) trap();
    auto direction = static_cast<uint8_t>(op->slot_key);
    if (direction == 0) trap();
    if (!active_operations_.try_reserve(op->fd, direction,
                                        op->allocation_lease))
      return false;
    op->active_direction = direction;
    op->owns_active_slot = 1;
    return true;
  }

  void release_active_operation(detail::linux_io_operation* op) noexcept {
    if (!op || !op->owns_active_slot) return;
    if (op->active_direction == 0 || !op->allocation_lease) trap();
    active_operations_.release(op->fd, op->active_direction,
                               op->allocation_lease);
    op->active_direction = 0;
    op->owns_active_slot = 0;
  }

  [[nodiscard]] expected<detail::reactor_slot_lease, resource_errc>
  try_acquire_descriptor_state_slot() noexcept {
    return descriptor_pool_.try_acquire(descriptor_slot_bytes,
                                        reactor_slot_alignment);
  }

  void release_descriptor_state_slot(
      const detail::reactor_slot_lease& lease) noexcept {
    descriptor_pool_.release(lease);
  }

  void record_descriptor_state_failure() noexcept {
    descriptor_pool_.record_failure();
  }

  [[nodiscard]] expected<detail::reactor_slot_lease, resource_errc>
  try_acquire_operation_slot() noexcept {
    return operation_pool_.try_acquire(sizeof(detail::linux_io_operation),
                                       alignof(detail::linux_io_operation));
  }

  void release_operation_slot(
      const detail::reactor_slot_lease& lease) noexcept {
    operation_pool_.release(lease);
  }

  static void destroy_planned_operation(
      detail::linux_io_operation* op) noexcept {
    if (!op || !op->allocation_owner || !op->allocation_lease) trap();
    auto* owner = op->allocation_owner;
    auto lease = op->allocation_lease;
    op->allocation_owner = nullptr;
    op->allocation_lease = {};
    op->destroy = nullptr;
    op->~linux_io_operation();
    owner->release_operation_slot(lease);
    owner->release();
  }

  [[nodiscard]] expected<detail::linux_io_operation*, resource_errc>
  try_create_operation() noexcept {
    auto lease = try_acquire_operation_slot();
    if (!lease) return unexpected{lease.error()};
    retain();
    auto* op = ::new (lease->data) detail::linux_io_operation{};
    op->allocation_owner = this;
    op->allocation_lease = *lease;
    op->destroy = &destroy_planned_operation;
    return op;
  }

  void increment_live_io_operation(
      bool external_completion_target = false) noexcept {
    auto old = atomic_fetch_add(&live_io_operations_, size_t{1},
                                memory_order::acq_rel);
    if (old == ~size_t{0}) trap();

    if (external_completion_target) {
      auto external_old =
          atomic_fetch_add(&live_external_completion_io_operations_, size_t{1},
                           memory_order::acq_rel);
      if (external_old == ~size_t{0}) trap();
    }

    auto now = old + 1;
    if (debug_max_pending_operations_ != 0 &&
        now > debug_max_pending_operations_)
      trap();
  }

  void decrement_live_io_operation(
      bool external_completion_target = false) noexcept {
    if (external_completion_target) {
      auto external_old =
          atomic_fetch_sub(&live_external_completion_io_operations_, size_t{1},
                           memory_order::acq_rel);
      if (external_old == 0) trap();
    }

    auto old = atomic_fetch_sub(&live_io_operations_, size_t{1},
                                memory_order::acq_rel);
    if (old == 0) trap();
  }

  void deliver_completion(detail::linux_io_operation* op) noexcept {
    if (!op || !op->continuation) trap();
    if (op->completion_cleanup) op->completion_cleanup(op);
    if (op->external_completion_target == 0 && running_in_this_thread()) {
      // Keep scheduled (non-recursive) completion semantics in an intrusive
      // operation-backed lane.  This neither consumes public post capacity nor
      // needs an eventfd round trip.
      enqueue_internal_ready(op);
      return;
    }
    auto h = exchange(op->continuation, std::coroutine_handle<>{});
    auto completion_executor = op->completion_executor;
    // No operation access is permitted after post(): the continuation may run
    // immediately, release the awaiter reference, and recycle this pool slot.
    note_reactor_call(
        detail::reactor_test_call::completion_post);
    completion_executor.post(h);
  }

  bool complete_operation(detail::linux_io_operation* op, int ec,
                          size_t bytes) noexcept {
    if (!op) trap();
    if (!op->claim_completed(ec, bytes)) return false;
    if (close_poll_fd(op, true)) return true;
    deliver_completion(op);
    return true;
  }

  void cancel_operation(detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    if (!op->claim_cancelled(ECANCELED)) return;
    if (close_poll_fd(op, true)) return;
    deliver_completion(op);
  }

  size_t drain_cancelled(size_t budget = post_drain_budget) noexcept {
    size_t drained = 0;
    while (drained < budget) {
      auto* op = pop_cancel();
      if (!op) break;
      cancel_operation(op);
      op->release_ref();
      ++drained;
    }
    return drained;
  }

  size_t drain_stale_events_after_retire() noexcept {
    size_t stale_events = 0;
    for (;;) {
      errno = 0;
      note_reactor_call(
          detail::reactor_test_call::backend_wait_syscall);
      int n = ::epoll_wait(epoll_fd_, events_,
                           static_cast<int>(event_batch_size_), 0);
      if (n < 0) {
        int ec = errno_or_eio();
        if (ec == EINTR) continue;
        trap();
      }
      if (n == 0) return stale_events;

      for (int i = 0; i < n; ++i) {
        if (events_[i].data.ptr != nullptr) {
          ++stale_events;
          process_event(events_[i]);
        }
      }
      for (int i = 0; i < n; ++i) {
        if (events_[i].data.ptr == nullptr) drain_wake_fd();
      }
      if (drain_cancelled(post_drain_budget) == post_drain_budget) wake();
      if (static_cast<size_t>(n) < event_batch_size_) return stale_events;
    }
  }

  size_t drain_retired_registrations() noexcept {
    size_t released = 0;
    for (;;) {
      auto* list = take_retired_registrations();
      if (!list) break;
      (void)drain_stale_events_after_retire();
      while (list) {
        auto* op = list;
        list = op->next_retired_registration;
        op->next_retired_registration = nullptr;
        bool deliver =
            exchange(op->completion_deferred_until_retire, uint8_t{0}) != 0;
        op->release_ref();
        if (deliver) deliver_completion(op);
        ++released;
      }
    }
    return released;
  }

  bool try_speculative_io(detail::linux_io_operation* op) noexcept {
    if (!speculative_io_ || !op || op->poll_fd < 0) return false;
    bool eligible = op->kind == detail::linux_io_operation_kind::read_some ||
                    op->kind == detail::linux_io_operation_kind::write_some ||
                    op->kind == detail::linux_io_operation_kind::accept ||
                    op->kind == detail::linux_io_operation_kind::readv ||
                    op->kind == detail::linux_io_operation_kind::writev;
    if (!eligible) return false;

    note_reactor_call(
        detail::reactor_test_call::speculative_attempt);
    for (;;) {
      errno = 0;
      ssize_t transferred = -1;
      if (op->kind == detail::linux_io_operation_kind::read_some) {
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        transferred = ::read(op->poll_fd, const_cast<void*>(op->buffer_data),
                             op->buffer_count);
      } else if (op->kind == detail::linux_io_operation_kind::write_some) {
        note_reactor_call(
            detail::reactor_test_call::data_write_syscall);
        transferred =
            ::write(op->poll_fd, op->buffer_data, op->buffer_count);
      } else if (op->kind == detail::linux_io_operation_kind::readv) {
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        transferred = ::readv(op->poll_fd, op->native_payload.vectors,
                              static_cast<int>(op->vector_count));
      } else if (op->kind == detail::linux_io_operation_kind::writev) {
        note_reactor_call(
            detail::reactor_test_call::data_write_syscall);
        transferred = ::writev(op->poll_fd, op->native_payload.vectors,
                               static_cast<int>(op->vector_count));
      } else {
        ::socklen_t address_length = sizeof(op->native_payload.address);
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        int accepted = ::accept4(
            op->poll_fd,
            reinterpret_cast<::sockaddr*>(&op->native_payload.address),
            &address_length, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (accepted >= 0) {
          op->socket_address_length = address_length;
          op->accepted_native_fd = accepted;
          note_reactor_call(
              detail::reactor_test_call::speculative_hit);
          if (!complete_operation(op, 0, 0))
            (void)::close(exchange(op->accepted_native_fd, -1));
          return true;
        }
      }

      if (transferred >= 0) {
        note_reactor_call(
            detail::reactor_test_call::speculative_hit);
        complete_operation(op, 0, static_cast<size_t>(transferred));
        return true;
      }

      int ec = errno_or_eio();
      if (ec == EINTR) continue;
      if (ec == EAGAIN || ec == EWOULDBLOCK) {
        note_reactor_call(
            detail::reactor_test_call::speculative_miss);
        return false;
      }
      note_reactor_call(
          detail::reactor_test_call::speculative_hit);
      complete_operation(op, ec, 0);
      return true;
    }
  }

  void rearm_operation(detail::linux_io_operation* op) noexcept {
    if (!op || op->poll_fd < 0 ||
        op->kind != detail::linux_io_operation_kind::connect)
      trap();
    struct epoll_event ev{};
    ev.events = op->epoll_events | EPOLLONESHOT | EPOLLRDHUP;
    ev.data.ptr = op;
    note_reactor_call(
        detail::reactor_test_call::registry_change_syscall);
    note_reactor_call(
        detail::reactor_test_call::registry_modify_record);
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, op->poll_fd, &ev) != 0) {
      int ec = errno_or_eio();
      complete_operation(op, ec, 0);
    }
  }

  static bool connect_in_progress_errno(int ec) noexcept {
    return ec == EINPROGRESS || ec == EALREADY || ec == EWOULDBLOCK ||
           ec == EINTR;
  }

  void process_ready_operation(detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    if (op->race_value() != detail::race_state::idle) return;

    switch (op->kind) {
      case detail::linux_io_operation_kind::wait_readable:
      case detail::linux_io_operation_kind::wait_writable:
        complete_operation(op, 0, 0);
        return;

      case detail::linux_io_operation_kind::read_some:
      case detail::linux_io_operation_kind::write_some:
      case detail::linux_io_operation_kind::accept:
      case detail::linux_io_operation_kind::connect:
      case detail::linux_io_operation_kind::readv:
      case detail::linux_io_operation_kind::writev:
        break;

      default:
        trap();
    }

    if (op->kind == detail::linux_io_operation_kind::connect) {
      int socket_error = 0;
      ::socklen_t error_length = sizeof(socket_error);
      int result = -1;
      do {
        errno = 0;
        note_reactor_call(
            detail::reactor_test_call::validation_syscall);
        result = ::getsockopt(op->poll_fd, SOL_SOCKET, SO_ERROR, &socket_error,
                              &error_length);
      } while (result != 0 && errno == EINTR);

      int ec = result == 0 ? socket_error : errno_or_eio();
      if (ec == EISCONN) ec = 0;
      if (connect_in_progress_errno(ec)) {
        rearm_operation(op);
        return;
      }
      complete_operation(op, ec, 0);
      return;
    }

    if (op->kind == detail::linux_io_operation_kind::accept) {
      for (;;) {
        ::socklen_t address_length = sizeof(op->native_payload.address);
        errno = 0;
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        int accepted = ::accept4(
            op->poll_fd,
            reinterpret_cast<::sockaddr*>(&op->native_payload.address),
            &address_length, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (accepted >= 0) {
          op->socket_address_length = address_length;
          op->accepted_native_fd = accepted;
          if (!complete_operation(op, 0, 0))
            (void)::close(exchange(op->accepted_native_fd, -1));
          return;
        }

        int ec = errno_or_eio();
        if (ec == EINTR) continue;
        if (ec == EAGAIN || ec == EWOULDBLOCK) {
          return;
        }
        complete_operation(op, ec, 0);
        return;
      }
    }

    for (;;) {
      errno = 0;
      ssize_t n = -1;
      if (op->kind == detail::linux_io_operation_kind::read_some) {
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        n = ::read(op->poll_fd, const_cast<void*>(op->buffer_data),
                   op->buffer_count);
      } else if (op->kind == detail::linux_io_operation_kind::write_some) {
        note_reactor_call(
            detail::reactor_test_call::data_write_syscall);
        n = ::write(op->poll_fd, op->buffer_data, op->buffer_count);
      } else if (op->kind == detail::linux_io_operation_kind::readv) {
        note_reactor_call(
            detail::reactor_test_call::data_read_syscall);
        n = ::readv(op->poll_fd, op->native_payload.vectors,
                    static_cast<int>(op->vector_count));
      } else if (op->kind == detail::linux_io_operation_kind::writev) {
        note_reactor_call(
            detail::reactor_test_call::data_write_syscall);
        n = ::writev(op->poll_fd, op->native_payload.vectors,
                     static_cast<int>(op->vector_count));
      } else {
        trap();
      }

      if (n >= 0) {
        complete_operation(op, 0, static_cast<size_t>(n));
        return;
      }

      int ec = errno_or_eio();
      if (ec == EINTR) continue;
      if (ec == EAGAIN || ec == EWOULDBLOCK) {
        return;
      }

      complete_operation(op, ec, 0);
      return;
    }
  }

  void process_event(struct epoll_event const& ev) noexcept {
    if (ev.data.ptr == nullptr) {
      drain_wake_fd();
      return;
    }

    auto* op = static_cast<detail::linux_io_operation*>(ev.data.ptr);
    process_ready_operation(op);
  }

  void start_operation(
      detail::linux_io_operation* op,
      detail::submit_gate::permit const& operation_permit) noexcept {
    operation_submit_gate_.require_held(operation_permit);
    if (!op) trap();
    if (!accepting_operations()) trap_operation_start_after_stop();
    if (op->race_value() != detail::race_state::idle) return;

    if (!duplicated_descriptor_counters_.try_acquire()) {
      op->result_resource = resource_errc::capacity_exhausted;
      complete_operation(op, EAGAIN, 0);
      return;
    }
    op->owns_duplicate_admission = 1;

    errno = 0;
    note_reactor_call(
        detail::reactor_test_call::duplicate_syscall);
    op->poll_fd = ::fcntl(op->fd, F_DUPFD_CLOEXEC, 0);
    if (op->poll_fd < 0) {
      release_duplicate_admission(op);
      complete_operation(op, errno_or_eio(), 0);
      return;
    }

    int validation_ec = detail::linux_descriptor_validation_error(
        op->poll_fd, &runtime_metrics_);
    if (validation_ec != 0) {
      complete_operation(op, validation_ec, 0);
      return;
    }

    if (op->kind == detail::linux_io_operation_kind::connect) {
      if (op->socket_address_length == 0 ||
          static_cast<size_t>(op->socket_address_length) >
              sizeof(op->native_payload.address)) {
        complete_operation(op, EINVAL, 0);
        return;
      }

      errno = 0;
      note_reactor_call(
          detail::reactor_test_call::data_write_syscall);
      int connected = ::connect(
          op->poll_fd,
          reinterpret_cast<::sockaddr const*>(&op->native_payload.address),
          op->socket_address_length);
      if (connected == 0) {
        complete_operation(op, 0, 0);
        return;
      }
      int ec = errno_or_eio();
      if (ec == EISCONN) {
        complete_operation(op, 0, 0);
        return;
      }
      if (!connect_in_progress_errno(ec)) {
        complete_operation(op, ec, 0);
        return;
      }
    }

    if (try_speculative_io(op)) return;

    struct epoll_event ev{};
    ev.events = op->epoll_events | EPOLLRDHUP;
    if (op->kind == detail::linux_io_operation_kind::connect)
      ev.events |= EPOLLONESHOT;
    ev.data.ptr = op;
    if (!backend_registry_counters_.try_acquire()) {
      op->result_resource = resource_errc::capacity_exhausted;
      complete_operation(op, EAGAIN, 0);
      return;
    }
    op->owns_registry_admission = 1;
    op->add_ref();
    atomic_store(&op->registered, uint8_t{1}, memory_order::release);
    errno = 0;
    note_reactor_call(
        detail::reactor_test_call::registry_change_syscall);
    note_reactor_call(
        detail::reactor_test_call::registry_add_record);
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, op->poll_fd, &ev) != 0) {
      int ec = errno_or_eio();
      complete_operation(op, ec, 0);
      return;
    }
  }

  void complete_immediate(detail::linux_io_operation* op, int ec,
                          size_t bytes) noexcept {
    if (!op) trap();
    op->kind = detail::linux_io_operation_kind::synthetic;
    complete_operation(op, ec, bytes);
  }

  void cancel_immediate(detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    op->kind = detail::linux_io_operation_kind::synthetic;
    cancel_operation(op);
  }

  bool try_publish_cancel_adopt_ref(detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    if (op->race_value() != detail::race_state::idle) {
      op->release_ref();
      return true;
    }
    auto permit = operation_submit_gate_.try_acquire();
    if (!permit) {
      op->release_ref();
      return false;
    }
    if (!accepting_operations()) {
      op->release_ref();
      return false;
    }
    (void)push_cancel_adopt_ref(op);
    return true;
  }

  void run() noexcept {
    tls_key_.set(this);
    if (tls_key_.get() != this) trap();
    detail::current_owner_guard owner_guard{executor_ref{*this}};
    block_sigpipe_on_current_thread();

    for (;;) {
      (void)timers_.process_current();
      drain_available_work();
      (void)drain_retired_registrations();
      if (atomic_load(&stop_state_, memory_order::acquire) != state_accepting &&
          queues_empty_for_stop()) {
        drain_destroy_all_locked();
        break;
      }

      // A reactor-local completion can enqueue another scheduled continuation
      // while the current post batch is being resumed.  Consume that bounded
      // follow-up batch before sleeping; no eventfd round trip is needed.
      if (!post_queue_.empty() || internal_ready_head_ != nullptr) continue;

      errno = 0;
      auto timer_wait = timers_.linux_wait_milliseconds();
      timers_.record_backend_wait(timer_wait == 0);
      note_reactor_call(
          detail::reactor_test_call::backend_wait_syscall);
      int n = ::epoll_wait(epoll_fd_, events_,
                           static_cast<int>(event_batch_size_), timer_wait);
      if (n < 0) {
        int ec = errno_or_eio();
        if (ec == EINTR) continue;
        trap();
      }

      for (int i = 0; i < n; ++i) {
        if (events_[i].data.ptr != nullptr) process_event(events_[i]);
      }
      for (int i = 0; i < n; ++i) {
        if (events_[i].data.ptr == nullptr) drain_wake_fd();
      }
      if (drain_cancelled(post_drain_budget) == post_drain_budget) wake();
      (void)drain_retired_registrations();
      (void)timers_.process_current();
    }

    if (tls_key_.get() != this) trap();
    tls_key_.set(nullptr);
  }

  explicit io_reactor_core(
      const prepared_storage& prepared, int epoll_fd, int wake_fd,
      void* reclaim_base = nullptr, size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept
      : detail::executor_core_base{
            &detail::executor_core_base::destroy_planned_as<io_reactor_core>,
            reclaim_base, reclaim_bytes, reclaim},
        post_queue_capacity_{prepared.post_queue.bytes},
        event_batch_size_{prepared.events.capacity()},
        debug_max_pending_operations_{
            prepared.options.debug_max_pending_operations},
        speculative_io_{prepared.options.speculative_io},
        thread_name_{checked_thread_name(prepared.options.thread_name)},
        epoll_fd_{epoll_fd},
        wake_fd_{wake_fd},
        events_{prepared.events.data()},
        post_queue_{prepared.post_queue},
        internal_ready_head_{nullptr},
        internal_ready_tail_{nullptr},
        descriptor_pool_{prepared.descriptor_pool},
        operation_pool_{prepared.operation_pool},
        timers_{prepared.timers, this,
                [](void* context) noexcept {
                  auto* core = static_cast<io_reactor_core*>(context);
                  if (!core->running_in_this_thread()) core->wake();
                }},
        duplicated_descriptor_counters_{prepared.options.operation_capacity},
        backend_registry_counters_{prepared.options.operation_capacity},
        runtime_metrics_{prepared.options.collect_metrics},
        destroy_q_{prepared.destroy_queue},
        destroy_drain_lock_{},
        public_submit_gate_{},
        operation_submit_gate_{},
        stop_latch_{},
        cancel_queue_lock_{},
        cancel_head_{nullptr},
        cancel_tail_{nullptr},
        retired_registration_lock_{},
        retired_registration_head_{nullptr},
        retired_registration_tail_{nullptr},
        live_io_operations_{0},
        live_external_completion_io_operations_{0},
        stop_state_{state_accepting},
        destroy_enqueue_active_{0},
        wake_pending_{0},
        active_operations_{prepared.active_registry.data(),
                           prepared.active_registry.capacity(),
                           prepared.options.operation_capacity,
                           &runtime_metrics_},
        reactor_thread_{prepared.thread_record.data()},
        thread_stack_{prepared.thread_stack},
        thread_options_{prepared.options.threads},
        shutdown_{prepared.descriptor.shutdown},
        thread_started_{false} {}

  ~io_reactor_core() noexcept {
    stop();
    stop_latch_.require_stopped();
    public_submit_gate_.require_no_active();
    operation_submit_gate_.require_no_active();
    if (active_operations_.size() != 0) trap();
    if (internal_ready_head_ != nullptr || internal_ready_tail_ != nullptr)
      trap();
    if (!retired_registration_queue_empty()) trap();
    if (thread_started_) reactor_thread_->~thread();
    (void)::close(wake_fd_);
    (void)::close(epoll_fd_);
  }

 public:
  io_reactor_core(io_reactor_core const&) = delete;
  io_reactor_core& operator=(io_reactor_core const&) = delete;

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(io_reactor_options options = {}) noexcept {
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::reactor, executor_queue_routing::reactor_commands, 1,
        options.threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error().resource};
    if (options.routing != executor_queue_routing::reactor_commands)
      return unexpected{resource_errc::policy_mismatch};
    if (options.thread_name && options.thread_name[0] != '\0' &&
        !thread::supports_naming())
      return unexpected{resource_errc::unsupported_resource};
    if (options.event_batch_size == 0 ||
        options.event_batch_size > static_cast<size_t>(INT_MAX))
      return unexpected{resource_errc::insufficient_slots};
    if (options.descriptor_capacity == 0 || options.operation_capacity == 0)
      return unexpected{resource_errc::insufficient_slots};
    if (options.debug_max_pending_operations != 0 &&
        options.debug_max_pending_operations > options.operation_capacity)
      return unexpected{resource_errc::policy_mismatch};
    if (options.post_queue_capacity > detail::max_executor_queue_capacity)
      return unexpected{resource_errc::insufficient_bytes};
    auto slots =
        post_queue_type::slot_capacity_for_bytes(options.post_queue_capacity);
    if (slots < detail::minimum_executor_queue_slots ||
        options.post_queue_capacity < minimum_post_queue_capacity())
      return unexpected{resource_errc::insufficient_slots};

    auto post = post_queue_type::requirements(slots);
    auto destroy = destroy_queue_type::requirements();
    auto events = event_storage_type::requirements(options.event_batch_size);
    auto descriptors = descriptor_pool_type::requirements(
        {options.descriptor_capacity, descriptor_slot_bytes,
         reactor_slot_alignment});
    auto operations = operation_pool_type::requirements(
        {options.operation_capacity, operation_slot_bytes,
         reactor_slot_alignment});
    auto active_registry =
        detail::active_io_registry::requirements(options.operation_capacity);
    auto timers = detail::timer_service::requirements(options.timers);
    auto record = thread_record_storage<thread>::requirements(1);
    auto stack = thread_stack_storage::requirements(descriptor->stacks);
    if (!post) return unexpected{post.error()};
    if (!destroy) return unexpected{destroy.error()};
    if (!events) return unexpected{events.error()};
    if (!descriptors) return unexpected{descriptors.error()};
    if (!operations) return unexpected{operations.error()};
    if (!active_registry) return unexpected{active_registry.error()};
    if (!timers) return unexpected{timers.error()};
    if (!record) return unexpected{record.error()};
    if (!stack) return unexpected{stack.error()};

    resource_requirements total{};
    total.backing_bytes = sizeof(io_reactor_core);
    total.metadata_bytes = total.backing_bytes;
    total.object_count = 1;
    total.alignment = alignof(io_reactor_core);
    auto compose = [&total](const resource_requirements& part) constexpr
        -> expected<void, resource_errc> {
      auto next = total.try_compose(part);
      if (!next) return unexpected{next.error()};
      total = *next;
      return {};
    };
    if (auto r = compose(*post); !r) return unexpected{r.error()};
    if (auto r = compose(*destroy); !r) return unexpected{r.error()};
    if (auto r = compose(*events); !r) return unexpected{r.error()};
    if (auto r = compose(*descriptors); !r) return unexpected{r.error()};
    if (auto r = compose(*operations); !r) return unexpected{r.error()};
    if (auto r = compose(*active_registry); !r)
      return unexpected{r.error()};
    if (auto r = compose(*timers); !r) return unexpected{r.error()};
    if (auto r = compose(*record); !r) return unexpected{r.error()};
    if (auto r = compose(*stack); !r) return unexpected{r.error()};
    total.internal_kernel_handles = 2;
    if (!resource_detail::checked_multiply(options.operation_capacity,
                                           size_t{2},
                                           total.external_kernel_admissions))
      return unexpected{resource_errc::arithmetic_overflow};
    return total;
  }

  [[nodiscard]] static expected<prepared_storage, executor_prepare_error>
  try_prepare(borrowed_region<storage_tag> region,
              io_reactor_options options = {}) noexcept {
    executor_prepare_error error{};
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::reactor, executor_queue_routing::reactor_commands, 1,
        options.threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error()};
    auto required = requirements(options);
    if (!required) {
      error.resource = required.error();
      return unexpected{error};
    }
    auto slots =
        post_queue_type::slot_capacity_for_bytes(options.post_queue_capacity);
    auto post_required = post_queue_type::requirements(slots);
    auto destroy_required = destroy_queue_type::requirements();
    auto event_required =
        event_storage_type::requirements(options.event_batch_size);
    auto descriptor_required = descriptor_pool_type::requirements(
        {options.descriptor_capacity, descriptor_slot_bytes,
         reactor_slot_alignment});
    auto operation_required = operation_pool_type::requirements(
        {options.operation_capacity, operation_slot_bytes,
         reactor_slot_alignment});
    auto active_registry_required =
        detail::active_io_registry::requirements(options.operation_capacity);
    auto timer_required = detail::timer_service::requirements(options.timers);
    auto record_required = thread_record_storage<thread>::requirements(1);
    auto stack_required =
        thread_stack_storage::requirements(descriptor->stacks);
    if (!post_required || !destroy_required || !event_required ||
        !descriptor_required || !operation_required ||
        !active_registry_required || !timer_required || !record_required ||
        !stack_required) {
      error.resource = resource_errc::unsupported_resource;
      return unexpected{error};
    }
    resource_layout<10> layout{};
    auto append = [&layout](uint32_t id, resource_memory_kind kind,
                            const resource_requirements& part)
        -> expected<void, resource_errc> {
      auto result = layout.try_append(id, kind, part.backing_bytes,
                                      part.alignment, part.bound);
      if (!result) return unexpected{result.error()};
      return {};
    };
    resource_requirements core_required{};
    core_required.backing_bytes = sizeof(io_reactor_core);
    core_required.alignment = alignof(io_reactor_core);
    if (auto r = append(1, resource_memory_kind::metadata, core_required); !r)
      return unexpected{executor_prepare_error{r.error()}};
    if (auto r =
            append(2, resource_memory_kind::virtual_address, *post_required);
        !r)
      return unexpected{executor_prepare_error{r.error()}};
    if (auto r = append(3, resource_memory_kind::committed, *destroy_required);
        !r)
      return unexpected{executor_prepare_error{r.error()}};
    if (auto r = append(4, resource_memory_kind::committed, *event_required);
        !r)
      return unexpected{executor_prepare_error{r.error()}};
    if (auto r =
            append(5, resource_memory_kind::committed, *descriptor_required);
        !r)
      return unexpected{executor_prepare_error{r.error()}};
    if (auto r =
            append(6, resource_memory_kind::committed, *operation_required);
        !r)
      return unexpected{executor_prepare_error{r.error()}};
    if (auto r = append(7, resource_memory_kind::metadata,
                        *active_registry_required);
        !r)
      return unexpected{executor_prepare_error{r.error()}};
    auto timer_append = layout.try_append_subplan(8, *timer_required);
    if (!timer_append)
      return unexpected{executor_prepare_error{timer_append.error()}};
    if (auto r = append(9, resource_memory_kind::metadata, *record_required);
        !r)
      return unexpected{executor_prepare_error{r.error()}};
    if (auto r = append(10, resource_memory_kind::stack, *stack_required); !r)
      return unexpected{executor_prepare_error{r.error()}};
    auto bound = layout.try_bind(region);
    if (!bound) {
      error.resource = bound.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }

    auto post_region =
        borrowed_region<queue_storage_tag<std::coroutine_handle<>, 14>>::
            try_make((*bound)[1].data(), (*bound)[1].size(),
                     (*bound)[1].alignment(), (*bound)[1].provenance());
    auto destroy_region =
        borrowed_region<typename destroy_queue_type::storage_tag>::try_make(
            (*bound)[2].data(), (*bound)[2].size(), (*bound)[2].alignment(),
            (*bound)[2].provenance());
    auto event_region =
        borrowed_region<event_batch_storage_tag<struct epoll_event>>::try_make(
            (*bound)[3].data(), (*bound)[3].size(), (*bound)[3].alignment(),
            (*bound)[3].provenance());
    auto descriptor_region =
        borrowed_region<io_reactor_descriptor_pool_storage_tag>::try_make(
            (*bound)[4].data(), (*bound)[4].size(), (*bound)[4].alignment(),
            (*bound)[4].provenance());
    auto operation_region =
        borrowed_region<io_reactor_operation_pool_storage_tag>::try_make(
            (*bound)[5].data(), (*bound)[5].size(), (*bound)[5].alignment(),
            (*bound)[5].provenance());
    auto active_registry_region =
        borrowed_region<event_batch_storage_tag<
            detail::active_io_registry_entry>>::try_make(
            (*bound)[6].data(), (*bound)[6].size(), (*bound)[6].alignment(),
            (*bound)[6].provenance());
    auto timer_region = borrowed_region<timer_service_storage_tag>::try_make(
        (*bound)[7].data(), (*bound)[7].size(), (*bound)[7].alignment(),
        (*bound)[7].provenance());
    auto record_region = borrowed_region<thread_record_storage_tag>::try_make(
        (*bound)[8].data(), (*bound)[8].size(), (*bound)[8].alignment(),
        (*bound)[8].provenance());
    auto stack_region = borrowed_region<thread_stack_storage_tag>::try_make(
        (*bound)[9].data(), (*bound)[9].size(), (*bound)[9].alignment(),
        (*bound)[9].provenance());
    if (!post_region || !destroy_region || !event_region ||
        !descriptor_region || !operation_region || !active_registry_region ||
        !timer_region || !record_region || !stack_region) {
      error.resource = resource_errc::invalid_region;
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto post = post_queue_type::try_prepare(*post_region, slots);
    auto destroy = destroy_queue_type::try_prepare(*destroy_region);
    auto descriptors = descriptor_pool_type::try_prepare(
        *descriptor_region, {options.descriptor_capacity, descriptor_slot_bytes,
                             reactor_slot_alignment});
    auto operations = operation_pool_type::try_prepare(
        *operation_region, {options.operation_capacity, operation_slot_bytes,
                            reactor_slot_alignment});
    auto active_registry_capacity =
        detail::active_io_registry::slot_capacity(options.operation_capacity);
    if (!active_registry_capacity) {
      error.resource = active_registry_capacity.error();
      return unexpected{error};
    }
    auto active_registry = active_registry_storage_type::try_prepare(
        *active_registry_region, *active_registry_capacity);
    auto timers =
        detail::timer_service::try_prepare(*timer_region, options.timers);
    auto record = thread_record_storage<thread>::try_prepare(*record_region, 1);
    auto stack =
        thread_stack_storage::try_prepare(*stack_region, descriptor->stacks);
    if (!post || !destroy || !descriptors || !operations ||
        !active_registry || !timers || !record || !stack) {
      error.resource = !post          ? post.error()
                       : !destroy     ? destroy.error()
                       : !descriptors ? descriptors.error()
                       : !operations  ? operations.error()
                       : !active_registry ? active_registry.error()
                       : !timers      ? timers.error()
                       : !record      ? record.error()
                                      : stack.error();
      error.stage = !post    ? executor_prepare_stage::prepare_queue
                    : !stack ? executor_prepare_stage::prepare_stacks
                             : executor_prepare_stage::prepare_metadata;
      return unexpected{error};
    }
    auto events = event_storage_type::try_prepare(*event_region,
                                                  options.event_batch_size);
    if (!events) {
      error.resource = events.error();
      error.stage = executor_prepare_stage::prepare_metadata;
      return unexpected{error};
    }
    return prepared_storage{(*bound)[0].data(),
                            *post,
                            *destroy,
                            *events,
                            *descriptors,
                            *operations,
                            *active_registry,
                            *timers,
                            *record,
                            *stack,
                            *descriptor,
                            options};
  }

  [[nodiscard]] static expected<io_reactor_core*, executor_prepare_error>
  try_construct(
      const prepared_storage& prepared, void* reclaim_base = nullptr,
      size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept {
    executor_prepare_error error{};
    error.resource = resource_errc::unsupported_resource;
    error.stage = executor_prepare_stage::create_kernel_state;
    errno = 0;
    int epoll_fd = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) {
      error.system_error = errno_or_eio();
      if (reclaim) reclaim(reclaim_base, reclaim_bytes);
      return unexpected{error};
    }
    errno = 0;
    int wake_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd < 0) {
      error.system_error = errno_or_eio();
      (void)::close(epoll_fd);
      if (reclaim) reclaim(reclaim_base, reclaim_bytes);
      return unexpected{error};
    }
    struct epoll_event wake_event{};
    wake_event.events = EPOLLIN;
    wake_event.data.ptr = nullptr;
    if (::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, wake_fd, &wake_event) != 0) {
      error.system_error = errno_or_eio();
      (void)::close(wake_fd);
      (void)::close(epoll_fd);
      if (reclaim) reclaim(reclaim_base, reclaim_bytes);
      return unexpected{error};
    }
    auto* core = ::new (prepared.core_slot) io_reactor_core{
        prepared, epoll_fd, wake_fd, reclaim_base, reclaim_bytes, reclaim};
    auto created = detail::try_create_plan_thread(
        core->thread_stack_, core->thread_options_, 0, [core] { core->run(); });
    if (!created) {
      auto create_error = created.error();
      core->stop();
      core->release_owner();
      return unexpected{create_error};
    }
    ::new (static_cast<void*>(core->reactor_thread_))
        thread{ogi::move(*created)};
    core->thread_started_ = true;
    auto named = core->try_apply_thread_name();
    if (!named) {
      error.system_error = named.error();
      error.stage = executor_prepare_stage::prepare_platform;
      core->stop();
      core->release_owner();
      return unexpected{error};
    }
    return core;
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return {
        executor_topology::reactor,
        executor_queue_routing::reactor_commands,
        1,
        {1, thread_stack_.bytes_per_stack(), thread_options_.stack_alignment},
        thread_options_.affinity,
        shutdown_};
  }

  static executor_core_vtable const* vtable() noexcept {
    static constexpr executor_core_vtable table{
        [](void* p) noexcept { static_cast<io_reactor_core*>(p)->retain(); },
        [](void* p) noexcept { static_cast<io_reactor_core*>(p)->release(); },
        [](void const* p) noexcept -> void const* { return p; },
        [](void const*) noexcept -> void const* { return nullptr; },
        [](void* p, std::coroutine_handle<> h) noexcept -> bool {
          return static_cast<io_reactor_core*>(p)->try_post(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_reactor_core*>(p)->post(h);
        },
        [](void* p,
           std::coroutine_handle<> h) noexcept -> std::coroutine_handle<> {
          return static_cast<io_reactor_core*>(p)->dispatch(h);
        },
        [](void const* p) noexcept -> bool {
          return static_cast<io_reactor_core const*>(p)
              ->running_in_this_thread();
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_reactor_core*>(p)->enqueue_destroy(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_reactor_core*>(p)->enqueue_destroy_from_final_suspend(
              h);
        },
        [](void* p, size_t n) noexcept -> size_t {
          return static_cast<io_reactor_core*>(p)->drain_destroy(n);
        },
        [](void* p) noexcept { static_cast<io_reactor_core*>(p)->stop(); },
    };
    return &table;
  }

  executor_handle share() noexcept { return executor_handle{*this}; }

  void stop() noexcept {
    if (running_in_this_thread()) trap();

    if (!stop_latch_.begin_stop()) return;

    public_submit_gate_.close_and_wait();
    operation_submit_gate_.close_and_wait();
    public_submit_gate_.require_no_active();
    operation_submit_gate_.require_no_active();

    auto live = atomic_load(&live_io_operations_, memory_order::acquire);
    auto external = atomic_load(&live_external_completion_io_operations_,
                                memory_order::acquire);
    if (live != 0 || external != 0)
      trap_stop_with_live_io_operations(live, external);

    timers_.stop();
    atomic_store(&stop_state_, state_stopping, memory_order::release);
    if (thread_started_) {
      wake();
      reactor_thread_->join();
    }

    atomic_fetch_or(&destroy_enqueue_active_, destroy_closed_bit,
                    memory_order::acq_rel);
    detail::bounded_spin_until([this] {
      return (atomic_load(&destroy_enqueue_active_, memory_order::acquire) &
              destroy_active_mask) == 0;
    });

    drain_destroy_all_locked();
    atomic_store(&stop_state_, state_destroy_closed, memory_order::release);
    stop_latch_.finish_stop();
  }

  bool try_post(std::coroutine_handle<> h) noexcept {
    auto permit = public_submit_gate_.try_acquire();
    if (!permit) return false;
    if (!try_push_post(h)) return false;
    wake();
    return true;
  }

  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) trap();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    if (running_in_this_thread()) return h;
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept {
    return tls_key_.get() == this;
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (!h) return;
    auto permit = public_submit_gate_.try_acquire();
    if (!permit) trap();

    auto const on_reactor = running_in_this_thread();
    destroy_q_.enqueue_destroy(h);
    if (!on_reactor) wake();
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    if (!h) return;

    auto const destroy_state =
        atomic_fetch_add(&destroy_enqueue_active_, destroy_active_increment,
                         memory_order::acq_rel);
    if (destroy_state & destroy_closed_bit) {
      atomic_fetch_sub(&destroy_enqueue_active_, destroy_active_increment,
                       memory_order::release);
      trap();
    }

    auto const on_reactor = running_in_this_thread();
    auto const state = atomic_load(&stop_state_, memory_order::acquire);
    destroy_q_.enqueue_destroy(h);
    if (!on_reactor && state == state_accepting) wake();

    atomic_fetch_sub(&destroy_enqueue_active_, destroy_active_increment,
                     memory_order::release);
  }

  size_t drain_destroy(size_t n) noexcept { return drain_destroy_locked(n); }

  size_t post_queue_capacity() const noexcept { return post_queue_capacity_; }
  size_t queue_capacity() const noexcept { return post_queue_capacity_; }
  size_t event_batch_size() const noexcept { return event_batch_size_; }
  bool speculative_io_enabled() const noexcept { return speculative_io_; }
  [[nodiscard]] timer_awaitable sleep_until(
      monotonic_deadline deadline) noexcept {
    return timers_.sleep_until(deadline, executor_ref{*this});
  }
  [[nodiscard]] timer_awaitable sleep_for(timer_duration duration) noexcept {
    return timers_.sleep_for(duration, executor_ref{*this});
  }
  [[nodiscard]] io_reactor_resource_plan resource_plan() const noexcept {
    auto descriptors = descriptor_pool_.capacity();
    auto operations = operation_pool_.capacity();
    return {event_batch_size_,
            descriptors,
            operations,
            operation_slot_bytes,
            operations,
            maximum_io_vectors_per_operation,
            sizeof(::sockaddr_storage),
            operations,
            0,
            operations,
            operations,
            active_operations_.capacity(),
            operations,
            timers_.capacity(),
            timers_.capacity(),
            timers_.expiry_batch_size(),
            0};
  }
  [[nodiscard]] resource_snapshot descriptor_pool_snapshot() const noexcept {
    return descriptor_pool_.snapshot();
  }
  [[nodiscard]] resource_snapshot operation_pool_snapshot() const noexcept {
    return operation_pool_.snapshot();
  }
  [[nodiscard]] resource_snapshot timer_snapshot() const noexcept {
    return timers_.snapshot();
  }
  [[nodiscard]] timer_service_metrics timer_metrics() const noexcept {
    return timers_.metrics();
  }
  [[nodiscard]] resource_snapshot duplicated_descriptor_snapshot()
      const noexcept {
    return duplicated_descriptor_counters_.snapshot();
  }
  [[nodiscard]] resource_snapshot backend_registry_snapshot() const noexcept {
    return backend_registry_counters_.snapshot();
  }
  [[nodiscard]] io_reactor_snapshot snapshot() const noexcept {
    return {
        post_queue_.snapshot(),
        destroy_q_.snapshot(),
        descriptor_pool_.snapshot(),
        operation_pool_.snapshot(),
        timers_.snapshot(),
        duplicated_descriptor_counters_.snapshot(),
        backend_registry_counters_.snapshot(),
        timers_.metrics(),
        runtime_metrics_.snapshot(),
        runtime_metrics_.enabled(),
    };
  }
  size_t debug_max_pending_operations() const noexcept {
    return debug_max_pending_operations_;
  }
};

class io_reactor {
  using core_type = io_reactor_core;

  core_type* core_;

  friend struct executor_core_traits<io_reactor>;

  struct adopt_core_t {};

  explicit io_reactor(adopt_core_t, core_type* core) noexcept : core_{core} {
    if (!core_) trap();
  }

  static core_type* make_owned_core(io_reactor_options options) noexcept {
    auto required = core_type::requirements(options);
    if (!required) trap();
    size_t mapped_bytes{};
    if (!resource_detail::checked_add(required->backing_bytes,
                                      required->alignment - 1, mapped_bytes))
      trap();
    auto* mapped = mmap<capi::trap_policy>(
        nullptr, mapped_bytes, {prot::read, prot::write},
        {map_flag::private_, map_flag::anon}, -1, 0);
    size_t aligned{};
    if (!resource_detail::checked_align_up(reinterpret_cast<size_t>(mapped),
                                           required->alignment, aligned))
      trap();
    auto region = borrowed_region<typename core_type::storage_tag>::try_make(
        reinterpret_cast<void*>(aligned), required->backing_bytes,
        required->alignment);
    if (!region) {
      munmap<capi::ignore_policy>(mapped, mapped_bytes);
      trap();
    }
    auto prepared = core_type::try_prepare(*region, options);
    if (!prepared) {
      munmap<capi::ignore_policy>(mapped, mapped_bytes);
      trap();
    }
    auto core =
        core_type::try_construct(*prepared, mapped, mapped_bytes,
                                 &detail::reclaim_mapped_executor_backing);
    if (!core) trap();
    return *core;
  }

 public:
  using storage_tag = typename core_type::storage_tag;
  static constexpr size_t default_post_queue_capacity =
      core_type::default_post_queue_capacity;
  static constexpr size_t legacy_post_queue_capacity =
      core_type::legacy_post_queue_capacity;
  static constexpr size_t default_queue_capacity =
      core_type::default_queue_capacity;
  static constexpr size_t legacy_queue_capacity =
      core_type::legacy_queue_capacity;

  static size_t minimum_post_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return core_type::minimum_post_queue_capacity(required_slots);
  }

  static size_t minimum_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return core_type::minimum_queue_capacity(required_slots);
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(io_reactor_options options = {}) noexcept {
    return core_type::requirements(options);
  }

  explicit io_reactor(io_reactor_options options = {})
      : core_{make_owned_core(options)} {}

  [[nodiscard]] static expected<io_reactor, executor_prepare_error> try_prepare(
      borrowed_region<storage_tag> region,
      io_reactor_options options = {}) noexcept {
    auto prepared = core_type::try_prepare(region, options);
    if (!prepared) return unexpected{prepared.error()};
    auto core = core_type::try_construct(*prepared);
    if (!core) return unexpected{core.error()};
    return io_reactor{adopt_core_t{}, *core};
  }

  ~io_reactor() noexcept {
    if (!core_) return;
    core_->stop();
    core_->release_owner();
    core_ = nullptr;
  }

  io_reactor(io_reactor const&) = delete;
  io_reactor& operator=(io_reactor const&) = delete;

  io_reactor(io_reactor&& other) noexcept : core_{other.core_} {
    other.core_ = nullptr;
  }

  io_reactor& operator=(io_reactor&& other) noexcept {
    if (this != &other) {
      if (core_) {
        core_->stop();
        core_->release_owner();
      }
      core_ = other.core_;
      other.core_ = nullptr;
    }
    return *this;
  }

  executor_handle share() noexcept { return executor_handle{*this}; }
  executor_handle reactor_executor() noexcept { return share(); }

  void stop() noexcept { core_->stop(); }

  bool try_post(std::coroutine_handle<> h) noexcept {
    return core_->try_post(h);
  }

  [[nodiscard]] resource_snapshot duplicated_descriptor_snapshot()
      const noexcept {
    return core_->duplicated_descriptor_snapshot();
  }

  [[nodiscard]] resource_snapshot backend_registry_snapshot() const noexcept {
    return core_->backend_registry_snapshot();
  }

  void post(std::coroutine_handle<> h) { core_->post(h); }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) {
    return core_->dispatch(h);
  }

  bool running_in_this_thread() const noexcept {
    return core_->running_in_this_thread();
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy(h);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy_from_final_suspend(h);
  }

  size_t drain_destroy(size_t n) noexcept { return core_->drain_destroy(n); }

  size_t post_queue_capacity() const noexcept {
    return core_->post_queue_capacity();
  }
  size_t queue_capacity() const noexcept { return core_->queue_capacity(); }
  size_t event_batch_size() const noexcept { return core_->event_batch_size(); }
  bool speculative_io_enabled() const noexcept {
    return core_->speculative_io_enabled();
  }
  [[nodiscard]] timer_awaitable sleep_until(
      monotonic_deadline deadline) noexcept {
    return core_->sleep_until(deadline);
  }
  [[nodiscard]] timer_awaitable sleep_for(timer_duration duration) noexcept {
    return core_->sleep_for(duration);
  }
  [[nodiscard]] io_reactor_resource_plan resource_plan() const noexcept {
    return core_->resource_plan();
  }
  [[nodiscard]] resource_snapshot descriptor_pool_snapshot() const noexcept {
    return core_->descriptor_pool_snapshot();
  }
  [[nodiscard]] resource_snapshot operation_pool_snapshot() const noexcept {
    return core_->operation_pool_snapshot();
  }
  [[nodiscard]] resource_snapshot timer_snapshot() const noexcept {
    return core_->timer_snapshot();
  }
  [[nodiscard]] timer_service_metrics timer_metrics() const noexcept {
    return core_->timer_metrics();
  }
  [[nodiscard]] io_reactor_snapshot snapshot() const noexcept {
    return core_->snapshot();
  }
  size_t debug_max_pending_operations() const noexcept {
    return core_->debug_max_pending_operations();
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return core_->plan_descriptor();
  }

  [[nodiscard]] bool uses_owned_backing() const noexcept {
    return core_->has_owned_backing();
  }
};

using owned_io_reactor = io_reactor;

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
namespace detail {

struct io_reactor_test_access {
  static io_reactor_core& core(io_reactor& reactor) noexcept {
    auto* c = executor_core_traits<io_reactor>::core(reactor);
    if (!c) trap();
    return *c;
  }

  static linux_io_operation* register_linux_operation(
      io_reactor& reactor, int fd, linux_io_operation_kind kind,
      linux_io_operation_slot_key slot_key, uint32_t events) noexcept {
    auto& c = core(reactor);
    auto created = c.try_create_operation();
    if (!created) return nullptr;
    auto* op = *created;
    op->kind = kind;
    op->slot_key = slot_key;
    op->fd = fd;
    op->epoll_events = events;

    auto permit = c.acquire_operation_submit_permit();
    c.start_operation(op, permit);
    if (op->poll_fd < 0 ||
        atomic_load(&op->registered, memory_order::acquire) == 0) {
      op->release_ref();
      return nullptr;
    }

    return op;
  }

  static void retire_linux_operation_cancelled(
      io_reactor& reactor, linux_io_operation* op) noexcept {
    if (!op) trap();
    atomic_store(&op->race, static_cast<uint8_t>(race_state::cancelled),
                 memory_order::release);
    core(reactor).close_poll_fd(op);
  }

  static size_t drain_linux_stale_events_after_retire(
      io_reactor& reactor) noexcept {
    return core(reactor).drain_stale_events_after_retire();
  }

  static size_t drain_linux_retired_registrations(
      io_reactor& reactor) noexcept {
    return core(reactor).drain_retired_registrations();
  }

  static size_t fetch_linux_ready_events(io_reactor& reactor) noexcept {
    auto& c = core(reactor);
    for (;;) {
      errno = 0;
      int n = ::epoll_wait(c.epoll_fd_, c.events_,
                           static_cast<int>(c.event_batch_size_), 0);
      if (n >= 0) return static_cast<size_t>(n);
      int ec = errno != 0 ? errno : EIO;
      if (ec == EINTR) continue;
      trap();
    }
  }

  static size_t process_linux_fetched_events(io_reactor& reactor,
                                             size_t count) noexcept {
    auto& c = core(reactor);
    if (count > c.event_batch_size_) trap();

    size_t processed = 0;
    for (size_t i = 0; i < count; ++i) {
      if (c.events_[i].data.ptr != nullptr) {
        ++processed;
        c.process_event(c.events_[i]);
      }
    }
    for (size_t i = 0; i < count; ++i) {
      if (c.events_[i].data.ptr == nullptr) c.drain_wake_fd();
    }
    return processed;
  }
};

}  // namespace detail
#endif

inline io_reactor_core* executor_core_traits<io_reactor_core>::core(
    io_reactor_core& ex) noexcept {
  return &ex;
}

inline executor_core_vtable const*
executor_core_traits<io_reactor_core>::vtable() noexcept {
  return io_reactor_core::vtable();
}

inline io_reactor_core* executor_core_traits<io_reactor>::core(
    io_reactor& ex) noexcept {
  return ex.core_;
}

inline executor_core_vtable const*
executor_core_traits<io_reactor>::vtable() noexcept {
  return io_reactor_core::vtable();
}

static_assert(Executor<io_reactor_core>);
static_assert(Executor<io_reactor>);
static_assert(SharedExecutorCore<io_reactor_core>);
static_assert(SharedExecutorCore<io_reactor>);

}  // namespace ogi

#else
#error \
    "ogi/coro/io_reactor.hpp requires a configured FreeBSD kqueue or Linux epoll backend"
#endif
