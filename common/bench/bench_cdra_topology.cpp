#define OGI_TEST_PAGE_ALLOCATOR_HOOKS 1

#include <ogi/experimental/cdra_planned_builder.hpp>

#include <ogi/memory.hpp>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

namespace m = ogi;
namespace x = ogi::experimental;

namespace {

#ifndef OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT
#define OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT 12
#endif

constexpr m::size_t leaf_shift = OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT;
static_assert(leaf_shift == 12 || leaf_shift == 14);
using cdra = x::cooperative_dyadic_region_allocator<32, leaf_shift>;
using page_allocator = m::page_allocator<32, leaf_shift>;
constexpr m::size_t arena_bytes = m::size_t{1} << 32;
constexpr m::size_t leaf_bytes = m::size_t{1} << leaf_shift;
constexpr m::size_t page_count = arena_bytes / leaf_bytes;
constexpr m::size_t standard_elements = 151535;
constexpr m::size_t standard_application_bytes =
    standard_elements * sizeof(int);
constexpr m::size_t standard_allocated_bytes = 606208;
static_assert(standard_allocated_bytes % leaf_bytes == 0);
constexpr m::size_t standard_leaves = standard_allocated_bytes / leaf_bytes;
constexpr m::size_t exact_cycle_bytes = m::size_t{1} << 19;
constexpr m::size_t exact_cycle_leaves = exact_cycle_bytes / leaf_bytes;
constexpr unsigned exact_cycle_order = 19 - leaf_shift;
static_assert(exact_cycle_leaves == (m::size_t{1} << exact_cycle_order));

struct bench_value {
  int value{};
  static inline m::size_t direct_constructors{};
  static inline m::size_t copy_move_constructors{};
  static inline m::size_t destructors{};

  explicit bench_value(int input) noexcept : value{input} {
    ++direct_constructors;
  }
  bench_value(const bench_value& other) noexcept : value{other.value} {
    ++copy_move_constructors;
  }
  bench_value(bench_value&& other) noexcept : value{other.value} {
    ++copy_move_constructors;
  }
  bench_value& operator=(const bench_value&) = delete;
  bench_value& operator=(bench_value&&) = delete;
  ~bench_value() noexcept { ++destructors; }

  static void reset() noexcept {
    direct_constructors = 0;
    copy_move_constructors = 0;
    destructors = 0;
  }
};

static_assert(sizeof(bench_value) == sizeof(int));
static_assert(leaf_bytes % sizeof(bench_value) == 0);
constexpr m::size_t elements_per_leaf = leaf_bytes / sizeof(bench_value);

struct metrics {
  m::size_t operations{};
  m::size_t elapsed_ns{};
  m::size_t requested_bytes{};
  m::size_t allocator_requested_bytes{};
  m::size_t returned_bytes{};
  m::size_t committed_bytes{};
  m::size_t live_bytes{};
  m::size_t peak_owned_bytes{};
  m::size_t metadata_bytes{};
  m::size_t frontier_bytes{};
  m::size_t bookkeeping_bytes{};
  m::size_t directory_used_entries{};
  m::size_t directory_capacity{};
  m::size_t directory_provisioned_bytes{};
  m::size_t segments_returned{};
  m::size_t elements_constructed{};
  m::size_t copy_move_constructors{};
  m::size_t destructor_calls{};
  m::size_t saved_pointer_failures{};
  m::size_t allocation_calls{};
  m::size_t release_calls{};
  m::size_t plan_attempts{};
  m::size_t envelope_visited_nodes{};
  m::size_t fallback_visited_nodes{};
  m::size_t claim_preflight_nodes{};
  m::size_t claim_commit_nodes{};
  m::size_t release_parent_nodes{};
  m::size_t ownership_validation_nodes{};
  m::size_t frontier_queries{};
  m::size_t frontier_order_reads{};
  m::size_t frontier_skipped_orders{};
  m::size_t frontier_capacity_rejections{};
  m::size_t observation_units{};
  m::size_t full_validation_state_reads{};
  m::size_t split_operations{};
  m::size_t coalesce_operations{};
  m::size_t largest_free_bytes{};
  m::size_t late_large_success{};
  m::size_t full_recovery{};
  m::size_t rejection_observed{};
  uint64_t checksum{};
};

static m::size_t now_ns() noexcept {
  timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0) {
    perror("clock_gettime");
    abort();
  }
  return static_cast<m::size_t>(value.tv_sec) * m::size_t{1000000000} +
         static_cast<m::size_t>(value.tv_nsec);
}

static bool strings_equal(const char* lhs, const char* rhs) noexcept {
  return ::strcmp(lhs, rhs) == 0;
}

static m::size_t parse_size(const char* text) noexcept {
  if (!text || *text == 0) return 0;
  m::size_t value = 0;
  while (*text >= '0' && *text <= '9') {
    auto digit = static_cast<m::size_t>(*text - '0');
    if (value > (~m::size_t{0} - digit) / 10) return 0;
    value = value * 10 + digit;
    ++text;
  }
  return *text == 0 ? value : 0;
}

static void add_live(metrics& out, m::size_t bytes) noexcept {
  out.live_bytes += bytes;
  if (out.live_bytes > out.peak_owned_bytes)
    out.peak_owned_bytes = out.live_bytes;
}

static void compiler_memory_barrier() noexcept {
  __asm__ __volatile__("" ::: "memory");
}

class aligned_buffer {
  void* data_{};

 public:
  aligned_buffer(m::size_t bytes, m::size_t alignment) noexcept {
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    if (::posix_memalign(&data_, alignment, bytes) != 0 || !data_) {
      fprintf(stderr, "buffer allocation failed: bytes=%zu alignment=%zu\n",
              static_cast<size_t>(bytes), static_cast<size_t>(alignment));
      abort();
    }
    ::memset(data_, 0, bytes);
  }
  ~aligned_buffer() noexcept { ::free(data_); }
  aligned_buffer(const aligned_buffer&) = delete;
  aligned_buffer& operator=(const aligned_buffer&) = delete;
  void* data() const noexcept { return data_; }
};

