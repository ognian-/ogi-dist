#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/capi/error.hpp>
#include <ogi/coro/detail/destroy_queue.hpp>
#include <ogi/coro/detail/executor_lifetime.hpp>
#include <ogi/coro/detail/executor_queue_capacity.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_handle.hpp>
#include <ogi/coro/executor_plan.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/memory.hpp>
#include <ogi/mman.hpp>
#include <ogi/pthread/key.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/queue.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// ── executor_post_awaitable ─────────────────────────────────────────
//
// Awaitable that posts the calling coroutine to an executor_ref.
// Used by io_thread::run() to hop to the I/O executor, then back to the
// compute executor after completing blocking work on an I/O worker.

struct executor_post_awaitable {
  executor_ref exec;
  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) { exec.post(h); }
  void await_resume() const noexcept {}
  auto operator co_await() { return *this; }
};

namespace detail {

template <class Fn>
auto io_thread_run_impl(executor_ref io_exec, executor_ref resume_exec, Fn fn)
    -> task<decltype(fn()), io_trait> {
  co_await executor_post_awaitable{io_exec};
  if constexpr (is_void_v<decltype(fn())>) {
    fn();
    if (resume_exec) co_await executor_post_awaitable{resume_exec};
    co_return;
  } else {
    auto result = fn();
    if (resume_exec) co_await executor_post_awaitable{resume_exec};
    co_return result;
  }
}

}  // namespace detail

// ── io_thread ──────────────────────────────────────────────────────
//
// Multi-worker I/O thread pool for offloading blocking operations from
// coroutines.  Satisfies the Executor concept so it can be used with
// schedule_on().  Provides run(Fn) that a coroutine can co_await to execute a
// blocking callable on an I/O worker and resume the caller on its compute
// executor.  This is blocking-work offload only; it is not
// readiness/completion-based async I/O and does not include a
// kqueue/epoll/io_uring reactor.
//
//   auto result = co_await iot.run([&]{ return ::open(...); });
//
// Internally: post to io_thread → fn() → post to compute executor.
// The work queue's virtual reservation is configurable through
// io_thread_options::queue_capacity; the default is 64 MiB of virtual address
// space with lazy physical commitment.  The historical 4 GiB reservation
// remains available as legacy_queue_capacity.
//
// Shutdown contract is a permit-gated drain stop.  Direct object calls may
// race stop() only while object lifetime is externally guaranteed.  External
// try_post()/enqueue_destroy() acquire the submit gate before touching the work
// or destroy queues; the first stopper closes that gate, waits for active
// publishers to finish, appends worker exit tokens after already-accepted queue
// entries, joins workers, then drains the destroy queue.  Concurrent stop()
// callers wait for the stop owner to finish.  Accepted work that is still in
// flight during stop must not rely on posting new continuations back to this
// io_thread after the submit gate has closed.  Executor-internal final-suspend
// destroy enqueueing (including foreign-worker finish of an io_thread-owned
// task) remains valid until stop closes and drains the internal destroy gate
// after worker join.
//
// Shared lifetime: io_thread::share() returns an owning executor_handle.  The
// public wrapper owns one strong reference to a planned io_thread_core. The
// static try_prepare path borrows its complete root region; the compatibility
// constructor maps one root region and is named explicitly by owned_io_thread.
// Handles and lifetime-aware executor_ref copies retain the core, and owned
// root backing is reclaimed only after the last retained handle releases it.
// io_thread::run()
// captures lifetime-aware refs for the I/O core and the selected compute resume
// executor before returning its task, so an accepted blocking operation can
// finish while the public io_thread wrapper is being destroyed.

struct io_thread_options {
  size_t queue_capacity = detail::default_executor_queue_capacity;
  executor_thread_options threads{};
  executor_shutdown_options shutdown{};
  executor_queue_routing routing = executor_queue_routing::shared_fifo;
};

struct io_thread_storage_tag {};

