#define OGI_CORO_REACTOR_TEST_HOOKS 1
#define OGI_RUNTIME_TEST_HOOKS 1

#include <coroutine>
#include <errno.h>
#include <new>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/detail/reactor_metrics.hpp>
#include <ogi/coro/frame_domain.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/memory.hpp>
#include <ogi/mman.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace m = ogi;

namespace {

constexpr m::size_t default_frame_iterations = 1'000'000;
constexpr m::size_t default_advice_pages = 1'000'000;
constexpr m::size_t default_reactor_operations = 100'000;
constexpr m::size_t maximum_reactor_batch = 64;

m::size_t global_allocation_calls = 0;
m::size_t global_deallocation_calls = 0;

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

struct allocation_snapshot {
  m::size_t allocations{};
  m::size_t deallocations{};

  static allocation_snapshot take() noexcept {
    return {
        m::atomic_load(&global_allocation_calls, m::memory_order::relaxed),
        m::atomic_load(&global_deallocation_calls, m::memory_order::relaxed)};
  }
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
  m::size_t result = 0;
  while (*value >= '0' && *value <= '9') {
    auto digit = static_cast<m::size_t>(*value - '0');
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
  m::size_t requested_bytes{};
  m::size_t class_bytes{};
  m::uint64_t elapsed_ns{};
  m::size_t allocations{};
  m::size_t deallocations{};
  m::size_t maps{};
  m::size_t unmaps{};
  m::size_t advice_calls{};
  m::size_t wake_requests{};
  m::size_t wake_syscalls{};
  m::size_t wake_drain_syscalls{};
  m::size_t backend_waits{};
  m::size_t registry_change_syscalls{};
  m::size_t registry_adds{};
  m::size_t registry_modifies{};
  m::size_t registry_deletes{};
  m::size_t duplicate_syscalls{};
  m::size_t duplicate_close_syscalls{};
  m::size_t validation_syscalls{};
  m::size_t data_syscalls{};
  m::size_t completion_posts{};
  m::size_t registry_probes{};
  m::size_t speculative_attempts{};
  m::size_t speculative_hits{};
  m::size_t speculative_misses{};
  m::size_t checksum{};
};

// Keep the Phase 19 test-hook workload valid at both the frozen baseline and
// the candidate. Distinct struct members are named explicitly; equal types and
// adjacent layout do not make them an array for pointer arithmetic.
void reset_reactor_metrics() noexcept {
  auto& value = m::detail::reactor_test_metrics_state;
  m::atomic_store(&value.wake_requests, m::size_t{}, m::memory_order::relaxed);
  m::atomic_store(&value.wake_syscalls, m::size_t{}, m::memory_order::relaxed);
  m::atomic_store(&value.wake_drain_syscalls, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.backend_wait_syscalls, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.registry_change_syscalls, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.registry_add_records, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.registry_modify_records, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.registry_delete_records, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.duplicate_syscalls, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.duplicate_close_syscalls, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.validation_syscalls, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.data_read_syscalls, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.data_write_syscalls, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.completion_posts, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.registry_probes, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.speculative_attempts, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.speculative_hits, m::size_t{},
                  m::memory_order::relaxed);
  m::atomic_store(&value.speculative_misses, m::size_t{},
                  m::memory_order::relaxed);
}

m::detail::reactor_test_metrics read_reactor_metrics() noexcept {
  auto& value = m::detail::reactor_test_metrics_state;
  return {
      m::atomic_load(&value.wake_requests, m::memory_order::relaxed),
      m::atomic_load(&value.wake_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.wake_drain_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.backend_wait_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.registry_change_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.registry_add_records, m::memory_order::relaxed),
      m::atomic_load(&value.registry_modify_records, m::memory_order::relaxed),
      m::atomic_load(&value.registry_delete_records, m::memory_order::relaxed),
      m::atomic_load(&value.duplicate_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.duplicate_close_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.validation_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.data_read_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.data_write_syscalls, m::memory_order::relaxed),
      m::atomic_load(&value.completion_posts, m::memory_order::relaxed),
      m::atomic_load(&value.registry_probes, m::memory_order::relaxed),
      m::atomic_load(&value.speculative_attempts, m::memory_order::relaxed),
      m::atomic_load(&value.speculative_hits, m::memory_order::relaxed),
      m::atomic_load(&value.speculative_misses, m::memory_order::relaxed),
  };
}

int report(measurement const& value) noexcept {
  printf(
      "schema\tfamily\titerations\tbatch\trequested_bytes\tclass_bytes\t"
      "elapsed_ns\tns_per_operation\tallocations\tdeallocations\tmap\t"
      "unmap\tadvice\twake_requests\twake_syscalls\tbackend_waits\t"
      "wake_drain_syscalls\t"
      "registry_change_syscalls\tregistry_adds\tregistry_modifies\t"
      "registry_deletes\tduplicates\tduplicate_closes\t"
      "validation_syscalls\tdata_syscalls\t"
      "completion_posts\tregistry_probes\tspeculative_attempts\t"
      "speculative_hits\tspeculative_misses\tchecksum\n");
  auto per_operation = value.iterations == 0
                           ? 0.0
                           : static_cast<double>(value.elapsed_ns) /
                                 static_cast<double>(value.iterations);
  printf(
      "1\t%s\t%zu\t%zu\t%zu\t%zu\t%llu\t%.3f\t%zu\t%zu\t%zu\t%zu\t"
      "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t"
      "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\n",
      value.family, value.iterations, value.batch, value.requested_bytes,
      value.class_bytes, static_cast<unsigned long long>(value.elapsed_ns),
      per_operation, value.allocations, value.deallocations, value.maps,
      value.unmaps, value.advice_calls, value.wake_requests,
      value.wake_syscalls, value.backend_waits, value.wake_drain_syscalls,
      value.registry_change_syscalls, value.registry_adds,
      value.registry_modifies, value.registry_deletes, value.duplicate_syscalls,
      value.duplicate_close_syscalls, value.validation_syscalls,
      value.data_syscalls, value.completion_posts, value.registry_probes,
      value.speculative_attempts, value.speculative_hits,
      value.speculative_misses, value.checksum);
  return 0;
}

inline constexpr m::frame_class_options frame_classes[] = {
    {64, 1, 64},     {256, 1, 64},     {1024, 1, 64},    {2048, 1, 64},
    {4096, 1, 4096}, {16384, 1, 4096}, {65536, 1, 4096},
};
inline constexpr m::frame_domain_options frame_options{
    frame_classes,
    sizeof(frame_classes) / sizeof(frame_classes[0]),
    m::frame_oversize_policy::planned_page_class,
    sizeof(frame_classes) / sizeof(frame_classes[0]) - 1,
    {},
    1,
    0,
};
inline constexpr auto frame_required =
    m::frame_domain::requirements(frame_options);
static_assert(frame_required.has_value());
alignas(4096) unsigned char frame_storage[frame_required->backing_bytes];

m::size_t class_for_request(m::size_t bytes) noexcept {
  for (auto const& cls : frame_classes)
    if (bytes <= cls.usable_bytes) return cls.usable_bytes;
  return 0;
}

measurement measure_frame(m::size_t requested, m::size_t iterations,
                          bool expect_success = true) noexcept {
  auto region = m::borrowed_region<m::frame_domain_storage_tag>::try_make(
      frame_storage, sizeof(frame_storage), frame_required->alignment,
      m::resource_provenance{0x1901});
  if (!region) m::trap();
  auto domain = m::frame_domain::try_prepare(*region, frame_options);
  if (!domain) m::trap();

  m::detail::runtime_backing_test_hooks backing{};
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks, &backing,
                  m::memory_order::release);
  auto allocation_before = allocation_snapshot::take();
  auto start = now_ns();
  for (m::size_t i = 0; i < iterations; ++i) {
    auto block = domain->try_allocate(requested);
    if (expect_success) {
      if (!block) m::trap();
      auto released = m::frame_domain_ref::try_deallocate(*block, requested);
      if (!released) m::trap();
    } else if (block) {
      m::trap();
    }
  }
  auto finish = now_ns();
  m::size_t observed_class_bytes{};
  if (expect_success) {
    auto observed = domain->try_allocate(requested);
    if (!observed) m::trap();
    auto footer = m::frame_domain_detail::read_footer(*observed, requested);
    if (footer.class_index == m::no_frame_class ||
        footer.class_index >= sizeof(frame_classes) / sizeof(frame_classes[0]))
      m::trap();
    observed_class_bytes = frame_classes[footer.class_index].usable_bytes;
    auto released = m::frame_domain_ref::try_deallocate(*observed, requested);
    if (!released) m::trap();
  }
  auto allocation_after = allocation_snapshot::take();
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
                  m::memory_order::release);
  if (backing.map_calls != 0 || backing.unmap_calls != 0 ||
      backing.advise_calls != 0 || backing.residency_calls != 0 ||
      backing.lock_calls != 0 || backing.unlock_calls != 0)
    m::trap();
  auto snapshot = domain->snapshot();
  if (snapshot.current != 0 ||
      snapshot.rejections != (expect_success ? 0 : iterations) ||
      snapshot.failures != 0 ||
      observed_class_bytes != class_for_request(requested))
    m::trap();
  measurement result{};
  result.family = expect_success ? "frame" : "frame_oversize_reject";
  result.iterations = iterations;
  result.batch = 1;
  result.requested_bytes = requested;
  result.class_bytes = observed_class_bytes;
  result.elapsed_ns = finish - start;
  result.allocations =
      allocation_after.allocations - allocation_before.allocations;
  result.deallocations =
      allocation_after.deallocations - allocation_before.deallocations;
  result.maps = backing.map_calls;
  result.unmaps = backing.unmap_calls;
  result.advice_calls = backing.advise_calls;
  result.checksum = requested ^ observed_class_bytes;
  return result;
}