class aligned_arena {
  void* mapping_{};
  m::size_t mapping_bytes_{};
  m::byte* data_{};

 public:
  aligned_arena() noexcept : mapping_bytes_{arena_bytes + leaf_bytes} {
    mapping_ = ::mmap(nullptr, mapping_bytes_, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping_ == MAP_FAILED) {
      fprintf(stderr, "arena mmap failed: errno=%d\n", errno);
      abort();
    }
    auto address = reinterpret_cast<m::uintptr_t>(mapping_);
    auto aligned = (address + leaf_bytes - 1) & ~(leaf_bytes - 1);
    data_ = reinterpret_cast<m::byte*>(aligned);
  }
  ~aligned_arena() noexcept {
    if (mapping_ && mapping_ != MAP_FAILED)
      (void)::munmap(mapping_, mapping_bytes_);
  }
  aligned_arena(const aligned_arena&) = delete;
  aligned_arena& operator=(const aligned_arena&) = delete;
  m::byte* data() const noexcept { return data_; }
};

template <bool WithFrontier>
struct cdra_environment {
  aligned_arena arena{};
  aligned_buffer metadata{cdra::metadata_size, cdra::metadata_alignment};
  aligned_buffer frontier{WithFrontier ? cdra::frontier_size : 1,
                          cdra::frontier_alignment};
  cdra allocator{};

  cdra_environment() noexcept {
    auto initialized = [&]() noexcept {
      if constexpr (WithFrontier)
        return allocator.initialize_with_frontier(
            arena.data(), arena_bytes, metadata.data(), cdra::metadata_size,
            frontier.data(), cdra::frontier_size);
      return allocator.initialize(arena.data(), arena_bytes, metadata.data(),
                                  cdra::metadata_size);
    }();
    if (!initialized) {
      fprintf(stderr, "CDRA initialization failed: %u\n",
              static_cast<unsigned>(initialized.error()));
      abort();
    }
  }
};

struct page_environment {
  aligned_arena arena{};
  aligned_buffer metadata{page_allocator::metadata_size,
                          page_allocator::metadata_alignment};
  page_allocator allocator;

  page_environment() noexcept
      : allocator{static_cast<char*>(metadata.data()),
                  arena.data(),
                  {m::page_advice_policy::skip}} {}
};

static m::size_t delta(m::size_t after, m::size_t before) noexcept {
  return after >= before ? after - before : 0;
}

template <bool WithFrontier>
static void initialize_cdra_metrics(metrics& out) noexcept {
  out.metadata_bytes = cdra::metadata_size;
  out.frontier_bytes = WithFrontier ? cdra::frontier_size : 0;
  out.bookkeeping_bytes = sizeof(cdra);
}

static void record_cdra_work(metrics& out, const x::cdra_snapshot& before,
                             const x::cdra_snapshot& after) noexcept {
  out.plan_attempts =
      delta(after.composite_plan_attempts, before.composite_plan_attempts);
  out.envelope_visited_nodes = delta(after.composite_envelope_visited_nodes,
                                     before.composite_envelope_visited_nodes);
  out.fallback_visited_nodes = delta(after.composite_fallback_visited_nodes,
                                     before.composite_fallback_visited_nodes);
  out.claim_preflight_nodes =
      delta(after.claim_preflight_nodes, before.claim_preflight_nodes);
  out.claim_commit_nodes =
      delta(after.claim_commit_nodes, before.claim_commit_nodes);
  out.release_parent_nodes =
      delta(after.release_parent_nodes, before.release_parent_nodes);
  out.ownership_validation_nodes = delta(after.ownership_validation_nodes,
                                         before.ownership_validation_nodes);
  out.frontier_queries = delta(after.frontier_queries, before.frontier_queries);
  out.frontier_order_reads =
      delta(after.frontier_order_reads, before.frontier_order_reads);
  out.frontier_skipped_orders =
      delta(after.frontier_skipped_orders, before.frontier_skipped_orders);
  out.frontier_capacity_rejections = delta(after.frontier_capacity_rejections,
                                           before.frontier_capacity_rejections);
  out.split_operations = delta(after.split_operations, before.split_operations);
  out.coalesce_operations =
      delta(after.coalesce_operations, before.coalesce_operations);
}

template <bool WithFrontier>
static bool finish_cdra(cdra_environment<WithFrontier>& environment,
                        metrics& out) noexcept {
  auto state = environment.allocator.snapshot();
  if (!state.frontier_consistent ||
      state.free_bytes + state.unavailable_bytes != arena_bytes)
    return false;
  if (out.largest_free_bytes == 0)
    out.largest_free_bytes =
        state.has_free_region
            ? cdra::capacity_for_order(state.largest_free_order)
            : 0;
  constexpr m::size_t late_bytes = m::size_t{1} << 22;
  constexpr m::size_t late_leaves = late_bytes / leaf_bytes;
  x::cdra_region_id late_directory[1]{};
  auto late = environment.allocator.try_acquire_composite(late_leaves,
                                                          late_directory, 1);
  out.late_large_success = late ? 1 : 0;
  if (late && !environment.allocator.release_composite(*late)) return false;
  auto root = environment.allocator.try_claim_exact({cdra::height, 0});
  out.full_recovery = root ? 1 : 0;
  if (root && !environment.allocator.release(*root)) return false;
  return out.live_bytes == 0 && out.late_large_success != 0 &&
         out.full_recovery != 0 && environment.allocator.debug_validate_state();
}

