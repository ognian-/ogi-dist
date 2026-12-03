#if !defined(__FreeBSD__) && !defined(__linux__)
int main() { return 0; }
#else

#include <pthread.h>
#include <sched.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/runtime.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/timer.hpp>
#include <ogi/mman.hpp>
#include <ogi/thread_pool.hpp>
#include <ogi/utility.hpp>

#include "coro_test_owner.hpp"

namespace m = ogi;

static m::size_t global_allocations{};
static m::size_t global_deallocations{};

static void* counted_allocate(m::size_t bytes) {
  __atomic_fetch_add(&global_allocations, m::size_t{1}, __ATOMIC_RELAXED);
  auto* value = ::malloc(bytes == 0 ? m::size_t{1} : bytes);
  if (!value) ::abort();
  return value;
}

static void* counted_aligned_allocate(m::size_t bytes, m::size_t alignment) {
  __atomic_fetch_add(&global_allocations, m::size_t{1}, __ATOMIC_RELAXED);
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* value = nullptr;
  if (::posix_memalign(&value, alignment, bytes == 0 ? m::size_t{1} : bytes) !=
      0)
    ::abort();
  return value;
}

void* operator new(m::size_t bytes) { return counted_allocate(bytes); }
void* operator new[](m::size_t bytes) { return counted_allocate(bytes); }
void* operator new(m::size_t bytes, const std::nothrow_t&) noexcept {
  return counted_allocate(bytes);
}
void* operator new[](m::size_t bytes, const std::nothrow_t&) noexcept {
  return counted_allocate(bytes);
}
void* operator new(m::size_t bytes, std::align_val_t alignment) {
  return counted_aligned_allocate(bytes, static_cast<m::size_t>(alignment));
}
void* operator new[](m::size_t bytes, std::align_val_t alignment) {
  return counted_aligned_allocate(bytes, static_cast<m::size_t>(alignment));
}
void* operator new(m::size_t bytes, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  return counted_aligned_allocate(bytes, static_cast<m::size_t>(alignment));
}
void* operator new[](m::size_t bytes, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  return counted_aligned_allocate(bytes, static_cast<m::size_t>(alignment));
}

void operator delete(void* value) noexcept {
  __atomic_fetch_add(&global_deallocations, m::size_t{1}, __ATOMIC_RELAXED);
  ::free(value);
}
void operator delete[](void* value) noexcept { ::operator delete(value); }
void operator delete(void* value, m::size_t) noexcept {
  ::operator delete(value);
}
void operator delete[](void* value, m::size_t) noexcept {
  ::operator delete(value);
}
void operator delete(void* value, std::align_val_t) noexcept {
  ::operator delete(value);
}
void operator delete[](void* value, std::align_val_t) noexcept {
  ::operator delete(value);
}
void operator delete(void* value, m::size_t, std::align_val_t) noexcept {
  ::operator delete(value);
}
void operator delete[](void* value, m::size_t, std::align_val_t) noexcept {
  ::operator delete(value);
}

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return false;                                    \
    }                                                  \
  } while (0)

static m::uint64_t monotonic_nanoseconds() noexcept {
  ::timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
  return static_cast<m::uint64_t>(value.tv_sec) * 1'000'000'000u +
         static_cast<m::uint64_t>(value.tv_nsec);
}

static bool wait_until(m::size_t* value, m::size_t target,
                       m::uint64_t timeout_ns = 5'000'000'000u) noexcept {
  auto start = monotonic_nanoseconds();
  for (;;) {
    if (m::atomic_load(value, m::memory_order::acquire) >= target) return true;
    auto now = monotonic_nanoseconds();
    if (start != 0 && now >= start && now - start >= timeout_ns) return false;
    ::usleep(100);
  }
}

static bool wait_for_timer_occupancy(
    m::io_reactor& reactor, m::size_t target,
    m::uint64_t timeout_ns = 5'000'000'000u) noexcept {
  auto start = monotonic_nanoseconds();
  for (;;) {
    if (reactor.timer_snapshot().current == target) return true;
    auto now = monotonic_nanoseconds();
    if (start != 0 && now >= start && now - start >= timeout_ns) return false;
    ::usleep(100);
  }
}

static bool wait_for_shutdown_cancellations(
    m::io_reactor& reactor, m::size_t target,
    m::uint64_t timeout_ns = 5'000'000'000u) noexcept {
  auto start = monotonic_nanoseconds();
  for (;;) {
    if (reactor.timer_metrics().shutdown_cancellations >= target) return true;
    auto now = monotonic_nanoseconds();
    if (start != 0 && now >= start && now - start >= timeout_ns) return false;
    ::usleep(100);
  }
}

static bool wait_for_backend_waits(
    m::io_reactor& reactor, m::size_t target,
    m::uint64_t timeout_ns = 5'000'000'000u) noexcept {
  auto start = monotonic_nanoseconds();
  for (;;) {
    if (reactor.timer_metrics().backend_waits >= target) return true;
    auto now = monotonic_nanoseconds();
    if (start != 0 && now >= start && now - start >= timeout_ns) return false;
    ::usleep(100);
  }
}

static bool test_timer_metric_saturation() {
  constexpr auto maximum = static_cast<m::size_t>(-1);
  m::size_t value = maximum - 1;
  m::detail::saturating_timer_metric_add(&value);
  CHECK(value == maximum, "timer metric reaches saturation");
  m::detail::saturating_timer_metric_add(&value);
  CHECK(value == maximum, "timer metric remains saturated");

  value = 1;
  m::detail::saturating_timer_metric_add(&value, maximum);
  CHECK(value == maximum, "timer metric delta saturates");
  return true;
}

