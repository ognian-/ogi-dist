#include <coroutine>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/timer.hpp>
#include <ogi/mman.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace m = ogi;

namespace {

constexpr m::size_t default_iterations = 100'000;
constexpr m::size_t timer_capacity = 64;
constexpr m::uint64_t timer_resolution_ns = 1'000'000;

inline constexpr m::timer_service_options timer_options{
    .capacity = timer_capacity,
    .expiry_batch_size = timer_capacity,
    .resolution_nanoseconds = timer_resolution_ns,
};
inline constexpr auto timer_required =
    m::detail::timer_service::requirements(timer_options);
static_assert(timer_required.has_value());
static_assert(timer_required->alignment <= 4096);

alignas(4096) unsigned char timer_storage[timer_required->backing_bytes];

m::size_t global_allocation_calls{};
m::size_t global_deallocation_calls{};

void note_global_allocation() noexcept {
  m::atomic_fetch_add(&global_allocation_calls, m::size_t{1},
                      m::memory_order::relaxed);
}

void note_global_deallocation() noexcept {
  m::atomic_fetch_add(&global_deallocation_calls, m::size_t{1},
                      m::memory_order::relaxed);
}

void* allocate_global(m::size_t bytes) {
  note_global_allocation();
  auto* result = ::malloc(bytes == 0 ? m::size_t{1} : bytes);
  if (!result) ::abort();
  return result;
}

void* allocate_global_aligned(m::size_t bytes, m::size_t alignment) {
  note_global_allocation();
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* result = nullptr;
  if (::posix_memalign(&result, alignment, bytes == 0 ? m::size_t{1} : bytes) !=
      0)
    ::abort();
  return result;
}

[[noreturn]] void fail(char const* message) noexcept {
  fprintf(stderr, "timer-metric benchmark: %s\n", message);
  ::abort();
}

void require(bool condition, char const* message) noexcept {
  if (!condition) fail(message);
}

m::uint64_t monotonic_nanoseconds() noexcept {
  ::timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0) fail("clock_gettime");
  return static_cast<m::uint64_t>(value.tv_sec) * m::uint64_t{1'000'000'000} +
         static_cast<m::uint64_t>(value.tv_nsec);
}

bool equal(char const* lhs, char const* rhs) noexcept {
  while (*lhs != 0 && *lhs == *rhs) {
    ++lhs;
    ++rhs;
  }
  return *lhs == *rhs;
}

bool starts_with(char const* value, char const* prefix) noexcept {
  while (*prefix != 0) {
    if (*value != *prefix) return false;
    ++value;
    ++prefix;
  }
  return true;
}

m::size_t parse_size(char const* value) noexcept {
  if (!value || *value == 0) return 0;
  m::size_t result = 0;
  while (*value >= '0' && *value <= '9') {
    auto const digit = static_cast<m::size_t>(*value - '0');
    if (result > (~m::size_t{0} - digit) / 10) return 0;
    result = result * 10 + digit;
    ++value;
  }
  return *value == 0 ? result : 0;
}

struct measurement {
  char const* family{};
  m::size_t iterations{};
  m::size_t batch{};
  m::size_t required_bytes{};
  m::size_t supplied_bytes{};
  m::size_t short_rejected{};
  m::uint64_t elapsed_ns{};
  m::size_t completions{};
  m::size_t expired_results{};
  m::size_t cancelled_results{};
  m::size_t metric_expirations{};
  m::size_t metric_cancellations{};
  m::size_t shutdown_cancellations{};
  m::size_t clock_failures{};
  m::size_t expiry_batches{};
  m::size_t maximum_expiry_batch{};
  m::size_t backend_waits{};
  m::size_t zero_timeout_waits{};
  m::size_t wake_requests{};
  m::size_t wake_calls{};
  m::size_t current{};
  m::size_t capacity{};
  m::size_t high_water{};
  m::size_t rejections{};
  m::size_t allocations{};
  m::size_t deallocations{};
  m::size_t maps{};
  m::size_t unmaps{};
  m::size_t advice{};
  m::size_t residency{};
  m::size_t locks{};
  m::size_t unlocks{};
  m::size_t clock_calls{};
  m::size_t checksum{};
};

void count_wake(void* context) noexcept {
  auto* count = static_cast<m::size_t*>(context);
  ++*count;
}

m::size_t expected_checksum(measurement const& value) noexcept {
  return value.required_bytes + value.completions + value.expired_results * 3 +
         value.cancelled_results * 5 + value.metric_expirations * 7 +
         value.metric_cancellations * 11 + value.shutdown_cancellations * 13 +
         value.clock_failures * 17 + value.expiry_batches * 19 +
         value.maximum_expiry_batch * 23 + value.backend_waits * 29 +
         value.zero_timeout_waits * 31 + value.wake_requests * 37 +
         value.wake_calls * 41 + value.capacity * 43 + value.high_water * 47 +
         value.clock_calls * 53;
}

void measure_expiry(m::detail::timer_service& service,
                    m::detail::timer_clock_test_hooks& clock,
                    m::size_t iterations, m::size_t batch,
                    measurement& result) noexcept {
  m::timer_awaitable timers[timer_capacity];
  m::size_t completed = 0;
  m::uint64_t epoch = 1'000'000'000;
  while (completed != iterations) {
    auto const remaining = iterations - completed;
    auto const count = remaining < batch ? remaining : batch;
    auto const deadline = epoch + timer_resolution_ns;
    m::atomic_store(&clock.now_nanoseconds, epoch, m::memory_order::release);
    for (m::size_t i = 0; i < count; ++i) {
      timers[i] = service.sleep_until(m::monotonic_deadline{deadline},
                                      m::executor_ref{});
      require(!timers[i].await_ready(), "one-tick timer was immediate");
      require(timers[i].await_suspend(std::noop_coroutine(), nullptr),
              "one-tick timer did not suspend");
    }
    m::atomic_store(&clock.now_nanoseconds, deadline, m::memory_order::release);
    require(service.process_current() == count,
            "one-tick expiry batch count mismatch");
    for (m::size_t i = 0; i < count; ++i) {
      auto const value = timers[i].await_resume();
      require(value.status == m::timer_status::expired,
              "one-tick timer did not expire");
      ++result.completions;
      ++result.expired_results;
    }
    completed += count;
    epoch += (timer_capacity + 2) * timer_resolution_ns;
  }
}

void measure_cancel_half(m::detail::timer_service& service,
                         m::detail::timer_clock_test_hooks& clock,
                         m::size_t iterations, m::size_t batch,
                         measurement& result) noexcept {
  m::timer_awaitable timers[timer_capacity];
  m::size_t completed = 0;
  m::uint64_t epoch = 10'000'000'000;
  while (completed != iterations) {
    auto const remaining = iterations - completed;
    auto const count = remaining < batch ? remaining : batch;
    require((count & 1) == 0, "cancel-half batch was not even");
    m::stop_source cancellation;
    m::io_env cancelled_environment{
        m::executor_ref{}, m::executor_ref{}, cancellation.get_token(), {}};
    m::atomic_store(&clock.now_nanoseconds, epoch, m::memory_order::release);
    for (m::size_t i = 0; i < count; ++i) {
      auto const deadline = epoch + (i + 1) * timer_resolution_ns;
      timers[i] = service.sleep_until(m::monotonic_deadline{deadline},
                                      m::executor_ref{});
      require(!timers[i].await_ready(), "sparse timer was immediate");
      auto const* environment = (i & 1) == 0 ? &cancelled_environment : nullptr;
      require(timers[i].await_suspend(std::noop_coroutine(), environment),
              "sparse timer did not suspend");
    }
    require(cancellation.request_stop(), "cancel-half request was not new");
    m::atomic_store(&clock.now_nanoseconds, epoch + count * timer_resolution_ns,
                    m::memory_order::release);
    require(service.process_current() == count,
            "cancel-half delivery batch count mismatch");
    for (m::size_t i = 0; i < count; ++i) {
      auto const value = timers[i].await_resume();
      auto const expected =
          (i & 1) == 0 ? m::timer_status::cancelled : m::timer_status::expired;
      require(value.status == expected, "cancel-half result mismatch");
      ++result.completions;
      if (value.status == m::timer_status::cancelled)
        ++result.cancelled_results;
      else
        ++result.expired_results;
    }
    completed += count;
    epoch += (timer_capacity + 2) * timer_resolution_ns;
  }
}

void measure_backend_counts(m::detail::timer_service& service,
                            m::size_t iterations,
                            measurement& result) noexcept {
  for (m::size_t i = 0; i < iterations; ++i) {
    service.record_backend_wait((i & 1) == 0);
    ++result.completions;
  }
}

measurement measure(char const* mode, m::size_t iterations,
                    m::size_t batch) noexcept {
  require(iterations != 0, "iterations must be nonzero");
  require(batch == timer_capacity, "batch must equal the frozen capacity");
  require((iterations & 1) == 0 && (batch & 1) == 0,
          "iterations and batch must be even");

  measurement result{};
  result.family = mode;
  result.iterations = iterations;
  result.batch = batch;
  result.required_bytes = timer_required->backing_bytes;
  result.supplied_bytes = sizeof(timer_storage);

  auto short_region =
      m::borrowed_region<m::timer_service_storage_tag>::try_make(
          timer_storage, sizeof(timer_storage) - 1, timer_required->alignment,
          m::resource_provenance{0x2316});
  require(short_region.has_value(), "one-short region shape rejected");
  auto short_prepare =
      m::detail::timer_service::try_prepare(*short_region, timer_options);
  require(!short_prepare &&
              short_prepare.error() == m::resource_errc::insufficient_bytes,
          "one-short timer backing did not reject exactly");
  result.short_rejected = 1;

  auto region = m::borrowed_region<m::timer_service_storage_tag>::try_make(
      timer_storage, sizeof(timer_storage), timer_required->alignment,
      m::resource_provenance{0x2316});
  require(region.has_value(), "exact timer region shape rejected");
  auto prepared = m::detail::timer_service::try_prepare(*region, timer_options);
  require(prepared.has_value(), "exact timer preparation rejected");

  m::size_t wake_calls = 0;
  m::detail::timer_clock_test_hooks clock{};
  m::atomic_store(&clock.now_nanoseconds, m::uint64_t{1'000'000'000},
                  m::memory_order::release);
  m::detail::runtime_backing_test_hooks backing{};
  backing.deny = 1;

  {
    m::detail::timer_service service{*prepared, &wake_calls, &count_wake};
    m::atomic_store(&m::detail::timer_clock_active_test_hooks, &clock,
                    m::memory_order::release);
    m::atomic_store(&m::detail::runtime_backing_active_test_hooks, &backing,
                    m::memory_order::release);
    auto const allocations_before =
        m::atomic_load(&global_allocation_calls, m::memory_order::relaxed);
    auto const deallocations_before =
        m::atomic_load(&global_deallocation_calls, m::memory_order::relaxed);

    auto const started = monotonic_nanoseconds();
    if (equal(mode, "timer-expiry"))
      measure_expiry(service, clock, iterations, batch, result);
    else if (equal(mode, "timer-cancel-half"))
      measure_cancel_half(service, clock, iterations, batch, result);
    else if (equal(mode, "timer-backend-count"))
      measure_backend_counts(service, iterations, result);
    else
      fail("unknown mode");
    auto const finished = monotonic_nanoseconds();
    result.elapsed_ns = finished - started;

    auto const metrics = service.metrics();
    auto const slots = service.snapshot();
    service.stop();
    result.wake_calls = wake_calls;
    result.metric_expirations = metrics.expirations;
    result.metric_cancellations = metrics.cancellations;
    result.shutdown_cancellations = metrics.shutdown_cancellations;
    result.clock_failures = metrics.clock_failures;
    result.expiry_batches = metrics.expiry_batches;
    result.maximum_expiry_batch = metrics.maximum_expiry_batch;
    result.backend_waits = metrics.backend_waits;
    result.zero_timeout_waits = metrics.zero_timeout_waits;
    result.wake_requests = metrics.wake_requests;
    result.current = slots.current;
    result.capacity = slots.capacity;
    result.high_water = slots.high_water;
    result.rejections = slots.rejections;
    result.clock_calls = m::atomic_load(&clock.calls, m::memory_order::acquire);
    result.allocations =
        m::atomic_load(&global_allocation_calls, m::memory_order::relaxed) -
        allocations_before;
    result.deallocations =
        m::atomic_load(&global_deallocation_calls, m::memory_order::relaxed) -
        deallocations_before;
    result.maps = backing.map_calls;
    result.unmaps = backing.unmap_calls;
    result.advice = backing.advise_calls;
    result.residency = backing.residency_calls;
    result.locks = backing.lock_calls;
    result.unlocks = backing.unlock_calls;
    m::atomic_store(
        &m::detail::runtime_backing_active_test_hooks,
        static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
        m::memory_order::release);
    m::atomic_store(&m::detail::timer_clock_active_test_hooks,
                    static_cast<m::detail::timer_clock_test_hooks*>(nullptr),
                    m::memory_order::release);
  }

  require(result.elapsed_ns != 0, "zero elapsed time");
  require(result.current == 0 && result.rejections == 0,
          "timer slot accounting mismatch");
  require(result.allocations == 0 && result.deallocations == 0,
          "global allocation changed during timer workload");
  require(result.maps == 0 && result.unmaps == 0 && result.advice == 0 &&
              result.residency == 0 && result.locks == 0 && result.unlocks == 0,
          "timer workload acquired or released backing");
  result.checksum = expected_checksum(result);
  return result;
}

int report(measurement const& value) noexcept {
  printf(
      "schema\tfamily\titerations\tbatch\trequired_bytes\t"
      "supplied_bytes\tshort_rejected\telapsed_ns\tns_per_operation\t"
      "completions\texpired_results\tcancelled_results\t"
      "metric_expirations\tmetric_cancellations\tshutdown_cancellations\t"
      "clock_failures\texpiry_batches\tmaximum_expiry_batch\t"
      "backend_waits\tzero_timeout_waits\twake_requests\twake_calls\t"
      "current\tcapacity\thigh_water\trejections\tallocations\t"
      "deallocations\tmap\tunmap\tadvice\tresidency\tlock\tunlock\t"
      "clock_calls\tchecksum\tstatus\n");
  auto const per_operation = static_cast<double>(value.elapsed_ns) /
                             static_cast<double>(value.iterations);
  printf(
      "1\t%s\t%zu\t%zu\t%zu\t%zu\t%zu\t%llu\t%.3f\t%zu\t%zu\t"
      "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t"
      "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t"
      "%zu\t%zu\t%zu\t1\n",
      value.family, value.iterations, value.batch, value.required_bytes,
      value.supplied_bytes, value.short_rejected,
      static_cast<unsigned long long>(value.elapsed_ns), per_operation,
      value.completions, value.expired_results, value.cancelled_results,
      value.metric_expirations, value.metric_cancellations,
      value.shutdown_cancellations, value.clock_failures, value.expiry_batches,
      value.maximum_expiry_batch, value.backend_waits, value.zero_timeout_waits,
      value.wake_requests, value.wake_calls, value.current, value.capacity,
      value.high_water, value.rejections, value.allocations,
      value.deallocations, value.maps, value.unmaps, value.advice,
      value.residency, value.locks, value.unlocks, value.clock_calls,
      value.checksum);
  return 0;
}

}  // namespace

void* operator new(m::size_t bytes) { return allocate_global(bytes); }
void* operator new[](m::size_t bytes) { return allocate_global(bytes); }
void* operator new(m::size_t bytes, const std::nothrow_t&) noexcept {
  return allocate_global(bytes);
}
void* operator new[](m::size_t bytes, const std::nothrow_t&) noexcept {
  return allocate_global(bytes);
}
void* operator new(m::size_t bytes, std::align_val_t alignment) {
  return allocate_global_aligned(bytes, static_cast<m::size_t>(alignment));
}
void* operator new[](m::size_t bytes, std::align_val_t alignment) {
  return allocate_global_aligned(bytes, static_cast<m::size_t>(alignment));
}
void* operator new(m::size_t bytes, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  return allocate_global_aligned(bytes, static_cast<m::size_t>(alignment));
}
void* operator new[](m::size_t bytes, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  return allocate_global_aligned(bytes, static_cast<m::size_t>(alignment));
}

void operator delete(void* value) noexcept {
  note_global_deallocation();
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

int main(int argc, char** argv) {
  char const* mode = nullptr;
  m::size_t iterations = default_iterations;
  m::size_t batch = timer_capacity;
  for (int i = 1; i < argc; ++i) {
    if (starts_with(argv[i], "--iterations="))
      iterations = parse_size(argv[i] + 13);
    else if (starts_with(argv[i], "--batch="))
      batch = parse_size(argv[i] + 8);
    else if (!mode)
      mode = argv[i];
    else
      fail("unexpected argument");
  }
  if (!mode) {
    fprintf(stderr, "usage: %s MODE [--iterations=N] [--batch=64]\n", argv[0]);
    return 2;
  }
  return report(measure(mode, iterations, batch));
}