static bool finish_page(page_environment& environment, metrics& out) noexcept {
  constexpr m::size_t late_pages = (m::size_t{1} << 22) / leaf_bytes;
  auto late = environment.allocator.try_allocate_exact(
      page_allocator::page_t{0},
      static_cast<page_allocator::page_t>(late_pages));
  out.late_large_success = late ? 1 : 0;
  if (late)
    environment.allocator.deallocate(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(late_pages));
  auto root = environment.allocator.try_allocate_exact(
      page_allocator::page_t{0},
      static_cast<page_allocator::page_t>(page_count));
  out.full_recovery = root ? 1 : 0;
  if (root)
    environment.allocator.deallocate(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
  if (out.largest_free_bytes == 0)
    out.largest_free_bytes =
        environment.allocator.largest_free_run_for_test() * leaf_bytes;
  return out.live_bytes == 0 && out.late_large_success != 0 &&
         out.full_recovery != 0;
}

template <bool WithFrontier>
struct cdra_fragmentation {
  x::cdra_region blockers[96]{};
  m::size_t count{};

  bool setup(cdra_environment<WithFrontier>& environment) noexcept {
    for (unsigned order = 7; order < cdra::height; ++order) {
      auto blocker = environment.allocator.try_claim_exact({order, 1});
      if (!blocker) return false;
      blockers[count++] = *blocker;
    }
    for (m::size_t leaf = 0; leaf < 128; leaf += 2) {
      auto blocker = environment.allocator.try_claim_exact({0, leaf});
      if (!blocker) return false;
      blocker->data[0] = static_cast<m::byte>(0x80u + (leaf & 0x3fu));
      blockers[count++] = *blocker;
    }
    auto state = environment.allocator.snapshot();
    return state.free_bytes == 64 * leaf_bytes &&
           state.largest_free_order == 0 && state.frontier_consistent;
  }

  bool teardown(cdra_environment<WithFrontier>& environment) noexcept {
    while (count != 0) {
      auto blocker = blockers[--count];
      if (blocker.id.order == 0 &&
          blocker.data[0] !=
              static_cast<m::byte>(0x80u + (blocker.id.index & 0x3fu)))
        return false;
      if (!environment.allocator.release(blocker)) return false;
    }
    return environment.allocator.debug_validate_state();
  }
};

struct page_fragmentation {
  page_environment& environment;
  bool ready{};

  bool setup() noexcept {
    auto suffix_count = page_count - 128;
    if (!environment.allocator.try_allocate_exact(
            static_cast<page_allocator::page_t>(128),
            static_cast<page_allocator::page_t>(suffix_count)))
      return false;
    for (m::size_t leaf = 0; leaf < 128; leaf += 2) {
      if (!environment.allocator.try_allocate_exact(
              static_cast<page_allocator::page_t>(leaf), 1))
        return false;
      environment.arena.data()[leaf * leaf_bytes] =
          static_cast<m::byte>(0x80u + (leaf & 0x3fu));
    }
    ready = true;
    return environment.allocator.largest_free_run_for_test() == 1;
  }

  bool teardown() noexcept {
    if (!ready) return false;
    for (m::size_t leaf = 0; leaf < 128; leaf += 2) {
      if (environment.arena.data()[leaf * leaf_bytes] !=
          static_cast<m::byte>(0x80u + (leaf & 0x3fu)))
        return false;
      environment.allocator.deallocate(
          static_cast<page_allocator::page_t>(leaf), 1);
    }
    environment.allocator.deallocate(
        static_cast<page_allocator::page_t>(128),
        static_cast<page_allocator::page_t>(page_count - 128));
    ready = false;
    return true;
  }
};

template <bool WithFrontier>
static bool cold_initialize_cdra(metrics& out, m::size_t iterations) noexcept {
  aligned_arena arena{};
  aligned_buffer metadata{cdra::metadata_size, cdra::metadata_alignment};
  aligned_buffer frontier{WithFrontier ? cdra::frontier_size : 1,
                          cdra::frontier_alignment};
  alignas(cdra) unsigned char storage[sizeof(cdra)]{};
  auto cycles = iterations / 8;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto* allocator = ::new (static_cast<void*>(storage)) cdra{};
    auto initialized = [&]() noexcept {
      if constexpr (WithFrontier)
        return allocator->initialize_with_frontier(
            arena.data(), arena_bytes, metadata.data(), cdra::metadata_size,
            frontier.data(), cdra::frontier_size);
      return allocator->initialize(arena.data(), arena_bytes, metadata.data(),
                                   cdra::metadata_size);
    }();
    if (!initialized) return false;
    out.checksum += allocator->initialized() ? 1 : 0;
    allocator->~cdra();
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  initialize_cdra_metrics<WithFrontier>(out);

  auto* check = ::new (static_cast<void*>(storage)) cdra{};
  auto initialized = [&]() noexcept {
    if constexpr (WithFrontier)
      return check->initialize_with_frontier(
          arena.data(), arena_bytes, metadata.data(), cdra::metadata_size,
          frontier.data(), cdra::frontier_size);
    return check->initialize(arena.data(), arena_bytes, metadata.data(),
                             cdra::metadata_size);
  }();
  bool valid = initialized && check->debug_validate_state();
  check->~cdra();
  out.late_large_success = valid ? 1 : 0;
  out.full_recovery = valid ? 1 : 0;
  out.largest_free_bytes = valid ? arena_bytes : 0;
  return valid;
}

static bool cold_initialize_page(metrics& out, m::size_t iterations) noexcept {
  aligned_arena arena{};
  aligned_buffer metadata{page_allocator::metadata_size,
                          page_allocator::metadata_alignment};
  alignas(page_allocator) unsigned char storage[sizeof(page_allocator)]{};
  auto cycles = iterations / 8;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto* allocator = ::new (static_cast<void*>(storage))
        page_allocator{static_cast<char*>(metadata.data()),
                       arena.data(),
                       {m::page_advice_policy::skip}};
    out.checksum += allocator->base() == arena.data() ? 1 : 0;
    allocator->~page_allocator();
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.metadata_bytes = page_allocator::metadata_size;
  out.bookkeeping_bytes = sizeof(page_allocator);
  auto* check = ::new (static_cast<void*>(storage))
      page_allocator{static_cast<char*>(metadata.data()),
                     arena.data(),
                     {m::page_advice_policy::skip}};
  auto root = check->try_allocate_exact(
      page_allocator::page_t{0},
      static_cast<page_allocator::page_t>(page_count));
  if (root)
    check->deallocate(page_allocator::page_t{0},
                      static_cast<page_allocator::page_t>(page_count));
  check->~page_allocator();
  out.late_large_success = root ? 1 : 0;
  out.full_recovery = root ? 1 : 0;
  out.largest_free_bytes = root ? arena_bytes : 0;
  return root;
}

template <bool WithFrontier>
static bool available_preflight(metrics& out, m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out);
  auto before = environment.allocator.snapshot();
  auto cycles = iterations * 16;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto count =
        environment.allocator.try_composite_segment_count(standard_leaves);
    if (!count || *count != 3) return false;
    out.checksum += *count;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = cycles * standard_application_bytes;
  out.allocator_requested_bytes = cycles * standard_allocated_bytes;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out, before, after);
  return finish_cdra(environment, out);
}

