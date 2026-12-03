#include <coroutine>
#include <errno.h>
#include <new>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/chain.hpp>
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/runtime.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/memory.hpp>
#include <ogi/small_vector.hpp>
#include <ogi/utility.hpp>

#if defined(__linux__) && defined(__x86_64__)
#include <signal.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#endif

namespace m = ogi;

namespace {

constexpr m::size_t latency_capacity = 4096;
constexpr m::size_t frame_class_count = 4;
constexpr m::size_t direct_frame_count = 5;
constexpr m::size_t structured_capacity = 32;
constexpr m::uint64_t nanoseconds_per_second = 1'000'000'000;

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

  [[nodiscard]] static allocation_snapshot take() noexcept {
    return {
        m::atomic_load(&global_allocation_calls, m::memory_order::relaxed),
        m::atomic_load(&global_deallocation_calls, m::memory_order::relaxed),
    };
  }
};

[[noreturn]] void fail(char const* label) noexcept {
  ::fprintf(stderr, "runtime-observability failure: %s\n", label);
  ::abort();
}

void require(bool condition, char const* label) noexcept {
  if (!condition) fail(label);
}

[[nodiscard]] m::uint64_t now_ns() noexcept {
  timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0) fail("clock_gettime");
  return static_cast<m::uint64_t>(value.tv_sec) * nanoseconds_per_second +
         static_cast<m::uint64_t>(value.tv_nsec);
}

[[nodiscard]] bool equal(char const* lhs, char const* rhs) noexcept {
  while (*lhs != 0 && *lhs == *rhs) {
    ++lhs;
    ++rhs;
  }
  return *lhs == *rhs;
}

[[nodiscard]] bool starts_with(char const* value, char const* prefix) noexcept {
  while (*prefix != 0) {
    if (*value != *prefix) return false;
    ++value;
    ++prefix;
  }
  return true;
}

[[nodiscard]] m::size_t parse_size(char const* value) noexcept {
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

void spin_until(m::size_t* value, m::size_t expected,
                char const* label) noexcept {
  auto const start = now_ns();
  while (m::atomic_load(value, m::memory_order::acquire) != expected) {
    if (now_ns() - start > 30 * nanoseconds_per_second) fail(label);
    ::sched_yield();
  }
}

void spin_until_at_least(m::size_t* value, m::size_t expected,
                         char const* label) noexcept {
  auto const start = now_ns();
  while (m::atomic_load(value, m::memory_order::acquire) < expected) {
    if (now_ns() - start > 30 * nanoseconds_per_second) fail(label);
    ::sched_yield();
  }
}

struct usage_snapshot {
  long minor_faults{};
  long major_faults{};
  long maximum_rss{};

  [[nodiscard]] static usage_snapshot take() noexcept {
    rusage usage{};
    if (::getrusage(RUSAGE_SELF, &usage) != 0) fail("getrusage");
    return {usage.ru_minflt, usage.ru_majflt, usage.ru_maxrss};
  }
};

struct free_on_exit {
  void* pointer{};
  explicit free_on_exit(void* value) noexcept : pointer{value} {}
  free_on_exit(free_on_exit const&) = delete;
  free_on_exit& operator=(free_on_exit const&) = delete;
  ~free_on_exit() noexcept { ::free(pointer); }
};

void sort_samples(m::uint64_t* values, m::size_t count) noexcept {
  for (m::size_t gap = count / 2; gap != 0; gap /= 2) {
    for (m::size_t i = gap; i < count; ++i) {
      auto value = values[i];
      auto j = i;
      while (j >= gap && values[j - gap] > value) {
        values[j] = values[j - gap];
        j -= gap;
      }
      values[j] = value;
    }
  }
}

[[nodiscard]] m::uint64_t percentile(m::uint64_t const* values, m::size_t count,
                                     m::size_t numerator) noexcept {
  if (count == 0) return 0;
  auto rank = (count * numerator + 99) / 100;
  if (rank == 0) rank = 1;
  if (rank > count) rank = count;
  return values[rank - 1];
}

[[nodiscard]] m::size_t mix_container_checksum(m::size_t checksum, int value,
                                               m::size_t index) noexcept {
  auto word = static_cast<m::uint64_t>(static_cast<m::uint32_t>(value));
  word ^= static_cast<m::uint64_t>(index) * 0x9e3779b97f4a7c15ull;
  auto mixed = static_cast<m::uint64_t>(checksum) ^ word;
  mixed *= 0x100000001b3ull;
  return static_cast<m::size_t>(mixed);
}

struct evidence_row {
  char const* record{};
  char const* epoch{};
  char const* name{};
  m::size_t metrics_enabled{};
  m::size_t iterations{};
  m::uint64_t elapsed_ns{};
  double operations_per_second{};
  m::uint64_t p50_ns{};
  m::uint64_t p95_ns{};
  m::uint64_t p99_ns{};
  m::size_t current{};
  m::size_t capacity{};
  m::size_t high_water{};
  m::size_t rejections{};
  m::size_t failures{};
  m::size_t fallbacks{};
  m::size_t planned_capacity{};
  m::size_t margin{};
  m::size_t bound{};
  m::size_t violations{};
  m::size_t allocations{};
  m::size_t deallocations{};
  m::size_t maps{};
  m::size_t unmaps{};
  m::size_t advice{};
  long minor_faults{};
  long major_faults{};
  long maximum_rss{};
  m::size_t checksum{};
  m::size_t status{};
  m::size_t error{};
  m::size_t stage{};
  m::size_t budget{};
  m::size_t lane{};
  m::size_t fallback_lane{};
  m::size_t recovered{};
  m::size_t resource_mappings{};
  m::size_t resource_syscalls{};
  double margin_percent{};
};

void print_header() noexcept {
  ::printf(
      "schema\trecord\tepoch\tname\tmetrics_enabled\titerations\t"
      "elapsed_ns\toperations_per_second\tp50_ns\tp95_ns\tp99_ns\t"
      "current\tcapacity\thigh_water\trejections\tfailures\tfallbacks\t"
      "planned_capacity\tmargin\tbound\tviolations\tallocations\t"
      "deallocations\tmaps\tunmaps\tadvice\tminor_faults\tmajor_faults\t"
      "maximum_rss\tchecksum\tstatus\terror\tstage\tbudget\tlane\t"
      "fallback_lane\trecovered\tresource_mappings\tresource_syscalls\t"
      "margin_percent\n");
}

void print_row(evidence_row const& row) noexcept {
  ::printf(
      "1\t%s\t%s\t%s\t%zu\t%zu\t%llu\t%.3f\t%llu\t%llu\t%llu\t"
      "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t"
      "%zu\t%zu\t%zu\t%zu\t%ld\t%ld\t%ld\t%zu\t%zu\t%zu\t%zu\t%zu\t"
      "%zu\t%zu\t%zu\t%zu\t%zu\t%.6f\n",
      row.record, row.epoch, row.name, row.metrics_enabled, row.iterations,
      static_cast<unsigned long long>(row.elapsed_ns),
      row.operations_per_second, static_cast<unsigned long long>(row.p50_ns),
      static_cast<unsigned long long>(row.p95_ns),
      static_cast<unsigned long long>(row.p99_ns), row.current, row.capacity,
      row.high_water, row.rejections, row.failures, row.fallbacks,
      row.planned_capacity, row.margin, row.bound, row.violations,
      row.allocations, row.deallocations, row.maps, row.unmaps, row.advice,
      row.minor_faults, row.major_faults, row.maximum_rss, row.checksum,
      row.status, row.error, row.stage, row.budget, row.lane, row.fallback_lane,
      row.recovered, row.resource_mappings, row.resource_syscalls,
      row.margin_percent);
}

struct compute_key {};
struct reactor_key {};
struct frames_key {};
struct algorithm_workspace_key {};
struct parallel_key {};
struct scope_key {};
struct group_key {};
struct channel_key {};
struct strand_key {};

using compute_component = m::runtime_work_stealing_component<compute_key>;
using reactor_component = m::runtime_io_reactor_component<reactor_key>;
using frames_component = m::runtime_frame_domain_component<frames_key>;
using algorithm_workspace_component =
    m::runtime_resource_component<algorithm_workspace_key>;
using parallel_component =
    m::runtime_parallel_for_component<parallel_key, frames_key,
                                      m::planned_cpu_trait>;
using scope_component =
    m::runtime_task_scope_component<scope_key, compute_key, frames_key,
                                    m::planned_cpu_trait>;
using group_component =
    m::runtime_task_group_component<int, group_key, compute_key, frames_key,
                                    m::planned_cpu_trait>;
using channel_component = m::runtime_channel_component<int, channel_key>;
using strand_component =
    m::runtime_strand_component<strand_key, compute_key, 8>;
using plan_type =
    m::runtime_plan<compute_component, reactor_component, frames_component,
                    algorithm_workspace_component, parallel_component,
                    scope_component, group_component, channel_component,
                    strand_component>;
using runtime_type = typename plan_type::runtime_type;

inline constexpr m::frame_class_options frame_classes[frame_class_count]{
    {256, 16, 64},
    {1024, 16, 64},
    {4096, 256, 4096},
    {16384, 16, 4096},
};

[[nodiscard]] m::work_stealing_executor_options executor_options(
    bool metrics) noexcept {
  m::work_stealing_executor_options options{};
  options.shared_queue_capacity =
      compute_component::object_type::minimum_shared_queue_capacity(1024);
  options.local_deque_capacity = 64;
  options.local_deque_max_capacity = 64;
  options.thread_inbox_capacity = 64;
  options.threads.stack_bytes = m::size_t{512} << 10;
  options.collect_metrics = metrics;
  return options;
}

[[nodiscard]] m::io_reactor_options io_options(bool metrics) noexcept {
  m::io_reactor_options options{};
  options.post_queue_capacity = m::io_reactor::minimum_post_queue_capacity(256);
  options.event_batch_size = 16;
  options.descriptor_capacity = 8;
  options.operation_capacity = 16;
  options.timers.capacity = 32;
  options.timers.expiry_batch_size = 8;
  options.threads.stack_bytes = m::size_t{512} << 10;
  options.collect_metrics = metrics;
  return options;
}

[[nodiscard]] plan_type make_plan(bool metrics) noexcept {
  m::frame_domain_options frames{};
  frames.classes = frame_classes;
  frames.class_count = frame_class_count;
  frames.oversize_policy = m::frame_oversize_policy::reject;
  frames.reservation_capacity = 5;

  m::resource_requirements algorithm_workspace{
      .backing_bytes = 256 * 1024,
      .committed_bytes = 256 * 1024,
      .object_count = 1,
      .slot_count = 24'576,
      .alignment = 64,
  };
  m::strand_options strand{};
  strand.drain_frame_bytes = 8192;
  strand.drain_frame_alignment = 4096;
  return plan_type{
      compute_component{2, executor_options(metrics)},
      reactor_component{io_options(metrics)},
      frames_component{frames},
      algorithm_workspace_component{algorithm_workspace},
      parallel_component{structured_capacity, 4096},
      scope_component{
          {.child_capacity = structured_capacity, .maximum_frame_bytes = 4096}},
      group_component{
          {.child_capacity = structured_capacity, .maximum_frame_bytes = 4096}},
      channel_component{{.capacity = 64, .capture_waiter_executor = true}},
      strand_component{strand},
  };
}

[[nodiscard]] plan_type make_overload_plan() noexcept {
  auto compute = executor_options(true);
  compute.local_deque_capacity = 4;
  compute.local_deque_max_capacity = 4;
  compute.thread_inbox_capacity = 2;
  auto reactor = io_options(true);
  reactor.event_batch_size = 1;
  reactor.descriptor_capacity = 2;
  reactor.operation_capacity = 1;
  reactor.timers.capacity = 2;
  reactor.timers.expiry_batch_size = 1;
  m::frame_domain_options frames{};
  frames.classes = frame_classes;
  frames.class_count = frame_class_count;
  frames.oversize_policy = m::frame_oversize_policy::reject;
  frames.reservation_capacity = 4;
  m::resource_requirements algorithm_workspace{
      .backing_bytes = 4096,
      .committed_bytes = 4096,
      .object_count = 1,
      .slot_count = 16,
      .alignment = 64,
  };
  m::strand_options strand{};
  strand.drain_frame_bytes = 8192;
  strand.drain_frame_alignment = 4096;
  return plan_type{
      compute_component{2, compute},
      reactor_component{reactor},
      frames_component{frames},
      algorithm_workspace_component{algorithm_workspace},
      parallel_component{2, 4096},
      scope_component{{.child_capacity = 2, .maximum_frame_bytes = 4096}},
      group_component{{.child_capacity = 2, .maximum_frame_bytes = 4096}},
      channel_component{{.capacity = 2, .capture_waiter_executor = true}},
      strand_component{strand},
  };
}

struct edge_state {
  m::size_t stop{};
  m::size_t ready{1};
  m::size_t completions{};
  m::size_t done{};
};

struct strand_state {
  m::size_t stop{};
  m::size_t ready{1};
  m::size_t completions{};
  m::size_t done{};
};

struct strand_suspend {
  strand_state* state{};
  [[nodiscard]] bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<>) const noexcept {
    // The coroutine is fully suspended before await_suspend publishes ready,
    // so the producer may safely submit this one persistent frame again.
    m::atomic_store(&state->ready, m::size_t{1}, m::memory_order::release);
  }
  void await_resume() const noexcept {}
};

m::task<void, m::planned_cpu_trait> strand_loop(strand_state* state) {
  while (m::atomic_load(&state->stop, m::memory_order::acquire) == 0) {
    m::atomic_fetch_add(&state->completions, m::size_t{1},
                        m::memory_order::release);
    co_await strand_suspend{state};
  }
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
}

struct edge_suspend {
  edge_state* state{};
  [[nodiscard]] bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<>) const noexcept {
    m::atomic_store(&state->ready, m::size_t{1}, m::memory_order::release);
  }
  void await_resume() const noexcept {}
};

m::task<void, m::planned_cpu_trait> edge_loop(edge_state* state) {
  for (;;) {
    m::atomic_fetch_add(&state->completions, m::size_t{1},
                        m::memory_order::release);
    if (m::atomic_load(&state->stop, m::memory_order::acquire) != 0) break;
    co_await edge_suspend{state};
  }
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
}

struct socket_state {
  m::size_t stop{};
  m::size_t peer_stop{};
  m::size_t transactions{};
  m::size_t scalar_transactions{};
  m::size_t vector_transactions{};
  m::size_t transferred_bytes{};
  m::size_t failures{};
  m::size_t checksum{};
  m::size_t done{};
  int peer_fd{-1};
};