struct recording_frame_provider {
  static constexpr bool planned = false;
  static inline m::size_t requested{};

  static void* try_allocate(m::size_t bytes) noexcept {
    requested = bytes;
    return ::malloc(bytes);
  }
  static void deallocate(void* ptr, m::size_t) noexcept { ::free(ptr); }
};

struct corpus_trait : m::inline_trait {
  using frame_provider = recording_frame_provider;
};

template <m::size_t LocalBytes>
m::task<m::size_t, corpus_trait> corpus_task() {
  volatile unsigned char local[LocalBytes == 0 ? 1 : LocalBytes]{};
  local[0] = static_cast<unsigned char>(LocalBytes);
  co_await std::suspend_always{};
  co_return static_cast<m::size_t>(local[0]);
}

template <m::size_t LocalBytes>
void report_corpus_row() noexcept {
  recording_frame_provider::requested = 0;
  auto pending = corpus_task<LocalBytes>();
  printf("1\tframe_corpus\t%zu\t%zu\n", LocalBytes,
         recording_frame_provider::requested);
}

int report_frame_corpus() noexcept {
  printf("schema\tfamily\tlocal_bytes\tcompiler_requested_bytes\n");
  report_corpus_row<0>();
  report_corpus_row<64>();
  report_corpus_row<256>();
  report_corpus_row<1024>();
  report_corpus_row<2048>();
  report_corpus_row<4096>();
  report_corpus_row<16384>();
  report_corpus_row<65536>();
  return 0;
}