template <bool WithFrontier>
static bool exhausted_preflight(metrics& out, m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out);
  cdra_fragmentation<WithFrontier> fragmentation{};
  if (!fragmentation.setup(environment)) return false;
  auto before = environment.allocator.snapshot();
  auto cycles = iterations * 8;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto count = environment.allocator.try_composite_segment_count(65);
    if (count || count.error() != x::cdra_errc::capacity_exhausted)
      return false;
    ++out.rejection_observed;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = cycles * 65 * leaf_bytes;
  out.allocator_requested_bytes = out.requested_bytes;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out, before, after);
  out.largest_free_bytes = cdra::capacity_for_order(after.largest_free_order);
  if (!fragmentation.teardown(environment)) return false;
  return finish_cdra(environment, out);
}

template <bool WithFrontier>
static bool exact_cycle_cdra(metrics& out, m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out);
  auto before = environment.allocator.snapshot();
  auto cycles = iterations * 4;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto region = environment.allocator.try_claim_exact({exact_cycle_order, 0});
    if (!region || region->size != exact_cycle_bytes) return false;
    add_live(out, exact_cycle_bytes);
    region->data[0] = static_cast<m::byte>(cycle);
    out.checksum += static_cast<unsigned char>(region->data[0]);
    if (!environment.allocator.release(*region)) return false;
    out.live_bytes -= exact_cycle_bytes;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = cycles * exact_cycle_bytes;
  out.allocator_requested_bytes = out.requested_bytes;
  out.returned_bytes = out.requested_bytes;
  out.committed_bytes = out.requested_bytes;
  out.peak_owned_bytes = exact_cycle_bytes;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out, before, after);
  return finish_cdra(environment, out);
}

static bool exact_cycle_page(metrics& out, m::size_t iterations) noexcept {
  page_environment environment{};
  out.metadata_bytes = page_allocator::metadata_size;
  out.bookkeeping_bytes = sizeof(page_allocator);
  auto cycles = iterations * 4;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!environment.allocator.try_allocate_exact(
            page_allocator::page_t{0},
            static_cast<page_allocator::page_t>(exact_cycle_leaves)))
      return false;
    add_live(out, exact_cycle_bytes);
    environment.arena.data()[0] = static_cast<m::byte>(cycle);
    out.checksum += static_cast<unsigned char>(environment.arena.data()[0]);
    environment.allocator.deallocate(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(exact_cycle_leaves));
    out.live_bytes -= exact_cycle_bytes;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = cycles * exact_cycle_bytes;
  out.allocator_requested_bytes = out.requested_bytes;
  out.returned_bytes = out.requested_bytes;
  out.committed_bytes = out.requested_bytes;
  out.peak_owned_bytes = exact_cycle_bytes;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  return finish_page(environment, out);
}

template <bool WithFrontier>
static bool composite_cycle_cdra(metrics& out, m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out);
  out.directory_capacity = 4;
  out.directory_provisioned_bytes = 4 * sizeof(x::cdra_region_id);
  auto before = environment.allocator.snapshot();
  auto cycles = iterations * 2;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[4]{};
    auto region = environment.allocator.try_acquire_composite(standard_leaves,
                                                              directory, 4);
    if (!region || region->segment_count != 3) return false;
    add_live(out, standard_allocated_bytes);
    auto first = environment.allocator.composite_segment(*region, 0);
    auto last = environment.allocator.composite_segment(*region, 2);
    if (!first || !last) return false;
    first->data[0] = static_cast<m::byte>(cycle);
    last->data[last->size - 1] = static_cast<m::byte>(cycle ^ 0x5a);
    out.checksum += static_cast<unsigned char>(first->data[0]);
    out.checksum += static_cast<unsigned char>(last->data[last->size - 1]);
    if (!environment.allocator.release_composite(*region)) return false;
    out.live_bytes -= standard_allocated_bytes;
    for (const auto& id : directory)
      if (id != x::cdra_region_id{}) return false;
    out.segments_returned += 3;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = cycles * standard_application_bytes;
  out.allocator_requested_bytes = cycles * standard_allocated_bytes;
  out.returned_bytes = out.allocator_requested_bytes;
  out.committed_bytes = out.allocator_requested_bytes;
  out.peak_owned_bytes = standard_allocated_bytes;
  out.directory_used_entries = 3;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out, before, after);
  return finish_cdra(environment, out);
}

static bool composite_cycle_page(metrics& out, m::size_t iterations) noexcept {
  page_environment environment{};
  out.metadata_bytes = page_allocator::metadata_size;
  out.bookkeeping_bytes = sizeof(page_allocator);
  out.directory_capacity = 4;
  out.directory_provisioned_bytes = 4 * sizeof(page_allocator::page_run);
  auto cycles = iterations * 2;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    page_allocator::page_run runs[4]{};
    m::size_t requested = standard_leaves;
    auto count = environment.allocator.allocate(requested, runs, 4);
    if (requested != standard_leaves || count != 1) return false;
    add_live(out, standard_allocated_bytes);
    auto* first = environment.arena.data() +
                  static_cast<m::size_t>(runs[0].start) * leaf_bytes;
    first[0] = static_cast<m::byte>(cycle);
    first[standard_allocated_bytes - 1] = static_cast<m::byte>(cycle ^ 0x5a);
    out.checksum += static_cast<unsigned char>(first[0]);
    out.checksum +=
        static_cast<unsigned char>(first[standard_allocated_bytes - 1]);
    environment.allocator.deallocate(runs[0].start, runs[0].count);
    out.live_bytes -= standard_allocated_bytes;
    ++out.segments_returned;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = cycles * standard_application_bytes;
  out.allocator_requested_bytes = cycles * standard_allocated_bytes;
  out.returned_bytes = out.allocator_requested_bytes;
  out.committed_bytes = out.allocator_requested_bytes;
  out.peak_owned_bytes = standard_allocated_bytes;
  out.directory_used_entries = 1;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  return finish_page(environment, out);
}

