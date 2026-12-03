#include <coroutine>
#include <new>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/mman.hpp>
#include <ogi/runtime_storage.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace m = ogi;

namespace {

constexpr m::size_t default_local_iterations = 1'000'000;
constexpr m::size_t default_park_iterations = 100'000;
constexpr m::uint64_t timeout_ns = m::uint64_t{120} * 1'000'000'000;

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
  void* result{};
  if (::posix_memalign(&result, alignment, bytes == 0 ? m::size_t{1} : bytes) !=
      0)
    ::abort();
  return result;
}

struct allocation_snapshot {
  m::size_t allocations{};
  m::size_t deallocations{};

  static allocation_snapshot take() noexcept {
    return {
        m::atomic_load(&global_allocation_calls, m::memory_order::relaxed),
        m::atomic_load(&global_deallocation_calls, m::memory_order::relaxed),
    };
  }
};

struct libc_allocation {
  void* data{};

  explicit libc_allocation(void* value) noexcept : data{value} {}
  libc_allocation(libc_allocation const&) = delete;
  libc_allocation& operator=(libc_allocation const&) = delete;
  ~libc_allocation() { ::free(data); }
};

m::uint64_t now_ns() noexcept {
  timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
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
  m::size_t result{};
  while (*value >= '0' && *value <= '9') {
    auto const digit = static_cast<m::size_t>(*value - '0');
    if (result > (~m::size_t{0} - digit) / 10) return 0;
    result = result * 10 + digit;
    ++value;
  }
  return *value == 0 ? result : 0;
}

bool pin_current_thread(m::size_t cpu) noexcept {
  if (cpu >= static_cast<m::size_t>(CPU_SETSIZE)) return false;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<int>(cpu), &set);
  return ::sched_setaffinity(0, sizeof(set), &set) == 0;
}

bool wait_for_value(m::size_t const* value, m::size_t expected) noexcept {
  auto const start = now_ns();
  while (m::atomic_load(value, m::memory_order::acquire) < expected) {
    if (now_ns() - start > timeout_ns) return false;
    ::sched_yield();
  }
  return true;
}

bool wait_for_futex_waits(m::size_t expected) noexcept {
  auto const start = now_ns();
  while (m::detail::read_futex_test_counters().waits < expected) {
    if (now_ns() - start > timeout_ns) return false;
    ::sched_yield();
  }
  return true;
}

m::uint64_t expected_checksum(m::size_t iterations) noexcept {
  auto lhs = static_cast<m::uint64_t>(iterations);
  auto rhs = lhs + 1;
  if ((lhs & 1) == 0)
    lhs /= 2;
  else
    rhs /= 2;
  return lhs * rhs;
}

class bench_coroutine {
 public:
  struct promise_type;
  using handle_type = std::coroutine_handle<promise_type>;

  struct promise_type {
    bench_coroutine get_return_object() noexcept {
      return bench_coroutine{handle_type::from_promise(*this)};
    }
    std::suspend_always initial_suspend() const noexcept { return {}; }
    std::suspend_always final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    void unhandled_exception() const noexcept { m::trap(); }
  };

 private:
  handle_type handle_{};

  explicit bench_coroutine(handle_type handle) noexcept : handle_{handle} {}

 public:
  bench_coroutine() noexcept = default;
  bench_coroutine(bench_coroutine const&) = delete;
  bench_coroutine& operator=(bench_coroutine const&) = delete;
  bench_coroutine(bench_coroutine&& other) noexcept : handle_{other.handle_} {
    other.handle_ = {};
  }
  bench_coroutine& operator=(bench_coroutine&& other) noexcept {
    if (this != &other) {
      if (handle_) handle_.destroy();
      handle_ = other.handle_;
      other.handle_ = {};
    }
    return *this;
  }
  ~bench_coroutine() {
    if (handle_) handle_.destroy();
  }

  [[nodiscard]] std::coroutine_handle<> handle() const noexcept {
    return handle_;
  }
};

struct probe_state {
  m::size_t done{};
  int cpu{-1};
};