void* echo_peer(void* raw) noexcept {
  auto* state = static_cast<socket_state*>(raw);
  unsigned char bytes[256]{};
  while (m::atomic_load(&state->peer_stop, m::memory_order::acquire) == 0) {
    auto count = ::read(state->peer_fd, bytes, sizeof(bytes));
    if (count > 0) {
      ssize_t written{};
      while (written < count) {
        auto result = ::write(state->peer_fd, bytes + written,
                              static_cast<m::size_t>(count - written));
        if (result > 0) {
          written += result;
          continue;
        }
        if (result < 0 && errno == EINTR) continue;
        if (result < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          ::sched_yield();
          continue;
        }
        m::atomic_fetch_add(&state->failures, m::size_t{1},
                            m::memory_order::release);
        return nullptr;
      }
      continue;
    }
    if (count < 0 && errno == EINTR) continue;
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      ::sched_yield();
      continue;
    }
    if (count == 0) return nullptr;
    m::atomic_fetch_add(&state->failures, m::size_t{1},
                        m::memory_order::release);
    return nullptr;
  }
  return nullptr;
}

m::task<void, m::planned_io_trait> socket_loop(
    m::async_file_descriptor* descriptor, socket_state* state) {
  unsigned char first = 0x31;
  unsigned char second = 0x72;
  while (m::atomic_load(&state->stop, m::memory_order::acquire) == 0) {
    m::size_t transferred{};
    if ((state->transactions & 1u) == 0) {
      auto write_result = co_await descriptor->write_some(m::const_buffer{
          reinterpret_cast<m::byte const*>(&first), m::size_t{1}});
      if (!write_result || write_result.get<0>() == 0) {
        m::atomic_fetch_add(&state->failures, m::size_t{1},
                            m::memory_order::release);
        break;
      }
      transferred = write_result.get<0>();
      auto read_result = co_await descriptor->read_some(
          m::mutable_buffer{reinterpret_cast<m::byte*>(&first), transferred});
      if (!read_result || read_result.get<0>() != transferred) {
        m::atomic_fetch_add(&state->failures, m::size_t{1},
                            m::memory_order::release);
        break;
      }
      m::atomic_fetch_add(&state->scalar_transactions, m::size_t{1},
                          m::memory_order::relaxed);
    } else {
      m::const_buffer output[2]{
          {reinterpret_cast<m::byte const*>(&first), m::size_t{1}},
          {reinterpret_cast<m::byte const*>(&second), m::size_t{1}},
      };
      auto write_result = co_await descriptor->writev(
          m::span<m::const_buffer const>{output, 2});
      if (!write_result || write_result.get<0>() == 0) {
        m::atomic_fetch_add(&state->failures, m::size_t{1},
                            m::memory_order::release);
        break;
      }
      transferred = write_result.get<0>();
      m::mutable_buffer input[2]{
          {reinterpret_cast<m::byte*>(&first), m::size_t{1}},
          {reinterpret_cast<m::byte*>(&second), m::size_t{1}},
      };
      auto read_result = co_await descriptor->readv(
          m::span<m::mutable_buffer const>{input, 2});
      if (!read_result || read_result.get<0>() != transferred) {
        m::atomic_fetch_add(&state->failures, m::size_t{1},
                            m::memory_order::release);
        break;
      }
      m::atomic_fetch_add(&state->vector_transactions, m::size_t{1},
                          m::memory_order::relaxed);
    }
    m::atomic_fetch_add(&state->checksum,
                        static_cast<m::size_t>(first) + second + transferred,
                        m::memory_order::relaxed);
    m::atomic_fetch_add(&state->transferred_bytes, transferred,
                        m::memory_order::relaxed);
    m::atomic_fetch_add(&state->transactions, m::size_t{1},
                        m::memory_order::release);
  }
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
}

struct timer_loop_state {
  m::size_t stop{};
  m::size_t expirations{};
  m::size_t failures{};
  m::size_t done{};
};

struct timer_cancellation_state {
  m::size_t cancelled{};
  m::size_t failures{};
  m::size_t done{};
};

m::task<void, m::planned_io_trait> timer_loop(m::io_reactor* reactor,
                                              timer_loop_state* state) {
  while (m::atomic_load(&state->stop, m::memory_order::acquire) == 0) {
    auto result = co_await reactor->sleep_for(m::timer_duration{1'000'000});
    if (!result.elapsed()) {
      m::atomic_fetch_add(&state->failures, m::size_t{1},
                          m::memory_order::release);
      break;
    }
    m::atomic_fetch_add(&state->expirations, m::size_t{1},
                        m::memory_order::release);
  }
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
}

m::task<void, m::planned_io_trait> timer_cancellation_child(
    m::io_reactor* reactor, timer_cancellation_state* state) {
  auto result = co_await reactor->sleep_for(
      m::timer_duration{10 * nanoseconds_per_second});
  if (result.status == m::timer_status::cancelled)
    m::atomic_fetch_add(&state->cancelled, m::size_t{1},
                        m::memory_order::relaxed);
  else
    m::atomic_fetch_add(&state->failures, m::size_t{1},
                        m::memory_order::relaxed);
  m::atomic_fetch_add(&state->done, m::size_t{1}, m::memory_order::release);
}

m::task<void, m::planned_cpu_trait> scope_child(m::size_t* count) {
  m::atomic_fetch_add(count, m::size_t{1}, m::memory_order::release);
  co_return;
}

m::task<int, m::planned_cpu_trait> group_child(m::size_t index,
                                               m::size_t* count) {
  m::atomic_fetch_add(count, m::size_t{1}, m::memory_order::release);
  co_return static_cast<int>(index * 3 + 1);
}

struct int_range {
  int* first{};
  int* last{};
  [[nodiscard]] int* begin() const noexcept { return first; }
  [[nodiscard]] int* end() const noexcept { return last; }
};

struct parallel_state {
  int values[128]{};
  m::size_t processed{};
  m::size_t failures{};
  m::size_t done{};
};

m::task<void, m::planned_cpu_trait> parallel_root(
    compute_component::object_type& executor,
    m::runtime_parallel_for_resources<m::planned_cpu_trait>& resources,
    parallel_state* state) {
  m::planned_parallel_for_options options{};
  options.maximum_forks = resources.maximum_forks();
  options.chunk_size = 4;
  auto result = co_await m::try_parallel_for<m::planned_cpu_trait>(
      executor, resources.frames(), resources.workspace(),
      int_range{state->values, state->values + 128},
      [state](int& value) {
        ++value;
        m::atomic_fetch_add(&state->processed, m::size_t{1},
                            m::memory_order::relaxed);
      },
      options);
  if (!result)
    m::atomic_fetch_add(&state->failures, m::size_t{1},
                        m::memory_order::release);
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
}

struct gate_state {
  m::size_t release{};
  m::size_t started{};
  m::size_t done{};
};