template <bool WithFrontier>
static bool fragmented_cycle_cdra(metrics& out, m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out);
  out.directory_capacity = 8;
  out.directory_provisioned_bytes = 8 * sizeof(x::cdra_region_id);
  cdra_fragmentation<WithFrontier> fragmentation{};
  if (!fragmentation.setup(environment)) return false;
  auto before = environment.allocator.snapshot();
  auto cycles = iterations;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[8]{};
    auto region = environment.allocator.try_acquire_composite(5, directory, 8);
    if (!region || region->segment_count != 5) return false;
    add_live(out, 5 * leaf_bytes);
    for (m::size_t segment = 0; segment < 5; ++segment) {
      auto part = environment.allocator.composite_segment(*region, segment);
      if (!part || part->size != leaf_bytes) return false;
      part->data[0] = static_cast<m::byte>(cycle + segment);
      out.checksum += static_cast<unsigned char>(part->data[0]);
    }
    if (!environment.allocator.release_composite(*region)) return false;
    out.live_bytes -= 5 * leaf_bytes;
    out.segments_returned += 5;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = cycles * 5 * leaf_bytes;
  out.allocator_requested_bytes = out.requested_bytes;
  out.returned_bytes = out.requested_bytes;
  out.committed_bytes = out.requested_bytes;
  out.peak_owned_bytes = 5 * leaf_bytes;
  out.directory_used_entries = 5;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out, before, after);
  out.largest_free_bytes = cdra::capacity_for_order(after.largest_free_order);
  if (!fragmentation.teardown(environment)) return false;
  return finish_cdra(environment, out);
}

static bool fragmented_cycle_page(metrics& out, m::size_t iterations) noexcept {
  page_environment environment{};
  out.metadata_bytes = page_allocator::metadata_size;
  out.bookkeeping_bytes = sizeof(page_allocator);
  out.directory_capacity = 8;
  out.directory_provisioned_bytes = 8 * sizeof(page_allocator::page_run);
  page_fragmentation fragmentation{environment};
  if (!fragmentation.setup()) return false;
  auto cycles = iterations;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    page_allocator::page_run runs[8]{};
    m::size_t requested = 5;
    auto count = environment.allocator.allocate(requested, runs, 8);
    if (requested != 5 || count != 5) return false;
    add_live(out, 5 * leaf_bytes);
    for (m::size_t run = 0; run < count; ++run) {
      auto* data = environment.arena.data() +
                   static_cast<m::size_t>(runs[run].start) * leaf_bytes;
      data[0] = static_cast<m::byte>(cycle + run);
      out.checksum += static_cast<unsigned char>(data[0]);
    }
    for (m::size_t run = 0; run < count; ++run)
      environment.allocator.deallocate(runs[run].start, runs[run].count);
    out.live_bytes -= 5 * leaf_bytes;
    out.segments_returned += count;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = cycles * 5 * leaf_bytes;
  out.allocator_requested_bytes = out.requested_bytes;
  out.returned_bytes = out.requested_bytes;
  out.committed_bytes = out.requested_bytes;
  out.peak_owned_bytes = 5 * leaf_bytes;
  out.directory_used_entries = 5;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  out.largest_free_bytes =
      environment.allocator.largest_free_run_for_test() * leaf_bytes;
  if (!fragmentation.teardown()) return false;
  return finish_page(environment, out);
}

template <bool WithFrontier>
static bool observation_cdra(metrics& out, m::size_t iterations,
                             bool full_validation) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out);
  x::cdra_region_id directory[4]{};
  auto owned = environment.allocator.try_acquire_composite(standard_leaves,
                                                           directory, 4);
  if (!owned) return false;
  add_live(out, standard_allocated_bytes);
  auto before = environment.allocator.snapshot();
  auto cycles = iterations / 128;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if constexpr (WithFrontier) {
      if (!full_validation) {
        auto observed = environment.allocator.try_frontier_snapshot();
        if (!observed || !observed->has_free_region) return false;
        out.observation_units += observed->order_reads;
        out.largest_free_bytes =
            cdra::capacity_for_order(observed->largest_free_order);
        out.checksum += observed->largest_free_order;
        continue;
      }
    }
    auto observed = environment.allocator.snapshot();
    if (!observed.has_free_region || !observed.frontier_consistent)
      return false;
    out.observation_units += observed.full_validation_state_reads;
    out.full_validation_state_reads += observed.full_validation_state_reads;
    out.largest_free_bytes =
        cdra::capacity_for_order(observed.largest_free_order);
    out.checksum += observed.largest_free_order;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = standard_application_bytes;
  out.allocator_requested_bytes = standard_allocated_bytes;
  out.returned_bytes = standard_allocated_bytes;
  out.committed_bytes = standard_allocated_bytes;
  out.allocation_calls = 1;
  out.release_calls = 1;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out, before, after);
  if (!environment.allocator.release_composite(*owned)) return false;
  out.live_bytes -= standard_allocated_bytes;
  return finish_cdra(environment, out);
}