using advice_page_allocator = m::page_allocator<18, 12>;
using advice_chain_allocator = m::chain_allocator<advice_page_allocator>;

measurement measure_page_advice(
    m::size_t pages, bool chain_extent,
    m::page_advice_policy policy = m::page_advice_policy::deferred) noexcept {
  constexpr m::size_t page_count = 64;
  constexpr m::size_t region_bytes = m::size_t{1} << 18;
  m::mapped_region<18> region{region_bytes};
  alignas(advice_page_allocator::metadata_alignment) char
      page_metadata[advice_page_allocator::metadata_size];
  m::page_advice_run advice_runs[8]{};
  m::page_advice_options advice_options{};
  advice_options.policy = policy;
  if (policy == m::page_advice_policy::deferred) {
    advice_options.quarantine_runs = advice_runs;
    advice_options.quarantine_capacity = 8;
    advice_options.flush_threshold_pages = page_count;
  }
  advice_page_allocator allocator{page_metadata, region.as_span().data,
                                  advice_options};
  m::detail::runtime_backing_test_hooks backing{};
  allocation_snapshot allocation_before{};
  allocation_snapshot allocation_after{};

  m::size_t completed = 0;
  m::uint64_t start = 0;
  m::uint64_t finish = 0;
  if (!chain_extent) {
    m::atomic_store(&m::detail::runtime_backing_active_test_hooks, &backing,
                    m::memory_order::release);
    allocation_before = allocation_snapshot::take();
    start = now_ns();
    while (completed < pages) {
      auto run = allocator.allocate(
          static_cast<advice_page_allocator::page_t>(page_count));
      if (run == advice_page_allocator::nil_page) m::trap();
      for (m::size_t i = 0; i < page_count; ++i)
        allocator.deallocate(
            static_cast<advice_page_allocator::page_t>(run + i),
            advice_page_allocator::page_t{1});
      completed += page_count;
    }
    finish = now_ns();
  } else {
    alignas(advice_chain_allocator::metadata_alignment) char
        chain_metadata[advice_chain_allocator::metadata_size];
    advice_chain_allocator chain{allocator, chain_metadata};
    m::atomic_store(&m::detail::runtime_backing_active_test_hooks, &backing,
                    m::memory_order::release);
    allocation_before = allocation_snapshot::take();
    start = now_ns();
    while (completed < pages) {
      auto segment = chain.allocate(region_bytes / 2);
      if (!segment.data || segment.count < region_bytes / 2) m::trap();
      auto segment_pages = static_cast<m::size_t>(segment.count) /
                           advice_page_allocator::page_size;
      chain.deallocate(segment.data, segment.count);
      completed += segment_pages;
    }
  }
  (void)allocator.flush_deferred_advice();
  finish = now_ns();
  allocation_after = allocation_snapshot::take();

  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
                  m::memory_order::release);
  if (backing.map_calls != 0 || backing.unmap_calls != 0 ||
      backing.residency_calls != 0 || backing.lock_calls != 0 ||
      backing.unlock_calls != 0)
    m::trap();
  measurement result{};
  result.family =
      chain_extent                                 ? "chain_extent_advice"
      : policy == m::page_advice_policy::immediate ? "page_immediate_advice"
      : policy == m::page_advice_policy::skip      ? "page_skip_advice"
                                                   : "page_deferred_advice";
  result.iterations = completed;
  result.batch = page_count;
  result.requested_bytes = advice_page_allocator::page_size;
  result.elapsed_ns = finish - start;
  result.allocations =
      allocation_after.allocations - allocation_before.allocations;
  result.deallocations =
      allocation_after.deallocations - allocation_before.deallocations;
  result.maps = backing.map_calls;
  result.unmaps = backing.unmap_calls;
  result.advice_calls = backing.advise_calls;
  auto advice = allocator.advice_snapshot();
  auto const expected_advice_calls =
      policy == m::page_advice_policy::skip ? m::size_t{0}
      : policy == m::page_advice_policy::immediate
          ? completed
          : completed / page_count + (completed % page_count == 0 ? 0 : 1);
  auto const expected_high_water_pages =
      completed < page_count ? completed : page_count;
  bool deferred_ok =
      policy != m::page_advice_policy::deferred ||
      (advice.high_water_runs == 1 &&
       advice.high_water_pages == expected_high_water_pages &&
       advice.flushes == expected_advice_calls &&
       advice.pressure_flushes == 0 && advice.advised_pages == completed &&
       advice.skipped_pages == 0);
  bool immediate_ok =
      policy != m::page_advice_policy::immediate ||
      (advice.high_water_runs == 0 && advice.advised_pages == completed &&
       advice.skipped_pages == 0);
  bool skip_ok =
      policy != m::page_advice_policy::skip ||
      (advice.high_water_runs == 0 && advice.advice_calls == 0 &&
       advice.advised_pages == 0 && advice.skipped_pages == completed);
  if (result.allocations != 0 || result.deallocations != 0 ||
      advice.quarantine_runs != 0 || advice.quarantine_pages != 0 ||
      advice.advice_calls != expected_advice_calls ||
      advice.advice_calls != backing.advise_calls || !deferred_ok ||
      !immediate_ok || !skip_ok)
    m::trap();
  result.checksum = completed;
  return result;
}