m::task<void, m::planned_cpu_trait> blocking_cpu_task(gate_state* state) {
  m::atomic_fetch_add(&state->started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    ::sched_yield();
  m::atomic_fetch_add(&state->done, m::size_t{1}, m::memory_order::release);
  co_return;
}

m::task<void, m::planned_cpu_trait> blocking_scope_child(gate_state* state) {
  m::atomic_fetch_add(&state->started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    ::sched_yield();
  m::atomic_fetch_add(&state->done, m::size_t{1}, m::memory_order::release);
  co_return;
}

m::task<int, m::planned_cpu_trait> blocking_group_child(m::size_t index,
                                                        gate_state* state) {
  m::atomic_fetch_add(&state->started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    ::sched_yield();
  m::atomic_fetch_add(&state->done, m::size_t{1}, m::memory_order::release);
  co_return static_cast<int>(index + 41);
}

struct local_overload_state {
  m::work_stealing_post_result excess{};
  m::resource_snapshot local_before{};
  m::resource_snapshot shared_before{};
  m::resource_snapshot local_after{};
  m::resource_snapshot shared_after{};
  m::size_t failures{};
  m::size_t done{};
};

m::task<void, m::planned_cpu_trait> fill_local_and_shared(
    compute_component::object_type* executor, local_overload_state* state) {
  auto initial = executor->snapshot();
  auto const local_per_worker = initial.local_deques.capacity / initial.workers;
  for (m::size_t i = 0; i < local_per_worker; ++i) {
    auto admitted = executor->try_post_result(std::noop_coroutine());
    if (!admitted ||
        admitted.accepted_lane != m::work_stealing_post_lane::local_deque)
      ++state->failures;
  }
  for (m::size_t i = 0; i < initial.shared_queue.capacity; ++i) {
    auto admitted = executor->try_post_result(std::noop_coroutine());
    if (!admitted ||
        admitted.accepted_lane != m::work_stealing_post_lane::shared_queue ||
        admitted.fallback_from != m::work_stealing_post_lane::local_deque)
      ++state->failures;
  }
  auto before = executor->snapshot();
  state->local_before = before.local_deques;
  state->shared_before = before.shared_queue;
  state->excess = executor->try_post_result(std::noop_coroutine());
  auto after = executor->snapshot();
  state->local_after = after.local_deques;
  state->shared_after = after.shared_queue;
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
  co_return;
}

void wait_executor_empty(compute_component::object_type& executor,
                         char const* label) noexcept {
  auto const start = now_ns();
  for (;;) {
    auto snapshot = executor.snapshot();
    if (snapshot.shared_queue.current == 0 &&
        snapshot.local_deques.current == 0 && snapshot.inboxes.current == 0)
      return;
    if (now_ns() - start > 30 * nanoseconds_per_second) fail(label);
    ::sched_yield();
  }
}

struct io_wait_state {
  int system_error{};
  m::resource_errc resource{m::resource_errc::none};
  m::size_t done{};
};

m::task<void, m::planned_io_trait> wait_readable_task(
    m::async_file_descriptor* descriptor, io_wait_state* state) {
  auto result = co_await descriptor->wait_readable();
  state->system_error = result.ec;
  state->resource = result.resource;
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
}

struct parallel_overload_state {
  int values[3]{};
  m::parallel_for_error error{};
  m::size_t processed{};
  m::size_t done{};
};

m::task<void, m::planned_cpu_trait> parallel_overload_root(
    compute_component::object_type* executor,
    m::runtime_parallel_for_resources<m::planned_cpu_trait>* resources,
    parallel_overload_state* state, m::size_t count) {
  m::planned_parallel_for_options options{};
  options.maximum_forks = resources->maximum_forks();
  options.chunk_size = 1;
  auto result = co_await m::try_parallel_for<m::planned_cpu_trait>(
      *executor, resources->frames(), resources->workspace(),
      int_range{state->values, state->values + count},
      [state](int& value) {
        ++value;
        m::atomic_fetch_add(&state->processed, m::size_t{1},
                            m::memory_order::relaxed);
      },
      options);
  if (!result) state->error = result.error();
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
}

[[nodiscard]] bool all_bytes_equal(void const* memory, m::size_t bytes,
                                   unsigned char value) noexcept {
  auto const* data = static_cast<unsigned char const*>(memory);
  for (m::size_t i = 0; i < bytes; ++i)
    if (data[i] != value) return false;
  return true;
}

#if defined(__linux__) && defined(__x86_64__)
constexpr unsigned long trace_magic_first = 0x4f474931ul;
constexpr unsigned long trace_magic_last = 0x5345414cul;
void trace_marker(unsigned long phase) noexcept {
  static constexpr char begin[] = "OGI_TRACE_BEGIN\n";
  static constexpr char end[] = "OGI_TRACE_END\n";
  auto const* text = phase == 1 ? begin : end;
  auto const bytes = phase == 1 ? sizeof(begin) - 1 : sizeof(end) - 1;
  (void)::write(STDERR_FILENO, text, bytes);
  (void)::syscall(SYS_prctl, PR_GET_DUMPABLE, trace_magic_first, phase,
                  trace_magic_last, 0ul);
}
#else
void trace_marker(unsigned long) noexcept {}
#endif

[[nodiscard]] char const* resource_name(
    m::runtime_observed_resource resource) noexcept {
  using resource_type = m::runtime_observed_resource;
  switch (resource) {
    case resource_type::executor_shared_queue:
      return "executor_shared_queue";
    case resource_type::executor_local_deques:
      return "executor_local_deques";
    case resource_type::executor_inboxes:
      return "executor_inboxes";
    case resource_type::executor_destroy_fast_lanes:
      return "executor_destroy_fast_lanes";
    case resource_type::executor_destroy_waiter_lanes:
      return "executor_destroy_waiter_lanes";
    case resource_type::reactor_post_queue:
      return "reactor_post_queue";
    case resource_type::reactor_destroy_queue:
      return "reactor_destroy_queue";
    case resource_type::reactor_descriptors:
      return "reactor_descriptors";
    case resource_type::reactor_operations:
      return "reactor_operations";
    case resource_type::reactor_timers:
      return "reactor_timers";
    case resource_type::reactor_duplicated_descriptors:
      return "reactor_duplicated_descriptors";
    case resource_type::reactor_backend_registry:
      return "reactor_backend_registry";
    case resource_type::static_reservations:
      return "static_reservations";
    case resource_type::frame_domains:
      return "frame_domains";
    case resource_type::parallel_workspaces:
      return "parallel_workspaces";
    case resource_type::task_scopes:
      return "task_scopes";
    case resource_type::task_groups:
      return "task_groups";
    case resource_type::channels:
      return "channels";
    case resource_type::strands:
      return "strands";
    case resource_type::count:
      break;
  }
  return "invalid";
}

[[nodiscard]] m::resource_snapshot resource_value(
    m::runtime_observability_snapshot const& snapshot,
    m::runtime_observed_resource resource) noexcept {
  using resource_type = m::runtime_observed_resource;
  switch (resource) {
    case resource_type::executor_shared_queue:
      return snapshot.executors.shared_queue;
    case resource_type::executor_local_deques:
      return snapshot.executors.local_deques;
    case resource_type::executor_inboxes:
      return snapshot.executors.inboxes;
    case resource_type::executor_destroy_fast_lanes:
      return snapshot.executors.destroy_fast_lanes;
    case resource_type::executor_destroy_waiter_lanes:
      return snapshot.executors.destroy_waiter_lanes;
    case resource_type::reactor_post_queue:
      return snapshot.reactors.post_queue;
    case resource_type::reactor_destroy_queue:
      return snapshot.reactors.destroy_queue;
    case resource_type::reactor_descriptors:
      return snapshot.reactors.descriptors;
    case resource_type::reactor_operations:
      return snapshot.reactors.operations;
    case resource_type::reactor_timers:
      return snapshot.reactors.timers;
    case resource_type::reactor_duplicated_descriptors:
      return snapshot.reactors.duplicated_descriptors;
    case resource_type::reactor_backend_registry:
      return snapshot.reactors.backend_registry;
    case resource_type::static_reservations:
      return snapshot.static_reservations;
    case resource_type::frame_domains:
      return snapshot.frame_domains;
    case resource_type::parallel_workspaces:
      return snapshot.parallel_workspaces;
    case resource_type::task_scopes:
      return snapshot.task_scopes;
    case resource_type::task_groups:
      return snapshot.task_groups;
    case resource_type::channels:
      return snapshot.channels;
    case resource_type::strands:
      return snapshot.strands;
    case resource_type::count:
      break;
  }
  return {};
}

void report_observation(m::runtime_observability_snapshot const& snapshot,
                        char const* epoch, bool metrics) noexcept {
  for (m::size_t i = 0; i < m::runtime_observed_resource_count; ++i) {
    auto const resource = static_cast<m::runtime_observed_resource>(i);
    auto const value = resource_value(snapshot, resource);
    auto const& plan = snapshot.resource_plan(resource);
    print_row({
        .record = "resource",
        .epoch = epoch,
        .name = resource_name(resource),
        .metrics_enabled = metrics ? 1u : 0u,
        .current = value.current,
        .capacity = value.capacity,
        .high_water = value.high_water,
        .rejections = value.rejections,
        .failures = value.failures,
        .fallbacks = value.fallbacks,
        .planned_capacity = plan.planned_capacity,
        .margin = plan.high_water_margin(),
        .bound = static_cast<m::size_t>(plan.high_water_bound),
        .violations = plan.violations,
        .status = plan.within_plan() ? 1u : 0u,
        .resource_mappings = value.mappings,
        .resource_syscalls = value.syscalls,
        .margin_percent = plan.planned_capacity == 0
                              ? 0.0
                              : static_cast<double>(plan.high_water_margin()) *
                                    100.0 /
                                    static_cast<double>(plan.planned_capacity),
    });
  }
}

struct run_result {
  struct latency_sample {
    m::size_t sequence{};
    m::uint64_t elapsed_ns{};
  };

  m::resource_requirements planned{};
  m::runtime_observability_snapshot steady{};
  m::runtime_observability_snapshot final{};
  m::frame_class_snapshot frame_classes[frame_class_count]{};
  m::detail::runtime_backing_test_hooks backing{};
  allocation_snapshot allocations_before{};
  allocation_snapshot allocations_after{};
  allocation_snapshot allocations_after_release{};
  usage_snapshot usage_before{};
  usage_snapshot usage_after{};
  m::uint64_t elapsed_ns{};
  latency_sample samples[latency_capacity]{};
  m::size_t sample_count{};
  m::size_t sample_seen{};
  m::size_t iterations{};
  m::size_t completed_operations{};
  m::size_t checksum{};
  m::size_t container_checksum{};
  m::size_t container_expected_checksum{};
  m::size_t algorithm_workspace_used{};
  m::size_t algorithm_workspace_capacity{};
  m::size_t io_transactions{};
  m::size_t socket_scalar_transactions{};
  m::size_t socket_vector_transactions{};
  m::size_t socket_transferred_bytes{};
  m::size_t socket_checksum{};
  m::size_t timer_expirations{};
  m::size_t timer_storm_cancellations{};
  m::size_t timer_storm_rejections{};
  m::size_t scope_completions{};
  m::size_t group_completions{};
  m::size_t parallel_completions{};
  m::size_t strand_completions{};
};

[[nodiscard]] run_result run_steady(bool metrics, m::size_t seconds,
                                    bool markers) noexcept {
  run_result result{};
  auto plan = make_plan(metrics);
  auto required_plan = plan.requirements();
  require(required_plan.has_value(), "aggregate requirements");
  result.planned = *required_plan;
  auto allocation_alignment = required_plan->alignment;
  if (allocation_alignment < sizeof(void*))
    allocation_alignment = sizeof(void*);
  void* backing{};
  require(::posix_memalign(&backing, allocation_alignment,
                           required_plan->backing_bytes) == 0,
          "aggregate backing allocation");
  free_on_exit backing_owner{backing};
  auto region = m::borrowed_region<plan_type::storage_tag>::try_make(
      backing, required_plan->backing_bytes, required_plan->alignment,
      m::resource_provenance{0x2301});
  require(region.has_value(), "aggregate region");
  auto prepared = runtime_type::try_prepare(
      *region, plan, m::runtime_resource_budget::exact(*required_plan));
  require(prepared.has_value(), "aggregate prepare");
  require(prepared->start().has_value(), "aggregate start");

  auto& executor = prepared->template get<compute_key>();
  auto& reactor = prepared->template get<reactor_key>();
  auto& frames = prepared->template get<frames_key>();
  auto& parallel = prepared->template get<parallel_key>();
  auto& scope = prepared->template get<scope_key>();
  auto& group = prepared->template get<group_key>();
  auto& channel = prepared->template get<channel_key>();
  auto& strand = prepared->template get<strand_key>();
  auto& algorithm_workspace = prepared->template get<algorithm_workspace_key>();

  auto direct_frames = frames.try_reserve(direct_frame_count, 16384);
  require(direct_frames.has_value(), "direct frame reservation");
  auto cancellation_frames =
      frames.try_reserve(io_options(metrics).timers.capacity, 4096);
  require(cancellation_frames.has_value(), "timer cancellation frames");

  using algorithm_allocator = m::bump_allocator<32>;
  auto algorithm_bytes = m::writable_memory<32>{
      algorithm_workspace.data(),
      static_cast<m::uint32_t>(algorithm_workspace.size())};
  algorithm_allocator allocator{algorithm_bytes};
  result.algorithm_workspace_capacity = allocator.capacity();
  m::small_vector<int, 0, algorithm_allocator> large_vector{allocator};
  m::chain<int, algorithm_allocator> churn_chain{allocator};
  int expected_large_vector[16'384]{};
  int expected_churn_chain[8192]{};
  require(large_vector.try_reserve(16'384).has_value(), "large vector reserve");
  require(churn_chain.try_reserve(8192).has_value(), "chain reserve");
  for (m::size_t i = 0; i < 16'384; ++i) {
    require(large_vector.try_push_back_no_grow(static_cast<int>(i)).has_value(),
            "large vector fill");
    expected_large_vector[i] = static_cast<int>(i);
  }
  for (m::size_t i = 0; i < 8192; ++i) {
    require(
        churn_chain.try_emplace_back_no_grow(static_cast<int>(i)).has_value(),
        "chain fill");
    expected_churn_chain[i] = static_cast<int>(i);
  }

  int sockets[2]{-1, -1};
  require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                       sockets) == 0,
          "socketpair");
  auto descriptor_result =
      m::async_file_descriptor::try_adopt(reactor, sockets[0]);
  require(descriptor_result.has_value(), "planned descriptor admission");
  sockets[0] = -1;
  m::async_file_descriptor descriptor{m::move(*descriptor_result)};

  edge_state edge{};
  strand_state strand_work{};
  socket_state socket{};
  socket.peer_fd = sockets[1];
  timer_loop_state timer{};
  parallel_state parallel_work{};
  m::task<void, m::planned_cpu_trait> edge_task;
  m::task<void, m::planned_cpu_trait> strand_task;
  m::task<void, m::planned_io_trait> socket_task;
  m::task<void, m::planned_io_trait> timer_task;
  m::task<void, m::planned_cpu_trait> parallel_task;
  m::io_env environment{
      m::executor_ref{reactor}, m::executor_ref{executor}, {}, {}};
  {
    m::detail::current_owner_guard owner{m::executor_ref{executor}};
    m::scoped_frame_reservation frame_scope{*direct_frames};
    edge_task = edge_loop(&edge);
    strand_task = strand_loop(&strand_work);
    parallel_task = parallel_root(executor, parallel, &parallel_work);
  }
  {
    m::detail::current_owner_guard owner{m::executor_ref{reactor}};
    m::scoped_frame_reservation frame_scope{*direct_frames};
    m::scoped_io_env io_scope{environment};
    socket_task = socket_loop(&descriptor, &socket);
    timer_task = timer_loop(&reactor, &timer);
  }
  require(
      edge_task && strand_task && socket_task && timer_task && parallel_task,
      "planned workload frames");
  auto edge_handle = edge_task.release();
  auto strand_handle = strand_task.release();
  auto socket_handle = socket_task.release();
  auto timer_handle = timer_task.release();
  auto parallel_handle = parallel_task.release();

  auto peer_stack_bytes = m::size_t{512} << 10;
  void* peer_stack{};
  require(::posix_memalign(&peer_stack, 4096, peer_stack_bytes) == 0,
          "peer stack allocation");
  pthread_attr_t peer_attributes{};
  require(::pthread_attr_init(&peer_attributes) == 0, "peer attr init");
  require(::pthread_attr_setstack(&peer_attributes, peer_stack,
                                  peer_stack_bytes) == 0,
          "peer attr stack");
  pthread_t peer{};
  require(::pthread_create(&peer, &peer_attributes, &echo_peer, &socket) == 0,
          "peer create");
  require(::pthread_attr_destroy(&peer_attributes) == 0, "peer attr destroy");

  require(prepared->seal().has_value(), "aggregate seal");
  if (markers) trace_marker(1);
  m::atomic_store(&result.backing.deny, m::uint8_t{1},
                  m::memory_order::release);
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  &result.backing, m::memory_order::release);
  result.allocations_before = allocation_snapshot::take();
  result.usage_before = usage_snapshot::take();

  auto const start = now_ns();
  auto const deadline =
      start + static_cast<m::uint64_t>(seconds) * nanoseconds_per_second;

  require(reactor.try_post(socket_handle), "socket task post");
  require(reactor.try_post(timer_handle), "timer task post");
  require(executor.try_post(parallel_handle), "parallel root post");

  for (m::size_t i = 0; i < scope.capacity(); ++i) {
    auto admitted =
        scope.try_spawn([&] { return scope_child(&result.scope_completions); });
    require(admitted.has_value(), "scope fanout admission");
  }
  auto group_admitted = m::try_runtime_when_all(group, [&](m::size_t index) {
    return group_child(index, &result.group_completions);
  });
  require(group_admitted.has_value(), "group fanout admission");
  scope.join();
  group.join();
  spin_until(&parallel_work.done, 1, "parallel completion");
  require(parallel_work.failures == 0 && parallel_work.processed == 128,
          "parallel result");
  result.parallel_completions = parallel_work.processed;
  for (m::size_t i = 0; i < structured_capacity; ++i) {
    auto value = group.take_result(i);
    require(value.has_value() && *value == static_cast<int>(i * 3 + 1),
            "group result");
  }

  m::uint64_t random = 0x9e3779b97f4a7c15ull;
  m::uint64_t sample_random = 0xd1b54a32d192ed03ull;
  while (now_ns() < deadline) {
    auto expected =
        m::atomic_load(&edge.completions, m::memory_order::acquire) + 1;
    m::atomic_store(&edge.ready, m::size_t{0}, m::memory_order::release);
    auto const edge_start = now_ns();
    auto admission = executor.try_post_result(edge_handle);
    require(admission.has_value(), "steady edge admission");
    spin_until(&edge.ready, 1, "steady edge suspension");
    spin_until_at_least(&edge.completions, expected, "steady edge completion");
    auto const edge_finish = now_ns();
    auto const latency = edge_finish - edge_start;
    ++result.sample_seen;
    if (result.sample_count < latency_capacity) {
      result.samples[result.sample_count++] = {result.sample_seen, latency};
    } else {
      sample_random ^= sample_random << 13;
      sample_random ^= sample_random >> 7;
      sample_random ^= sample_random << 17;
      auto const slot =
          static_cast<m::size_t>(sample_random % result.sample_seen);
      if (slot < latency_capacity)
        result.samples[slot] = {result.sample_seen, latency};
    }

    int value = static_cast<int>(result.iterations);
    auto sent = channel.try_send(value);
    require(sent.has_value(), "steady channel send");
    auto received = channel.receive();
    require(!received.await_suspend(std::noop_coroutine()),
            "steady channel receive ready");
    auto received_value = received.await_resume();
    require(!received_value.closed && received_value.value == value,
            "steady channel value");
    auto const strand_expected =
        m::atomic_load(&strand_work.completions, m::memory_order::acquire) + 1;
    m::atomic_store(&strand_work.ready, m::size_t{0}, m::memory_order::release);
    require(strand.try_post_result(strand_handle).has_value(),
            "steady strand post");
    spin_until(&strand_work.ready, 1, "steady strand suspension");
    require(m::atomic_load(&strand_work.completions,
                           m::memory_order::acquire) == strand_expected,
            "steady strand exactly-once completion");

    random ^= random << 13;
    random ^= random >> 7;
    random ^= random << 17;
    auto const vector_index =
        static_cast<m::size_t>(random % large_vector.size());
    large_vector[vector_index] ^= static_cast<int>(random);
    expected_large_vector[vector_index] ^= static_cast<int>(random);
    auto const replacement = large_vector.back();
    auto const expected_replacement = expected_large_vector[16'383];
    large_vector.pop_back();
    require(large_vector.try_push_back_no_grow(replacement + 1).has_value(),
            "large vector no-grow churn");
    expected_large_vector[16'383] = expected_replacement + 1;
    auto const chain_index =
        static_cast<m::size_t>((random >> 17) % churn_chain.size());
    auto chain_position = churn_chain.iter_at(chain_index);
    *chain_position ^= static_cast<int>(random >> 32);
    expected_churn_chain[chain_index] ^= static_cast<int>(random >> 32);

    if ((result.iterations & 255u) == 0) {
      auto immediate = reactor.sleep_for(m::timer_duration{});
      require(immediate.await_ready() && immediate.await_resume().elapsed(),
              "immediate timer");
      {
        auto cancelled =
            reactor.sleep_for(m::timer_duration{10 * nanoseconds_per_second});
        require(!cancelled.await_ready(), "future timer reservation");
      }
    }
    if ((result.iterations & 4095u) == 0) {
      int churn[2]{-1, -1};
      require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                           0, churn) == 0,
              "descriptor churn socketpair");
      auto admitted = m::async_file_descriptor::try_adopt(reactor, churn[0]);
      require(admitted.has_value(), "descriptor churn admission");
      churn[0] = -1;
      admitted->reset();
      require(::close(churn[1]) == 0, "descriptor churn peer close");
    }
    ++result.iterations;
  }
  while (strand.pending_snapshot().current != 0) ::sched_yield();
  auto const finish = now_ns();
  result.elapsed_ns = finish - start;
  result.io_transactions =
      m::atomic_load(&socket.transactions, m::memory_order::acquire);
  result.timer_expirations =
      m::atomic_load(&timer.expirations, m::memory_order::acquire);
  // A mixed cycle is complete only after its task edge, channel round trip,
  // strand dispatch, and fixed-capacity container churn have all drained.
  // Independent I/O, timer, and one-shot fanout completions are reported as
  // separate workload families rather than folded into a synthetic weight.
  result.completed_operations = result.iterations;
  result.algorithm_workspace_used = allocator.used();
  result.strand_completions =
      m::atomic_load(&strand_work.completions, m::memory_order::acquire);
  require(result.strand_completions == result.iterations,
          "steady strand completion count");

  m::size_t actual_container_checksum = 0xcbf29ce484222325ull;
  m::size_t expected_container_checksum = 0xcbf29ce484222325ull;
  for (m::size_t i = 0; i < large_vector.size(); ++i) {
    actual_container_checksum =
        mix_container_checksum(actual_container_checksum, large_vector[i], i);
    expected_container_checksum = mix_container_checksum(
        expected_container_checksum, expected_large_vector[i], i);
  }
  m::size_t final_chain_index{};
  for (auto value : churn_chain) {
    actual_container_checksum =
        mix_container_checksum(actual_container_checksum, value,
                               large_vector.size() + final_chain_index);
    expected_container_checksum = mix_container_checksum(
        expected_container_checksum, expected_churn_chain[final_chain_index],
        large_vector.size() + final_chain_index);
    ++final_chain_index;
  }
  require(final_chain_index == 8192 &&
              actual_container_checksum == expected_container_checksum,
          "container churn final-state oracle");
  result.container_checksum = actual_container_checksum;
  result.container_expected_checksum = expected_container_checksum;

  m::atomic_store(&edge.stop, m::size_t{1}, m::memory_order::release);
  m::atomic_store(&edge.ready, m::size_t{0}, m::memory_order::release);
  require(executor.try_post_result(edge_handle).has_value(),
          "edge shutdown post");
  spin_until(&edge.done, 1, "edge shutdown");
  m::atomic_store(&strand_work.stop, m::size_t{1}, m::memory_order::release);
  m::atomic_store(&strand_work.ready, m::size_t{0}, m::memory_order::release);
  require(strand.try_post_result(strand_handle).has_value(),
          "strand shutdown post");
  spin_until(&strand_work.done, 1, "strand shutdown");
  m::atomic_store(&socket.stop, m::size_t{1}, m::memory_order::release);
  m::atomic_store(&timer.stop, m::size_t{1}, m::memory_order::release);
  spin_until(&socket.done, 1, "socket shutdown");
  spin_until(&timer.done, 1, "timer shutdown");
  require(socket.failures == 0 && timer.failures == 0, "steady async results");
  auto const socket_transactions =
      m::atomic_load(&socket.transactions, m::memory_order::acquire);
  auto const scalar_transactions =
      m::atomic_load(&socket.scalar_transactions, m::memory_order::acquire);
  auto const vector_transactions =
      m::atomic_load(&socket.vector_transactions, m::memory_order::acquire);
  auto const transferred_bytes =
      m::atomic_load(&socket.transferred_bytes, m::memory_order::acquire);
  auto const socket_checksum =
      m::atomic_load(&socket.checksum, m::memory_order::acquire);
  require(scalar_transactions + vector_transactions == socket_transactions &&
              scalar_transactions == (socket_transactions + 1) / 2 &&
              vector_transactions == socket_transactions / 2 &&
              socket_checksum == socket_transactions * 0xa3 + transferred_bytes,
          "socket exactly-once accounting");
  result.socket_scalar_transactions = scalar_transactions;
  result.socket_vector_transactions = vector_transactions;
  result.socket_transferred_bytes = transferred_bytes;
  result.socket_checksum = socket_checksum;
  for (m::size_t i = 0; i < 128; ++i)
    require(parallel_work.values[i] == 1, "parallel exactly-once element");

  auto timer_quiet_start = now_ns();
  while (reactor.timer_snapshot().current != 0) {
    if (now_ns() - timer_quiet_start > 30 * nanoseconds_per_second)
      fail("timer pre-storm drain");
    ::sched_yield();
  }
  auto const timer_before_storm = reactor.timer_snapshot();
  auto const metrics_before_storm = reactor.timer_metrics();
  require(timer_before_storm.current == 0 && timer_before_storm.capacity <= 32,
          "timer storm capacity");
  auto const storm_count = timer_before_storm.capacity;
  m::stop_source cancellation_source;
  m::io_env cancellation_environment{m::executor_ref{reactor},
                                     m::executor_ref{executor},
                                     cancellation_source.get_token(),
                                     {}};
  timer_cancellation_state cancellation_state{};
  m::task<void, m::planned_io_trait> cancellation_tasks[32];
  {
    m::detail::current_owner_guard owner{m::executor_ref{reactor}};
    m::scoped_frame_reservation frame_scope{*cancellation_frames};
    m::scoped_io_env io_scope{cancellation_environment};
    for (m::size_t i = 0; i < storm_count; ++i)
      cancellation_tasks[i] =
          timer_cancellation_child(&reactor, &cancellation_state);
  }
  for (m::size_t i = 0; i < storm_count; ++i)
    require(cancellation_tasks[i] &&
                reactor.try_post(cancellation_tasks[i].release()),
            "timer storm task admission");
  timer_quiet_start = now_ns();
  while (reactor.timer_snapshot().current != storm_count) {
    if (now_ns() - timer_quiet_start > 30 * nanoseconds_per_second)
      fail("timer storm active fill");
    ::sched_yield();
  }
  auto const timer_full = reactor.timer_snapshot();
  require(timer_full.current == timer_full.capacity, "timer storm exact fill");
  auto timer_excess =
      reactor.sleep_for(m::timer_duration{10 * nanoseconds_per_second});
  require(timer_excess.await_ready(), "timer storm one-over ready");
  auto timer_excess_result = timer_excess.await_resume();
  require(
      timer_excess_result.status == m::timer_status::capacity_exhausted &&
          timer_excess_result.resource == m::resource_errc::capacity_exhausted,
      "timer storm typed rejection");
  require(cancellation_source.request_stop(), "timer storm stop request");
  spin_until(&cancellation_state.done, storm_count,
             "timer storm cancellation completion");
  require(cancellation_state.cancelled == storm_count &&
              cancellation_state.failures == 0 &&
              reactor.timer_snapshot().current == 0,
          "timer storm cancellation results");
  auto const timer_after_storm = reactor.timer_snapshot();
  auto const metrics_after_storm = reactor.timer_metrics();
  result.timer_storm_cancellations =
      metrics_after_storm.cancellations - metrics_before_storm.cancellations;
  result.timer_storm_rejections =
      timer_after_storm.rejections - timer_before_storm.rejections;
  require(result.timer_storm_cancellations == storm_count &&
              result.timer_storm_rejections == 1 &&
              timer_after_storm.high_water == timer_after_storm.capacity,
          "timer storm exact accounting");

  descriptor.reset();
  m::atomic_store(&socket.peer_stop, m::size_t{1}, m::memory_order::release);
  require(::pthread_join(peer, nullptr) == 0, "peer join");
  require(::close(sockets[1]) == 0, "peer close");
  sockets[1] = -1;
  result.steady = prepared->observability_snapshot();
  require(result.steady.validation.within_plan(), "steady plan validation");
  for (m::size_t i = 0; i < frame_class_count; ++i) {
    auto one = frames.class_snapshot(i);
    require(one.has_value(), "frame class observation");
    result.frame_classes[i] = *one;
  }
  require(prepared->stop().has_value(), "aggregate stop");
  require(prepared->join().has_value(), "aggregate join");
  result.final = prepared->observability_snapshot();
  require(result.final.validation.within_plan(), "final plan validation");
  if (markers) trace_marker(2);
  result.usage_after = usage_snapshot::take();
  result.allocations_after = allocation_snapshot::take();
  require(result.backing.map_calls == 0 && result.backing.unmap_calls == 0 &&
              result.backing.advise_calls == 0 &&
              result.backing.residency_calls == 0 &&
              result.backing.lock_calls == 0 &&
              result.backing.unlock_calls == 0,
          "sealed backing calls");
  require(result.allocations_after.allocations ==
                  result.allocations_before.allocations &&
              result.allocations_after.deallocations ==
                  result.allocations_before.deallocations,
          "sealed global allocation calls");
  result.checksum = result.container_checksum + result.io_transactions +
                    result.timer_expirations + result.scope_completions +
                    result.group_completions + result.parallel_completions;

  // Drop every reference into caller backing before destroying the aggregate.
  // This is a distinct wrapper-release epoch; the external backing itself is
  // freed only after the hook and allocation deltas have been captured.
  environment = {};
  cancellation_environment = {};
  *direct_frames = m::frame_reservation{};
  *cancellation_frames = m::frame_reservation{};
  prepared = {};
  result.allocations_after_release = allocation_snapshot::take();
  require(result.backing.map_calls == 0 && result.backing.unmap_calls == 0 &&
              result.backing.advise_calls == 0,
          "wrapper release backing calls");
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
                  m::memory_order::release);
  ::free(peer_stack);
  return result;
}

void report_run(run_result& result, bool metrics) noexcept {
  m::uint64_t sorted_samples[latency_capacity]{};
  for (m::size_t i = 0; i < result.sample_count; ++i)
    sorted_samples[i] = result.samples[i].elapsed_ns;
  sort_samples(sorted_samples, result.sample_count);
  auto const rate = result.elapsed_ns == 0
                        ? 0.0
                        : static_cast<double>(result.completed_operations) *
                              static_cast<double>(nanoseconds_per_second) /
                              static_cast<double>(result.elapsed_ns);
  print_header();
  print_row({
      .record = "summary",
      .epoch = "steady",
      .name = "mixed_runtime",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.completed_operations,
      .elapsed_ns = result.elapsed_ns,
      .operations_per_second = rate,
      .p50_ns = percentile(sorted_samples, result.sample_count, 50),
      .p95_ns = percentile(sorted_samples, result.sample_count, 95),
      .p99_ns = percentile(sorted_samples, result.sample_count, 99),
      .allocations = result.allocations_after.allocations -
                     result.allocations_before.allocations,
      .deallocations = result.allocations_after.deallocations -
                       result.allocations_before.deallocations,
      .maps = result.backing.map_calls,
      .unmaps = result.backing.unmap_calls,
      .advice = result.backing.advise_calls,
      .minor_faults =
          result.usage_after.minor_faults - result.usage_before.minor_faults,
      .major_faults =
          result.usage_after.major_faults - result.usage_before.major_faults,
      .maximum_rss =
          result.usage_after.maximum_rss - result.usage_before.maximum_rss,
      .checksum = result.checksum,
      .status = 1,
  });
  print_row({
      .record = "release",
      .epoch = "wrapper_release",
      .name = "borrowed_runtime_wrapper",
      .metrics_enabled = metrics ? 1u : 0u,
      .allocations = result.allocations_after_release.allocations -
                     result.allocations_after.allocations,
      .deallocations = result.allocations_after_release.deallocations -
                       result.allocations_after.deallocations,
      .maps = result.backing.map_calls,
      .unmaps = result.backing.unmap_calls,
      .advice = result.backing.advise_calls,
      .status = 1,
  });
  print_row({
      .record = "workload",
      .epoch = "steady",
      .name = "socket_transactions",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.io_transactions,
      .checksum = result.io_transactions,
      .status = result.io_transactions != 0,
  });
  print_row({
      .record = "workload",
      .epoch = "steady",
      .name = "container_large_data_churn",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.iterations * 4,
      .current = result.container_expected_checksum,
      .checksum = result.container_checksum,
      .status = result.container_checksum == result.container_expected_checksum,
  });
  print_row({
      .record = "workload",
      .epoch = "steady",
      .name = "strand_exactly_once",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.iterations,
      .current = result.iterations,
      .checksum = result.strand_completions,
      .status = result.strand_completions == result.iterations,
  });
  print_row({
      .record = "workload",
      .epoch = "final",
      .name = "socket_scalar_transactions",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.socket_scalar_transactions,
      .checksum = result.socket_checksum,
      .status = 1,
  });
  print_row({
      .record = "workload",
      .epoch = "final",
      .name = "socket_vector_transactions",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.socket_vector_transactions,
      .checksum = result.socket_transferred_bytes,
      .status = 1,
  });
  print_row({
      .record = "workload",
      .epoch = "steady",
      .name = "timer_expirations",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.timer_expirations,
      .checksum = result.timer_expirations,
      .status = result.timer_expirations != 0,
  });
  print_row({
      .record = "workload",
      .epoch = "steady",
      .name = "structured_fanout",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.scope_completions + result.group_completions +
                    result.parallel_completions,
      .checksum = result.scope_completions * 3 + result.group_completions * 5 +
                  result.parallel_completions * 7,
      .status = result.scope_completions == 32 &&
                result.group_completions == 32 &&
                result.parallel_completions == 128,
  });
  print_row({
      .record = "workload",
      .epoch = "cancellation",
      .name = "timer_storm",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.timer_storm_cancellations,
      .rejections = result.timer_storm_rejections,
      .status = result.timer_storm_cancellations == 32 &&
                result.timer_storm_rejections == 1,
  });
  auto requirement_row = [metrics](char const* name, m::size_t planned,
                                   m::size_t actual) noexcept {
    auto const within = actual == planned;
    auto const margin = actual <= planned ? planned - actual : 0;
    print_row({
        .record = "plan",
        .epoch = "prepared",
        .name = name,
        .metrics_enabled = metrics ? 1u : 0u,
        .current = actual,
        .planned_capacity = planned,
        .margin = margin,
        .violations = within ? 0u : 1u,
        .status = within ? 1u : 0u,
        .margin_percent = planned == 0 ? 0.0
                                       : static_cast<double>(margin) * 100.0 /
                                             static_cast<double>(planned),
    });
  };
  auto const& lifecycle = result.steady.lifecycle;
  requirement_row("backing_bytes", result.planned.backing_bytes,
                  lifecycle.actual.backing_bytes);
  requirement_row("virtual_bytes", result.planned.virtual_bytes,
                  lifecycle.actual.virtual_bytes);
  requirement_row("committed_bytes", result.planned.committed_bytes,
                  lifecycle.actual.committed_bytes);
  requirement_row("metadata_bytes", result.planned.metadata_bytes,
                  lifecycle.actual.metadata_bytes);
  requirement_row("stack_bytes", result.planned.stack_bytes,
                  lifecycle.actual.stack_bytes);
  requirement_row("object_count", result.planned.object_count,
                  lifecycle.actual.object_count);
  requirement_row("slot_count", result.planned.slot_count,
                  lifecycle.actual.slot_count);
  requirement_row("internal_kernel_handles",
                  result.planned.internal_kernel_handles,
                  lifecycle.actual.internal_kernel_handles);
  requirement_row("external_kernel_admissions",
                  result.planned.external_kernel_admissions,
                  lifecycle.actual.external_kernel_admissions);
  requirement_row("admitted_slots", result.planned.slot_count,
                  lifecycle.admitted.slots);
  requirement_row("admitted_internal_kernel_handles",
                  result.planned.internal_kernel_handles,
                  lifecycle.admitted.internal_kernel_handles);
  requirement_row("admitted_external_kernel_admissions",
                  result.planned.external_kernel_admissions,
                  lifecycle.admitted.external_kernel_admissions);
  requirement_row("supplied_backing_bytes", result.planned.backing_bytes,
                  lifecycle.supplied_backing_bytes);
  print_row({
      .record = "lifecycle",
      .epoch = "steady",
      .name = "runtime_state",
      .metrics_enabled = metrics ? 1u : 0u,
      .current = static_cast<m::size_t>(lifecycle.state),
      .capacity = static_cast<m::size_t>(m::runtime_lifecycle_state::sealed),
      .high_water = lifecycle.active_components,
      .planned_capacity = runtime_type::component_count,
      .margin = lifecycle.unused_backing_bytes,
      .checksum = lifecycle.seal_generation,
      .status = lifecycle.state == m::runtime_lifecycle_state::sealed &&
                lifecycle.caller_backed &&
                lifecycle.active_components == runtime_type::component_count,
  });
  print_row({
      .record = "lifecycle",
      .epoch = "final",
      .name = "observation_epoch",
      .metrics_enabled = metrics ? 1u : 0u,
      .current = static_cast<m::size_t>(result.final.epoch),
      .capacity = static_cast<m::size_t>(
          m::runtime_observation_epoch::final_before_component_destroy),
      .status = result.final.epoch ==
                m::runtime_observation_epoch::final_before_component_destroy,
  });
  print_row({
      .record = "resource",
      .epoch = "steady",
      .name = "algorithm_workspace_used",
      .metrics_enabled = metrics ? 1u : 0u,
      .current = result.algorithm_workspace_used,
      .capacity = result.algorithm_workspace_capacity,
      .high_water = result.algorithm_workspace_used,
      .planned_capacity = result.algorithm_workspace_capacity,
      .margin =
          result.algorithm_workspace_capacity - result.algorithm_workspace_used,
      .status = result.algorithm_workspace_used <=
                result.algorithm_workspace_capacity,
      .margin_percent =
          result.algorithm_workspace_capacity == 0
              ? 0.0
              : static_cast<double>(result.algorithm_workspace_capacity -
                                    result.algorithm_workspace_used) *
                    100.0 /
                    static_cast<double>(result.algorithm_workspace_capacity),
  });
  auto const& validation = result.final.validation;
  auto validation_row = [metrics](char const* name, m::size_t checks,
                                  m::size_t violations) noexcept {
    print_row({
        .record = "validation",
        .epoch = "final",
        .name = name,
        .metrics_enabled = metrics ? 1u : 0u,
        .current = checks,
        .violations = violations,
        .status = violations == 0,
    });
  };
  validation_row("memory", validation.memory_checks,
                 validation.memory_violations);
  validation_row("resource_capacity", validation.resource_checks,
                 validation.capacity_violations);
  validation_row("resource_plan", validation.resource_plan_checks,
                 validation.resource_plan_violations);
  validation_row("component_plan", validation.component_plan_checks,
                 validation.component_plan_violations);
  print_row({
      .record = "validation",
      .epoch = "final",
      .name = "component_bound_kinds",
      .metrics_enabled = metrics ? 1u : 0u,
      .current = validation.exact_components,
      .capacity =
          validation.exact_components + validation.conservative_components,
      .high_water = validation.conservative_components,
      .status = validation.within_plan(),
  });
  for (m::size_t i = 0; i < frame_class_count; ++i) {
    auto const& cls = result.frame_classes[i];
    print_row({
        .record = "frame_class",
        .epoch = "steady",
        .name = "frame_class",
        .metrics_enabled = metrics ? 1u : 0u,
        .iterations = cls.class_index,
        .current = cls.slots.current,
        .capacity = cls.slots.capacity,
        .high_water = cls.slots.high_water,
        .rejections = cls.slots.rejections,
        .planned_capacity = cls.slots.capacity,
        .margin = cls.slots.capacity - cls.slots.high_water,
        .checksum = cls.usable_bytes,
        .status = cls.slots.high_water <= cls.slots.capacity,
        .resource_mappings = cls.slots.mappings,
        .resource_syscalls = cls.slots.syscalls,
        .margin_percent = cls.slots.capacity == 0
                              ? 0.0
                              : static_cast<double>(cls.slots.capacity -
                                                    cls.slots.high_water) *
                                    100.0 /
                                    static_cast<double>(cls.slots.capacity),
    });
  }
  auto event_row = [metrics](char const* epoch, char const* name,
                             m::size_t value) noexcept {
    print_row({
        .record = "event",
        .epoch = epoch,
        .name = name,
        .metrics_enabled = metrics ? 1u : 0u,
        .iterations = value,
        .checksum = value,
        .status = 1,
    });
  };
  auto const& executor_events = result.final.executors.metrics;
  event_row("final", "executor_accepted_posts", executor_events.accepted_posts);
  event_row("final", "executor_targeted_posts", executor_events.targeted_posts);
  event_row("final", "executor_inline_dispatches",
            executor_events.inline_dispatches);
  event_row("final", "executor_executed_tasks", executor_events.executed_tasks);
  event_row("final", "executor_successful_steals",
            executor_events.successful_steals);
  event_row("final", "executor_park_announcements",
            executor_events.park_announcements);
  event_row("final", "executor_futex_waits", executor_events.futex_waits);
  event_row("final", "executor_wake_requests", executor_events.wake_requests);
  event_row("final", "executor_wake_syscalls", executor_events.wake_syscalls);
  event_row("final", "executor_wake_misses", executor_events.wake_misses);
  event_row("final", "executor_post_rejections",
            executor_events.post_rejections);
  auto const& reactor_events = result.final.reactors.metrics;
  event_row("final", "reactor_wake_requests", reactor_events.wake_requests);
  event_row("final", "reactor_wake_syscalls", reactor_events.wake_syscalls);
  event_row("final", "reactor_wake_drain_syscalls",
            reactor_events.wake_drain_syscalls);
  event_row("final", "reactor_backend_wait_syscalls",
            reactor_events.backend_wait_syscalls);
  event_row("final", "reactor_registry_change_syscalls",
            reactor_events.registry_change_syscalls);
  event_row("final", "reactor_registry_add_records",
            reactor_events.registry_add_records);
  event_row("final", "reactor_registry_modify_records",
            reactor_events.registry_modify_records);
  event_row("final", "reactor_registry_delete_records",
            reactor_events.registry_delete_records);
  event_row("final", "reactor_duplicate_syscalls",
            reactor_events.duplicate_syscalls);
  event_row("final", "reactor_duplicate_close_syscalls",
            reactor_events.duplicate_close_syscalls);
  event_row("final", "reactor_validation_syscalls",
            reactor_events.validation_syscalls);
  event_row("final", "reactor_data_read_syscalls",
            reactor_events.data_read_syscalls);
  event_row("final", "reactor_data_write_syscalls",
            reactor_events.data_write_syscalls);
  event_row("final", "reactor_completion_posts",
            reactor_events.completion_posts);
  event_row("final", "reactor_registry_probes", reactor_events.registry_probes);
  event_row("final", "reactor_speculative_attempts",
            reactor_events.speculative_attempts);
  event_row("final", "reactor_speculative_hits",
            reactor_events.speculative_hits);
  event_row("final", "reactor_speculative_misses",
            reactor_events.speculative_misses);
  auto const& timer_events = result.final.reactors.timer_activity;
  event_row("final", "timer_expirations", timer_events.expirations);
  event_row("final", "timer_cancellations", timer_events.cancellations);
  event_row("final", "timer_shutdown_cancellations",
            timer_events.shutdown_cancellations);
  event_row("final", "timer_clock_failures", timer_events.clock_failures);
  event_row("final", "timer_expiry_batches", timer_events.expiry_batches);
  event_row("final", "timer_maximum_expiry_batch",
            timer_events.maximum_expiry_batch);
  event_row("final", "timer_backend_waits", timer_events.backend_waits);
  event_row("final", "timer_zero_timeout_waits",
            timer_events.zero_timeout_waits);
  event_row("final", "timer_wake_requests", timer_events.wake_requests);
  for (m::size_t i = 0; i < result.sample_count; ++i) {
    print_row({
        .record = "latency_sample",
        .epoch = "steady",
        .name = "task_edge",
        .metrics_enabled = metrics ? 1u : 0u,
        .iterations = result.samples[i].sequence,
        .elapsed_ns = result.samples[i].elapsed_ns,
        .current = result.sample_seen,
        .capacity = latency_capacity,
        .status = 1,
    });
  }
  report_observation(result.steady, "steady", metrics);
  report_observation(result.final, "final", metrics);
}

struct snapshot_result {
  m::runtime_observability_snapshot observation{};
  m::frame_class_snapshot frame_classes[frame_class_count]{};
  m::detail::runtime_backing_test_hooks backing{};
  allocation_snapshot allocations_before{};
  allocation_snapshot allocations_after{};
  usage_snapshot usage_before{};
  usage_snapshot usage_after{};
  m::uint64_t elapsed_ns{};
  m::size_t iterations{};
};

[[nodiscard]] snapshot_result measure_snapshots(bool metrics,
                                                m::size_t iterations,
                                                bool markers) noexcept {
  snapshot_result result{};
  result.iterations = iterations;
  auto plan = make_plan(metrics);
  auto required_plan = plan.requirements();
  require(required_plan.has_value(), "snapshot aggregate requirements");
  auto alignment = required_plan->alignment;
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* backing{};
  require(
      ::posix_memalign(&backing, alignment, required_plan->backing_bytes) == 0,
      "snapshot backing allocation");
  free_on_exit backing_owner{backing};
  auto region = m::borrowed_region<plan_type::storage_tag>::try_make(
      backing, required_plan->backing_bytes, required_plan->alignment,
      m::resource_provenance{0x2302});
  require(region.has_value(), "snapshot aggregate region");
  auto prepared = runtime_type::try_prepare(
      *region, plan, m::runtime_resource_budget::exact(*required_plan));
  require(prepared.has_value(), "snapshot aggregate prepare");
  require(prepared->start().has_value(), "snapshot aggregate start");
  require(prepared->seal().has_value(), "snapshot aggregate seal");
  auto& frames = prepared->template get<frames_key>();

  // Let the executor and reactor reach their ordinary idle waits before the
  // measured main-thread interval. Native tracing keys off the markers and
  // attributes only syscalls issued by this reader thread.
  ::usleep(10'000);
  m::atomic_store(&result.backing.deny, m::uint8_t{1},
                  m::memory_order::release);
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  &result.backing, m::memory_order::release);
  result.allocations_before = allocation_snapshot::take();
  result.usage_before = usage_snapshot::take();
  if (markers) trace_marker(1);
  auto const start = now_ns();
  for (m::size_t i = 0; i < iterations; ++i) {
    result.observation = prepared->observability_snapshot();
    for (m::size_t class_index = 0; class_index < frame_class_count;
         ++class_index) {
      auto one = frames.class_snapshot(class_index);
      require(one.has_value(), "snapshot frame class read");
      result.frame_classes[class_index] = *one;
    }
  }
  auto const finish = now_ns();
  if (markers) trace_marker(2);
  result.elapsed_ns = finish - start;
  result.usage_after = usage_snapshot::take();
  result.allocations_after = allocation_snapshot::take();
  require(result.observation.validation.within_plan(),
          "snapshot plan validation");
  require(result.allocations_after.allocations ==
                  result.allocations_before.allocations &&
              result.allocations_after.deallocations ==
                  result.allocations_before.deallocations,
          "snapshot allocation-free");
  require(result.backing.map_calls == 0 && result.backing.unmap_calls == 0 &&
              result.backing.advise_calls == 0 &&
              result.backing.residency_calls == 0 &&
              result.backing.lock_calls == 0 &&
              result.backing.unlock_calls == 0,
          "snapshot backing-free");
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
                  m::memory_order::release);
  require(prepared->stop().has_value(), "snapshot aggregate stop");
  require(prepared->join().has_value(), "snapshot aggregate join");
  return result;
}

void report_snapshots(snapshot_result const& result, bool metrics) noexcept {
  auto const rate = result.elapsed_ns == 0
                        ? 0.0
                        : static_cast<double>(result.iterations) *
                              static_cast<double>(nanoseconds_per_second) /
                              static_cast<double>(result.elapsed_ns);
  print_header();
  print_row({
      .record = "summary",
      .epoch = "snapshot",
      .name = "aggregate_snapshot_read",
      .metrics_enabled = metrics ? 1u : 0u,
      .iterations = result.iterations,
      .elapsed_ns = result.elapsed_ns,
      .operations_per_second = rate,
      .allocations = result.allocations_after.allocations -
                     result.allocations_before.allocations,
      .deallocations = result.allocations_after.deallocations -
                       result.allocations_before.deallocations,
      .maps = result.backing.map_calls,
      .unmaps = result.backing.unmap_calls,
      .advice = result.backing.advise_calls,
      .minor_faults =
          result.usage_after.minor_faults - result.usage_before.minor_faults,
      .major_faults =
          result.usage_after.major_faults - result.usage_before.major_faults,
      .maximum_rss =
          result.usage_after.maximum_rss - result.usage_before.maximum_rss,
      .checksum = result.observation.validation.resource_plan_checks,
      .status = result.observation.validation.within_plan(),
  });
  report_observation(result.observation, "snapshot", metrics);
  for (m::size_t i = 0; i < frame_class_count; ++i) {
    auto const& cls = result.frame_classes[i];
    print_row({
        .record = "frame_class",
        .epoch = "snapshot",
        .name = "frame_class",
        .metrics_enabled = metrics ? 1u : 0u,
        .iterations = cls.class_index,
        .current = cls.slots.current,
        .capacity = cls.slots.capacity,
        .high_water = cls.slots.high_water,
        .rejections = cls.slots.rejections,
        .planned_capacity = cls.slots.capacity,
        .margin = cls.slots.capacity - cls.slots.high_water,
        .checksum = cls.usable_bytes,
        .status = cls.slots.high_water <= cls.slots.capacity,
        .resource_mappings = cls.slots.mappings,
        .resource_syscalls = cls.slots.syscalls,
        .margin_percent = cls.slots.capacity == 0
                              ? 0.0
                              : static_cast<double>(cls.slots.capacity -
                                                    cls.slots.high_water) *
                                    100.0 /
                                    static_cast<double>(cls.slots.capacity),
    });
  }
}

struct thread_create_probe {
  m::size_t calls{};
};

int count_thread_create(void* raw, m::size_t) noexcept {
  auto* probe = static_cast<thread_create_probe*>(raw);
  m::atomic_fetch_add(&probe->calls, m::size_t{1}, m::memory_order::release);
  return 0;
}

struct overload_evidence {
  m::size_t stage{};
  m::size_t budget{};
  m::size_t lane{};
  m::size_t fallback_lane{};
  m::size_t index{};
  bool recovered{};
};

void overload_row(char const* name, m::resource_errc error, m::size_t current,
                  m::size_t capacity, m::size_t high_water,
                  m::size_t rejections, bool status = true,
                  overload_evidence evidence = {}) noexcept {
  print_row({
      .record = "overload",
      .epoch = "overload",
      .name = name,
      .metrics_enabled = 1,
      .iterations = evidence.index,
      .current = current,
      .capacity = capacity,
      .high_water = high_water,
      .rejections = rejections,
      .checksum = static_cast<m::size_t>(error),
      .status = status ? 1u : 0u,
      .error = static_cast<m::size_t>(error),
      .stage = evidence.stage,
      .budget = evidence.budget,
      .lane = evidence.lane,
      .fallback_lane = evidence.fallback_lane,
      .recovered = evidence.recovered ? 1u : 0u,
  });
}

void report_prepare_overloads() noexcept {
  thread_create_probe probe{};
  auto plan = make_overload_plan();
  plan.template component<compute_key>().options.threads.before_create =
      &count_thread_create;
  plan.template component<compute_key>().options.threads.before_create_context =
      &probe;
  plan.template component<reactor_key>().options.threads.before_create =
      &count_thread_create;
  plan.template component<reactor_key>().options.threads.before_create_context =
      &probe;
  auto required_plan = plan.requirements();
  require(required_plan.has_value(), "overload aggregate requirements");
  auto alignment = required_plan->alignment;
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* backing{};
  require(
      ::posix_memalign(&backing, alignment, required_plan->backing_bytes) == 0,
      "overload aggregate backing");
  free_on_exit backing_owner{backing};
  auto region = m::borrowed_region<plan_type::storage_tag>::try_make(
      backing, required_plan->backing_bytes, required_plan->alignment,
      m::resource_provenance{0x2303});
  require(region.has_value(), "overload aggregate region");

  ::memset(backing, 0xa5, required_plan->backing_bytes);
  auto short_region = region->try_subregion(0, required_plan->backing_bytes - 1,
                                            required_plan->alignment);
  require(short_region.has_value(), "overload short region");
  auto short_result = runtime_type::try_prepare(
      *short_region, plan, m::runtime_resource_budget::exact(*required_plan));
  require(!short_result &&
              short_result.error().resource ==
                  m::resource_errc::insufficient_bytes &&
              short_result.error().stage ==
                  m::runtime_prepare_stage::bind_backing &&
              short_result.error().budget == m::runtime_budget_kind::none &&
              all_bytes_equal(backing, required_plan->backing_bytes, 0xa5),
          "aggregate backing one-short");
  overload_row("aggregate_backing_bytes", short_result.error().resource,
               required_plan->backing_bytes - 1, required_plan->backing_bytes,
               0, 0, true,
               {.stage = static_cast<m::size_t>(short_result.error().stage),
                .budget = static_cast<m::size_t>(short_result.error().budget),
                .recovered = true});

  auto budget = m::runtime_resource_budget::exact(*required_plan);
  require(budget.slots != 0, "aggregate slot budget nonzero");
  --budget.slots;
  auto slots = runtime_type::try_prepare(*region, plan, budget);
  require(!slots &&
              slots.error().resource == m::resource_errc::insufficient_slots &&
              slots.error().stage == m::runtime_prepare_stage::admit_budget &&
              slots.error().budget == m::runtime_budget_kind::slots &&
              all_bytes_equal(backing, required_plan->backing_bytes, 0xa5),
          "aggregate slots one-short");
  overload_row("aggregate_slots", slots.error().resource, budget.slots,
               required_plan->slot_count, 0, 0, true,
               {.stage = static_cast<m::size_t>(slots.error().stage),
                .budget = static_cast<m::size_t>(slots.error().budget),
                .recovered = true});

  budget = m::runtime_resource_budget::exact(*required_plan);
  require(budget.internal_kernel_handles != 0,
          "aggregate internal handles nonzero");
  --budget.internal_kernel_handles;
  auto internal = runtime_type::try_prepare(*region, plan, budget);
  require(
      !internal &&
          internal.error().resource == m::resource_errc::capacity_exhausted &&
          internal.error().stage == m::runtime_prepare_stage::admit_budget &&
          internal.error().budget ==
              m::runtime_budget_kind::internal_kernel_handles &&
          all_bytes_equal(backing, required_plan->backing_bytes, 0xa5),
      "aggregate internal handles one-short");
  overload_row("aggregate_internal_kernel_handles", internal.error().resource,
               budget.internal_kernel_handles,
               required_plan->internal_kernel_handles, 0, 0, true,
               {.stage = static_cast<m::size_t>(internal.error().stage),
                .budget = static_cast<m::size_t>(internal.error().budget),
                .recovered = true});

  budget = m::runtime_resource_budget::exact(*required_plan);
  require(budget.external_kernel_admissions != 0,
          "aggregate external handles nonzero");
  --budget.external_kernel_admissions;
  auto external = runtime_type::try_prepare(*region, plan, budget);
  require(
      !external &&
          external.error().resource == m::resource_errc::capacity_exhausted &&
          external.error().stage == m::runtime_prepare_stage::admit_budget &&
          external.error().budget ==
              m::runtime_budget_kind::external_kernel_admissions &&
          all_bytes_equal(backing, required_plan->backing_bytes, 0xa5),
      "aggregate external handles one-short");
  overload_row("aggregate_external_kernel_admissions",
               external.error().resource, budget.external_kernel_admissions,
               required_plan->external_kernel_admissions, 0, 0, true,
               {.stage = static_cast<m::size_t>(external.error().stage),
                .budget = static_cast<m::size_t>(external.error().budget),
                .recovered = true});
  require(m::atomic_load(&probe.calls, m::memory_order::acquire) == 0,
          "prepare overload created no threads");
  auto recovered = runtime_type::try_prepare(
      *region, plan, m::runtime_resource_budget::exact(*required_plan));
  require(recovered.has_value(), "aggregate prepare overload recovery");
  recovered = {};
  overload_row("aggregate_prepare_recovery", m::resource_errc::none,
               required_plan->slot_count, required_plan->slot_count, 0, 0, true,
               {.recovered = true});
}

void report_live_overloads(bool markers) noexcept {
  auto plan = make_overload_plan();
  auto required_plan = plan.requirements();
  require(required_plan.has_value(), "live overload requirements");
  auto alignment = required_plan->alignment;
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* backing{};
  require(
      ::posix_memalign(&backing, alignment, required_plan->backing_bytes) == 0,
      "live overload backing");
  free_on_exit backing_owner{backing};
  auto region = m::borrowed_region<plan_type::storage_tag>::try_make(
      backing, required_plan->backing_bytes, required_plan->alignment,
      m::resource_provenance{0x2304});
  require(region.has_value(), "live overload region");
  auto prepared = runtime_type::try_prepare(
      *region, plan, m::runtime_resource_budget::exact(*required_plan));
  require(prepared.has_value(), "live overload prepare");
  require(prepared->start().has_value(), "live overload start");
  auto& executor = prepared->template get<compute_key>();
  auto& reactor = prepared->template get<reactor_key>();
  auto& frames = prepared->template get<frames_key>();
  auto& parallel = prepared->template get<parallel_key>();
  auto& scope = prepared->template get<scope_key>();
  auto& group = prepared->template get<group_key>();
  auto& channel = prepared->template get<channel_key>();
  auto& strand = prepared->template get<strand_key>();
  auto direct_frames = frames.try_reserve(9, 16384);
  require(direct_frames.has_value(), "live overload direct frames");

  int pipes[2][2]{{-1, -1}, {-1, -1}};
  m::async_file_descriptor descriptors[2];
  for (m::size_t i = 0; i < 2; ++i) {
    require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                         pipes[i]) == 0,
            "operation socketpair");
    auto descriptor = m::async_file_descriptor::try_adopt(reactor, pipes[i][0]);
    require(descriptor.has_value(), "operation descriptor admission");
    pipes[i][0] = -1;
    descriptors[i] = m::move(*descriptor);
  }
  m::io_env environment{
      m::executor_ref{reactor}, m::executor_ref{executor}, {}, {}};
  require(prepared->seal().has_value(), "live overload seal");
  m::detail::runtime_backing_test_hooks backing_hooks{};
  m::atomic_store(&backing_hooks.deny, m::uint8_t{1}, m::memory_order::release);
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks, &backing_hooks,
                  m::memory_order::release);
  auto allocations_before = allocation_snapshot::take();
  if (markers) trace_marker(1);

  io_wait_state first_wait{};
  io_wait_state rejected_wait{};
  io_wait_state recovered_wait{};
  m::task<void, m::planned_io_trait> first_task;
  m::task<void, m::planned_io_trait> rejected_task;
  m::task<void, m::planned_io_trait> recovered_task;
  {
    m::detail::current_owner_guard owner{m::executor_ref{reactor}};
    m::scoped_frame_reservation frame_scope{*direct_frames};
    m::scoped_io_env io_scope{environment};
    first_task = wait_readable_task(&descriptors[0], &first_wait);
    rejected_task = wait_readable_task(&descriptors[1], &rejected_wait);
    recovered_task = wait_readable_task(&descriptors[1], &recovered_wait);
  }
  require(first_task && rejected_task && recovered_task,
          "operation overload tasks");
  require(reactor.try_post(first_task.release()), "first operation post");
  auto operation_start = now_ns();
  while (reactor.operation_pool_snapshot().current != 1) {
    if (now_ns() - operation_start > 30 * nanoseconds_per_second)
      fail("first operation registration");
    ::sched_yield();
  }
  auto operation_before = reactor.operation_pool_snapshot();
  require(reactor.try_post(rejected_task.release()),
          "rejected operation task post");
  spin_until(&rejected_wait.done, 1, "operation rejection completion");
  auto operation_after = reactor.operation_pool_snapshot();
  require(rejected_wait.resource == m::resource_errc::capacity_exhausted &&
              rejected_wait.system_error == EAGAIN &&
              operation_after.current == operation_before.current &&
              operation_after.rejections == operation_before.rejections + 1,
          "operation typed nonmutating rejection");
  auto registry_occupied = reactor.backend_registry_snapshot();
  require(registry_occupied.current == 1 && registry_occupied.capacity == 1,
          "backend registry coupled saturation");
  overload_row("reactor_operation_backend_coupled", rejected_wait.resource,
               operation_after.current, operation_after.capacity,
               operation_after.high_water,
               operation_after.rejections - operation_before.rejections, true,
               {.recovered = true});
  overload_row("reactor_backend_registry_coupled", rejected_wait.resource,
               registry_occupied.current, registry_occupied.capacity,
               registry_occupied.high_water, registry_occupied.rejections, true,
               {.recovered = true});
  unsigned char ready = 1;
  require(::write(pipes[0][1], &ready, 1) == 1, "first operation readiness");
  spin_until(&first_wait.done, 1, "first operation completion");
  require(reactor.try_post(recovered_task.release()),
          "recovered operation post");
  operation_start = now_ns();
  while (reactor.operation_pool_snapshot().current != 1) {
    if (now_ns() - operation_start > 30 * nanoseconds_per_second)
      fail("recovered operation registration");
    ::sched_yield();
  }
  require(::write(pipes[1][1], &ready, 1) == 1,
          "recovered operation readiness");
  spin_until(&recovered_wait.done, 1, "recovered operation completion");
  require(recovered_wait.resource == m::resource_errc::none,
          "operation recovery result");
  operation_start = now_ns();
  while (reactor.backend_registry_snapshot().current != 0) {
    if (now_ns() - operation_start > 30 * nanoseconds_per_second)
      fail("recovered backend registry drain");
    ::sched_yield();
  }

  int descriptor_pair[2]{-1, -1};
  require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                       descriptor_pair) == 0,
          "descriptor excess socketpair");
  auto descriptor_before = reactor.descriptor_pool_snapshot();
  auto descriptor_excess =
      m::async_file_descriptor::try_adopt(reactor, descriptor_pair[0]);
  auto descriptor_after = reactor.descriptor_pool_snapshot();
  require(
      !descriptor_excess &&
          descriptor_excess.error() == m::resource_errc::capacity_exhausted &&
          descriptor_after.current == descriptor_before.current &&
          descriptor_after.rejections == descriptor_before.rejections + 1,
      "descriptor typed nonmutating rejection");
  overload_row("reactor_descriptors", descriptor_excess.error().resource,
               descriptor_after.current, descriptor_after.capacity,
               descriptor_after.high_water,
               descriptor_after.rejections - descriptor_before.rejections, true,
               {.recovered = true});
  descriptors[0].reset();
  auto recovered_descriptor =
      m::async_file_descriptor::try_adopt(reactor, descriptor_pair[0]);
  require(recovered_descriptor.has_value(), "descriptor recovery");
  descriptor_pair[0] = -1;
  recovered_descriptor->reset();

  m::timer_awaitable timers[2];
  for (auto& timer : timers) {
    timer = reactor.sleep_for(m::timer_duration{10 * nanoseconds_per_second});
    require(!timer.await_ready(), "timer overload admission");
  }
  auto timer_before = reactor.timer_snapshot();
  auto timer_excess =
      reactor.sleep_for(m::timer_duration{10 * nanoseconds_per_second});
  auto timer_after = reactor.timer_snapshot();
  require(timer_excess.await_ready(), "timer excess ready");
  auto timer_error = timer_excess.await_resume();
  require(timer_error.resource == m::resource_errc::capacity_exhausted &&
              timer_after.current == timer_before.current &&
              timer_after.rejections == timer_before.rejections + 1,
          "timer typed nonmutating rejection");
  overload_row("reactor_timers", timer_error.resource, timer_after.current,
               timer_after.capacity, timer_after.high_water,
               timer_after.rejections - timer_before.rejections, true,
               {.recovered = true});
  timers[0] = m::timer_awaitable{};
  auto recovered_timer =
      reactor.sleep_for(m::timer_duration{10 * nanoseconds_per_second});
  require(!recovered_timer.await_ready(), "timer recovery");
  recovered_timer = m::timer_awaitable{};
  timers[1] = m::timer_awaitable{};

  int first_value = 1;
  int second_value = 2;
  int rejected_value = 3;
  require(channel.try_send(first_value).has_value() &&
              channel.try_send(second_value).has_value(),
          "channel overload admission");
  auto channel_before = channel.snapshot();
  auto channel_excess = channel.try_send(rejected_value);
  auto channel_after = channel.snapshot();
  require(!channel_excess &&
              channel_excess.error() == m::resource_errc::capacity_exhausted &&
              rejected_value == 3 &&
              channel_after.current == channel_before.current &&
              channel_after.rejections == channel_before.rejections + 1,
          "channel typed nonmutating rejection");
  overload_row("channel", channel_excess.error(), channel_after.current,
               channel_after.capacity, channel_after.high_water,
               channel_after.rejections - channel_before.rejections, true,
               {.recovered = true});
  auto receive = channel.receive();
  require(!receive.await_suspend(std::noop_coroutine()),
          "channel recovery receive");
  (void)receive.await_resume();
  require(channel.try_send(rejected_value).has_value(), "channel recovery");
  for (m::size_t i = 0; i < 2; ++i) {
    auto drain = channel.receive();
    require(!drain.await_suspend(std::noop_coroutine()), "channel drain");
    (void)drain.await_resume();
  }

  parallel_overload_state parallel_rejected{};
  parallel_overload_state parallel_recovered{};
  m::task<void, m::planned_cpu_trait> parallel_rejected_task;
  m::task<void, m::planned_cpu_trait> parallel_recovered_task;
  {
    m::detail::current_owner_guard owner{m::executor_ref{executor}};
    m::scoped_frame_reservation frame_scope{*direct_frames};
    parallel_rejected_task =
        parallel_overload_root(&executor, &parallel, &parallel_rejected, 3);
    parallel_recovered_task =
        parallel_overload_root(&executor, &parallel, &parallel_recovered, 2);
  }
  require(parallel_rejected_task && parallel_recovered_task,
          "parallel overload roots");
  require(executor.try_post(parallel_rejected_task.release()),
          "parallel rejected root post");
  spin_until(&parallel_rejected.done, 1, "parallel rejection");
  require(parallel_rejected.error.code ==
                  m::parallel_for_errc::fork_limit_exceeded &&
              parallel_rejected.error.resource ==
                  m::resource_errc::capacity_exhausted &&
              parallel_rejected.processed == 0,
          "parallel typed rejection");
  require(executor.try_post(parallel_recovered_task.release()),
          "parallel recovery root post");
  spin_until(&parallel_recovered.done, 1, "parallel recovery");
  require(parallel_recovered.error.code == m::parallel_for_errc::none &&
              parallel_recovered.processed == 2,
          "parallel recovery result");
  auto parallel_snapshot = parallel.snapshot();
  overload_row("parallel_workspace", parallel_rejected.error.resource,
               parallel_snapshot.current, parallel_snapshot.capacity,
               parallel_snapshot.high_water, parallel_snapshot.rejections, true,
               {.recovered = true});

  gate_state scope_gate{};
  for (m::size_t i = 0; i < 2; ++i)
    require(scope.try_spawn([&] { return blocking_scope_child(&scope_gate); })
                .has_value(),
            "scope overload admission");
  spin_until(&scope_gate.started, 2, "scope children start");
  auto scope_before = scope.snapshot();
  auto scope_excess =
      scope.try_spawn([&] { return blocking_scope_child(&scope_gate); });
  auto scope_after = scope.snapshot();
  require(!scope_excess &&
              scope_excess.error() == m::resource_errc::capacity_exhausted &&
              scope_after.current == scope_before.current &&
              scope_after.rejections == scope_before.rejections + 1,
          "scope typed nonmutating rejection");
  overload_row("task_scope", scope_excess.error(), scope_after.current,
               scope_after.capacity, scope_after.high_water,
               scope_after.rejections - scope_before.rejections, true,
               {.recovered = true});
  m::atomic_store(&scope_gate.release, m::size_t{1}, m::memory_order::release);
  scope.join();
  require(scope_gate.done == 2, "scope overload completion");

  gate_state group_gate{};
  auto group_admitted = m::try_runtime_when_all(group, [&](m::size_t index) {
    return blocking_group_child(index, &group_gate);
  });
  require(group_admitted.has_value(), "group overload admission");
  spin_until(&group_gate.started, 2, "group children start");
  auto group_before = group.snapshot();
  auto group_excess = m::try_runtime_when_all(group, [&](m::size_t index) {
    return blocking_group_child(index, &group_gate);
  });
  auto group_after = group.snapshot();
  require(!group_excess &&
              group_excess.error() == m::resource_errc::policy_mismatch &&
              group_after.current == group_before.current &&
              group_after.rejections == group_before.rejections,
          "group typed nonmutating index rejection");
  overload_row("task_group_index_set", group_excess.error(),
               group_after.current, group_after.capacity,
               group_after.high_water,
               group_after.rejections - group_before.rejections, true,
               {.recovered = true});
  m::atomic_store(&group_gate.release, m::size_t{1}, m::memory_order::release);
  group.join();
  require(group_gate.done == 2, "group overload completion");
  for (m::size_t i = 0; i < 2; ++i) {
    auto value = group.take_result(i);
    require(value.has_value() && *value == static_cast<int>(i + 41),
            "group overload result");
  }

  gate_state local_blocker{};
  local_overload_state local{};
  m::task<void, m::planned_cpu_trait> local_blocker_task;
  m::task<void, m::planned_cpu_trait> local_fill_task;
  {
    m::detail::current_owner_guard owner{m::executor_ref{executor}};
    m::scoped_frame_reservation frame_scope{*direct_frames};
    local_blocker_task = blocking_cpu_task(&local_blocker);
    local_fill_task = fill_local_and_shared(&executor, &local);
  }
  require(local_blocker_task && local_fill_task, "local overload tasks");
  require(
      executor.try_post_to_result(local_blocker_task.release(), 1).has_value(),
      "local blocker post");
  spin_until(&local_blocker.started, 1, "local blocker start");
  require(executor.try_post_to_result(local_fill_task.release(), 0).has_value(),
          "local fill post");
  spin_until(&local.done, 1, "local fill completion");
  require(
      local.failures == 0 && !local.excess &&
          local.excess.resource == m::resource_errc::capacity_exhausted &&
          local.excess.rejected_lane ==
              m::work_stealing_post_lane::shared_queue &&
          local.excess.fallback_from ==
              m::work_stealing_post_lane::local_deque &&
          local.local_after.current == local.local_before.current &&
          local.shared_after.current == local.shared_before.current &&
          local.local_after.rejections == local.local_before.rejections + 1 &&
          local.shared_after.rejections == local.shared_before.rejections + 1,
      "WSE local routed rejection");
  overload_row(
      "executor_local_fallback_source", local.excess.resource,
      local.local_after.current, local.local_after.capacity,
      local.local_after.high_water,
      local.local_after.rejections - local.local_before.rejections, true,
      {.lane = static_cast<m::size_t>(m::work_stealing_post_lane::local_deque),
       .recovered = true});
  overload_row(
      "executor_local_shared_route", local.excess.resource,
      local.shared_after.current, local.shared_after.capacity,
      local.shared_after.high_water,
      local.shared_after.rejections - local.shared_before.rejections, true,
      {.lane = static_cast<m::size_t>(local.excess.rejected_lane),
       .fallback_lane = static_cast<m::size_t>(local.excess.fallback_from),
       .recovered = true});
  m::atomic_store(&local_blocker.release, m::size_t{1},
                  m::memory_order::release);
  spin_until(&local_blocker.done, 1, "local blocker completion");
  wait_executor_empty(executor, "local overload drain");

  gate_state inbox_blockers{};
  m::task<void, m::planned_cpu_trait> inbox_blocker_tasks[2];
  {
    m::detail::current_owner_guard owner{m::executor_ref{executor}};
    m::scoped_frame_reservation frame_scope{*direct_frames};
    for (auto& task : inbox_blocker_tasks)
      task = blocking_cpu_task(&inbox_blockers);
  }
  for (m::size_t i = 0; i < 2; ++i)
    require(executor.try_post_to_result(inbox_blocker_tasks[i].release(), i)
                .has_value(),
            "inbox blocker post");
  spin_until(&inbox_blockers.started, 2, "inbox blockers start");

  auto strand_initial = strand.pending_snapshot();
  for (m::size_t i = 0; i < strand_initial.capacity; ++i)
    require(strand.try_post_result(std::noop_coroutine()).has_value(),
            "strand overload admission");
  auto strand_before = strand.pending_snapshot();
  auto strand_excess = strand.try_post_result(std::noop_coroutine());
  auto strand_after = strand.pending_snapshot();
  require(!strand_excess &&
              strand_excess.error() == m::resource_errc::capacity_exhausted &&
              strand_after.current == strand_before.current &&
              strand_after.rejections == strand_before.rejections + 1,
          "strand typed nonmutating rejection");
  overload_row("strand", strand_excess.error(), strand_after.current,
               strand_after.capacity, strand_after.high_water,
               strand_after.rejections - strand_before.rejections, true,
               {.recovered = true});

  auto inbox_initial = executor.snapshot();
  auto const inbox_per_worker =
      inbox_initial.inboxes.capacity / inbox_initial.workers;
  for (m::size_t i = 0; i < inbox_per_worker; ++i) {
    auto admitted = executor.try_post_to_result(std::noop_coroutine(), 0);
    require(admitted && admitted.accepted_lane ==
                            m::work_stealing_post_lane::target_inbox,
            "inbox overload admission");
  }
  auto const shared_remaining = executor.snapshot().shared_queue.capacity -
                                executor.snapshot().shared_queue.current;
  for (m::size_t i = 0; i < shared_remaining; ++i) {
    auto admitted = executor.try_post_to_result(std::noop_coroutine(), 0);
    require(
        admitted &&
            admitted.accepted_lane ==
                m::work_stealing_post_lane::shared_queue &&
            admitted.fallback_from == m::work_stealing_post_lane::target_inbox,
        "inbox shared fallback admission");
  }
  auto inbox_before = executor.snapshot();
  auto inbox_excess = executor.try_post_to_result(std::noop_coroutine(), 0);
  auto inbox_after = executor.snapshot();
  require(!inbox_excess &&
              inbox_excess.resource == m::resource_errc::capacity_exhausted &&
              inbox_excess.rejected_lane ==
                  m::work_stealing_post_lane::shared_queue &&
              inbox_excess.fallback_from ==
                  m::work_stealing_post_lane::target_inbox &&
              inbox_after.inboxes.current == inbox_before.inboxes.current &&
              inbox_after.shared_queue.current ==
                  inbox_before.shared_queue.current &&
              inbox_after.inboxes.rejections ==
                  inbox_before.inboxes.rejections + 1 &&
              inbox_after.shared_queue.rejections ==
                  inbox_before.shared_queue.rejections + 1,
          "WSE inbox routed rejection");
  overload_row(
      "executor_inbox_fallback_source", inbox_excess.resource,
      inbox_after.inboxes.current, inbox_after.inboxes.capacity,
      inbox_after.inboxes.high_water,
      inbox_after.inboxes.rejections - inbox_before.inboxes.rejections, true,
      {.lane = static_cast<m::size_t>(m::work_stealing_post_lane::target_inbox),
       .recovered = true});
  overload_row(
      "executor_inbox_shared_route", inbox_excess.resource,
      inbox_after.shared_queue.current, inbox_after.shared_queue.capacity,
      inbox_after.shared_queue.high_water,
      inbox_after.shared_queue.rejections -
          inbox_before.shared_queue.rejections,
      true,
      {.lane = static_cast<m::size_t>(inbox_excess.rejected_lane),
       .fallback_lane = static_cast<m::size_t>(inbox_excess.fallback_from),
       .recovered = true});
  m::atomic_store(&inbox_blockers.release, m::size_t{1},
                  m::memory_order::release);
  spin_until(&inbox_blockers.done, 2, "inbox blockers completion");
  wait_executor_empty(executor, "inbox overload drain");
  require(strand.pending_snapshot().current == 0, "strand overload drain");
  require(strand.try_post_result(std::noop_coroutine()).has_value(),
          "strand recovery");
  wait_executor_empty(executor, "strand recovery drain");
  require(executor.try_post_result(std::noop_coroutine()).has_value(),
          "WSE shared recovery");
  wait_executor_empty(executor, "WSE shared recovery drain");

  void* frame_blocks[256]{};
  char const* frame_names[frame_class_count]{
      "frame_class_256",
      "frame_class_1024",
      "frame_class_4096",
      "frame_class_16384",
  };
  for (m::size_t class_index = 0; class_index < frame_class_count;
       ++class_index) {
    auto before = frames.class_snapshot(class_index);
    require(before.has_value(), "frame overload class snapshot");
    auto const available = before->slots.capacity - before->slots.current;
    require(available != 0 && available <= 256,
            "frame overload pointer capacity");
    for (m::size_t i = 0; i < available; ++i) {
      auto block = frames.try_allocate(before->usable_bytes);
      require(block.has_value(), "frame overload admission");
      frame_blocks[i] = *block;
    }
    auto full = frames.class_snapshot(class_index);
    auto excess = frames.try_allocate(before->usable_bytes);
    auto after = frames.class_snapshot(class_index);
    require(full && after && !excess &&
                excess.error() == m::resource_errc::capacity_exhausted &&
                after->slots.current == full->slots.current &&
                after->slots.rejections == full->slots.rejections + 1,
            "frame typed nonmutating rejection");
    overload_row(frame_names[class_index], excess.error(), after->slots.current,
                 after->slots.capacity, after->slots.high_water,
                 after->slots.rejections - full->slots.rejections, true,
                 {.index = class_index, .recovered = true});
    require(m::frame_domain_ref::try_deallocate(frame_blocks[0],
                                                before->usable_bytes)
                .has_value(),
            "frame release one");
    auto recovered = frames.try_allocate(before->usable_bytes);
    require(recovered.has_value(), "frame recovery");
    require(
        m::frame_domain_ref::try_deallocate(*recovered, before->usable_bytes)
            .has_value(),
        "frame recovered release");
    for (m::size_t i = 1; i < available; ++i)
      require(m::frame_domain_ref::try_deallocate(frame_blocks[i],
                                                  before->usable_bytes)
                  .has_value(),
              "frame overload drain");
  }

  descriptors[1].reset();
  require(::close(pipes[0][1]) == 0 && ::close(pipes[1][1]) == 0 &&
              ::close(descriptor_pair[1]) == 0,
          "overload peer close");
  auto live = prepared->observability_snapshot();
  require(live.validation.within_plan(), "overload live plan validation");
  require(prepared->stop().has_value(), "live overload stop");
  require(prepared->join().has_value(), "live overload join");
  auto final = prepared->observability_snapshot();
  require(final.validation.within_plan(), "overload final plan validation");
  if (markers) trace_marker(2);
  require(allocation_snapshot::take().allocations ==
                  allocations_before.allocations &&
              allocation_snapshot::take().deallocations ==
                  allocations_before.deallocations,
          "overload sealed allocations");
  require(backing_hooks.map_calls == 0 && backing_hooks.unmap_calls == 0 &&
              backing_hooks.advise_calls == 0,
          "overload sealed backing calls");
  environment = {};
  *direct_frames = m::frame_reservation{};
  prepared = {};
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
                  m::memory_order::release);
  overload_row("aggregate_plan_validation", m::resource_errc::none,
               final.validation.resource_plan_checks,
               final.validation.resource_plan_checks, 0,
               final.validation.resource_plan_violations,
               final.validation.within_plan());
}