static bool largest_query_page(metrics& out, m::size_t iterations) noexcept {
  page_environment environment{};
  out.metadata_bytes = page_allocator::metadata_size;
  out.bookkeeping_bytes = sizeof(page_allocator);
  page_allocator::page_run runs[4]{};
  m::size_t requested = standard_leaves;
  auto run_count = environment.allocator.allocate(requested, runs, 4);
  if (requested != standard_leaves || run_count != 1) return false;
  add_live(out, standard_allocated_bytes);
  auto cycles = iterations / 128;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto largest = environment.allocator.largest_free_run_for_test();
    if (largest == 0) return false;
    out.observation_units += page_count;
    out.largest_free_bytes = largest * leaf_bytes;
    out.checksum += largest;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  out.requested_bytes = standard_application_bytes;
  out.allocator_requested_bytes = standard_allocated_bytes;
  out.returned_bytes = standard_allocated_bytes;
  out.committed_bytes = standard_allocated_bytes;
  out.allocation_calls = 1;
  out.release_calls = 1;
  environment.allocator.deallocate(runs[0].start, runs[0].count);
  out.live_bytes -= standard_allocated_bytes;
  return finish_page(environment, out);
}

template <bool WithFrontier>
static bool builder_cdra(metrics& out, m::size_t iterations,
                         bool traverse) noexcept {
  using builder_type = x::cdra_planned_builder<bench_value, cdra>;
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out);
  out.bookkeeping_bytes += sizeof(builder_type);
  out.directory_capacity = 4;
  out.directory_provisioned_bytes = 4 * sizeof(x::cdra_region_id);
  auto before = environment.allocator.snapshot();
  auto cycles = iterations / 32;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[4]{};
    builder_type builder{};
    if (!builder.initialize(environment.allocator, standard_elements, directory,
                            4))
      return false;
    add_live(out, standard_allocated_bytes);
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    m::size_t constructed = 0;
    while (constructed < standard_elements) {
      auto chunk = builder.try_construction_chunk();
      if (!chunk) return false;
      auto count = chunk->capacity;
      if (count > standard_elements - constructed)
        count = standard_elements - constructed;
      for (m::size_t index = 0; index < count; ++index) {
        auto* slot = chunk->data + index;
        ::new (static_cast<void*>(slot))
            bench_value(static_cast<int>(constructed + index));
        if (constructed == 0 && index == 0) first = slot;
        last = slot;
      }
      if (!builder.commit_constructed(count)) return false;
      constructed += count;
    }
    compiler_memory_barrier();
    if (!builder.try_seal() || !first || !last || first->value != 0 ||
        last->value != static_cast<int>(standard_elements - 1))
      return false;
    if (traverse) {
      auto cursor = builder.try_cursor();
      if (!cursor) return false;
      while (*cursor) {
        auto chunk = cursor->chunk();
        if (!chunk) return false;
        for (m::size_t index = 0; index < chunk->size; ++index)
          out.checksum += static_cast<uint64_t>(chunk->data[index].value);
        if (!cursor->advance(chunk->size)) return false;
      }
    } else {
      out.checksum += static_cast<uint64_t>(first->value + last->value);
    }
    auto saved = first;
    if (saved->value != 0) ++out.saved_pointer_failures;
    if (!builder.try_release()) return false;
    out.live_bytes -= standard_allocated_bytes;
    if (saved != first) ++out.saved_pointer_failures;
    out.segments_returned += 3;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles * standard_elements * (traverse ? 3 : 2);
  out.requested_bytes = cycles * standard_application_bytes;
  out.allocator_requested_bytes = cycles * standard_allocated_bytes;
  out.returned_bytes = out.allocator_requested_bytes;
  out.committed_bytes = out.allocator_requested_bytes;
  out.peak_owned_bytes = standard_allocated_bytes;
  out.directory_used_entries = 3;
  out.elements_constructed = cycles * standard_elements;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out, before, after);
  return finish_cdra(environment, out);
}

template <bool WithFrontier>
static bool raw_payload_cdra(metrics& out, m::size_t iterations,
                             bool traverse) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out);
  out.bookkeeping_bytes +=
      sizeof(x::cdra_composite_region) + 4 * sizeof(m::size_t);
  out.directory_capacity = 4;
  out.directory_provisioned_bytes = 4 * sizeof(x::cdra_region_id);
  auto before = environment.allocator.snapshot();
  auto cycles = iterations / 32;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[4]{};
    auto composite = environment.allocator.try_acquire_composite(
        standard_leaves, directory, 4);
    if (!composite || composite->segment_count != 3) return false;
    add_live(out, standard_allocated_bytes);
    bench_value* values[4]{};
    m::size_t used[4]{};
    m::size_t remaining = standard_elements;
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    m::size_t logical = 0;
    for (m::size_t segment = 0; segment < composite->segment_count; ++segment) {
      auto region =
          environment.allocator.composite_segment(*composite, segment);
      if (!region) return false;
      values[segment] = reinterpret_cast<bench_value*>(region->data);
      auto capacity = region->size / sizeof(bench_value);
      auto count = capacity < remaining ? capacity : remaining;
      used[segment] = count;
      for (m::size_t index = 0; index < count; ++index) {
        auto* slot = values[segment] + index;
        ::new (static_cast<void*>(slot))
            bench_value(static_cast<int>(logical + index));
        if (logical == 0 && index == 0) first = slot;
        last = slot;
      }
      logical += count;
      remaining -= count;
    }
    compiler_memory_barrier();
    if (remaining != 0 || !first || !last || first->value != 0 ||
        last->value != static_cast<int>(standard_elements - 1))
      return false;
    if (traverse) {
      for (m::size_t segment = 0; segment < composite->segment_count; ++segment)
        for (m::size_t index = 0; index < used[segment]; ++index)
          out.checksum += static_cast<uint64_t>(values[segment][index].value);
    } else {
      out.checksum += static_cast<uint64_t>(first->value + last->value);
    }
    for (m::size_t segment = composite->segment_count; segment != 0;) {
      --segment;
      auto count = used[segment];
      while (count != 0) values[segment][--count].~bench_value();
    }
    if (!environment.allocator.release_composite(*composite)) return false;
    out.live_bytes -= standard_allocated_bytes;
    out.segments_returned += 3;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles * standard_elements * (traverse ? 3 : 2);
  out.requested_bytes = cycles * standard_application_bytes;
  out.allocator_requested_bytes = cycles * standard_allocated_bytes;
  out.returned_bytes = out.allocator_requested_bytes;
  out.committed_bytes = out.allocator_requested_bytes;
  out.peak_owned_bytes = standard_allocated_bytes;
  out.directory_used_entries = 3;
  out.elements_constructed = cycles * standard_elements;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out, before, after);
  return finish_cdra(environment, out);
}