struct reactor_peer_state {
  int peer_fds[maximum_reactor_batch]{};
  m::size_t targets[maximum_reactor_batch]{};
  m::size_t drained[maximum_reactor_batch]{};
  m::size_t batch{};
  bool peer_writes{};
  bool wait_for_registry{};
  m::size_t start{};
  m::size_t primed{};
  m::size_t transferred{};
  m::size_t failure{};
};

void* run_reactor_peer(void* raw) noexcept {
  auto* state = static_cast<reactor_peer_state*>(raw);
  while (m::atomic_load(&state->start, m::memory_order::acquire) == 0)
    ::sched_yield();

  m::size_t progress[maximum_reactor_batch]{};
  unsigned char bytes[256]{};
  for (m::size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = 1;

  if (state->peer_writes && !state->wait_for_registry) {
    for (m::size_t i = 0; i < state->batch; ++i) {
      for (;;) {
        auto n = ::write(state->peer_fds[i], bytes, 1);
        if (n == 1) {
          progress[i] = 1;
          break;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          ::sched_yield();
          continue;
        }
        m::atomic_store(&state->failure, m::size_t{1},
                        m::memory_order::release);
        return nullptr;
      }
    }
    m::atomic_store(&state->primed, m::size_t{1}, m::memory_order::release);
  } else {
    m::atomic_store(&state->primed, m::size_t{1}, m::memory_order::release);
  }

  if (state->wait_for_registry) {
    m::size_t expected_adds = 0;
    for (m::size_t round = 0;; ++round) {
      m::size_t active = 0;
      for (m::size_t i = 0; i < state->batch; ++i)
        if (round < state->targets[i]) ++active;
      if (active == 0) return nullptr;
      expected_adds += active;
      while (read_reactor_metrics().registry_add_records < expected_adds) {
        if (m::atomic_load(&state->failure, m::memory_order::acquire) != 0)
          return nullptr;
        ::sched_yield();
      }
      for (m::size_t i = 0; i < state->batch; ++i) {
        if (round >= state->targets[i]) continue;
        for (;;) {
          auto n = ::write(state->peer_fds[i], bytes, 1);
          if (n == 1) break;
          if (n < 0 && errno == EINTR) continue;
          if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            ::sched_yield();
            continue;
          }
          m::atomic_store(&state->failure, m::size_t{1},
                          m::memory_order::release);
          return nullptr;
        }
      }
    }
  }

  m::size_t total = state->peer_writes ? state->batch : 0;
  while (total < state->transferred) {
    bool moved = false;
    for (m::size_t i = 0; i < state->batch; ++i) {
      if (progress[i] >= state->targets[i]) continue;
      auto left = state->targets[i] - progress[i];
      auto count = left < sizeof(bytes) ? left : sizeof(bytes);
      ssize_t n = state->peer_writes ? ::write(state->peer_fds[i], bytes, count)
                                     : ::read(state->peer_fds[i], bytes, count);
      if (n > 0) {
        progress[i] += static_cast<m::size_t>(n);
        if (!state->peer_writes)
          m::atomic_store(&state->drained[i], progress[i],
                          m::memory_order::release);
        total += static_cast<m::size_t>(n);
        moved = true;
        continue;
      }
      if (n < 0 && errno == EINTR) {
        moved = true;
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
      m::atomic_store(&state->failure, m::size_t{1}, m::memory_order::release);
      return nullptr;
    }
    if (!moved) ::sched_yield();
  }
  return nullptr;
}

struct reactor_work_state {
  m::async_file_descriptor* descriptors{};
  m::size_t* targets{};
  reactor_peer_state* peer{};
  bool read_mode{};
  m::size_t completed{};
  m::size_t failures{};
  m::size_t checksum{};
};

m::task<void, m::io_trait> run_reactor_worker(reactor_work_state* state,
                                              m::size_t index) {
  unsigned char value = static_cast<unsigned char>(index + 1);
  for (m::size_t i = 0; i < state->targets[index]; ++i) {
    m::io_result<m::size_t> result =
        state->read_mode
            ? co_await state->descriptors[index].read_some(
                  m::mutable_buffer{reinterpret_cast<m::byte*>(&value), 1})
            : co_await state->descriptors[index].write_some(
                  m::const_buffer{reinterpret_cast<m::byte const*>(&value), 1});
    if (!result || result.get<0>() != 1) {
      m::atomic_fetch_add(&state->failures, m::size_t{1},
                          m::memory_order::release);
      break;
    }
    m::atomic_fetch_add(&state->checksum, static_cast<m::size_t>(value) + 1,
                        m::memory_order::relaxed);
    // A one-byte AF_UNIX write consumes substantially more than one byte of
    // socket accounting. Keep the measurement's pre-ready premise explicit
    // even when the reactor and its peer share one benchmark CPU.
    if (!state->read_mode && ((i + 1) % 64) == 0) {
      while (m::atomic_load(&state->peer->drained[index],
                            m::memory_order::acquire) < i + 1)
        ::sched_yield();
    }
  }
  m::atomic_fetch_add(&state->completed, m::size_t{1},
                      m::memory_order::release);
}

bool wait_for_value(m::size_t* value, m::size_t expected) noexcept {
  auto start = now_ns();
  while (m::atomic_load(value, m::memory_order::acquire) != expected) {
    if (now_ns() - start > m::uint64_t{120} * 1'000'000'000) return false;
    ::sched_yield();
  }
  return true;
}

measurement measure_reactor(bool read_mode, m::size_t operations,
                            m::size_t batch,
                            bool force_initial_miss = false) noexcept {
  if (batch == 0 || batch > maximum_reactor_batch || operations < batch)
    m::trap();

  m::io_reactor_options options{};
  options.post_queue_capacity = m::io_reactor::minimum_post_queue_capacity(128);
  options.event_batch_size = batch;
  options.descriptor_capacity = batch;
  options.operation_capacity = batch;
  options.speculative_io = true;
  options.threads.stack_bytes = m::size_t{512} << 10;
  m::io_reactor reactor{options};

  m::async_file_descriptor descriptors[maximum_reactor_batch];
  int peer_fds[maximum_reactor_batch];
  for (m::size_t i = 0; i < maximum_reactor_batch; ++i) peer_fds[i] = -1;
  for (m::size_t i = 0; i < batch; ++i) {
    int pair[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                     pair) != 0)
      m::trap();
    descriptors[i] = m::async_file_descriptor{reactor, pair[0]};
    peer_fds[i] = pair[1];
  }

  m::size_t targets[maximum_reactor_batch]{};
  auto base = operations / batch;
  auto extra = operations % batch;
  m::size_t write_checksum{};
  for (m::size_t i = 0; i < batch; ++i) {
    targets[i] = base + (i < extra ? 1 : 0);
    write_checksum += targets[i] * (i + 2);
  }
  // Read-side peers use a constant byte, making the exact oracle independent
  // of valid partial SOCK_STREAM writes and batching boundaries.
  auto const expected_checksum = read_mode ? operations * 2 : write_checksum;

  reactor_peer_state peer{};
  peer.batch = batch;
  peer.peer_writes = read_mode;
  peer.wait_for_registry = force_initial_miss;
  peer.transferred = operations;
  for (m::size_t i = 0; i < batch; ++i) {
    peer.peer_fds[i] = peer_fds[i];
    peer.targets[i] = targets[i];
  }

  reactor_work_state work{descriptors, targets, &peer, read_mode, 0, 0, 0};
  m::io_env environment{
      m::executor_ref{reactor}, m::executor_ref{reactor}, {}, {}};
  std::coroutine_handle<> handles[maximum_reactor_batch]{};
  {
    m::detail::current_owner_guard owner{m::executor_ref{reactor}};
    m::scoped_io_env env{environment};
    for (m::size_t i = 0; i < batch; ++i) {
      auto task = run_reactor_worker(&work, i);
      if (!task) m::trap();
      handles[i] = task.release();
    }
  }

  pthread_t peer_thread{};
  if (::pthread_create(&peer_thread, nullptr, &run_reactor_peer, &peer) != 0)
    m::trap();
  m::atomic_store(&peer.start, m::size_t{1}, m::memory_order::release);
  if (!wait_for_value(&peer.primed, 1)) m::trap();

  m::detail::runtime_backing_test_hooks backing{};
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks, &backing,
                  m::memory_order::release);
  auto allocation_before = allocation_snapshot::take();
  reset_reactor_metrics();
  auto start = now_ns();
  for (m::size_t i = 0; i < batch; ++i) reactor.post(handles[i]);
  if (!wait_for_value(&work.completed, batch)) m::trap();
  auto finish = now_ns();
  auto metrics = read_reactor_metrics();
  auto allocation_after = allocation_snapshot::take();
  m::atomic_store(&m::detail::runtime_backing_active_test_hooks,
                  static_cast<m::detail::runtime_backing_test_hooks*>(nullptr),
                  m::memory_order::release);
  if (backing.map_calls != 0 || backing.unmap_calls != 0 ||
      backing.advise_calls != 0 || backing.residency_calls != 0 ||
      backing.lock_calls != 0 || backing.unlock_calls != 0 ||
      m::atomic_load(&work.checksum, m::memory_order::acquire) !=
          expected_checksum)
    m::trap();

  bool ready_counts =
      !force_initial_miss && metrics.speculative_attempts == operations &&
      metrics.speculative_hits == operations &&
      metrics.speculative_misses == 0 && metrics.registry_add_records == 0 &&
      metrics.registry_modify_records == 0 &&
      metrics.registry_delete_records == 0 &&
      metrics.data_read_syscalls + metrics.data_write_syscalls == operations &&
      metrics.completion_posts == 0;
  bool miss_counts = force_initial_miss &&
                     metrics.speculative_attempts == operations &&
                     metrics.speculative_hits == 0 &&
                     metrics.speculative_misses == operations &&
                     metrics.registry_add_records == operations &&
                     metrics.registry_modify_records == 0 &&
                     metrics.registry_delete_records == operations &&
                     metrics.data_read_syscalls + metrics.data_write_syscalls ==
                         operations * 2 &&
                     metrics.completion_posts == 0;
  if (!ready_counts && !miss_counts) m::trap();

  if (::pthread_join(peer_thread, nullptr) != 0) m::trap();
  if (m::atomic_load(&peer.failure, m::memory_order::acquire) != 0 ||
      m::atomic_load(&work.failures, m::memory_order::acquire) != 0)
    m::trap();

  for (m::size_t i = 0; i < batch; ++i) {
    descriptors[i].reset();
    (void)::close(peer_fds[i]);
  }
  reactor.stop();

  measurement result{};
  result.family = force_initial_miss ? "reactor_initial_miss_read"
                                     : (read_mode ? "reactor_ready_read"
                                                  : "reactor_ready_write");
  result.iterations = operations;
  result.batch = batch;
  result.requested_bytes = 1;
  result.elapsed_ns = finish - start;
  result.allocations =
      allocation_after.allocations - allocation_before.allocations;
  result.deallocations =
      allocation_after.deallocations - allocation_before.deallocations;
  result.maps = backing.map_calls;
  result.unmaps = backing.unmap_calls;
  result.advice_calls = backing.advise_calls;
  result.wake_requests = metrics.wake_requests;
  result.wake_syscalls = metrics.wake_syscalls;
  result.wake_drain_syscalls = metrics.wake_drain_syscalls;
  result.backend_waits = metrics.backend_wait_syscalls;
  result.registry_change_syscalls = metrics.registry_change_syscalls;
  result.registry_adds = metrics.registry_add_records;
  result.registry_modifies = metrics.registry_modify_records;
  result.registry_deletes = metrics.registry_delete_records;
  result.duplicate_syscalls = metrics.duplicate_syscalls;
  result.duplicate_close_syscalls = metrics.duplicate_close_syscalls;
  result.validation_syscalls = metrics.validation_syscalls;
  result.data_syscalls =
      metrics.data_read_syscalls + metrics.data_write_syscalls;
  result.completion_posts = metrics.completion_posts;
  result.registry_probes = metrics.registry_probes;
  result.speculative_attempts = metrics.speculative_attempts;
  result.speculative_hits = metrics.speculative_hits;
  result.speculative_misses = metrics.speculative_misses;
  result.checksum = m::atomic_load(&work.checksum, m::memory_order::acquire);
  return result;
}