void report_structured_fresh_epoch_recovery() noexcept {
  auto plan = make_overload_plan();
  auto required_plan = plan.requirements();
  require(required_plan.has_value(), "fresh recovery requirements");
  auto alignment = required_plan->alignment;
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* backing{};
  require(
      ::posix_memalign(&backing, alignment, required_plan->backing_bytes) == 0,
      "fresh recovery backing");
  free_on_exit backing_owner{backing};
  auto region = m::borrowed_region<plan_type::storage_tag>::try_make(
      backing, required_plan->backing_bytes, required_plan->alignment,
      m::resource_provenance{0x2305});
  require(region.has_value(), "fresh recovery region");
  auto prepared = runtime_type::try_prepare(
      *region, plan, m::runtime_resource_budget::exact(*required_plan));
  require(prepared.has_value(), "fresh recovery prepare");
  require(prepared->start().has_value(), "fresh recovery start");
  auto& scope = prepared->template get<scope_key>();
  auto& group = prepared->template get<group_key>();
  auto const group_capacity = group.snapshot().capacity;
  require(prepared->seal().has_value(), "fresh recovery seal");
  m::detail::runtime_backing_test_hooks backing_hooks{};
  m::atomic_store(&backing_hooks.deny, m::uint8_t{1}, m::memory_order::release);
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks, &backing_hooks,
                  m::memory_order::release);
  auto const allocations_before = allocation_snapshot::take();

  m::size_t scope_completions{};
  for (m::size_t i = 0; i < scope.capacity(); ++i)
    require(scope.try_spawn([&] { return scope_child(&scope_completions); })
                .has_value(),
            "fresh scope recovery admission");
  auto group_completions = m::size_t{};
  auto admitted = m::try_runtime_when_all(group, [&](m::size_t index) {
    return group_child(index, &group_completions);
  });
  require(admitted.has_value(), "fresh group recovery admission");
  scope.join();
  group.join();
  for (m::size_t i = 0; i < group_capacity; ++i) {
    auto value = group.take_result(i);
    require(value.has_value() && *value == static_cast<int>(i * 3 + 1),
            "fresh group recovery result");
  }
  require(scope_completions == scope.capacity() &&
              group_completions == group_capacity,
          "fresh structured recovery completion");
  require(prepared->stop().has_value(), "fresh recovery stop");
  require(prepared->join().has_value(), "fresh recovery join");
  require(allocation_snapshot::take().allocations ==
                  allocations_before.allocations &&
              allocation_snapshot::take().deallocations ==
                  allocations_before.deallocations &&
              backing_hooks.map_calls == 0 && backing_hooks.unmap_calls == 0 &&
              backing_hooks.advise_calls == 0,
          "fresh recovery sealed backing");
  prepared = {};
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
                  m::memory_order::release);
  overload_row("task_scope_fresh_epoch", m::resource_errc::none,
               scope_completions, 2, 2, 0, true, {.recovered = true});
  overload_row("task_group_fresh_epoch", m::resource_errc::none,
               group_completions, 2, 2, 0, true, {.recovered = true});
}