static bool builder_page(metrics& out, m::size_t iterations,
                         bool traverse) noexcept {
  page_environment environment{};
  out.metadata_bytes = page_allocator::metadata_size;
  out.bookkeeping_bytes = sizeof(page_allocator);
  out.directory_capacity = 4;
  out.directory_provisioned_bytes = 4 * sizeof(page_allocator::page_run);
  auto cycles = iterations / 32;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    page_allocator::page_run runs[4]{};
    m::size_t requested = standard_leaves;
    auto run_count = environment.allocator.allocate(requested, runs, 4);
    if (requested != standard_leaves || run_count != 1) return false;
    add_live(out, standard_allocated_bytes);
    auto* values = reinterpret_cast<bench_value*>(
        environment.arena.data() +
        static_cast<m::size_t>(runs[0].start) * leaf_bytes);
    for (m::size_t index = 0; index < standard_elements; ++index)
      ::new (static_cast<void*>(values + index))
          bench_value(static_cast<int>(index));
    compiler_memory_barrier();
    auto* first = values;
    auto* last = values + standard_elements - 1;
    if (traverse) {
      for (m::size_t index = 0; index < standard_elements; ++index)
        out.checksum += static_cast<uint64_t>(values[index].value);
    } else {
      out.checksum += static_cast<uint64_t>(first->value + last->value);
    }
    for (m::size_t index = standard_elements; index != 0;)
      values[--index].~bench_value();
    environment.allocator.deallocate(runs[0].start, runs[0].count);
    out.live_bytes -= standard_allocated_bytes;
    if (first != values || last != values + standard_elements - 1)
      ++out.saved_pointer_failures;
    ++out.segments_returned;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles * standard_elements * (traverse ? 3 : 2);
  out.requested_bytes = cycles * standard_application_bytes;
  out.allocator_requested_bytes = cycles * standard_allocated_bytes;
  out.returned_bytes = out.allocator_requested_bytes;
  out.committed_bytes = out.allocator_requested_bytes;
  out.peak_owned_bytes = standard_allocated_bytes;
  out.directory_used_entries = 1;
  out.elements_constructed = cycles * standard_elements;
  out.allocation_calls = cycles;
  out.release_calls = cycles;
  return finish_page(environment, out);
}

template <bool WithFrontier>
static bool dispatch_cdra(const char* workload, metrics& out,
                          m::size_t iterations) noexcept {
  if (strings_equal(workload, "cold_initialize"))
    return cold_initialize_cdra<WithFrontier>(out, iterations);
  if (strings_equal(workload, "available_preflight"))
    return available_preflight<WithFrontier>(out, iterations);
  if (strings_equal(workload, "exhausted_preflight"))
    return exhausted_preflight<WithFrontier>(out, iterations);
  if (strings_equal(workload, "exact_cycle"))
    return exact_cycle_cdra<WithFrontier>(out, iterations);
  if (strings_equal(workload, "composite_cycle"))
    return composite_cycle_cdra<WithFrontier>(out, iterations);
  if (strings_equal(workload, "fragmented_cycle"))
    return fragmented_cycle_cdra<WithFrontier>(out, iterations);
  if (strings_equal(workload, "largest_query"))
    return observation_cdra<WithFrontier>(out, iterations, false);
  if (strings_equal(workload, "full_validation"))
    return observation_cdra<WithFrontier>(out, iterations, true);
  if (strings_equal(workload, "builder_lifecycle"))
    return builder_cdra<WithFrontier>(out, iterations, false);
  if (strings_equal(workload, "builder_cursor"))
    return builder_cdra<WithFrontier>(out, iterations, true);
  if (strings_equal(workload, "raw_lifecycle"))
    return raw_payload_cdra<WithFrontier>(out, iterations, false);
  if (strings_equal(workload, "raw_cursor"))
    return raw_payload_cdra<WithFrontier>(out, iterations, true);
  return false;
}

static bool dispatch_page(const char* workload, metrics& out,
                          m::size_t iterations) noexcept {
  if (strings_equal(workload, "cold_initialize"))
    return cold_initialize_page(out, iterations);
  if (strings_equal(workload, "exact_cycle"))
    return exact_cycle_page(out, iterations);
  if (strings_equal(workload, "composite_cycle"))
    return composite_cycle_page(out, iterations);
  if (strings_equal(workload, "fragmented_cycle"))
    return fragmented_cycle_page(out, iterations);
  if (strings_equal(workload, "largest_query"))
    return largest_query_page(out, iterations);
  if (strings_equal(workload, "builder_lifecycle"))
    return builder_page(out, iterations, false);
  if (strings_equal(workload, "builder_cursor"))
    return builder_page(out, iterations, true);
  if (strings_equal(workload, "raw_lifecycle"))
    return builder_page(out, iterations, false);
  if (strings_equal(workload, "raw_cursor"))
    return builder_page(out, iterations, true);
  return false;
}

static void print_header() noexcept {
  puts(
      "schema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\t"
      "allocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\t"
      "peak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\t"
      "directory_used_entries\tdirectory_capacity\t"
      "directory_provisioned_bytes\tsegments_returned\telements_constructed\t"
      "copy_move_constructors\tdestructor_calls\tsaved_pointer_failures\t"
      "allocation_calls\trelease_calls\tplan_attempts\t"
      "envelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\t"
      "claim_commit_nodes\trelease_parent_nodes\townership_validation_nodes\t"
      "frontier_queries\tfrontier_order_reads\tfrontier_skipped_orders\t"
      "frontier_capacity_rejections\tobservation_units\t"
      "full_validation_state_reads\tsplit_operations\tcoalesce_operations\t"
      "largest_free_bytes\tlate_large_success\tfull_recovery\t"
      "rejection_observed\tchecksum");
}