void usage(char const* program) noexcept {
  fprintf(stderr,
          "usage: %s MODE [--iterations=N] [--batch=1|16|64]\n"
          "MODE: frame-64 | frame-256 | frame-1024 | frame-2048 | "
          "frame-2049 | frame-4096 | frame-16384 | frame-65536 | "
          "frame-oversize | frame-corpus | advice-immediate | "
          "advice-deferred | advice-skip | chain-extent | "
          "reactor-read | reactor-write | reactor-miss-read\n",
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
  if (argc < 2) {
    usage(argv[0]);
    return 2;
  }
  m::size_t iterations = 0;
  m::size_t batch = 1;
  for (int i = 2; i < argc; ++i) {
    if (starts_with(argv[i], "--iterations=")) {
      iterations = parse_size(argv[i] + 13);
    } else if (starts_with(argv[i], "--batch=")) {
      batch = parse_size(argv[i] + 8);
    } else {
      usage(argv[0]);
      return 2;
    }
    if (iterations == 0 && starts_with(argv[i], "--iterations=")) {
      usage(argv[0]);
      return 2;
    }
  }

  if (equal(argv[1], "frame-corpus")) return report_frame_corpus();

  struct frame_mode {
    char const* name;
    m::size_t bytes;
  };
  constexpr frame_mode frame_modes[] = {
      {"frame-64", 64},       {"frame-256", 256},     {"frame-1024", 1024},
      {"frame-2048", 2048},   {"frame-2049", 2049},   {"frame-4096", 4096},
      {"frame-16384", 16384}, {"frame-65536", 65536},
  };
  for (auto const& mode : frame_modes) {
    if (equal(argv[1], mode.name))
      return report(measure_frame(
          mode.bytes, iterations == 0 ? default_frame_iterations : iterations));
  }
  if (equal(argv[1], "frame-oversize"))
    return report(measure_frame(
        65537, iterations == 0 ? default_frame_iterations : iterations, false));

  if (equal(argv[1], "advice-deferred"))
    return report(measure_page_advice(
        iterations == 0 ? default_advice_pages : iterations, false));
  if (equal(argv[1], "advice-immediate"))
    return report(
        measure_page_advice(iterations == 0 ? default_advice_pages : iterations,
                            false, m::page_advice_policy::immediate));
  if (equal(argv[1], "advice-skip"))
    return report(
        measure_page_advice(iterations == 0 ? default_advice_pages : iterations,
                            false, m::page_advice_policy::skip));
  if (equal(argv[1], "chain-extent"))
    return report(measure_page_advice(
        iterations == 0 ? default_advice_pages : iterations, true));
  if (equal(argv[1], "reactor-read"))
    return report(measure_reactor(
        true, iterations == 0 ? default_reactor_operations : iterations,
        batch));
  if (equal(argv[1], "reactor-write"))
    return report(measure_reactor(
        false, iterations == 0 ? default_reactor_operations : iterations,
        batch));
  if (equal(argv[1], "reactor-miss-read"))
    return report(measure_reactor(
        true, iterations == 0 ? default_reactor_operations : iterations, batch,
        true));

  usage(argv[0]);
  return 2;
}