bench_coroutine worker_probe(probe_state* state) {
  state->cpu = ::sched_getcpu();
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
  co_return;
}

using executor_type = m::work_stealing_executor<>;

struct run_state {
  executor_type* executor{};
  m::size_t iterations{};
  m::size_t accepted_posts{};
  m::size_t rejected_posts{};
  m::size_t executions{};
  m::size_t completion_records{};
  m::size_t failed{};
  m::size_t done{};
  m::uint64_t checksum{};
  m::uint64_t finish_ns{};
};

bool counted_post(run_state* state, std::coroutine_handle<> handle) noexcept {
  if (state->executor->try_post(handle)) {
    m::atomic_fetch_add(&state->accepted_posts, m::size_t{1},
                        m::memory_order::relaxed);
    return true;
  }
  m::atomic_fetch_add(&state->rejected_posts, m::size_t{1},
                      m::memory_order::relaxed);
  m::atomic_store(&state->failed, m::size_t{1}, m::memory_order::release);
  return false;
}

struct local_repost_awaitable {
  run_state* state{};

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> handle) const noexcept {
    if (counted_post(state, handle)) return;
    state->finish_ns = now_ns();
    m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
  }
  void await_resume() const noexcept {}
};

bench_coroutine run_local_chain(run_state* state) {
  for (m::size_t i = 0; i < state->iterations; ++i) {
    m::atomic_fetch_add(&state->executions, m::size_t{1},
                        m::memory_order::relaxed);
    state->checksum += static_cast<m::uint64_t>(i) + 1;
    if (i + 1 == state->iterations) {
      state->finish_ns = now_ns();
      m::atomic_store(&state->completion_records, m::size_t{1},
                      m::memory_order::relaxed);
      m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
      co_return;
    }
    co_await local_repost_awaitable{state};
  }
}

bench_coroutine run_park_wake(run_state* state) {
  for (m::size_t i = 0; i < state->iterations; ++i) {
    m::atomic_fetch_add(&state->executions, m::size_t{1},
                        m::memory_order::relaxed);
    m::atomic_fetch_add(&state->completion_records, m::size_t{1},
                        m::memory_order::relaxed);
    state->checksum += static_cast<m::uint64_t>(i) + 1;
    if (i + 1 == state->iterations) {
      state->finish_ns = now_ns();
      m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
      co_return;
    }
    co_await std::suspend_always{};
  }
}

struct measurement {
  char const* family{};
  m::size_t iterations{};
  m::uint64_t elapsed_ns{};
  m::size_t accepted_posts{};
  m::size_t rejected_posts{};
  m::size_t executions{};
  m::size_t completion_records{};
  m::uint64_t checksum{};
  m::uint64_t expected{};
  m::detail::futex_test_snapshot futex{};
  m::size_t allocations{};
  m::size_t deallocations{};
  m::detail::runtime_backing_test_hooks backing{};
  m::size_t backing_bytes{};
  int producer_cpu{-1};
  int worker_cpu{-1};
  bool status{};
};