static void print_result(const char* workload, const char* variant,
                         const metrics& out) noexcept {
  printf("cdra-topology-v1\t%s\t%s", workload, variant);
  printf("\t%zu", static_cast<size_t>(out.operations));
  printf("\t%zu", static_cast<size_t>(out.elapsed_ns));
  printf("\t%zu", static_cast<size_t>(out.requested_bytes));
  printf("\t%zu", static_cast<size_t>(out.allocator_requested_bytes));
  printf("\t%zu", static_cast<size_t>(out.returned_bytes));
  printf("\t%zu", static_cast<size_t>(out.committed_bytes));
  printf("\t%zu", static_cast<size_t>(out.live_bytes));
  printf("\t%zu", static_cast<size_t>(out.peak_owned_bytes));
  printf("\t%zu", static_cast<size_t>(out.metadata_bytes));
  printf("\t%zu", static_cast<size_t>(out.frontier_bytes));
  printf("\t%zu", static_cast<size_t>(out.bookkeeping_bytes));
  printf("\t%zu", static_cast<size_t>(out.directory_used_entries));
  printf("\t%zu", static_cast<size_t>(out.directory_capacity));
  printf("\t%zu", static_cast<size_t>(out.directory_provisioned_bytes));
  printf("\t%zu", static_cast<size_t>(out.segments_returned));
  printf("\t%zu", static_cast<size_t>(out.elements_constructed));
  printf("\t%zu", static_cast<size_t>(out.copy_move_constructors));
  printf("\t%zu", static_cast<size_t>(out.destructor_calls));
  printf("\t%zu", static_cast<size_t>(out.saved_pointer_failures));
  printf("\t%zu", static_cast<size_t>(out.allocation_calls));
  printf("\t%zu", static_cast<size_t>(out.release_calls));
  printf("\t%zu", static_cast<size_t>(out.plan_attempts));
  printf("\t%zu", static_cast<size_t>(out.envelope_visited_nodes));
  printf("\t%zu", static_cast<size_t>(out.fallback_visited_nodes));
  printf("\t%zu", static_cast<size_t>(out.claim_preflight_nodes));
  printf("\t%zu", static_cast<size_t>(out.claim_commit_nodes));
  printf("\t%zu", static_cast<size_t>(out.release_parent_nodes));
  printf("\t%zu", static_cast<size_t>(out.ownership_validation_nodes));
  printf("\t%zu", static_cast<size_t>(out.frontier_queries));
  printf("\t%zu", static_cast<size_t>(out.frontier_order_reads));
  printf("\t%zu", static_cast<size_t>(out.frontier_skipped_orders));
  printf("\t%zu", static_cast<size_t>(out.frontier_capacity_rejections));
  printf("\t%zu", static_cast<size_t>(out.observation_units));
  printf("\t%zu", static_cast<size_t>(out.full_validation_state_reads));
  printf("\t%zu", static_cast<size_t>(out.split_operations));
  printf("\t%zu", static_cast<size_t>(out.coalesce_operations));
  printf("\t%zu", static_cast<size_t>(out.largest_free_bytes));
  printf("\t%zu", static_cast<size_t>(out.late_large_success));
  printf("\t%zu", static_cast<size_t>(out.full_recovery));
  printf("\t%zu", static_cast<size_t>(out.rejection_observed));
  printf("\t%llu\n", static_cast<unsigned long long>(out.checksum));
}

static void usage(const char* program) noexcept {
  fprintf(stderr,
          "usage: %s VARIANT WORKLOAD [ITERATIONS]\n"
          "variants: packed frontier page\n"
          "workloads: cold_initialize available_preflight "
          "exhausted_preflight exact_cycle composite_cycle fragmented_cycle "
          "largest_query full_validation builder_lifecycle builder_cursor "
          "raw_lifecycle raw_cursor\n",
          program);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc < 3 || argc > 4) {
    usage(argv[0]);
    return EXIT_FAILURE;
  }
  auto* variant = argv[1];
  auto* workload = argv[2];
  auto iterations = argc == 4 ? parse_size(argv[3]) : m::size_t{512};
  if (iterations == 0) {
    usage(argv[0]);
    return EXIT_FAILURE;
  }

  bench_value::reset();
  metrics out{};
  bool success = false;
  if (strings_equal(variant, "packed"))
    success = dispatch_cdra<false>(workload, out, iterations);
  else if (strings_equal(variant, "frontier"))
    success = dispatch_cdra<true>(workload, out, iterations);
  else if (strings_equal(variant, "page"))
    success = dispatch_page(workload, out, iterations);
  else {
    usage(argv[0]);
    return EXIT_FAILURE;
  }

  out.copy_move_constructors = bench_value::copy_move_constructors;
  out.destructor_calls = bench_value::destructors;
  if (!success || out.operations == 0 || out.elapsed_ns == 0 ||
      out.live_bytes != 0 || out.copy_move_constructors != 0 ||
      out.saved_pointer_failures != 0 ||
      bench_value::direct_constructors != out.elements_constructed ||
      out.elements_constructed != out.destructor_calls ||
      out.late_large_success != 1 || out.full_recovery != 1) {
    fprintf(stderr,
            "topology benchmark failed: variant=%s workload=%s operations=%zu "
            "constructed=%zu destroyed=%zu live=%zu late=%zu recovery=%zu\n",
            variant, workload, static_cast<size_t>(out.operations),
            static_cast<size_t>(out.elements_constructed),
            static_cast<size_t>(out.destructor_calls),
            static_cast<size_t>(out.live_bytes),
            static_cast<size_t>(out.late_large_success),
            static_cast<size_t>(out.full_recovery));
    return EXIT_FAILURE;
  }
  print_header();
  print_result(workload, variant, out);
  return EXIT_SUCCESS;
}