struct timer_record {
  m::timer_result result{};
  m::size_t completions{};
  m::size_t on_reactor{};
  m::size_t on_pool{};
  m::uint64_t completed_at{};
};

static m::task<void, m::io_trait> sleep_for_task(
    m::io_reactor* reactor, m::timer_duration duration, timer_record* record,
    m::thread_pool<>* pool = nullptr) {
  auto result = co_await reactor->sleep_for(duration);
  record->result = result;
  record->completed_at = monotonic_nanoseconds();
  m::atomic_store(
      &record->on_reactor,
      reactor->running_in_this_thread() ? m::size_t{1} : m::size_t{0},
      m::memory_order::release);
  m::atomic_store(
      &record->on_pool,
      pool && pool->running_in_this_thread() ? m::size_t{1} : m::size_t{0},
      m::memory_order::release);
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
}

static m::task<void, m::io_trait> sleep_until_task(
    m::io_reactor* reactor, m::monotonic_deadline deadline,
    timer_record* record) {
  auto result = co_await reactor->sleep_until(deadline);
  record->result = result;
  record->completed_at = monotonic_nanoseconds();
  m::atomic_store(
      &record->on_reactor,
      reactor->running_in_this_thread() ? m::size_t{1} : m::size_t{0},
      m::memory_order::release);
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
}

static m::task<int, m::io_trait> fast_value() { co_return 42; }
static m::task<void, m::io_trait> fast_void() { co_return; }