measurement measure(char const* family, m::size_t iterations,
                    m::size_t producer_cpu, m::size_t worker_cpu) noexcept {
  measurement result{};
  result.family = family;
  result.iterations = iterations;
  result.expected = expected_checksum(iterations);

  if (!pin_current_thread(worker_cpu)) return result;

  m::work_stealing_executor_options options{};
  options.shared_queue_capacity =
      executor_type::minimum_shared_queue_capacity(64);
  options.local_deque_capacity = 64;
  options.local_deque_max_capacity = 64;
  options.thread_inbox_capacity = 64;
  options.spin_count = 1;
  options.threads.stack_bytes = m::size_t{512} << 10;

  auto required = executor_type::requirements(1, options);
  if (!required) return result;
  result.backing_bytes = required->backing_bytes;

  void* storage{};
  if (::posix_memalign(&storage, required->alignment,
                       required->backing_bytes) != 0)
    return result;
  libc_allocation storage_owner{storage};
  auto* bytes = static_cast<unsigned char*>(storage);
  for (m::size_t i = 0; i < required->backing_bytes; ++i) bytes[i] = 0;

  auto region = m::borrowed_region<executor_type::storage_tag>::try_make(
      storage, required->backing_bytes, required->alignment,
      m::resource_provenance{0xe500});
  if (!region) return result;
  auto prepared = executor_type::try_prepare(*region, 1, options);
  if (!prepared) return result;

  {
    auto executor = m::move(*prepared);
    if (!wait_for_futex_waits(1) || !pin_current_thread(producer_cpu)) {
      executor.stop();
      return result;
    }

    probe_state probe{};
    {
      auto probe_task = worker_probe(&probe);
      auto const wait_before = m::detail::read_futex_test_counters().waits;
      if (!executor.try_post(probe_task.handle()) ||
          !wait_for_value(&probe.done, 1) ||
          !wait_for_futex_waits(wait_before + 1)) {
        executor.stop();
        return result;
      }
    }

    result.producer_cpu = ::sched_getcpu();
    result.worker_cpu = probe.cpu;

    run_state state{&executor, iterations};
    auto task = equal(family, "local-chain") ? run_local_chain(&state)
                                             : run_park_wake(&state);

    m::detail::reset_futex_test_counters();
    auto allocation_before = allocation_snapshot::take();
    m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                    &result.backing, m::memory_order::release);
    auto const start = now_ns();

    bool ran = true;
    if (equal(family, "local-chain")) {
      ran = counted_post(&state, task.handle()) &&
            wait_for_value(&state.done, 1) && wait_for_futex_waits(1);
    } else {
      for (m::size_t i = 0; i < iterations && ran; ++i) {
        if (i != 0) ran = wait_for_futex_waits(i);
        if (ran) ran = counted_post(&state, task.handle());
        if (ran) ran = wait_for_value(&state.executions, i + 1);
      }
      if (ran)
        ran =
            wait_for_value(&state.done, 1) && wait_for_futex_waits(iterations);
    }

    if (!ran) {
      executor.stop();
      m::atomic_store(
          &m::detail::runtime_backing_active_test_hooks,
          static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
          m::memory_order::release);
      return result;
    }

    auto allocation_after = allocation_snapshot::take();
    result.futex = m::detail::read_futex_test_counters();
    m::atomic_store(
        &m::detail::runtime_backing_active_test_hooks,
        static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
        m::memory_order::release);

    result.elapsed_ns = state.finish_ns >= start ? state.finish_ns - start : 0;
    result.accepted_posts =
        m::atomic_load(&state.accepted_posts, m::memory_order::acquire);
    result.rejected_posts =
        m::atomic_load(&state.rejected_posts, m::memory_order::acquire);
    result.executions =
        m::atomic_load(&state.executions, m::memory_order::acquire);
    result.completion_records =
        m::atomic_load(&state.completion_records, m::memory_order::acquire);
    result.checksum = state.checksum;
    result.allocations =
        allocation_after.allocations - allocation_before.allocations;
    result.deallocations =
        allocation_after.deallocations - allocation_before.deallocations;

    auto const expected_completions =
        equal(family, "local-chain") ? m::size_t{1} : iterations;
    auto const expected_waits =
        equal(family, "local-chain") ? m::size_t{1} : iterations;
    auto const expected_wakes = expected_waits;
    result.status =
        ran && m::atomic_load(&state.failed, m::memory_order::acquire) == 0 &&
        result.elapsed_ns != 0 && result.accepted_posts == iterations &&
        result.rejected_posts == 0 && result.executions == iterations &&
        result.completion_records == expected_completions &&
        result.checksum == result.expected &&
        result.futex.waits == expected_waits && result.futex.timed_waits == 0 &&
        result.futex.wake_ones == expected_wakes &&
        result.futex.wake_alls == 0 && result.allocations == 0 &&
        result.deallocations == 0 && result.backing.map_calls == 0 &&
        result.backing.unmap_calls == 0 && result.backing.advise_calls == 0 &&
        result.backing.residency_calls == 0 && result.backing.lock_calls == 0 &&
        result.backing.unlock_calls == 0 &&
        result.producer_cpu == static_cast<int>(producer_cpu) &&
        result.worker_cpu == static_cast<int>(worker_cpu);

    executor.stop();
  }
  return result;
}