void run_overloads(bool markers) noexcept {
  print_header();
  report_prepare_overloads();
  report_live_overloads(markers);
  report_structured_fresh_epoch_recovery();
}

enum class native_trace_target : m::uint8_t {
  steady,
  overload,
  snapshot,
};

#if defined(__linux__) && defined(__x86_64__) && !defined(OGI_ASAN) && \
    !defined(OGI_TSAN)

struct traced_thread_state {
  pid_t tid{};
};

struct native_trace_counts {
  m::size_t entry_calls{};
  m::size_t marker_calls{};
  m::size_t mmap_calls{};
  m::size_t mremap_calls{};
  m::size_t brk_calls{};
  m::size_t madvise_calls{};
  m::size_t mlock_calls{};
  m::size_t mlock2_calls{};
  m::size_t munlock_calls{};
  m::size_t munmap_calls{};
  m::size_t futex_calls{};
  m::size_t epoll_wait_calls{};
  m::size_t epoll_ctl_calls{};
  bool saw_begin{};
  bool saw_end{};
};

enum class trace_window_state : m::uint8_t {
  awaiting_begin,
  active,
  ended,
  invalid,
};

[[nodiscard]] traced_thread_state* trace_thread(traced_thread_state* threads,
                                                m::size_t& count,
                                                pid_t tid) noexcept {
  for (m::size_t i = 0; i < count; ++i)
    if (threads[i].tid == tid) return threads + i;
  if (count == 64) return nullptr;
  threads[count] = {tid};
  return threads + count++;
}