static m::task<int, m::io_trait> cooperative_slow_value(
    m::io_reactor* reactor) {
  auto result = co_await reactor->sleep_for(m::timer_duration{5'000'000'000u});
  co_return result.status == m::timer_status::cancelled ? -1 : 7;
}

struct deadline_record {
  m::expected<int, m::timer_result> result{
      m::unexpected{m::timer_result{m::timer_status::invalid_deadline}}};
  m::size_t completions{};
};

struct void_deadline_record {
  m::expected<void, m::timer_result> result{
      m::unexpected{m::timer_result{m::timer_status::invalid_deadline}}};
  m::size_t completions{};
};

static m::task<void, m::io_trait> fast_deadline_task(m::io_reactor* reactor,
                                                     deadline_record* record) {
  record->result = co_await m::with_timeout(
      *reactor, m::timer_duration{1'000'000'000u}, fast_value());
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
}

static m::task<void, m::io_trait> expiring_deadline_task(
    m::io_reactor* reactor, deadline_record* record) {
  record->result =
      co_await m::with_timeout(*reactor, m::timer_duration{10'000'000u},
                               cooperative_slow_value(reactor));
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
}

static m::task<void, m::io_trait> absolute_deadline_task(
    m::io_reactor* reactor, deadline_record* record) {
  auto deadline =
      m::try_monotonic_deadline_after(m::timer_duration{1'000'000'000u});
  if (!deadline) {
    record->result = m::unexpected{deadline.error()};
  } else {
    record->result =
        co_await m::with_deadline(*reactor, *deadline, fast_value());
  }
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
}

static m::task<void, m::io_trait> void_deadline_task(
    m::io_reactor* reactor, void_deadline_record* record) {
  record->result = co_await m::with_timeout(
      *reactor, m::timer_duration{1'000'000'000u}, fast_void());
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
}

struct stop_at_record {
  m::timer_result result{};
  m::size_t source_stopped{};
  m::size_t completions{};
};

static m::task<void, m::io_trait> stop_at_task(m::io_reactor* reactor,
                                               m::monotonic_deadline deadline,
                                               m::stop_source* source,
                                               stop_at_record* record) {
  record->result =
      co_await m::request_stop_at<m::io_trait>(*reactor, deadline, *source);
  m::atomic_store(&record->source_stopped,
                  source->stop_requested() ? m::size_t{1} : m::size_t{0},
                  m::memory_order::release);
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
}

template <class Factory>
static m::task<void, m::io_trait> make_owned_io_task(m::io_reactor& reactor,
                                                     m::io_env& environment,
                                                     Factory&& factory) {
  m::test::with_owner_guard owner{reactor};
  m::scoped_io_env scoped{environment};
  return static_cast<Factory&&>(factory)();
}

static void start_task(m::task<void, m::io_trait>& task, m::io_env& environment,
                       m::test::task_completion& completion) noexcept {
  completion.arm(task);
  m::test::with_owner_guard owner{environment.executor};
  m::scoped_io_env scoped{environment};
  task.handle().resume();
}

static bool test_requirements_capacity_and_immediates() {
  auto invalid_capacity = m::timer_service_requirements(
      m::timer_service_options{.capacity = 0, .expiry_batch_size = 0});
  CHECK(!invalid_capacity &&
            invalid_capacity.error() == m::resource_errc::insufficient_slots,
        "zero timer capacity rejects");
  auto invalid_resolution = m::timer_service_requirements(
      m::timer_service_options{.capacity = 1,
                               .expiry_batch_size = 1,
                               .resolution_nanoseconds = 999'999u});
  CHECK(!invalid_resolution &&
            invalid_resolution.error() == m::resource_errc::policy_mismatch,
        "sub-millisecond resolution rejects");

  m::io_reactor_options options{};
  options.timers.capacity = 2;
  options.timers.expiry_batch_size = 1;
  auto required = m::io_reactor::requirements(options);
  CHECK(required, "timer reactor requirements");

  void* short_backing = nullptr;
  CHECK(::posix_memalign(&short_backing, required->alignment,
                         required->backing_bytes) == 0,
        "timer short backing allocation");
  auto short_region = m::borrowed_region<m::io_reactor::storage_tag>::try_make(
      short_backing, required->backing_bytes - 1, required->alignment);
  CHECK(short_region, "timer short region shape");
  auto short_prepare = m::io_reactor::try_prepare(*short_region, options);
  CHECK(!short_prepare && short_prepare.error().resource ==
                              m::resource_errc::insufficient_bytes,
        "timer one-byte-short prepare rejects");
  ::free(short_backing);

  void* backing = nullptr;
  CHECK(::posix_memalign(&backing, required->alignment,
                         required->backing_bytes) == 0,
        "timer exact backing allocation");
  auto region = m::borrowed_region<m::io_reactor::storage_tag>::try_make(
      backing, required->backing_bytes, required->alignment);
  CHECK(region, "timer exact region shape");
  {
    auto prepared = m::io_reactor::try_prepare(*region, options);
    CHECK(prepared, "timer exact prepare");
    auto reactor = m::move(*prepared);
    auto plan = reactor.resource_plan();
    CHECK(plan.timer_slots == 2 && plan.timer_heap_entries == 2 &&
              plan.timer_expiry_batch_records == 1 &&
              plan.timer_wake_handles == 0,
          "timer resource formula");

    {
      auto first = reactor.sleep_for(m::timer_duration{5'000'000'000u});
      auto second = reactor.sleep_for(m::timer_duration{5'000'000'000u});
      auto over = reactor.sleep_for(m::timer_duration{5'000'000'000u});
      CHECK(over.await_ready(), "timer one-over ready failure");
      auto over_result = over.await_resume();
      CHECK(over_result.status == m::timer_status::capacity_exhausted &&
                over_result.resource == m::resource_errc::capacity_exhausted,
            "timer one-over typed capacity");
      auto snapshot = reactor.timer_snapshot();
      CHECK(snapshot.current == 2 && snapshot.capacity == 2 &&
                snapshot.high_water == 2 && snapshot.rejections == 1,
            "timer exact capacity telemetry");
    }
    CHECK(reactor.timer_snapshot().current == 0,
          "unawaited timer reservations release");

    auto zero = reactor.sleep_for(m::timer_duration{});
    CHECK(zero.await_ready() && zero.await_resume().elapsed(),
          "zero timer is immediate");
    auto past = reactor.sleep_until(m::monotonic_deadline{});
    CHECK(past.await_ready() && past.await_resume().elapsed(),
          "past timer is immediate");
    auto overflow =
        reactor.sleep_for(m::timer_duration{static_cast<m::uint64_t>(-1)});
    CHECK(overflow.await_ready() && overflow.await_resume().status ==
                                        m::timer_status::invalid_deadline,
          "duration overflow is typed");
    auto now = m::try_monotonic_now();
    auto later = m::try_monotonic_deadline_after(m::timer_duration{1'000'000u});
    CHECK(now && later && later->nanoseconds >= now->nanoseconds + 1'000'000u,
          "checked public monotonic deadline construction");
    auto milliseconds = m::timer_duration::try_from_milliseconds(7);
    CHECK(milliseconds && milliseconds->nanoseconds == 7'000'000u,
          "checked duration conversion");
    auto conversion_overflow =
        m::timer_duration::try_from_microseconds(static_cast<m::uint64_t>(-1));
    CHECK(!conversion_overflow && conversion_overflow.error() ==
                                      m::resource_errc::arithmetic_overflow,
          "checked duration conversion overflow");

    auto reserved_after_stop =
        reactor.sleep_for(m::timer_duration{5'000'000'000u});
    reactor.stop();
    CHECK(!reserved_after_stop.await_ready(),
          "pre-stop reservation retains its operation");
    CHECK(!reserved_after_stop.await_suspend(std::noop_coroutine(), nullptr),
          "pre-stop reservation completes without suspension");
    CHECK(reserved_after_stop.await_resume().status ==
                  m::timer_status::service_stopped &&
              reactor.timer_snapshot().current == 0,
          "pre-stop reservation observes stop and releases");
  }
  ::free(backing);
  return true;
}

static bool test_aggregate_runtime_registration() {
  struct reactor_key {};
  using component = m::runtime_io_reactor_component<reactor_key>;
  using plan_type = m::runtime_plan<component>;
  using runtime_type = typename plan_type::runtime_type;

  component reactor_component{};
  reactor_component.options.timers.capacity = 3;
  reactor_component.options.timers.expiry_batch_size = 2;
  plan_type plan{reactor_component};
  auto required = plan.requirements();
  CHECK(required, "aggregate timer requirements");
  CHECK(required->slot_count >= 3,
        "aggregate requirements include timer slots");

  void* backing = nullptr;
  CHECK(::posix_memalign(&backing, required->alignment,
                         required->backing_bytes) == 0,
        "aggregate timer backing");
  auto region =
      m::borrowed_region<typename runtime_type::storage_tag>::try_make(
          backing, required->backing_bytes, required->alignment,
          m::resource_provenance{0x1601});
  CHECK(region, "aggregate timer region");
  {
    auto prepared = runtime_type::try_prepare(
        *region, plan, m::runtime_resource_budget::exact(*required));
    CHECK(prepared, "aggregate timer prepare");
    auto runtime = m::move(*prepared);
    CHECK(runtime.start(), "aggregate timer start");
    auto& reactor = runtime.get<reactor_key>();
    m::io_env environment = m::make_io_env(reactor.share());
    timer_record record{};
    auto task = make_owned_io_task(reactor, environment, [&] {
      return sleep_for_task(&reactor, m::timer_duration{5'000'000u}, &record);
    });
    CHECK(runtime.seal(), "aggregate timer seal");
    auto snapshot = runtime.component_snapshot<reactor_key>();
    CHECK(snapshot.has_primary && snapshot.has_secondary &&
              snapshot.has_tertiary && snapshot.tertiary.capacity == 3,
          "aggregate exposes timer admission snapshot");
    CHECK(reactor.resource_plan().timer_slots == 3,
          "aggregate reactor retains timer plan");
#ifdef OGI_RUNTIME_TEST_HOOKS
    m::detail::runtime_backing_test_hooks backing_hooks{};
    m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                    &backing_hooks, m::memory_order::release);
#endif
    m::test::task_completion completion;
    start_task(task, environment, completion);
    CHECK(wait_until(&record.completions, 1),
          "sealed aggregate timer completion");
    CHECK(record.result.elapsed(), "sealed aggregate timer result");
    task.join_and_destroy();
    CHECK(runtime.stop(), "aggregate timer stop");
    CHECK(runtime.join(), "aggregate timer join");
#ifdef OGI_RUNTIME_TEST_HOOKS
    m::atomic_store(
        &m::detail::runtime_backing_active_test_hooks,
        static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
        m::memory_order::release);
    CHECK(backing_hooks.map_calls == 0 && backing_hooks.unmap_calls == 0 &&
              backing_hooks.advise_calls == 0 &&
              backing_hooks.residency_calls == 0 &&
              backing_hooks.lock_calls == 0 && backing_hooks.unlock_calls == 0,
          "sealed aggregate timer and stop use no backing wrappers");
#endif
  }
  ::free(backing);
  return true;
}

#ifdef OGI_RUNTIME_TEST_HOOKS
static bool test_clock_failure_is_typed_and_drained() {
  m::io_reactor_options options{};
  options.timers.capacity = 2;
  options.timers.expiry_batch_size = 2;
  m::io_reactor reactor{options};
  m::io_env environment = m::make_io_env(reactor.share());
  m::detail::timer_clock_test_hooks clock_hooks{};
  m::atomic_store(&clock_hooks.now_nanoseconds, m::uint64_t{10'000'000'000u},
                  m::memory_order::release);
  m::atomic_store(&m::detail::timer_clock_active_test_hooks, &clock_hooks,
                  m::memory_order::release);

  timer_record record{};
  auto task = make_owned_io_task(reactor, environment, [&] {
    return sleep_for_task(&reactor, m::timer_duration{1'000'000'000u}, &record);
  });
  m::test::task_completion completion;
  start_task(task, environment, completion);
  auto admitted = wait_for_timer_occupancy(reactor, 1);
  m::atomic_store(&clock_hooks.system_error, EIO, m::memory_order::release);
  auto woke = reactor.try_post(std::noop_coroutine());
  auto completed = wait_until(&record.completions, 1);
  m::atomic_store(&m::detail::timer_clock_active_test_hooks,
                  static_cast<m::detail::timer_clock_test_hooks*>(nullptr),
                  m::memory_order::release);

  CHECK(admitted && woke && completed, "clock failure test made progress");
  CHECK(record.result.status == m::timer_status::clock_failure &&
            record.result.system_error == EIO && record.completions == 1,
        "installed timer reports one clock failure");
  task.join_and_destroy();
  CHECK(reactor.timer_snapshot().current == 0 &&
            reactor.timer_metrics().clock_failures == 1,
        "clock failure drains and releases timer slot");

  m::atomic_store(&clock_hooks.system_error, ERANGE, m::memory_order::release);
  m::atomic_store(&m::detail::timer_clock_active_test_hooks, &clock_hooks,
                  m::memory_order::release);
  auto immediate = reactor.sleep_for(m::timer_duration{1'000'000u});
  m::atomic_store(&m::detail::timer_clock_active_test_hooks,
                  static_cast<m::detail::timer_clock_test_hooks*>(nullptr),
                  m::memory_order::release);
  CHECK(immediate.await_ready(), "clock failure awaitable is immediate");
  auto immediate_result = immediate.await_resume();
  CHECK(immediate_result.status == m::timer_status::clock_failure &&
            immediate_result.system_error == ERANGE,
        "admission clock failure is typed");
  reactor.stop();
  return true;
}

struct stop_thread_context {
  m::io_reactor* reactor{};
  m::size_t returned{};
};

static void* stop_reactor_thread(void* raw) noexcept {
  auto* context = static_cast<stop_thread_context*>(raw);
  context->reactor->stop();
  m::atomic_store(&context->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static bool test_forced_expiry_cancel_stop_winners() {
  constexpr m::uint64_t initial_now = 10'000'000'000u;
  constexpr m::uint64_t due_now = 12'000'000'000u;

  // Remove the due operation from the heap, then hold delivery while a stop
  // callback attempts cancellation.  The already-published expiry must win.
  {
    m::io_reactor_options options{};
    options.timers.capacity = 1;
    options.timers.expiry_batch_size = 1;
    m::io_reactor reactor{options};
    m::stop_source source;
    m::io_env environment = m::make_io_env(reactor.share(), source.get_token());
    m::detail::timer_clock_test_hooks clock{};
    m::atomic_store(&clock.now_nanoseconds, initial_now,
                    m::memory_order::release);
    m::atomic_store(&m::detail::timer_clock_active_test_hooks, &clock,
                    m::memory_order::release);

    timer_record record{};
    auto task = make_owned_io_task(reactor, environment, [&] {
      return sleep_for_task(&reactor, m::timer_duration{1'000'000'000u},
                            &record);
    });
    m::test::task_completion completion;
    start_task(task, environment, completion);
    CHECK(wait_for_timer_occupancy(reactor, 1), "forced expiry timer admitted");

    m::detail::timer_process_test_hooks process{};
    process.stage = m::detail::timer_process_pause_stage::after_collection;
    m::atomic_store(&m::detail::timer_process_active_test_hooks, &process,
                    m::memory_order::release);
    m::atomic_store(&clock.now_nanoseconds, due_now, m::memory_order::release);
    CHECK(reactor.try_post(std::noop_coroutine()),
          "forced expiry wake submitted");
    CHECK(wait_until(&process.entered, 1),
          "forced expiry paused after collection");
    (void)source.request_stop();
    m::atomic_store(&process.release, m::size_t{1}, m::memory_order::release);
    CHECK(wait_until(&process.exited, 1) && wait_until(&record.completions, 1),
          "forced expiry resumed");
    m::atomic_store(&m::detail::timer_process_active_test_hooks,
                    static_cast<m::detail::timer_process_test_hooks*>(nullptr),
                    m::memory_order::release);
    m::atomic_store(&m::detail::timer_clock_active_test_hooks,
                    static_cast<m::detail::timer_clock_test_hooks*>(nullptr),
                    m::memory_order::release);
    CHECK(record.result.status == m::timer_status::expired &&
              record.completions == 1,
          "forced expiry beats cancellation once");
    task.join_and_destroy();
    CHECK(reactor.timer_snapshot().current == 0,
          "forced expiry releases one slot");
    reactor.stop();
  }

  // Hold the reactor after its due-time observation, then cancel while the
  // operation is still pending in the heap.  Cancellation must remove it
  // before expiry collection.
  {
    m::io_reactor_options options{};
    options.timers.capacity = 1;
    options.timers.expiry_batch_size = 1;
    m::io_reactor reactor{options};
    m::stop_source source;
    m::io_env environment = m::make_io_env(reactor.share(), source.get_token());
    m::detail::timer_clock_test_hooks clock{};
    m::atomic_store(&clock.now_nanoseconds, initial_now,
                    m::memory_order::release);
    m::atomic_store(&m::detail::timer_clock_active_test_hooks, &clock,
                    m::memory_order::release);

    timer_record record{};
    auto task = make_owned_io_task(reactor, environment, [&] {
      return sleep_for_task(&reactor, m::timer_duration{1'000'000'000u},
                            &record);
    });
    m::test::task_completion completion;
    start_task(task, environment, completion);
    CHECK(wait_for_timer_occupancy(reactor, 1),
          "forced cancellation timer admitted");

    m::detail::timer_process_test_hooks process{};
    process.stage = m::detail::timer_process_pause_stage::after_clock_read;
    m::atomic_store(&m::detail::timer_process_active_test_hooks, &process,
                    m::memory_order::release);
    m::atomic_store(&clock.now_nanoseconds, due_now, m::memory_order::release);
    CHECK(reactor.try_post(std::noop_coroutine()),
          "forced cancellation wake submitted");
    CHECK(wait_until(&process.entered, 1),
          "forced cancellation paused after clock read");
    (void)source.request_stop();
    m::atomic_store(&process.release, m::size_t{1}, m::memory_order::release);
    CHECK(wait_until(&process.exited, 1) && wait_until(&record.completions, 1),
          "forced cancellation resumed");
    m::atomic_store(&m::detail::timer_process_active_test_hooks,
                    static_cast<m::detail::timer_process_test_hooks*>(nullptr),
                    m::memory_order::release);
    m::atomic_store(&m::detail::timer_clock_active_test_hooks,
                    static_cast<m::detail::timer_clock_test_hooks*>(nullptr),
                    m::memory_order::release);
    CHECK(record.result.status == m::timer_status::cancelled &&
              record.completions == 1,
          "forced cancellation beats expiry once");
    task.join_and_destroy();
    CHECK(reactor.timer_snapshot().current == 0,
          "forced cancellation releases one slot");
    reactor.stop();
  }

  // Hold the same pre-collection boundary while stop runs on another thread.
  // The timer is completed externally so reactor shutdown may close its own
  // destroy lane without taking ownership of the task frame.
  {
    m::io_reactor_options options{};
    options.timers.capacity = 1;
    options.timers.expiry_batch_size = 1;
    m::io_reactor reactor{options};
    m::thread_pool<> pool{1};
    m::io_env environment =
        m::make_io_env(reactor.share(), m::executor_ref{pool});
    m::detail::timer_clock_test_hooks clock{};
    m::atomic_store(&clock.now_nanoseconds, initial_now,
                    m::memory_order::release);
    m::atomic_store(&m::detail::timer_clock_active_test_hooks, &clock,
                    m::memory_order::release);

    timer_record record{};
    auto task = [&] {
      m::test::with_owner_guard owner{pool};
      m::scoped_io_env scoped{environment};
      return sleep_for_task(&reactor, m::timer_duration{1'000'000'000u},
                            &record, &pool);
    }();
    m::test::task_completion completion;
    start_task(task, environment, completion);
    CHECK(wait_for_timer_occupancy(reactor, 1), "forced stop timer admitted");

    m::detail::timer_process_test_hooks process{};
    process.stage = m::detail::timer_process_pause_stage::after_clock_read;
    m::atomic_store(&m::detail::timer_process_active_test_hooks, &process,
                    m::memory_order::release);
    m::atomic_store(&clock.now_nanoseconds, due_now, m::memory_order::release);
    CHECK(reactor.try_post(std::noop_coroutine()),
          "forced stop wake submitted");
    CHECK(wait_until(&process.entered, 1),
          "forced stop paused after clock read");

    stop_thread_context stop_context{&reactor};
    pthread_t stopper{};
    CHECK(::pthread_create(&stopper, nullptr, &stop_reactor_thread,
                           &stop_context) == 0,
          "forced stop thread created");
    CHECK(wait_for_shutdown_cancellations(reactor, 1),
          "forced stop claimed timer");
    m::atomic_store(&process.release, m::size_t{1}, m::memory_order::release);
    CHECK(::pthread_join(stopper, nullptr) == 0, "forced stop thread joined");
    CHECK(wait_until(&process.exited, 1) && wait_until(&record.completions, 1),
          "forced stop resumed");
    m::atomic_store(&m::detail::timer_process_active_test_hooks,
                    static_cast<m::detail::timer_process_test_hooks*>(nullptr),
                    m::memory_order::release);
    m::atomic_store(&m::detail::timer_clock_active_test_hooks,
                    static_cast<m::detail::timer_clock_test_hooks*>(nullptr),
                    m::memory_order::release);
    CHECK(stop_context.returned == 1 &&
              record.result.status == m::timer_status::service_stopped &&
              record.completions == 1,
          "forced stop beats expiry once");
    task.join_and_destroy();
    CHECK(reactor.timer_snapshot().current == 0,
          "forced stop releases one slot");
    pool.stop();
  }
  return true;
}
#endif

static bool test_expiry_drift_and_idle_wait() {
  m::io_reactor_options options{};
  options.timers.capacity = 4;
  options.timers.expiry_batch_size = 2;
  m::io_reactor reactor{options};
  m::io_env environment = m::make_io_env(reactor.share());

#ifdef OGI_RUNTIME_TEST_HOOKS
  m::detail::timer_clock_test_hooks idle_clock{};
  m::atomic_store(&idle_clock.now_nanoseconds, monotonic_nanoseconds(),
                  m::memory_order::release);
  auto waits_before_wake = reactor.timer_metrics().backend_waits;
  m::atomic_store(&m::detail::timer_clock_active_test_hooks, &idle_clock,
                  m::memory_order::release);
  CHECK(reactor.try_post(std::noop_coroutine()), "idle clock probe wake");
  CHECK(wait_for_backend_waits(reactor, waits_before_wake + 1),
        "idle clock probe returned to backend wait");
  m::atomic_store(&m::detail::timer_clock_active_test_hooks,
                  static_cast<m::detail::timer_clock_test_hooks*>(nullptr),
                  m::memory_order::release);
  CHECK(idle_clock.calls == 0, "idle timer path performs no clock read");
#endif

  ::usleep(20'000);
  auto idle_first = reactor.timer_metrics().backend_waits;
  ::usleep(20'000);
  auto idle_second = reactor.timer_metrics().backend_waits;
  CHECK(idle_first >= 1 && idle_second == idle_first,
        "idle reactor remains in one backend wait");

  timer_record record{};
  auto start = monotonic_nanoseconds();
  auto task = make_owned_io_task(reactor, environment, [&] {
    return sleep_for_task(&reactor, m::timer_duration{20'000'000u}, &record);
  });
  m::test::task_completion completion;
  auto allocations_before =
      __atomic_load_n(&global_allocations, __ATOMIC_RELAXED);
  auto deallocations_before =
      __atomic_load_n(&global_deallocations, __ATOMIC_RELAXED);
#ifdef OGI_RUNTIME_TEST_HOOKS
  m::detail::runtime_backing_test_hooks backing_hooks{};
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks, &backing_hooks,
                  m::memory_order::release);
#endif
  start_task(task, environment, completion);
  auto timer_completed = wait_until(&record.completions, 1);
#ifdef OGI_RUNTIME_TEST_HOOKS
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
                  m::memory_order::release);
#endif
  CHECK(timer_completed, "timer expiry completion");
  CHECK(__atomic_load_n(&global_allocations, __ATOMIC_RELAXED) ==
                allocations_before &&
            __atomic_load_n(&global_deallocations, __ATOMIC_RELAXED) ==
                deallocations_before,
        "timer run performs no global allocation or deallocation");
#ifdef OGI_RUNTIME_TEST_HOOKS
  CHECK(backing_hooks.map_calls == 0 && backing_hooks.unmap_calls == 0 &&
            backing_hooks.advise_calls == 0 &&
            backing_hooks.residency_calls == 0 &&
            backing_hooks.lock_calls == 0 && backing_hooks.unlock_calls == 0,
        "timer run performs no backing wrapper call");
#endif
  CHECK(record.result.elapsed(), "timer expiry result");
  CHECK(record.on_reactor == 1, "timer resumes on selected reactor");
  CHECK(record.completed_at >= start + 20'000'000u,
        "timer does not expire before requested duration");
  CHECK(record.completed_at - start < 2'000'000'000u,
        "timer drift remains bounded on idle host");
  task.join_and_destroy();
  auto metrics = reactor.timer_metrics();
  CHECK(metrics.expirations == 1 && metrics.maximum_expiry_batch <= 2 &&
            metrics.backend_waits > idle_second,
        "timer expiry metrics");
  printf(
      "timer measurement: requested_ns=%llu observed_ns=%llu waits=%zu "
      "zero_waits=%zu\n",
      static_cast<unsigned long long>(20'000'000u),
      static_cast<unsigned long long>(record.completed_at - start),
      metrics.backend_waits, metrics.zero_timeout_waits);
  reactor.stop();
  return true;
}

static bool test_cancellation_and_external_executor() {
  {
    m::io_reactor_options options{};
    options.timers.capacity = 2;
    options.timers.expiry_batch_size = 2;
    m::io_reactor reactor{options};
    m::stop_source source;
    m::io_env environment = m::make_io_env(reactor.share(), source.get_token());
    timer_record record{};
    auto task = make_owned_io_task(reactor, environment, [&] {
      return sleep_for_task(&reactor, m::timer_duration{5'000'000'000u},
                            &record);
    });
    m::test::task_completion completion;
    start_task(task, environment, completion);
    CHECK(wait_for_timer_occupancy(reactor, 1), "cancelled timer admitted");
    (void)source.request_stop();
    CHECK(wait_until(&record.completions, 1), "cancelled timer completion");
    CHECK(record.result.status == m::timer_status::cancelled &&
              record.completions == 1,
          "cancelled timer single result");
    task.join_and_destroy();
    CHECK(reactor.timer_snapshot().current == 0,
          "cancelled timer releases one slot");
    reactor.stop();
  }

  {
    m::io_reactor_options options{};
    options.timers.capacity = 2;
    options.timers.expiry_batch_size = 2;
    m::io_reactor reactor{options};
    m::thread_pool<> pool{1};
    m::io_env environment =
        m::make_io_env(reactor.share(), m::executor_ref{pool});
    timer_record record{};
    auto task = [&] {
      m::test::with_owner_guard owner{pool};
      m::scoped_io_env scoped{environment};
      return sleep_for_task(&reactor, m::timer_duration{5'000'000u}, &record,
                            &pool);
    }();
    m::test::task_completion completion;
    start_task(task, environment, completion);
    CHECK(wait_until(&record.completions, 1), "external timer completion");
    CHECK(record.result.elapsed() && record.on_pool == 1 &&
              record.on_reactor == 0,
          "timer resumes on selected external executor");
    task.join_and_destroy();
    reactor.stop();
    pool.stop();
  }
  return true;
}

static bool test_batching_and_cancel_races() {
  constexpr m::size_t count = 8;
  m::io_reactor_options options{};
  options.timers.capacity = count;
  options.timers.expiry_batch_size = 3;
  m::io_reactor reactor{options};
  m::io_env environment = m::make_io_env(reactor.share());
  auto deadline = m::monotonic_deadline{monotonic_nanoseconds() + 30'000'000u};
  timer_record records[count]{};
  m::task<void, m::io_trait> tasks[count]{};
  m::test::task_completion completions[count]{};
  for (m::size_t i = 0; i < count; ++i) {
    tasks[i] = make_owned_io_task(reactor, environment, [&] {
      return sleep_until_task(&reactor, deadline, &records[i]);
    });
    start_task(tasks[i], environment, completions[i]);
  }
  for (m::size_t i = 0; i < count; ++i) {
    CHECK(wait_until(&records[i].completions, 1), "batched timer completion");
    CHECK(records[i].result.elapsed() && records[i].completions == 1,
          "batched timer single expiry");
    tasks[i].join_and_destroy();
  }
  auto metrics = reactor.timer_metrics();
  CHECK(metrics.expirations == count && metrics.maximum_expiry_batch == 3 &&
            metrics.expiry_batches >= 3,
        "planned expiry batching bound");
  printf(
      "timer batching measurement: timers=%zu batch_limit=3 batches=%zu "
      "maximum_batch=%zu\n",
      count, metrics.expiry_batches, metrics.maximum_expiry_batch);

  m::size_t cancelled = 0;
  m::size_t expired = 0;
  for (m::size_t iteration = 0; iteration < 200; ++iteration) {
    m::stop_source source;
    m::io_env race_environment =
        m::make_io_env(reactor.share(), source.get_token());
    timer_record record{};
    auto task = make_owned_io_task(reactor, race_environment, [&] {
      return sleep_for_task(&reactor, m::timer_duration{1'000'000u}, &record);
    });
    m::test::task_completion completion;
    start_task(task, race_environment, completion);
    if ((iteration & 1) != 0) ::sched_yield();
    (void)source.request_stop();
    CHECK(wait_until(&record.completions, 1), "expiry cancel race completion");
    CHECK(record.completions == 1 &&
              (record.result.status == m::timer_status::cancelled ||
               record.result.status == m::timer_status::expired),
          "expiry cancel race single winner");
    if (record.result.status == m::timer_status::cancelled)
      ++cancelled;
    else
      ++expired;
    task.join_and_destroy();
    CHECK(reactor.timer_snapshot().current == 0,
          "expiry cancel race releases one slot");
  }
  CHECK(cancelled + expired == 200, "all expiry cancel races accounted");
  reactor.stop();
  return true;
}

static bool test_stop_and_deadline_composition() {
  {
    m::io_reactor_options options{};
    options.timers.capacity = 2;
    options.timers.expiry_batch_size = 2;
    m::io_reactor reactor{options};
    m::thread_pool<> pool{1};
    m::io_env environment =
        m::make_io_env(reactor.share(), m::executor_ref{pool});
    timer_record record{};
    auto task = [&] {
      m::test::with_owner_guard owner{pool};
      m::scoped_io_env scoped{environment};
      return sleep_for_task(&reactor, m::timer_duration{5'000'000'000u},
                            &record, &pool);
    }();
    m::test::task_completion completion;
    start_task(task, environment, completion);
    reactor.stop();
    CHECK(wait_until(&record.completions, 1), "stop timer completion");
    CHECK(record.result.status == m::timer_status::service_stopped &&
              record.completions == 1,
          "stop wins timer exactly once");
    task.join_and_destroy();
    CHECK(reactor.timer_snapshot().current == 0, "stop releases timer slot");
    pool.stop();
  }

  {
    m::io_reactor_options options{};
    options.timers.capacity = 4;
    options.timers.expiry_batch_size = 4;
    m::io_reactor reactor{options};
    m::io_env environment = m::make_io_env(reactor.share());

    deadline_record fast{};
    auto fast_task = make_owned_io_task(reactor, environment, [&] {
      return fast_deadline_task(&reactor, &fast);
    });
    m::test::task_completion fast_completion;
    start_task(fast_task, environment, fast_completion);
    CHECK(wait_until(&fast.completions, 1), "fast deadline completion");
    CHECK(fast.result && *fast.result == 42, "operation wins deadline race");
    fast_task.join_and_destroy();

    deadline_record absolute{};
    auto absolute_task = make_owned_io_task(reactor, environment, [&] {
      return absolute_deadline_task(&reactor, &absolute);
    });
    m::test::task_completion absolute_completion;
    start_task(absolute_task, environment, absolute_completion);
    CHECK(wait_until(&absolute.completions, 1), "absolute deadline completion");
    CHECK(absolute.result && *absolute.result == 42,
          "operation wins absolute deadline race");
    absolute_task.join_and_destroy();

    void_deadline_record void_result{};
    auto void_task = make_owned_io_task(reactor, environment, [&] {
      return void_deadline_task(&reactor, &void_result);
    });
    m::test::task_completion void_completion;
    start_task(void_task, environment, void_completion);
    CHECK(wait_until(&void_result.completions, 1), "void deadline completion");
    CHECK(void_result.result, "void operation wins timeout race");
    void_task.join_and_destroy();

    deadline_record expired{};
    auto expired_task = make_owned_io_task(reactor, environment, [&] {
      return expiring_deadline_task(&reactor, &expired);
    });
    m::test::task_completion expired_completion;
    start_task(expired_task, environment, expired_completion);
    CHECK(wait_until(&expired.completions, 1), "expiring deadline completion");
    CHECK(!expired.result &&
              expired.result.error().status == m::timer_status::expired,
          "deadline expiry cancels and joins operation");
    expired_task.join_and_destroy();
    CHECK(reactor.timer_snapshot().current == 0,
          "deadline composition releases all timers");

    m::stop_source stop_at_source;
    stop_at_record stop_at{};
    auto deadline =
        m::try_monotonic_deadline_after(m::timer_duration{5'000'000u});
    CHECK(deadline, "stop-at deadline construction");
    auto stop_at_operation = make_owned_io_task(reactor, environment, [&] {
      return stop_at_task(&reactor, *deadline, &stop_at_source, &stop_at);
    });
    m::test::task_completion stop_at_completion;
    start_task(stop_at_operation, environment, stop_at_completion);
    CHECK(wait_until(&stop_at.completions, 1), "stop-at completion");
    CHECK(stop_at.result.elapsed() && stop_at.source_stopped == 1,
          "request_stop_at requests only after expiry");
    stop_at_operation.join_and_destroy();
    reactor.stop();
  }
  return true;
}

static_assert(m::IoAwaitable<m::timer_awaitable>);
static_assert(m::deadline_fanout_frame_count() == 5);

int main() {
  if (!test_timer_metric_saturation()) return EXIT_FAILURE;
  if (!test_requirements_capacity_and_immediates()) return EXIT_FAILURE;
  if (!test_aggregate_runtime_registration()) return EXIT_FAILURE;
#ifdef OGI_RUNTIME_TEST_HOOKS
  if (!test_clock_failure_is_typed_and_drained()) return EXIT_FAILURE;
  if (!test_forced_expiry_cancel_stop_winners()) return EXIT_FAILURE;
#endif
  if (!test_expiry_drift_and_idle_wait()) return EXIT_FAILURE;
  if (!test_cancellation_and_external_executor()) return EXIT_FAILURE;
  if (!test_batching_and_cancel_races()) return EXIT_FAILURE;
  if (!test_stop_and_deadline_composition()) return EXIT_FAILURE;
  puts("PASS: bounded timer service");
  return EXIT_SUCCESS;
}

#endif