int report(measurement const& value) noexcept {
  printf(
      "schema\tfamily\titerations\telapsed_ns\tns_per_operation\t"
      "accepted_posts\trejected_posts\texecutions\tcompletion_records\t"
      "checksum\texpected_checksum\tfutex_waits\tfutex_timed_waits\t"
      "futex_wake_ones\tfutex_wake_alls\tallocations\tdeallocations\t"
      "maps\tunmaps\tadvice\tresidency\tlock\tunlock\tbacking_bytes\t"
      "producer_cpu\tworker_cpu\tstatus\n");
  auto const per_operation = value.iterations == 0
                                 ? 0.0
                                 : static_cast<double>(value.elapsed_ns) /
                                       static_cast<double>(value.iterations);
  printf(
      "1\t%s\t%zu\t%llu\t%.3f\t%zu\t%zu\t%zu\t%zu\t%llu\t%llu\t"
      "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t"
      "%zu\t%zu\t%d\t%d\t%d\n",
      value.family, value.iterations,
      static_cast<unsigned long long>(value.elapsed_ns), per_operation,
      value.accepted_posts, value.rejected_posts, value.executions,
      value.completion_records, static_cast<unsigned long long>(value.checksum),
      static_cast<unsigned long long>(value.expected), value.futex.waits,
      value.futex.timed_waits, value.futex.wake_ones, value.futex.wake_alls,
      value.allocations, value.deallocations, value.backing.map_calls,
      value.backing.unmap_calls, value.backing.advise_calls,
      value.backing.residency_calls, value.backing.lock_calls,
      value.backing.unlock_calls, value.backing_bytes, value.producer_cpu,
      value.worker_cpu, value.status ? 1 : 0);
  return value.status ? 0 : 1;
}

void usage(char const* program) noexcept {
  fprintf(stderr,
          "usage: %s local-chain|park-wake [--iterations=N] "
          "[--producer-cpu=N] [--worker-cpu=N]\n",
          program);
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
void operator delete(void* ptr) noexcept {
  note_global_deallocation();
  ::free(ptr);
}
void operator delete[](void* ptr) noexcept {
  note_global_deallocation();
  ::free(ptr);
}
void operator delete(void* ptr, m::size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, m::size_t) noexcept {
  ::operator delete[](ptr);
}
void operator delete(void* ptr, std::align_val_t) noexcept {
  ::operator delete(ptr);
}
void operator delete[](void* ptr, std::align_val_t) noexcept {
  ::operator delete[](ptr);
}
void operator delete(void* ptr, m::size_t, std::align_val_t) noexcept {
  ::operator delete(ptr);
}
void operator delete[](void* ptr, m::size_t, std::align_val_t) noexcept {
  ::operator delete[](ptr);
}

int main(int argc, char** argv) {
  if (argc < 2 ||
      (!equal(argv[1], "local-chain") && !equal(argv[1], "park-wake"))) {
    usage(argv[0]);
    return 2;
  }

  auto iterations = equal(argv[1], "local-chain") ? default_local_iterations
                                                  : default_park_iterations;
  m::size_t producer_cpu{};
  m::size_t worker_cpu{2};
  for (int i = 2; i < argc; ++i) {
    if (starts_with(argv[i], "--iterations="))
      iterations = parse_size(argv[i] + 13);
    else if (starts_with(argv[i], "--producer-cpu="))
      producer_cpu = parse_size(argv[i] + 15);
    else if (starts_with(argv[i], "--worker-cpu="))
      worker_cpu = parse_size(argv[i] + 13);
    else {
      usage(argv[0]);
      return 2;
    }
  }
  if (iterations == 0 || producer_cpu == worker_cpu) {
    usage(argv[0]);
    return 2;
  }
  return report(measure(argv[1], iterations, producer_cpu, worker_cpu));
}