[[nodiscard]] bool resume_tracee(pid_t tid, int signal = 0) noexcept {
  return ::ptrace(PTRACE_SYSCALL, tid, nullptr,
                  reinterpret_cast<void*>(static_cast<long>(signal))) == 0;
}

void inspect_syscall_entry(pid_t tid, m::uint64_t number,
                           const m::uint64_t* arguments,
                           native_trace_target target, pid_t& marker_tid,
                           trace_window_state& state,
                           native_trace_counts& counts) noexcept {
  if (number == SYS_prctl && arguments[0] == PR_GET_DUMPABLE &&
      arguments[1] == trace_magic_first && arguments[3] == trace_magic_last) {
    // syscall_entries is the complete traced-entry total, including the two
    // boundary markers that delimit the counted window.
    ++counts.entry_calls;
    ++counts.marker_calls;
    if (arguments[2] == 1) {
      if (state != trace_window_state::awaiting_begin) {
        state = trace_window_state::invalid;
        return;
      }
      counts.saw_begin = true;
      marker_tid = tid;
      state = trace_window_state::active;
    } else if (arguments[2] == 2) {
      if (state != trace_window_state::active || marker_tid != tid) {
        state = trace_window_state::invalid;
        return;
      }
      counts.saw_end = true;
      state = trace_window_state::ended;
    } else {
      state = trace_window_state::invalid;
    }
    return;
  }
  if (state != trace_window_state::active ||
      (target == native_trace_target::snapshot && tid != marker_tid))
    return;
  ++counts.entry_calls;
  switch (number) {
    case SYS_mmap:
      ++counts.mmap_calls;
      break;
#ifdef SYS_mremap
    case SYS_mremap:
      ++counts.mremap_calls;
      break;
#endif
    case SYS_brk:
      ++counts.brk_calls;
      break;
    case SYS_madvise:
      ++counts.madvise_calls;
      break;
    case SYS_mlock:
      ++counts.mlock_calls;
      break;
#ifdef SYS_mlock2
    case SYS_mlock2:
      ++counts.mlock2_calls;
      break;
#endif
#ifdef SYS_munlock
    case SYS_munlock:
      ++counts.munlock_calls;
      break;
#endif
    case SYS_munmap:
      ++counts.munmap_calls;
      break;
#ifdef SYS_futex
    case SYS_futex:
      ++counts.futex_calls;
      break;
#endif
#ifdef SYS_epoll_wait
    case SYS_epoll_wait:
      ++counts.epoll_wait_calls;
      break;
#endif
#ifdef SYS_epoll_pwait
    case SYS_epoll_pwait:
      ++counts.epoll_wait_calls;
      break;
#endif
#ifdef SYS_epoll_pwait2
    case SYS_epoll_pwait2:
      ++counts.epoll_wait_calls;
      break;
#endif
#ifdef SYS_epoll_ctl
    case SYS_epoll_ctl:
      ++counts.epoll_ctl_calls;
      break;
#endif
    default:
      break;
  }
}