class io_thread_core;
class io_thread;

template <>
struct executor_core_traits<io_thread_core> {
  static constexpr bool enabled = true;
  using core_type = io_thread_core;
  static core_type* core(core_type& ex) noexcept;
  static executor_core_vtable const* vtable() noexcept;
};

template <>
struct executor_core_traits<io_thread> {
  static constexpr bool enabled = true;
  using core_type = io_thread_core;
  static core_type* core(io_thread& ex) noexcept;
  static executor_core_vtable const* vtable() noexcept;
};

class io_thread_core : public detail::executor_core_base {
  using work_queue_type = queue<std::coroutine_handle<>, 14>;
  using destroy_queue_type = detail::shared_destroy_queue<>;

 public:
  using storage_tag = io_thread_storage_tag;

  struct prepared_storage {
    byte* core_slot{};
    typename work_queue_type::prepared_storage work_queue{};
    typename destroy_queue_type::prepared_storage destroy_queue{};
    thread_record_storage<thread> thread_records{};
    thread_stack_storage thread_stacks{};
    executor_plan_descriptor descriptor{};
    executor_thread_options thread_options{};
    executor_shutdown_bounds shutdown{};
  };

  static constexpr size_t default_queue_capacity =
      detail::default_executor_queue_capacity;
  static constexpr size_t legacy_queue_capacity =
      detail::legacy_executor_queue_capacity;
  static size_t minimum_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return detail::minimum_executor_queue_capacity<work_queue_type>(
        required_slots);
  }

 private:
  static constexpr uint32_t destroy_closed_bit = uint32_t{1};
  static constexpr uint32_t destroy_active_increment = uint32_t{2};
  static constexpr uint32_t destroy_active_mask = ~destroy_closed_bit;

  size_t queue_capacity_;
  work_queue_type work_queue_;
  destroy_queue_type destroy_q_;
  detail::destroy_drain_lock destroy_drain_lock_;
  thread* thread_mem_;
  thread_stack_storage thread_stacks_;
  executor_thread_options thread_options_;
  executor_shutdown_bounds shutdown_;
  size_t num_workers_;
  size_t started_workers_;
  detail::submit_gate external_submit_gate_;
  detail::stop_latch stop_latch_;
  // Low bit closes internal final-suspend permits; upper bits count active
  // enqueues that entered before close.
  uint32_t destroy_enqueue_active_;

  static inline process_thread_key<io_thread_core> tls_key_{};

  static size_t required_queue_slots(size_t workers) noexcept {
    if (workers > ~size_t{0} - detail::minimum_executor_queue_slots) trap();
    return workers + detail::minimum_executor_queue_slots;
  }

  static size_t checked_queue_capacity(size_t capacity,
                                       size_t workers) noexcept {
    return detail::validate_executor_queue_capacity<work_queue_type>(
        capacity, required_queue_slots(workers));
  }

  bool try_push_work(std::coroutine_handle<> h) noexcept {
    return work_queue_.try_push_reserved(num_workers_, h);
  }

  void append_stop_token() noexcept {
    if (!work_queue_.try_push_reserved(0, std::coroutine_handle<>{})) trap();
  }

  void try_push_destroy_wake() noexcept {
    (void)work_queue_.try_push_reserved(num_workers_, std::noop_coroutine());
  }

  byte* worker_addr(size_t i) noexcept {
    return reinterpret_cast<byte*>(thread_mem_ + i);
  }

  thread* worker_at(size_t i) noexcept {
    return launder(reinterpret_cast<thread*>(worker_addr(i)));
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

  void loop() noexcept;

  friend class io_thread;
  friend class detail::executor_core_base;

  explicit io_thread_core(
      const prepared_storage& prepared, void* reclaim_base = nullptr,
      size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept
      : detail::executor_core_base{
            &detail::executor_core_base::destroy_planned_as<io_thread_core>,
            reclaim_base, reclaim_bytes, reclaim},
        queue_capacity_{prepared.work_queue.bytes},
        work_queue_{prepared.work_queue},
        destroy_q_{prepared.destroy_queue},
        destroy_drain_lock_{},
        thread_mem_{prepared.thread_records.data()},
        thread_stacks_{prepared.thread_stacks},
        thread_options_{prepared.thread_options},
        shutdown_{prepared.shutdown},
        num_workers_{prepared.descriptor.worker_count},
        started_workers_{0},
        external_submit_gate_{},
        stop_latch_{},
        destroy_enqueue_active_{0} {}

  ~io_thread_core() noexcept {
    // Owner destruction is responsible for stopping before releasing the owner
    // reference.  Keep this defensive call so a future owner path cannot unmap
    // live worker state if it releases after an explicit stop omission.
    stop();
    stop_latch_.require_stopped();
    external_submit_gate_.require_no_active();
    for (size_t i = 0; i < started_workers_; ++i) worker_at(i)->~thread();
  }

 public:
  io_thread_core(io_thread_core const&) = delete;
  io_thread_core& operator=(io_thread_core const&) = delete;

  [[nodiscard]] static constexpr expected<size_t, resource_errc>
  planned_queue_slots(size_t workers, io_thread_options options) noexcept {
    if (workers >
        resource_detail::max_size - detail::minimum_executor_queue_slots)
      return unexpected{resource_errc::arithmetic_overflow};
    auto const needed = workers + detail::minimum_executor_queue_slots;
    if (options.queue_capacity > detail::max_executor_queue_capacity)
      return unexpected{resource_errc::insufficient_bytes};
    auto const slots =
        work_queue_type::slot_capacity_for_bytes(options.queue_capacity);
    if (slots < needed ||
        options.queue_capacity < minimum_queue_capacity(needed))
      return unexpected{resource_errc::insufficient_slots};
    return slots;
  }

 private:
  [[nodiscard]] static constexpr expected<resource_layout<5>, resource_errc>
  make_layout(size_t workers, io_thread_options options) noexcept {
    auto slots = planned_queue_slots(workers, options);
    if (!slots) return unexpected{slots.error()};
    auto queue_required = work_queue_type::requirements(*slots);
    auto destroy_required = destroy_queue_type::requirements();
    auto records_required =
        thread_record_storage<thread>::requirements(workers);
    auto stacks_required = thread_stack_storage::requirements(
        {workers, options.threads.stack_bytes,
         options.threads.stack_alignment});
    if (!queue_required) return unexpected{queue_required.error()};
    if (!destroy_required) return unexpected{destroy_required.error()};
    if (!records_required) return unexpected{records_required.error()};
    if (!stacks_required) return unexpected{stacks_required.error()};

    resource_layout<5> layout{};
    auto core =
        layout.try_append(1, resource_memory_kind::metadata,
                          sizeof(io_thread_core), alignof(io_thread_core));
    if (!core) return unexpected{core.error()};
    auto queue = layout.try_append(2, resource_memory_kind::virtual_address,
                                   queue_required->backing_bytes,
                                   queue_required->alignment);
    if (!queue) return unexpected{queue.error()};
    auto destroy = layout.try_append(3, resource_memory_kind::committed,
                                     destroy_required->backing_bytes,
                                     destroy_required->alignment);
    if (!destroy) return unexpected{destroy.error()};
    auto records = layout.try_append(4, resource_memory_kind::metadata,
                                     records_required->backing_bytes,
                                     records_required->alignment);
    if (!records) return unexpected{records.error()};
    auto stacks = layout.try_append(5, resource_memory_kind::stack,
                                    stacks_required->backing_bytes,
                                    stacks_required->alignment);
    if (!stacks) return unexpected{stacks.error()};
    return layout;
  }

  [[nodiscard]] expected<void, executor_prepare_error> try_start() noexcept {
    for (size_t i = 0; i < num_workers_; ++i) {
      auto created = detail::try_create_plan_thread(
          thread_stacks_, thread_options_, i, [this] { loop(); });
      if (!created) {
        stop();
        return unexpected{created.error()};
      }
      ::new (worker_addr(i)) thread{ogi::move(*created)};
      ++started_workers_;
    }
    return {};
  }

 public:
  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t workers = 4, io_thread_options options = {}) noexcept {
    auto plan = detail::validate_executor_thread_plan(
        executor_topology::blocking_io, executor_queue_routing::shared_fifo,
        workers, options.threads, options.shutdown);
    if (!plan) return unexpected{plan.error().resource};
    if (options.routing != executor_queue_routing::shared_fifo)
      return unexpected{resource_errc::policy_mismatch};
    auto slots = planned_queue_slots(workers, options);
    if (!slots) return unexpected{slots.error()};

    resource_requirements core{};
    core.backing_bytes = sizeof(io_thread_core);
    core.metadata_bytes = sizeof(io_thread_core);
    core.object_count = 1;
    core.alignment = alignof(io_thread_core);
    auto queue_required = work_queue_type::requirements(*slots);
    auto destroy_required = destroy_queue_type::requirements();
    auto records_required =
        thread_record_storage<thread>::requirements(workers);
    auto stacks_required = thread_stack_storage::requirements(plan->stacks);
    if (!queue_required) return unexpected{queue_required.error()};
    if (!destroy_required) return unexpected{destroy_required.error()};
    if (!records_required) return unexpected{records_required.error()};
    if (!stacks_required) return unexpected{stacks_required.error()};
    auto total = core.try_compose(*queue_required);
    if (!total) return unexpected{total.error()};
    total = total->try_compose(*destroy_required);
    if (!total) return unexpected{total.error()};
    total = total->try_compose(*records_required);
    if (!total) return unexpected{total.error()};
    total = total->try_compose(*stacks_required);
    if (!total) return unexpected{total.error()};
    return total;
  }

  [[nodiscard]] static constexpr expected<prepared_storage,
                                          executor_prepare_error>
  try_prepare(borrowed_region<storage_tag> region, size_t workers = 4,
              io_thread_options options = {}) noexcept {
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::blocking_io, executor_queue_routing::shared_fifo,
        workers, options.threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error()};
    if (options.routing != executor_queue_routing::shared_fifo) {
      auto error = executor_prepare_error{};
      error.resource = resource_errc::policy_mismatch;
      return unexpected{error};
    }
    auto layout = make_layout(workers, options);
    if (!layout) {
      auto error = executor_prepare_error{};
      error.resource = layout.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto bound = layout->try_bind(region);
    if (!bound) {
      auto error = executor_prepare_error{};
      error.resource = bound.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto retag =
        []<class Tag>(const borrowed_region<storage_tag>& source) constexpr
        -> expected<borrowed_region<Tag>, resource_errc> {
      return borrowed_region<Tag>::try_make(source.data(), source.size(),
                                            source.alignment(),
                                            source.provenance());
    };
    auto queue_region =
        retag.template
        operator()<queue_storage_tag<std::coroutine_handle<>, 14>>((*bound)[1]);
    auto destroy_region =
        retag.template operator()<typename destroy_queue_type::storage_tag>(
            (*bound)[2]);
    auto record_region =
        retag.template operator()<thread_record_storage_tag>((*bound)[3]);
    auto stack_region =
        retag.template operator()<thread_stack_storage_tag>((*bound)[4]);
    if (!queue_region || !destroy_region || !record_region || !stack_region) {
      auto error = executor_prepare_error{};
      error.resource = resource_errc::invalid_region;
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto slots = planned_queue_slots(workers, options);
    auto queue_prepared = work_queue_type::try_prepare(*queue_region, *slots);
    auto destroy_prepared = destroy_queue_type::try_prepare(*destroy_region);
    auto records =
        thread_record_storage<thread>::try_prepare(*record_region, workers);
    auto stacks =
        thread_stack_storage::try_prepare(*stack_region, descriptor->stacks);
    if (!queue_prepared || !destroy_prepared || !records || !stacks) {
      auto error = executor_prepare_error{};
      error.resource = !queue_prepared     ? queue_prepared.error()
                       : !destroy_prepared ? destroy_prepared.error()
                       : !records          ? records.error()
                                           : stacks.error();
      error.stage = !queue_prepared
                        ? executor_prepare_stage::prepare_queue
                        : (!stacks ? executor_prepare_stage::prepare_stacks
                                   : executor_prepare_stage::prepare_metadata);
      return unexpected{error};
    }
    return prepared_storage{(*bound)[0].data(),
                            *queue_prepared,
                            *destroy_prepared,
                            *records,
                            *stacks,
                            *descriptor,
                            options.threads,
                            descriptor->shutdown};
  }

  [[nodiscard]] static expected<io_thread_core*, executor_prepare_error>
  try_construct(
      const prepared_storage& prepared, void* reclaim_base = nullptr,
      size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept {
    auto* core = ::new (prepared.core_slot)
        io_thread_core{prepared, reclaim_base, reclaim_bytes, reclaim};
    auto started = core->try_start();
    if (!started) {
      auto error = started.error();
      core->release_owner();
      return unexpected{error};
    }
    return core;
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return {executor_topology::blocking_io,
            executor_queue_routing::shared_fifo,
            num_workers_,
            {num_workers_, thread_stacks_.bytes_per_stack(),
             thread_options_.stack_alignment},
            thread_options_.affinity,
            shutdown_};
  }

  static executor_core_vtable const* vtable() noexcept {
    static constexpr executor_core_vtable table{
        [](void* p) noexcept { static_cast<io_thread_core*>(p)->retain(); },
        [](void* p) noexcept { static_cast<io_thread_core*>(p)->release(); },
        [](void const* p) noexcept -> void const* { return p; },
        [](void const*) noexcept -> void const* { return nullptr; },
        [](void* p, std::coroutine_handle<> h) noexcept -> bool {
          return static_cast<io_thread_core*>(p)->try_post(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_thread_core*>(p)->post(h);
        },
        [](void* p,
           std::coroutine_handle<> h) noexcept -> std::coroutine_handle<> {
          return static_cast<io_thread_core*>(p)->dispatch(h);
        },
        [](void const* p) noexcept -> bool {
          return static_cast<io_thread_core const*>(p)
              ->running_in_this_thread();
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_thread_core*>(p)->enqueue_destroy(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<io_thread_core*>(p)->enqueue_destroy_from_final_suspend(
              h);
        },
        [](void* p, size_t n) noexcept -> size_t {
          return static_cast<io_thread_core*>(p)->drain_destroy(n);
        },
        [](void* p) noexcept { static_cast<io_thread_core*>(p)->stop(); },
    };
    return &table;
  }

  executor_handle share() noexcept { return executor_handle{*this}; }

  void stop() noexcept {
    // Waitable, idempotent drain stop.  The stop owner closes the external
    // submit gate before publishing poison so producers that acquired a permit
    // finish all queue/wake publication first. Normal posts reserve one tail
    // slot per worker for these null exit tokens; after publishing all tokens,
    // wake the complete consumer set so a wake spent behind an unpublished
    // FIFO predecessor cannot strand poison. Self-stop is unsupported in this
    // pass: an I/O worker must not try to join itself.
    if (running_in_this_thread()) trap();

    if (!stop_latch_.begin_stop()) return;

    external_submit_gate_.close_and_wait();
    external_submit_gate_.require_no_active();
    for (size_t i = 0; i < started_workers_; ++i) append_stop_token();
    work_queue_.notify_consumer_waiters();
    for (size_t i = 0; i < started_workers_; ++i) worker_at(i)->join();
    drain_destroy_all_locked();
    // Final-suspend destruction is executor-internal and can be produced by
    // already-accepted coroutines after the public submit gate has closed.
    // Close this separate gate only after workers have exited, then wait for
    // in-flight final-suspend enqueues before the final serialized drain.
    atomic_fetch_or(&destroy_enqueue_active_, destroy_closed_bit,
                    memory_order::acq_rel);
    detail::bounded_spin_until([this] {
      return (atomic_load(&destroy_enqueue_active_, memory_order::acquire) &
              destroy_active_mask) == 0;
    });
    drain_destroy_all_locked();
    stop_latch_.finish_stop();
  }

  // Acquire the external submit gate before touching queue state.  A closed
  // gate rejects without consuming h; capacity failure releases the permit and
  // leaves ownership with the caller.
  bool try_post(std::coroutine_handle<> h) noexcept {
    auto permit = external_submit_gate_.try_acquire();
    if (!permit) return false;
    return try_push_work(h);
  }

  // Enqueue while accepting; trap on synchronized after-stop or capacity
  // rejection.
  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) trap();
  }

  // See ogi::Executor concept: never calls h.resume() itself.
  // Caller receives h (for symmetric transfer) or noop_coroutine().
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    if (running_in_this_thread()) return h;
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept {
    return tls_key_.get() == this;
  }

  size_t queue_capacity() const noexcept { return queue_capacity_; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (!h) return;
    auto permit = external_submit_gate_.try_acquire();
    if (!permit) trap();

    auto const on_worker = running_in_this_thread();
    destroy_q_.enqueue_destroy(h);
    // Public foreign destroy producers hold the external submit permit through
    // the optional wake token publication, so stop cannot append poison or tear
    // down queue state until this enqueue/wake sequence is complete.  Public
    // enqueue_destroy() after stop is rejected; final-suspend uses the internal
    // path below.
    if (!on_worker) try_push_destroy_wake();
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

    auto const on_worker = running_in_this_thread();
    auto const state = stop_latch_.state();
    // Final-suspend cleanup is a no-block path.  Use the bounded/trapping
    // destroy enqueue wrapper; wait_enqueue_destroy() would hide unbounded
    // producer backpressure in the executor's reclamation path.
    destroy_q_.enqueue_destroy(h);

    // While accepting, foreign final-suspend producers still wake a parked
    // worker for prompt drain.  During stop, poison is about to be or has
    // already been appended; no wake token is needed because stop closes
    // internal producers and performs the final drain after worker join.  Keep
    // destroy_enqueue_active_ held through this optional queue touch so stop()
    // cannot return/unmap before it finishes.
    if (!on_worker && state == detail::stop_latch::state_accepting)
      try_push_destroy_wake();

    atomic_fetch_sub(&destroy_enqueue_active_, destroy_active_increment,
                     memory_order::release);
  }

  size_t drain_destroy(size_t n) noexcept { return drain_destroy_locked(n); }

  template <class Fn>
  auto run(Fn fn) -> task<decltype(fn()), io_trait> {
    executor_ref io_exec{*this};
    executor_ref resume_exec;
    auto* env_ptr = ogi::current_io_env();
    if (env_ptr)
      resume_exec = env_ptr->compute_executor ? env_ptr->compute_executor
                                              : env_ptr->executor;

    return detail::io_thread_run_impl(ogi::move(io_exec),
                                      ogi::move(resume_exec), ogi::move(fn));
  }
};

inline void io_thread_core::loop() noexcept {
  tls_key_.set(this);
  if (tls_key_.get() != this) trap();
  detail::current_owner_guard owner_guard{executor_ref{*this}};
  std::coroutine_handle<> h;
  for (;;) {
    work_queue_.pop(h);
    if (!h) break;
    // Submission permits are never held on the consumer side; they protect only
    // producer publication, not user coroutine execution.
    h.resume();
    drain_destroy_locked(shutdown_.destroy_batch);
  }
  if (tls_key_.get() != this) trap();
  tls_key_.set(nullptr);
}

class io_thread {
  using core_type = io_thread_core;

  core_type* core_;

  struct adopt_core_t {};

  explicit io_thread(adopt_core_t, core_type* core) noexcept : core_{core} {
    if (!core_) trap();
  }

  static core_type* make_owned_core(size_t workers,
                                    io_thread_options options) noexcept {
    auto required = core_type::requirements(workers, options);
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
    auto prepared = core_type::try_prepare(*region, workers, options);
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

  friend struct executor_core_traits<io_thread>;

 public:
  using storage_tag = typename core_type::storage_tag;
  static constexpr size_t default_queue_capacity =
      core_type::default_queue_capacity;
  static constexpr size_t legacy_queue_capacity =
      core_type::legacy_queue_capacity;
  static size_t minimum_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return core_type::minimum_queue_capacity(required_slots);
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t workers = 4, io_thread_options options = {}) noexcept {
    return core_type::requirements(workers, options);
  }

  explicit io_thread(size_t workers = 4, io_thread_options options = {})
      : core_{make_owned_core(workers, options)} {}

  [[nodiscard]] static expected<io_thread, executor_prepare_error> try_prepare(
      borrowed_region<storage_tag> region, size_t workers = 4,
      io_thread_options options = {}) noexcept {
    auto prepared = core_type::try_prepare(region, workers, options);
    if (!prepared) return unexpected{prepared.error()};
    auto core = core_type::try_construct(*prepared);
    if (!core) return unexpected{core.error()};
    return io_thread{adopt_core_t{}, *core};
  }

  ~io_thread() noexcept {
    if (!core_) return;
    core_->stop();
    core_->release_owner();
    core_ = nullptr;
  }

  io_thread(io_thread const&) = delete;
  io_thread& operator=(io_thread const&) = delete;

  io_thread(io_thread&& other) noexcept : core_{other.core_} {
    other.core_ = nullptr;
  }

  io_thread& operator=(io_thread&& other) noexcept {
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

  // ── scheduling ───────────────────────────────────────────────

  bool try_post(std::coroutine_handle<> h) noexcept {
    return core_->try_post(h);
  }
  void post(std::coroutine_handle<> h) noexcept { core_->post(h); }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return core_->dispatch(h);
  }

  template <class Fn>
  auto run(Fn fn) -> task<decltype(fn()), io_trait> {
    return core_->run(ogi::move(fn));
  }

  // ── destroy queue and stop ────────────────────────────────────

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy(h);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy_from_final_suspend(h);
  }

  size_t drain_destroy(size_t n) noexcept { return core_->drain_destroy(n); }

  void stop() noexcept { core_->stop(); }

  // ── queries ──────────────────────────────────────────────────

  bool running_in_this_thread() const noexcept {
    return core_->running_in_this_thread();
  }

  size_t queue_capacity() const noexcept { return core_->queue_capacity(); }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return core_->plan_descriptor();
  }

  [[nodiscard]] bool uses_owned_backing() const noexcept {
    return core_->has_owned_backing();
  }
};

using owned_io_thread = io_thread;

inline io_thread_core* executor_core_traits<io_thread_core>::core(
    io_thread_core& ex) noexcept {
  return &ex;
}

inline executor_core_vtable const*
executor_core_traits<io_thread_core>::vtable() noexcept {
  return io_thread_core::vtable();
}

inline io_thread_core* executor_core_traits<io_thread>::core(
    io_thread& ex) noexcept {
  return ex.core_;
}

inline executor_core_vtable const*
executor_core_traits<io_thread>::vtable() noexcept {
  return io_thread_core::vtable();
}

static_assert(Executor<io_thread_core>);
static_assert(Executor<io_thread>);
static_assert(SharedExecutorCore<io_thread_core>);
static_assert(SharedExecutorCore<io_thread>);

}  // namespace ogi
