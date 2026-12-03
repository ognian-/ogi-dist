#pragma once

#include <coroutine>
#include <errno.h>
#include <limits.h>
#include <time.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/reactor_slot_pool.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/stop_token.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/when_any.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/expected.hpp>
#include <ogi/new.hpp>
#include <ogi/optional.hpp>
#include <ogi/resource.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// Absolute CLOCK_MONOTONIC time.  The unsigned nanosecond representation makes
// the supported range and every overflow check explicit instead of inheriting
// time_t width or unchecked timespec arithmetic from the host.
struct monotonic_deadline {
  uint64_t nanoseconds{};

  constexpr bool operator==(const monotonic_deadline&) const noexcept = default;
  constexpr auto operator<=>(const monotonic_deadline&) const noexcept =
      default;
};

struct timer_duration {
  uint64_t nanoseconds{};

  [[nodiscard]] static constexpr expected<timer_duration, resource_errc>
  try_from_milliseconds(uint64_t milliseconds) noexcept {
    if (milliseconds > static_cast<uint64_t>(-1) / 1'000'000u)
      return unexpected{resource_errc::arithmetic_overflow};
    return timer_duration{milliseconds * 1'000'000u};
  }

  [[nodiscard]] static constexpr expected<timer_duration, resource_errc>
  try_from_microseconds(uint64_t microseconds) noexcept {
    if (microseconds > static_cast<uint64_t>(-1) / 1'000u)
      return unexpected{resource_errc::arithmetic_overflow};
    return timer_duration{microseconds * 1'000u};
  }
};

enum class timer_status : uint8_t {
  expired,
  cancelled,
  service_stopped,
  capacity_exhausted,
  invalid_deadline,
  clock_failure,
};

struct timer_result {
  timer_status status{timer_status::expired};
  resource_errc resource{resource_errc::none};
  int system_error{};

  [[nodiscard]] constexpr bool elapsed() const noexcept {
    return status == timer_status::expired;
  }

  constexpr bool operator==(const timer_result&) const noexcept = default;
};

struct timer_service_options {
  size_t capacity{1024};
  size_t expiry_batch_size{64};
  // epoll_wait has millisecond granularity.  Requiring at least one millisecond
  // gives Linux and FreeBSD the same public rounding contract.
  uint64_t resolution_nanoseconds{1'000'000};
};

struct timer_service_storage_tag {};
struct timer_operation_storage_tag {};

struct timer_service_metrics {
  size_t expirations{};
  size_t cancellations{};
  size_t shutdown_cancellations{};
  size_t clock_failures{};
  size_t expiry_batches{};
  size_t maximum_expiry_batch{};
  size_t backend_waits{};
  size_t zero_timeout_waits{};
  size_t wake_requests{};

  constexpr bool operator==(const timer_service_metrics&) const noexcept =
      default;
};

class timer_awaitable;

namespace detail {

class timer_service;
struct timer_operation;

#ifdef OGI_RUNTIME_TEST_HOOKS
struct timer_clock_test_hooks {
  uint64_t now_nanoseconds{};
  int system_error{};
  size_t calls{};
};

inline timer_clock_test_hooks* timer_clock_active_test_hooks{};

enum class timer_process_pause_stage : uint8_t {
  after_clock_read,
  after_collection,
};

struct timer_process_test_hooks {
  timer_process_pause_stage stage{timer_process_pause_stage::after_clock_read};
  size_t entered{};
  size_t release{};
  size_t exited{};
};

inline timer_process_test_hooks* timer_process_active_test_hooks{};

inline void pause_timer_process_for_test(
    timer_process_pause_stage stage) noexcept {
  auto* hooks =
      atomic_load(&timer_process_active_test_hooks, memory_order::acquire);
  if (!hooks || hooks->stage != stage) return;
  atomic_fetch_add(&hooks->entered, size_t{1}, memory_order::release);
  bounded_spin_until([hooks] noexcept {
    return atomic_load(&hooks->release, memory_order::acquire) != 0;
  });
  atomic_fetch_add(&hooks->exited, size_t{1}, memory_order::release);
}
#endif

inline void saturating_timer_metric_add(size_t* value,
                                        size_t count = 1) noexcept {
  auto observed = atomic_load(value, memory_order::relaxed);
  for (;;) {
    auto const desired = count > static_cast<size_t>(-1) - observed
                             ? static_cast<size_t>(-1)
                             : observed + count;
    if (atomic_compare_exchange_weak(value, &observed, desired,
                                     memory_order::relaxed,
                                     memory_order::relaxed))
      return;
  }
}

struct timer_stop_request {
  timer_operation* operation{};
  void operator()() const noexcept;
};

using timer_stop_callback = stop_callback<timer_stop_request>;

enum class timer_operation_state : uint8_t {
  reserved,
  setup,
  pending,
  ready,
  delivered,
};

struct timer_operation {
  timer_service* owner{};
  reactor_slot_lease lease{};
  monotonic_deadline deadline{};
  std::coroutine_handle<> continuation{};
  executor_ref service_lifetime{};
  executor_ref completion_executor{};
  optional<timer_stop_callback> stop_callback{};
  timer_operation* ready_next{};
  size_t heap_index{static_cast<size_t>(-1)};
  timer_result result{};
  uint8_t state{static_cast<uint8_t>(timer_operation_state::reserved)};
  uint8_t cancel_requested{};
  uint8_t external_completion{};

  timer_operation() noexcept = default;
  timer_operation(const timer_operation&) = delete;
  timer_operation& operator=(const timer_operation&) = delete;

  ~timer_operation() noexcept {
    stop_callback.reset();
    auto current = static_cast<timer_operation_state>(
        atomic_load(&state, memory_order::acquire));
    if (current != timer_operation_state::reserved &&
        current != timer_operation_state::delivered)
      trap();
  }
};

struct timer_wait_duration {
  bool finite{};
  uint64_t nanoseconds{};
};

class timer_service {
 public:
  using slot_pool_type = reactor_slot_pool<timer_operation_storage_tag>;
  using wake_fn = void (*)(void*) noexcept;

  struct prepared_storage {
    typename slot_pool_type::prepared_storage slots{};
    timer_operation** heap{};
    timer_operation** batch{};
    timer_service_options options{};
  };

 private:
  static constexpr size_t no_heap_index = static_cast<size_t>(-1);
  static constexpr uint64_t nanoseconds_per_second = 1'000'000'000u;
  static constexpr uint64_t nanoseconds_per_millisecond = 1'000'000u;
  static constexpr uint64_t maximum_backend_wait_nanoseconds =
      static_cast<uint64_t>(INT_MAX) * nanoseconds_per_millisecond;

  slot_pool_type slots_;
  timer_operation** heap_{};
  timer_operation** batch_{};
  size_t heap_size_{};
  size_t batch_capacity_{};
  uint64_t resolution_nanoseconds_{};
  spinlock lock_{};
  timer_operation* ready_head_{};
  timer_operation* ready_tail_{};
  void* wake_context_{};
  wake_fn wake_{};
  uint8_t accepting_{1};

  size_t expirations_{};
  size_t cancellations_{};
  size_t shutdown_cancellations_{};
  size_t clock_failures_{};
  size_t expiry_batches_{};
  size_t maximum_expiry_batch_{};
  size_t backend_waits_{};
  size_t zero_timeout_waits_{};
  size_t wake_requests_{};

  class lock_scope {
    spinlock& lock_;

   public:
    explicit lock_scope(spinlock& lock) noexcept : lock_{lock} { lock_.lock(); }
    lock_scope(const lock_scope&) = delete;
    lock_scope& operator=(const lock_scope&) = delete;
    ~lock_scope() noexcept { lock_.unlock(); }
  };

  [[nodiscard]] static constexpr expected<resource_layout<3>, resource_errc>
  make_layout(timer_service_options options) noexcept {
    if (options.capacity == 0 || options.expiry_batch_size == 0 ||
        options.expiry_batch_size > options.capacity)
      return unexpected{resource_errc::insufficient_slots};
    if (options.resolution_nanoseconds < nanoseconds_per_millisecond ||
        options.resolution_nanoseconds > nanoseconds_per_second)
      return unexpected{resource_errc::policy_mismatch};

    auto slots = slot_pool_type::requirements(
        {options.capacity, sizeof(timer_operation), alignof(timer_operation)});
    if (!slots) return unexpected{slots.error()};

    size_t heap_bytes{};
    size_t batch_bytes{};
    if (!resource_detail::checked_multiply(
            options.capacity, sizeof(timer_operation*), heap_bytes) ||
        !resource_detail::checked_multiply(
            options.expiry_batch_size, sizeof(timer_operation*), batch_bytes))
      return unexpected{resource_errc::arithmetic_overflow};

    resource_layout<3> layout{};
    auto slot_index = layout.try_append_subplan(1, *slots);
    if (!slot_index) return unexpected{slot_index.error()};
    auto heap_index = layout.try_append(2, resource_memory_kind::metadata,
                                        heap_bytes, alignof(timer_operation*));
    if (!heap_index) return unexpected{heap_index.error()};
    auto batch_index =
        layout.try_append(3, resource_memory_kind::metadata, batch_bytes,
                          alignof(timer_operation*));
    if (!batch_index) return unexpected{batch_index.error()};
    return layout;
  }

  [[nodiscard]] bool less(const timer_operation* lhs,
                          const timer_operation* rhs) const noexcept {
    if (lhs->deadline.nanoseconds != rhs->deadline.nanoseconds)
      return lhs->deadline.nanoseconds < rhs->deadline.nanoseconds;
    return lhs->lease.index < rhs->lease.index;
  }

  void swap_heap(size_t lhs, size_t rhs) noexcept {
    auto* tmp = heap_[lhs];
    heap_[lhs] = heap_[rhs];
    heap_[rhs] = tmp;
    heap_[lhs]->heap_index = lhs;
    heap_[rhs]->heap_index = rhs;
  }

  void sift_up(size_t index) noexcept {
    while (index != 0) {
      auto parent = (index - 1) / 2;
      if (!less(heap_[index], heap_[parent])) break;
      swap_heap(index, parent);
      index = parent;
    }
  }

  void sift_down(size_t index) noexcept {
    for (;;) {
      auto left = index * 2 + 1;
      if (left >= heap_size_) return;
      auto right = left + 1;
      auto smallest =
          right < heap_size_ && less(heap_[right], heap_[left]) ? right : left;
      if (!less(heap_[smallest], heap_[index])) return;
      swap_heap(index, smallest);
      index = smallest;
    }
  }

  void insert_locked(timer_operation* operation) noexcept {
    if (!operation || heap_size_ >= slots_.capacity() ||
        operation->heap_index != no_heap_index)
      trap();
    auto index = heap_size_++;
    heap_[index] = operation;
    operation->heap_index = index;
    sift_up(index);
  }

  timer_operation* remove_at_locked(size_t index) noexcept {
    if (index >= heap_size_) trap();
    auto* removed = heap_[index];
    auto last = --heap_size_;
    if (index != last) {
      heap_[index] = heap_[last];
      heap_[index]->heap_index = index;
      if (index != 0 && less(heap_[index], heap_[(index - 1) / 2]))
        sift_up(index);
      else
        sift_down(index);
    }
    heap_[last] = nullptr;
    removed->heap_index = no_heap_index;
    return removed;
  }

  void append_ready_locked(timer_operation* operation,
                           timer_result result) noexcept {
    if (!operation || operation->ready_next ||
        operation->heap_index != no_heap_index)
      trap();
    operation->result = result;
    atomic_store(&operation->state,
                 static_cast<uint8_t>(timer_operation_state::ready),
                 memory_order::release);
    if (ready_tail_)
      ready_tail_->ready_next = operation;
    else
      ready_head_ = operation;
    ready_tail_ = operation;
  }

  timer_operation* pop_ready_locked() noexcept {
    auto* operation = ready_head_;
    if (!operation) return nullptr;
    ready_head_ = operation->ready_next;
    operation->ready_next = nullptr;
    if (!ready_head_) ready_tail_ = nullptr;
    return operation;
  }

  void request_wake() noexcept {
    saturating_timer_metric_add(&wake_requests_);
    wake_(wake_context_);
  }

  static expected<uint64_t, int> system_now_nanoseconds() noexcept {
#ifdef OGI_RUNTIME_TEST_HOOKS
    if (auto* hooks = atomic_load(&timer_clock_active_test_hooks,
                                  memory_order::acquire)) {
      atomic_fetch_add(&hooks->calls, size_t{1}, memory_order::relaxed);
      auto error = atomic_load(&hooks->system_error, memory_order::acquire);
      if (error != 0) return unexpected{error};
      return atomic_load(&hooks->now_nanoseconds, memory_order::acquire);
    }
#endif
    ::timespec value{};
    errno = 0;
    if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0)
      return unexpected{errno != 0 ? errno : EIO};
    if (value.tv_sec < 0 || value.tv_nsec < 0 ||
        value.tv_nsec >= static_cast<long>(nanoseconds_per_second))
      return unexpected{ERANGE};
    auto seconds = static_cast<uint64_t>(value.tv_sec);
    if (seconds > static_cast<uint64_t>(-1) / nanoseconds_per_second)
      return unexpected{EOVERFLOW};
    return seconds * nanoseconds_per_second +
           static_cast<uint64_t>(value.tv_nsec);
  }

  expected<monotonic_deadline, timer_result> rounded_deadline(
      monotonic_deadline deadline) const noexcept {
    auto remainder = deadline.nanoseconds % resolution_nanoseconds_;
    if (remainder == 0) return deadline;
    auto increment = resolution_nanoseconds_ - remainder;
    if (deadline.nanoseconds > static_cast<uint64_t>(-1) - increment)
      return unexpected{timer_result{timer_status::invalid_deadline,
                                     resource_errc::arithmetic_overflow, 0}};
    return monotonic_deadline{deadline.nanoseconds + increment};
  }

  void release_record(timer_operation* operation) noexcept {
    if (!operation || operation->owner != this) trap();
    auto lease = operation->lease;
    // Keep the containing reactor core alive until the pool release and every
    // access through this service has completed.
    auto keep_alive = ogi::move(operation->service_lifetime);
    operation->~timer_operation();
    slots_.release(lease);
  }

  void deliver(timer_operation* operation) noexcept {
    if (!operation || !operation->continuation) trap();
    auto continuation = operation->continuation;
    auto external = operation->external_completion != 0;
    executor_ref target{};
    if (external) target = operation->completion_executor;
    atomic_store(&operation->state,
                 static_cast<uint8_t>(timer_operation_state::delivered),
                 memory_order::release);
    // operation may be consumed and recycled as soon as continuation runs.
    if (external)
      target.post(continuation);
    else
      continuation.resume();
  }

  size_t collect_ready_and_due(uint64_t now_nanoseconds) noexcept {
    size_t count = 0;
    lock_scope guard{lock_};
    while (count < batch_capacity_) {
      auto* operation = pop_ready_locked();
      if (!operation) break;
      batch_[count++] = operation;
    }
    while (count < batch_capacity_ && heap_size_ != 0 &&
           heap_[0]->deadline.nanoseconds <= now_nanoseconds) {
      auto* operation = remove_at_locked(0);
      operation->result = {timer_status::expired, resource_errc::none, 0};
      atomic_store(&operation->state,
                   static_cast<uint8_t>(timer_operation_state::ready),
                   memory_order::release);
      saturating_timer_metric_add(&expirations_);
      batch_[count++] = operation;
    }
    return count;
  }

  void publish_batch_metrics(size_t count) noexcept {
    if (count == 0) return;
    saturating_timer_metric_add(&expiry_batches_);
    auto observed = atomic_load(&maximum_expiry_batch_, memory_order::relaxed);
    while (observed < count &&
           !atomic_compare_exchange_weak(&maximum_expiry_batch_, &observed,
                                         count, memory_order::relaxed,
                                         memory_order::relaxed)) {
    }
  }

 public:
  timer_service(const prepared_storage& prepared, void* wake_context,
                wake_fn wake) noexcept
      : slots_{prepared.slots},
        heap_{prepared.heap},
        batch_{prepared.batch},
        batch_capacity_{prepared.options.expiry_batch_size},
        resolution_nanoseconds_{prepared.options.resolution_nanoseconds},
        wake_context_{wake_context},
        wake_{wake} {
    if (!heap_ || !batch_ || !wake_) trap();
  }

  timer_service(const timer_service&) = delete;
  timer_service& operator=(const timer_service&) = delete;

  ~timer_service() noexcept {
    lock_scope guard{lock_};
    if (heap_size_ != 0 || ready_head_ || ready_tail_ ||
        slots_.snapshot().current != 0)
      trap();
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(timer_service_options options = {}) noexcept {
    auto layout = make_layout(options);
    if (!layout) return unexpected{layout.error()};
    return layout->requirements();
  }

  [[nodiscard]] static expected<monotonic_deadline, timer_result>
  try_now() noexcept {
    auto value = system_now_nanoseconds();
    if (!value)
      return unexpected{timer_result{timer_status::clock_failure,
                                     resource_errc::none, value.error()}};
    return monotonic_deadline{*value};
  }

  [[nodiscard]] static expected<prepared_storage, resource_errc> try_prepare(
      borrowed_region<timer_service_storage_tag> region,
      timer_service_options options = {}) noexcept {
    auto layout = make_layout(options);
    if (!layout) return unexpected{layout.error()};
    auto bound = layout->try_bind(region);
    if (!bound) return unexpected{bound.error()};
    auto slot_region = borrowed_region<timer_operation_storage_tag>::try_make(
        (*bound)[0].data(), (*bound)[0].size(), (*bound)[0].alignment(),
        (*bound)[0].provenance());
    if (!slot_region) return unexpected{slot_region.error()};
    auto slots = slot_pool_type::try_prepare(
        *slot_region,
        {options.capacity, sizeof(timer_operation), alignof(timer_operation)});
    if (!slots) return unexpected{slots.error()};

    auto** heap = reinterpret_cast<timer_operation**>((*bound)[1].data());
    auto** batch = reinterpret_cast<timer_operation**>((*bound)[2].data());
    for (size_t i = 0; i < options.capacity; ++i) heap[i] = nullptr;
    for (size_t i = 0; i < options.expiry_batch_size; ++i) batch[i] = nullptr;
    return prepared_storage{*slots, heap, batch, options};
  }

  [[nodiscard]] timer_awaitable sleep_until(
      monotonic_deadline deadline, executor_ref service_executor) noexcept;

  [[nodiscard]] timer_awaitable sleep_for(
      timer_duration duration, executor_ref service_executor) noexcept;

  bool suspend(timer_operation* operation, std::coroutine_handle<> continuation,
               io_env const* environment) noexcept;

  timer_result consume(timer_operation* operation) noexcept {
    if (!operation || operation->owner != this) trap();
    auto state = static_cast<timer_operation_state>(
        atomic_load(&operation->state, memory_order::acquire));
    if (state != timer_operation_state::delivered) trap();
    auto result = operation->result;
    release_record(operation);
    return result;
  }

  void release_unawaited(timer_operation* operation) noexcept {
    if (!operation || operation->owner != this) trap();
    auto state = static_cast<timer_operation_state>(
        atomic_load(&operation->state, memory_order::acquire));
    if (state != timer_operation_state::reserved) trap();
    release_record(operation);
  }

  void request_cancel(timer_operation* operation) noexcept {
    if (!operation || operation->owner != this) trap();
    bool wake = false;
    {
      lock_scope guard{lock_};
      auto state = static_cast<timer_operation_state>(
          atomic_load(&operation->state, memory_order::relaxed));
      if (state == timer_operation_state::setup) {
        operation->cancel_requested = 1;
        return;
      }
      if (state != timer_operation_state::pending) return;
      if (operation->heap_index == no_heap_index) trap();
      (void)remove_at_locked(operation->heap_index);
      append_ready_locked(
          operation, {timer_status::cancelled, resource_errc::none, ECANCELED});
      saturating_timer_metric_add(&cancellations_);
      wake = true;
    }
    if (wake) request_wake();
  }

  // Reactor-thread entry.  At most expiry_batch_size continuations are
  // delivered per call, which is the documented worst-case expiry batch work.
  [[nodiscard]] size_t process_current() noexcept {
    bool has_heap = false;
    {
      lock_scope guard{lock_};
      has_heap = heap_size_ != 0;
      // Ready cancellations do not need a clock read.  An entirely idle
      // service therefore adds no clock syscall to the reactor's wait path.
      if (!has_heap && !ready_head_) return 0;
    }
    if (!has_heap) return process_ready_only();
    auto now = system_now_nanoseconds();
    if (!now) {
      fail_pending_clock(now.error());
      return process_ready_only();
    }
#ifdef OGI_RUNTIME_TEST_HOOKS
    pause_timer_process_for_test(timer_process_pause_stage::after_clock_read);
#endif
    auto count = collect_ready_and_due(*now);
#ifdef OGI_RUNTIME_TEST_HOOKS
    pause_timer_process_for_test(timer_process_pause_stage::after_collection);
#endif
    publish_batch_metrics(count);
    for (size_t i = 0; i < count; ++i) {
      auto* operation = batch_[i];
      batch_[i] = nullptr;
      deliver(operation);
    }
    return count;
  }

  [[nodiscard]] size_t process_ready_only() noexcept {
    size_t count = 0;
    {
      lock_scope guard{lock_};
      while (count < batch_capacity_) {
        auto* operation = pop_ready_locked();
        if (!operation) break;
        batch_[count++] = operation;
      }
    }
    publish_batch_metrics(count);
    for (size_t i = 0; i < count; ++i) {
      auto* operation = batch_[i];
      batch_[i] = nullptr;
      deliver(operation);
    }
    return count;
  }

  [[nodiscard]] timer_wait_duration wait_duration_current() noexcept {
    {
      lock_scope guard{lock_};
      if (ready_head_) return {true, 0};
      if (heap_size_ == 0) return {};
    }
    auto now = system_now_nanoseconds();
    if (!now) {
      fail_pending_clock(now.error());
      return {true, 0};
    }
    lock_scope guard{lock_};
    if (ready_head_) return {true, 0};
    if (heap_size_ == 0) return {};
    auto deadline = heap_[0]->deadline.nanoseconds;
    if (deadline <= *now) return {true, 0};
    auto remaining = deadline - *now;
    if (remaining > maximum_backend_wait_nanoseconds)
      remaining = maximum_backend_wait_nanoseconds;
    return {true, remaining};
  }

  [[nodiscard]] int linux_wait_milliseconds() noexcept {
    auto wait = wait_duration_current();
    if (!wait.finite) return -1;
    if (wait.nanoseconds == 0) return 0;
    auto milliseconds = (wait.nanoseconds + nanoseconds_per_millisecond - 1) /
                        nanoseconds_per_millisecond;
    return static_cast<int>(milliseconds);
  }

  [[nodiscard]] bool freebsd_wait_timespec(::timespec& out) noexcept {
    auto wait = wait_duration_current();
    if (!wait.finite) return false;
    out.tv_sec = static_cast<time_t>(wait.nanoseconds / nanoseconds_per_second);
    out.tv_nsec = static_cast<long>(wait.nanoseconds % nanoseconds_per_second);
    return true;
  }

  void record_backend_wait(bool zero_timeout) noexcept {
    saturating_timer_metric_add(&backend_waits_);
    if (zero_timeout) saturating_timer_metric_add(&zero_timeout_waits_);
  }

  void stop() noexcept {
    bool wake = false;
    {
      lock_scope guard{lock_};
      if (accepting_ == 0) return;
      accepting_ = 0;
      while (heap_size_ != 0) {
        auto* operation = remove_at_locked(0);
        append_ready_locked(operation, {timer_status::service_stopped,
                                        resource_errc::closed, ECANCELED});
        saturating_timer_metric_add(&shutdown_cancellations_);
        wake = true;
      }
    }
    if (wake) request_wake();
  }

  void fail_pending_clock(int system_error) noexcept {
    bool wake = false;
    {
      lock_scope guard{lock_};
      while (heap_size_ != 0) {
        auto* operation = remove_at_locked(0);
        append_ready_locked(operation, {timer_status::clock_failure,
                                        resource_errc::none, system_error});
        wake = true;
      }
    }
    if (wake) {
      saturating_timer_metric_add(&clock_failures_);
      request_wake();
    }
  }

  [[nodiscard]] bool empty_for_stop() noexcept {
    lock_scope guard{lock_};
    return heap_size_ == 0 && ready_head_ == nullptr;
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return slots_.snapshot();
  }

  [[nodiscard]] timer_service_metrics metrics() const noexcept {
    return {
        atomic_load(&expirations_, memory_order::acquire),
        atomic_load(&cancellations_, memory_order::acquire),
        atomic_load(&shutdown_cancellations_, memory_order::acquire),
        atomic_load(&clock_failures_, memory_order::acquire),
        atomic_load(&expiry_batches_, memory_order::acquire),
        atomic_load(&maximum_expiry_batch_, memory_order::acquire),
        atomic_load(&backend_waits_, memory_order::acquire),
        atomic_load(&zero_timeout_waits_, memory_order::acquire),
        atomic_load(&wake_requests_, memory_order::acquire),
    };
  }

  [[nodiscard]] size_t capacity() const noexcept { return slots_.capacity(); }
  [[nodiscard]] size_t expiry_batch_size() const noexcept {
    return batch_capacity_;
  }
  [[nodiscard]] uint64_t resolution_nanoseconds() const noexcept {
    return resolution_nanoseconds_;
  }

  friend class ::ogi::timer_awaitable;
};

inline void timer_stop_request::operator()() const noexcept {
  if (!operation || !operation->owner) trap();
  operation->owner->request_cancel(operation);
}

}  // namespace detail

class timer_awaitable {
  detail::timer_operation* operation_{};
  timer_result immediate_{};

  explicit timer_awaitable(detail::timer_operation* operation) noexcept
      : operation_{operation} {}

  explicit timer_awaitable(timer_result immediate) noexcept
      : immediate_{immediate} {}

  friend class detail::timer_service;

 public:
  timer_awaitable() noexcept = default;
  timer_awaitable(const timer_awaitable&) = delete;
  timer_awaitable& operator=(const timer_awaitable&) = delete;

  timer_awaitable(timer_awaitable&& other) noexcept
      : operation_{exchange(other.operation_, nullptr)},
        immediate_{other.immediate_} {}

  timer_awaitable& operator=(timer_awaitable&& other) noexcept {
    if (this != &other) {
      if (operation_) operation_->owner->release_unawaited(operation_);
      operation_ = exchange(other.operation_, nullptr);
      immediate_ = other.immediate_;
    }
    return *this;
  }

  ~timer_awaitable() noexcept {
    if (operation_) operation_->owner->release_unawaited(operation_);
  }

  [[nodiscard]] bool await_ready() const noexcept {
    return operation_ == nullptr;
  }

  bool await_suspend(std::coroutine_handle<> continuation,
                     io_env const* environment) noexcept {
    if (!operation_) trap();
    return operation_->owner->suspend(operation_, continuation, environment);
  }

  timer_result await_resume() noexcept {
    if (!operation_) return immediate_;
    auto* operation = exchange(operation_, nullptr);
    return operation->owner->consume(operation);
  }
};

namespace detail {

inline timer_awaitable timer_service::sleep_until(
    monotonic_deadline deadline, executor_ref service_executor) noexcept {
  auto now = system_now_nanoseconds();
  if (!now)
    return timer_awaitable{timer_result{timer_status::clock_failure,
                                        resource_errc::none, now.error()}};
  if (deadline.nanoseconds <= *now)
    return timer_awaitable{timer_result{timer_status::expired}};
  auto rounded = rounded_deadline(deadline);
  if (!rounded) return timer_awaitable{rounded.error()};

  {
    lock_scope guard{lock_};
    if (accepting_ == 0)
      return timer_awaitable{timer_result{timer_status::service_stopped,
                                          resource_errc::closed, ECANCELED}};
  }

  auto lease =
      slots_.try_acquire(sizeof(timer_operation), alignof(timer_operation));
  if (!lease)
    return timer_awaitable{
        timer_result{timer_status::capacity_exhausted, lease.error(), EAGAIN}};
  auto* operation = ::new (lease->data) timer_operation{};
  operation->owner = this;
  operation->lease = *lease;
  operation->deadline = *rounded;
  operation->service_lifetime = ogi::move(service_executor);

  // Close racing admission after the pool lease without leaving an untracked
  // deadline.  A stopped service returns the lease immediately.
  {
    lock_scope guard{lock_};
    if (accepting_ == 0) {
      auto keep_alive = ogi::move(operation->service_lifetime);
      operation->~timer_operation();
      slots_.release(*lease);
      return timer_awaitable{timer_result{timer_status::service_stopped,
                                          resource_errc::closed, ECANCELED}};
    }
  }
  return timer_awaitable{operation};
}

inline timer_awaitable timer_service::sleep_for(
    timer_duration duration, executor_ref service_executor) noexcept {
  auto now = system_now_nanoseconds();
  if (!now)
    return timer_awaitable{timer_result{timer_status::clock_failure,
                                        resource_errc::none, now.error()}};
  if (duration.nanoseconds == 0)
    return timer_awaitable{timer_result{timer_status::expired}};
  if (*now > static_cast<uint64_t>(-1) - duration.nanoseconds)
    return timer_awaitable{timer_result{timer_status::invalid_deadline,
                                        resource_errc::arithmetic_overflow, 0}};
  return sleep_until(monotonic_deadline{*now + duration.nanoseconds},
                     ogi::move(service_executor));
}

inline bool timer_service::suspend(timer_operation* operation,
                                   std::coroutine_handle<> continuation,
                                   io_env const* environment) noexcept {
  if (!operation || operation->owner != this || !continuation) trap();
  auto keep_alive = operation->service_lifetime;
  operation->continuation = continuation;

  executor_ref selected{};
  if (environment && environment->compute_executor)
    selected = environment->compute_executor;
  else if (environment && environment->executor)
    selected = environment->executor;
  if (selected && !same_executor(selected, operation->service_lifetime)) {
    operation->completion_executor = ogi::move(selected);
    operation->external_completion = 1;
  }

  atomic_store(&operation->state,
               static_cast<uint8_t>(timer_operation_state::setup),
               memory_order::release);
  auto token = environment ? environment->token : stop_token{};
  if (token.stop_possible())
    operation->stop_callback.emplace(token, timer_stop_request{operation});

  auto now = system_now_nanoseconds();
  bool suspend = false;
  {
    lock_scope guard{lock_};
    if (operation->cancel_requested != 0 || token.stop_requested()) {
      operation->result = {timer_status::cancelled, resource_errc::none,
                           ECANCELED};
      saturating_timer_metric_add(&cancellations_);
    } else if (accepting_ == 0) {
      operation->result = {timer_status::service_stopped, resource_errc::closed,
                           ECANCELED};
    } else if (!now) {
      operation->result = {timer_status::clock_failure, resource_errc::none,
                           now.error()};
      saturating_timer_metric_add(&clock_failures_);
    } else if (operation->deadline.nanoseconds <= *now) {
      operation->result = {timer_status::expired, resource_errc::none, 0};
      saturating_timer_metric_add(&expirations_);
    } else {
      insert_locked(operation);
      atomic_store(&operation->state,
                   static_cast<uint8_t>(timer_operation_state::pending),
                   memory_order::release);
      suspend = true;
    }

    if (!suspend)
      atomic_store(&operation->state,
                   static_cast<uint8_t>(timer_operation_state::delivered),
                   memory_order::release);
  }
  if (suspend) request_wake();
  return suspend;
}

}  // namespace detail

[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
timer_service_requirements(timer_service_options options = {}) noexcept {
  return detail::timer_service::requirements(options);
}

[[nodiscard]] inline expected<monotonic_deadline, timer_result>
try_monotonic_now() noexcept {
  return detail::timer_service::try_now();
}

[[nodiscard]] inline expected<monotonic_deadline, timer_result>
try_monotonic_deadline_after(timer_duration duration) noexcept {
  auto now = try_monotonic_now();
  if (!now) return unexpected{now.error()};
  if (now->nanoseconds > static_cast<uint64_t>(-1) - duration.nanoseconds)
    return unexpected{timer_result{timer_status::invalid_deadline,
                                   resource_errc::arithmetic_overflow, 0}};
  return monotonic_deadline{now->nanoseconds + duration.nanoseconds};
}

template <class Reactor>
[[nodiscard]] auto sleep_until(Reactor& reactor,
                               monotonic_deadline deadline) noexcept {
  return reactor.sleep_until(deadline);
}

template <class Reactor>
[[nodiscard]] auto sleep_for(Reactor& reactor,
                             timer_duration duration) noexcept {
  return reactor.sleep_for(duration);
}

namespace detail {

template <class T, CoroTraits Traits>
task<expected<T, timer_result>, Traits> deadline_value_child(
    task<T, Traits> child) {
  co_return expected<T, timer_result>{co_await ogi::move(child)};
}

template <CoroTraits Traits>
task<expected<void, timer_result>, Traits> deadline_void_child(
    task<void, Traits> child) {
  co_await ogi::move(child);
  co_return expected<void, timer_result>{};
}

template <class T, CoroTraits Traits, class Reactor>
task<expected<T, timer_result>, Traits> deadline_timer_child(
    Reactor* reactor, monotonic_deadline deadline) {
  auto result = co_await reactor->sleep_until(deadline);
  co_return unexpected{result};
}

template <class T, CoroTraits Traits, class Reactor>
task<expected<T, timer_result>, Traits> timeout_timer_child(
    Reactor* reactor, timer_duration duration) {
  auto result = co_await reactor->sleep_for(duration);
  co_return unexpected{result};
}

}  // namespace detail

// One root, two homogeneous wrapper children, and two when_any forks.  The
// caller's operation task is separate because it may already exist or may be
// included in a larger lazy-factory reservation.
[[nodiscard]] constexpr size_t deadline_fanout_frame_count() noexcept {
  return 5;
}

template <class T, CoroTraits Traits, class Reactor>
  requires(Traits::cancellation == cancel_kind::stop_token &&
           Traits::scheduler != scheduler_kind::inline_only)
task<expected<T, timer_result>, Traits> with_deadline(
    Reactor& reactor, monotonic_deadline deadline, task<T, Traits> operation) {
  auto winner = co_await when_any_scheduled<Traits>(
      detail::deadline_value_child<T, Traits>(ogi::move(operation)),
      detail::deadline_timer_child<T, Traits>(&reactor, deadline));
  co_return ogi::move(winner.value);
}

template <CoroTraits Traits, class Reactor>
  requires(Traits::cancellation == cancel_kind::stop_token &&
           Traits::scheduler != scheduler_kind::inline_only)
task<expected<void, timer_result>, Traits> with_deadline(
    Reactor& reactor, monotonic_deadline deadline,
    task<void, Traits> operation) {
  auto winner = co_await when_any_scheduled<Traits>(
      detail::deadline_void_child<Traits>(ogi::move(operation)),
      detail::deadline_timer_child<void, Traits>(&reactor, deadline));
  co_return ogi::move(winner.value);
}

template <class T, CoroTraits Traits, class Reactor>
  requires(Traits::cancellation == cancel_kind::stop_token &&
           Traits::scheduler != scheduler_kind::inline_only)
task<expected<T, timer_result>, Traits> with_timeout(
    Reactor& reactor, timer_duration duration, task<T, Traits> operation) {
  auto winner = co_await when_any_scheduled<Traits>(
      detail::deadline_value_child<T, Traits>(ogi::move(operation)),
      detail::timeout_timer_child<T, Traits>(&reactor, duration));
  co_return ogi::move(winner.value);
}

template <CoroTraits Traits, class Reactor>
  requires(Traits::cancellation == cancel_kind::stop_token &&
           Traits::scheduler != scheduler_kind::inline_only)
task<expected<void, timer_result>, Traits> with_timeout(
    Reactor& reactor, timer_duration duration, task<void, Traits> operation) {
  auto winner = co_await when_any_scheduled<Traits>(
      detail::deadline_void_child<Traits>(ogi::move(operation)),
      detail::timeout_timer_child<void, Traits>(&reactor, duration));
  co_return ogi::move(winner.value);
}

template <CoroTraits Traits, class Reactor>
  requires(Traits::cancellation == cancel_kind::stop_token)
task<timer_result, Traits> request_stop_at(Reactor& reactor,
                                           monotonic_deadline deadline,
                                           stop_source& source) {
  auto result = co_await reactor.sleep_until(deadline);
  if (result.elapsed()) (void)source.request_stop();
  co_return result;
}

}  // namespace ogi