[[nodiscard]] bool run_native_trace(native_trace_target target,
                                    m::size_t seconds,
                                    m::size_t iterations) noexcept {
  auto child = ::fork();
  require(child >= 0, "native trace fork");
  if (child == 0) {
    if (::ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != 0) _exit(120);
    if (::raise(SIGSTOP) != 0) _exit(121);
    (void)::close(STDOUT_FILENO);
    if (target == native_trace_target::steady) {
      auto result = run_steady(true, seconds, true);
      _exit(result.completed_operations != 0 ? 0 : 122);
    }
    if (target == native_trace_target::snapshot) {
      auto result = measure_snapshots(true, iterations, true);
      _exit(result.iterations == iterations ? 0 : 123);
    }
    run_overloads(true);
    _exit(0);
  }

  int status{};
  require(::waitpid(child, &status, 0) == child, "native trace initial wait");
  require(WIFSTOPPED(status), "native trace initial stop");
  constexpr long options = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACECLONE |
                           PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL;
  require(::ptrace(PTRACE_SETOPTIONS, child, nullptr,
                   reinterpret_cast<void*>(options)) == 0,
          "native trace options");

  traced_thread_state threads[64]{};
  m::size_t thread_count{};
  require(trace_thread(threads, thread_count, child) != nullptr,
          "native trace root thread");
  m::size_t live_threads = 1;
  pid_t marker_tid{};
  auto window_state = trace_window_state::awaiting_begin;
  native_trace_counts counts{};
  bool trace_ok = resume_tracee(child);
  bool child_ok{};

  while (trace_ok && live_threads != 0) {
    auto tid = ::waitpid(-1, &status, __WALL);
    if (tid < 0) {
      if (errno == EINTR) continue;
      trace_ok = false;
      break;
    }
    if (!trace_thread(threads, thread_count, tid)) {
      trace_ok = false;
      break;
    }
    if (WIFEXITED(status) || WIFSIGNALED(status)) {
      if (tid == child)
        child_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
      --live_threads;
      continue;
    }
    if (!WIFSTOPPED(status)) continue;

    auto const stop_signal = WSTOPSIG(status);
    auto const event = static_cast<unsigned>(status) >> 16;
    if (stop_signal == SIGTRAP && event == PTRACE_EVENT_CLONE) {
      unsigned long new_tid{};
      if (::ptrace(PTRACE_GETEVENTMSG, tid, nullptr, &new_tid) != 0 ||
          !trace_thread(threads, thread_count, static_cast<pid_t>(new_tid))) {
        trace_ok = false;
        break;
      }
      ++live_threads;
      trace_ok = resume_tracee(tid);
      continue;
    }
    if (stop_signal == (SIGTRAP | 0x80)) {
      __ptrace_syscall_info syscall_info{};
      auto const info_size = ::ptrace(
          PTRACE_GET_SYSCALL_INFO, tid,
          reinterpret_cast<void*>(sizeof(syscall_info)), &syscall_info);
      if (info_size < 0) {
        trace_ok = false;
        break;
      }
      if (syscall_info.op == PTRACE_SYSCALL_INFO_ENTRY)
        inspect_syscall_entry(tid, syscall_info.entry.nr,
                              syscall_info.entry.args, target, marker_tid,
                              window_state, counts);
      trace_ok = resume_tracee(tid);
      continue;
    }
    if (stop_signal == SIGSTOP || stop_signal == SIGTRAP) {
      (void)::ptrace(PTRACE_SETOPTIONS, tid, nullptr,
                     reinterpret_cast<void*>(options));
      trace_ok = resume_tracee(tid);
      continue;
    }
    trace_ok = resume_tracee(tid, stop_signal);
  }

  require(trace_ok, "native trace loop");
  require(child_ok, "native trace child");
  require(window_state == trace_window_state::ended && counts.saw_begin &&
              counts.saw_end,
          "native trace ordered markers");
  require(counts.marker_calls == 2, "native trace marker count");
  auto const zero_backing =
      counts.mmap_calls == 0 && counts.mremap_calls == 0 &&
      counts.brk_calls == 0 && counts.madvise_calls == 0 &&
      counts.mlock_calls == 0 && counts.mlock2_calls == 0 &&
      counts.munlock_calls == 0 && counts.munmap_calls == 0;
  require(zero_backing, "native trace sealed backing syscalls");
  auto const zero_reader_sync = counts.futex_calls == 0 &&
                                counts.epoll_wait_calls == 0 &&
                                counts.epoll_ctl_calls == 0;
  if (target == native_trace_target::snapshot)
    require(zero_reader_sync, "native trace snapshot reader syscalls");

  print_header();
  auto const* epoch = target == native_trace_target::steady ? "seal_to_drain"
                      : target == native_trace_target::overload
                          ? "overload_to_drain"
                          : "snapshot_reader";
  auto report = [epoch](char const* name, m::size_t count,
                        bool status = true) noexcept {
    print_row({
        .record = "trace",
        .epoch = epoch,
        .name = name,
        .metrics_enabled = 1,
        .iterations = count,
        .checksum = count,
        .status = status ? 1u : 0u,
    });
  };
  report("syscall_entries", counts.entry_calls);
  report("prctl_markers", counts.marker_calls, counts.marker_calls == 2);
  report("mmap", counts.mmap_calls, counts.mmap_calls == 0);
  report("mremap", counts.mremap_calls, counts.mremap_calls == 0);
  report("brk", counts.brk_calls, counts.brk_calls == 0);
  report("madvise", counts.madvise_calls, counts.madvise_calls == 0);
  report("mlock", counts.mlock_calls, counts.mlock_calls == 0);
  report("mlock2", counts.mlock2_calls, counts.mlock2_calls == 0);
  report("munlock", counts.munlock_calls, counts.munlock_calls == 0);
  report("munmap", counts.munmap_calls, counts.munmap_calls == 0);
  report("futex", counts.futex_calls,
         target != native_trace_target::snapshot || counts.futex_calls == 0);
  report(
      "epoll_wait_family", counts.epoll_wait_calls,
      target != native_trace_target::snapshot || counts.epoll_wait_calls == 0);
  report(
      "epoll_ctl", counts.epoll_ctl_calls,
      target != native_trace_target::snapshot || counts.epoll_ctl_calls == 0);
  return zero_backing &&
         (target != native_trace_target::snapshot || zero_reader_sync);
}

#else

[[nodiscard]] bool run_native_trace(native_trace_target, m::size_t,
                                    m::size_t) noexcept {
  print_header();
  print_row({
      .record = "trace",
      .epoch = "unsupported",
      .name = "native_ptrace",
      .status = 0,
  });
  return false;
}

#endif

void usage(char const* program) noexcept {
  ::fprintf(stderr,
            "usage: %s run|smoke|snapshot|overload|trace [--seconds=N] "
            "[--iterations=N] [--metrics=on|off] [--trace-markers] "
            "[--target=steady|overload|snapshot]\n",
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
void operator delete(void* pointer) noexcept {
  note_global_deallocation();
  ::free(pointer);
}
void operator delete[](void* pointer) noexcept {
  note_global_deallocation();
  ::free(pointer);
}
void operator delete(void* pointer, m::size_t) noexcept {
  ::operator delete(pointer);
}
void operator delete[](void* pointer, m::size_t) noexcept {
  ::operator delete[](pointer);
}
void operator delete(void* pointer, std::align_val_t) noexcept {
  ::operator delete(pointer);
}
void operator delete[](void* pointer, std::align_val_t) noexcept {
  ::operator delete[](pointer);
}
void operator delete(void* pointer, m::size_t, std::align_val_t) noexcept {
  ::operator delete(pointer);
}
void operator delete[](void* pointer, m::size_t, std::align_val_t) noexcept {
  ::operator delete[](pointer);
}

int main(int argc, char** argv) {
  if (argc < 2 || (!equal(argv[1], "run") && !equal(argv[1], "smoke") &&
                   !equal(argv[1], "snapshot") && !equal(argv[1], "overload") &&
                   !equal(argv[1], "trace"))) {
    usage(argv[0]);
    return 2;
  }
  bool const smoke = equal(argv[1], "smoke");
  bool const snapshot = equal(argv[1], "snapshot");
  bool const overload = equal(argv[1], "overload");
  bool const trace = equal(argv[1], "trace");
  bool metrics = true;
  bool markers{};
  auto trace_target = native_trace_target::steady;
  m::size_t seconds = smoke ? 1 : 60;
  m::size_t iterations = 100'000;
  for (int i = 2; i < argc; ++i) {
    if (starts_with(argv[i], "--seconds=")) {
      seconds = parse_size(argv[i] + 10);
      if (seconds == 0) {
        usage(argv[0]);
        return 2;
      }
    } else if (starts_with(argv[i], "--iterations=")) {
      iterations = parse_size(argv[i] + 13);
      if (iterations == 0) {
        usage(argv[0]);
        return 2;
      }
    } else if (equal(argv[i], "--metrics=on")) {
      metrics = true;
    } else if (equal(argv[i], "--metrics=off")) {
      metrics = false;
    } else if (equal(argv[i], "--trace-markers")) {
      markers = true;
    } else if (equal(argv[i], "--target=steady")) {
      trace_target = native_trace_target::steady;
    } else if (equal(argv[i], "--target=overload")) {
      trace_target = native_trace_target::overload;
    } else if (equal(argv[i], "--target=snapshot")) {
      trace_target = native_trace_target::snapshot;
    } else {
      usage(argv[0]);
      return 2;
    }
  }
  if (trace) return run_native_trace(trace_target, seconds, iterations) ? 0 : 1;
  if (snapshot) {
    auto result = measure_snapshots(metrics, iterations, markers);
    report_snapshots(result, metrics);
    return 0;
  }
  if (overload) {
    run_overloads(markers);
    return 0;
  }
  auto result = run_steady(metrics, seconds, markers);
  report_run(result, metrics);
  return 0;
}
