#define OGI_TEST_PAGE_ALLOCATOR_HOOKS 1

#include <ogi/experimental/cdra_planned_builder.hpp>

#include <ogi/chain.hpp>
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

#ifndef OGI_CDRA_BUILDER_BENCH_LEAF_SHIFT
#define OGI_CDRA_BUILDER_BENCH_LEAF_SHIFT 14
#endif

constexpr m::size_t leaf_shift = OGI_CDRA_BUILDER_BENCH_LEAF_SHIFT;
static_assert(leaf_shift == 12 || leaf_shift == 14);
using page_allocator = m::page_allocator<32, leaf_shift>;
using chain_allocator = m::chain_allocator<page_allocator>;
using cdra = x::cooperative_dyadic_region_allocator<32, leaf_shift>;

constexpr m::size_t arena_bytes = m::size_t{1} << 32;
constexpr m::size_t leaf_bytes = m::size_t{1} << leaf_shift;
constexpr m::size_t page_count = arena_bytes / leaf_bytes;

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

  static void reset_counters() noexcept {
    direct_constructors = 0;
    copy_move_constructors = 0;
    destructors = 0;
  }
};

static_assert(leaf_bytes % sizeof(bench_value) == 0);
constexpr m::size_t elements_per_leaf = leaf_bytes / sizeof(bench_value);

struct metrics {
  m::size_t operations{};
  m::size_t elapsed_ns{};
  m::size_t elements_constructed{};
  m::size_t requested_bytes{};
  m::size_t allocator_requested_bytes{};
  m::size_t returned_bytes{};
  m::size_t committed_bytes{};
  m::size_t live_bytes{};
  m::size_t peak_owned_bytes{};
  m::size_t copied_bytes{};
  m::size_t copy_move_constructors{};
  m::size_t destructor_calls{};
  m::size_t saved_pointer_failures{};
  m::size_t metadata_bytes{};
  m::size_t bookkeeping_bytes{};
  m::size_t directory_used_entries{};
  m::size_t directory_required_entries{};
  m::size_t directory_capacity{};
  m::size_t directory_entry_bytes{};
  m::size_t directory_used_bytes{};
  m::size_t directory_provisioned_bytes{};
  m::size_t segments_returned{};
  m::size_t segment_visits{};
  m::size_t full_token_validations{};
  m::size_t cursor_creations{};
  m::size_t cursor_segment_transitions{};
  m::size_t indexed_lookups{};
  m::size_t indexed_segment_scans{};
  m::size_t largest_free_bytes{};
  m::size_t late_large_success{};
  m::size_t visited_units{};
  m::size_t splits{};
  m::size_t coalesces{};
  m::size_t allocation_calls{};
  m::size_t release_calls{};
  m::size_t fragmentation_claims{};
  m::size_t rejection_observed{};
  m::size_t full_recovery{};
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

static unsigned order_for_pages(m::size_t pages) noexcept {
  unsigned order = 0;
  m::size_t capacity = 1;
  while (capacity < pages) {
    capacity <<= 1;
    ++order;
  }
  return order;
}

static m::size_t pages_for_elements(m::size_t elements) noexcept {
  auto pages = elements / elements_per_leaf;
  if (elements % elements_per_leaf != 0) ++pages;
  return pages;
}

static m::size_t standard_element_count() noexcept {
  constexpr m::size_t reference_leaf_bytes = m::size_t{1} << 14;
  constexpr m::size_t reference_elements_per_leaf =
      reference_leaf_bytes / sizeof(bench_value);
  return 37 * reference_elements_per_leaf - 17;
}

static m::size_t fragment_element_count() noexcept {
  return 5 * elements_per_leaf;
}

static void add_live(metrics& out, m::size_t bytes) noexcept {
  out.live_bytes += bytes;
  if (out.live_bytes > out.peak_owned_bytes)
    out.peak_owned_bytes = out.live_bytes;
}

class aligned_buffer {
  void* data_{};

 public:
  aligned_buffer(m::size_t bytes, m::size_t alignment) noexcept {
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    if (::posix_memalign(&data_, alignment, bytes) != 0 || !data_) {
      fprintf(stderr, "metadata allocation failed: bytes=%zu alignment=%zu\n",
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

struct chain_environment {
  aligned_arena arena{};
  aligned_buffer page_metadata{page_allocator::metadata_size,
                               page_allocator::metadata_alignment};
  page_allocator pages;
  aligned_buffer chain_metadata{chain_allocator::metadata_size,
                                chain_allocator::metadata_alignment};
  chain_allocator allocator;

  chain_environment() noexcept
      : pages{static_cast<char*>(page_metadata.data()),
              arena.data(),
              {m::page_advice_policy::skip}},
        allocator{pages, static_cast<char*>(chain_metadata.data())} {}
};

struct cdra_environment {
  aligned_arena arena{};
  aligned_buffer metadata{cdra::metadata_size, cdra::metadata_alignment};
  cdra allocator{};

  cdra_environment() noexcept {
    auto initialized = allocator.initialize(
        arena.data(), arena_bytes, metadata.data(), cdra::metadata_size);
    if (!initialized) {
      fprintf(stderr, "CDRA initialization failed: %u\n",
              static_cast<unsigned>(initialized.error()));
      abort();
    }
  }
};

static void count_single_scan(void* context, m::size_t) noexcept {
  ++*static_cast<m::size_t*>(context);
}

static void count_multi_scan(void* context, m::size_t) noexcept {
  ++*static_cast<m::size_t*>(context);
}

class page_hook_scope {
  m::detail::page_allocator_test_hooks hooks_{};

 public:
  explicit page_hook_scope(m::size_t& scans) noexcept {
    hooks_.context = &scans;
    hooks_.before_single_word_scan = count_single_scan;
    hooks_.before_multi_word_scan = count_multi_scan;
    m::atomic_store(&m::detail::page_allocator_active_test_hooks, &hooks_,
                    m::memory_order::release);
  }

  ~page_hook_scope() noexcept {
    m::atomic_store(&m::detail::page_allocator_active_test_hooks,
                    static_cast<m::detail::page_allocator_test_hooks*>(nullptr),
                    m::memory_order::release);
  }
};

struct cdra_fragmentation {
  x::cdra_region blockers[64]{};
  m::size_t count{};

  bool setup(cdra_environment& environment, metrics& out) noexcept {
    count = 0;
    for (unsigned order = cdra::height - 1;; --order) {
      if (order < 4) break;
      auto claimed = environment.allocator.try_claim_exact({order, 1});
      if (!claimed) return false;
      blockers[count++] = *claimed;
      ++out.fragmentation_claims;
      if (order == 4) break;
    }
    for (m::size_t index = 0; index < 8; ++index) {
      auto claimed = environment.allocator.try_claim_exact({0, index * 2});
      if (!claimed) return false;
      blockers[count++] = *claimed;
      claimed->data[0] = static_cast<m::byte>(0xa0u + index);
      ++out.fragmentation_claims;
    }
    return environment.allocator.snapshot().largest_free_order == 0;
  }

  bool teardown(cdra_environment& environment) noexcept {
    while (count != 0) {
      auto& blocker = blockers[--count];
      if (blocker.id.order == 0 &&
          blocker.data[0] != static_cast<m::byte>(0xa0u + blocker.id.index / 2))
        return false;
      if (!environment.allocator.release(blocker)) return false;
    }
    return true;
  }
};

struct page_fragmentation {
  page_allocator::page_run blockers[64]{};
  m::size_t count{};

  bool setup(page_environment& environment, metrics& out) noexcept {
    count = 0;
    for (unsigned order = cdra::height - 1;; --order) {
      if (order < 4) break;
      auto start = m::size_t{1} << order;
      auto pages = m::size_t{1} << order;
      if (!environment.allocator.try_allocate_exact(
              static_cast<page_allocator::page_t>(start),
              static_cast<page_allocator::page_t>(pages)))
        return false;
      blockers[count++] = {static_cast<page_allocator::page_t>(start),
                           static_cast<page_allocator::page_t>(pages)};
      ++out.fragmentation_claims;
      if (order == 4) break;
    }
    for (m::size_t index = 0; index < 8; ++index) {
      auto page = index * 2;
      if (!environment.allocator.try_allocate_exact(
              static_cast<page_allocator::page_t>(page),
              page_allocator::page_t{1}))
        return false;
      blockers[count++] = {static_cast<page_allocator::page_t>(page),
                           page_allocator::page_t{1}};
      environment.arena.data()[page * leaf_bytes] =
          static_cast<m::byte>(0xb0u + index);
      ++out.fragmentation_claims;
    }
    return environment.allocator.largest_free_run_for_test() == 1;
  }

  bool teardown(page_environment& environment) noexcept {
    while (count != 0) {
      auto blocker = blockers[--count];
      if (blocker.count == 1) {
        auto index = static_cast<m::size_t>(blocker.start) / 2;
        if (environment.arena
                .data()[static_cast<m::size_t>(blocker.start) * leaf_bytes] !=
            static_cast<m::byte>(0xb0u + index))
          return false;
      }
      environment.allocator.deallocate(blocker.start, blocker.count);
    }
    return true;
  }
};

template <m::size_t Capacity>
class builder_store {
  using builder_type = x::cdra_planned_builder<bench_value, cdra>;

  cdra_environment& environment_;
  metrics& metrics_;
  builder_type builder_{};
  x::cdra_region_id directory_[Capacity]{};
  cdra_fragmentation fragmentation_{};
  m::size_t current_bytes_{};

  void record_builder_snapshot() noexcept {
    auto snapshot = builder_.snapshot();
    metrics_.full_token_validations = snapshot.full_token_validations;
    metrics_.cursor_creations = snapshot.cursor_creations;
    metrics_.cursor_segment_transitions = snapshot.cursor_segment_transitions;
    metrics_.indexed_lookups = snapshot.indexed_lookups;
    metrics_.indexed_segment_scans = snapshot.indexed_segment_scans;
    metrics_.segment_visits = snapshot.full_token_validations;
    metrics_.release_calls = snapshot.releases;
  }

 public:
  builder_store(cdra_environment& environment, metrics& out) noexcept
      : environment_{environment}, metrics_{out} {
    metrics_.metadata_bytes = cdra::metadata_size;
    metrics_.bookkeeping_bytes = sizeof(builder_type);
    metrics_.directory_capacity = Capacity;
    metrics_.directory_entry_bytes = sizeof(x::cdra_region_id);
    metrics_.directory_provisioned_bytes = Capacity * sizeof(x::cdra_region_id);
  }

  bool begin(m::size_t elements) noexcept {
    auto layout = builder_type::layout_for(elements);
    auto required =
        builder_type::try_segment_count(environment_.allocator, elements);
    if (!layout || !required) return false;
    if (*required > metrics_.directory_required_entries)
      metrics_.directory_required_entries = *required;
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += elements * sizeof(bench_value);
    metrics_.allocator_requested_bytes += layout->allocated_bytes;
    if (!builder_.initialize(environment_.allocator, elements, directory_,
                             Capacity))
      return false;
    current_bytes_ = layout->allocated_bytes;
    metrics_.returned_bytes += current_bytes_;
    metrics_.committed_bytes += current_bytes_;
    add_live(metrics_, current_bytes_);
    metrics_.segments_returned += builder_.segment_count();
    if (builder_.segment_count() > metrics_.directory_used_entries) {
      metrics_.directory_used_entries = builder_.segment_count();
      metrics_.directory_used_bytes =
          builder_.segment_count() * sizeof(x::cdra_region_id);
    }
    return true;
  }

  bench_value* append(int value) noexcept {
    auto result = builder_.try_emplace_back(value);
    if (!result) return nullptr;
    ++metrics_.elements_constructed;
    return *result;
  }

  bool construct_sequence(m::size_t base, m::size_t elements,
                          bench_value*& first, bench_value*& last) noexcept {
    m::size_t constructed = 0;
    while (constructed < elements) {
      auto chunk = builder_.try_construction_chunk();
      if (!chunk) return false;
      auto count = chunk->capacity;
      if (count > elements - constructed) count = elements - constructed;
      for (m::size_t index = 0; index < count; ++index) {
        auto* slot = chunk->data + index;
        ::new (static_cast<void*>(slot))
            bench_value(static_cast<int>(base + constructed + index));
        if (constructed == 0 && index == 0) first = slot;
        last = slot;
      }
      if (!builder_.commit_constructed(count)) return false;
      metrics_.elements_constructed += count;
      constructed += count;
    }
    return true;
  }

  bool seal() noexcept { return static_cast<bool>(builder_.try_seal()); }

  bool sequential_checksum(uint64_t& checksum) noexcept {
    auto cursor = builder_.try_cursor();
    if (!cursor) return false;
    while (*cursor) {
      auto chunk = cursor->chunk();
      if (!chunk) return false;
      for (m::size_t index = 0; index < chunk->size; ++index)
        checksum += static_cast<uint64_t>(chunk->data[index].value);
      if (!cursor->advance(chunk->size)) return false;
    }
    return true;
  }

  bench_value* at(m::size_t index) noexcept {
    auto result = builder_.try_at(index);
    return result ? *result : nullptr;
  }

  bool release() noexcept {
    if (!builder_.try_release()) return false;
    metrics_.live_bytes -= current_bytes_;
    current_bytes_ = 0;
    record_builder_snapshot();
    return true;
  }

  bool setup_fragmentation() noexcept {
    return fragmentation_.setup(environment_, metrics_);
  }

  bool teardown_fragmentation() noexcept {
    return fragmentation_.teardown(environment_);
  }

  bool expected_tight_rejection(m::size_t elements) noexcept {
    auto layout = builder_type::layout_for(elements);
    auto required =
        builder_type::try_segment_count(environment_.allocator, elements);
    if (!layout || !required || *required <= Capacity) return false;
    if (*required > metrics_.directory_required_entries)
      metrics_.directory_required_entries = *required;
    metrics_.requested_bytes += elements * sizeof(bench_value);
    metrics_.allocator_requested_bytes += layout->allocated_bytes;
    ++metrics_.allocation_calls;
    for (auto& id : directory_) id = {cdra::height + 1, 77};
    auto before = environment_.allocator.snapshot();
    auto result = builder_.initialize(environment_.allocator, elements,
                                      directory_, Capacity);
    auto after = environment_.allocator.snapshot();
    if (result ||
        result.error().code != x::cdra_builder_errc::allocator_failure ||
        result.error().allocator_error !=
            x::cdra_errc::insufficient_directory ||
        before.free_bytes != after.free_bytes ||
        before.unavailable_bytes != after.unavailable_bytes)
      return false;
    for (const auto& id : directory_)
      if (id.order != cdra::height + 1 || id.index != 77) return false;
    ++metrics_.rejection_observed;
    record_builder_snapshot();
    return true;
  }

  void observe_largest_free() noexcept {
    auto snapshot = environment_.allocator.snapshot();
    metrics_.largest_free_bytes =
        snapshot.has_free_region
            ? cdra::capacity_for_order(snapshot.largest_free_order)
            : 0;
  }

  bool finish() noexcept {
    x::cdra_region_id late_directory[1]{};
    auto late =
        environment_.allocator.try_acquire_composite(1024, late_directory, 1);
    metrics_.late_large_success = late ? 1 : 0;
    if (late && !environment_.allocator.release_composite(*late)) return false;
    auto snapshot = environment_.allocator.snapshot();
    metrics_.visited_units = snapshot.composite_visited_nodes;
    metrics_.splits = snapshot.split_operations;
    metrics_.coalesces = snapshot.coalesce_operations;
    auto root = environment_.allocator.try_claim_exact({cdra::height, 0});
    metrics_.full_recovery = root ? 1 : 0;
    if (root && !environment_.allocator.release(*root)) return false;
    record_builder_snapshot();
    return metrics_.late_large_success != 0 && metrics_.full_recovery != 0;
  }
};

template <m::size_t Capacity>
class raw_composite_store {
  cdra_environment& environment_;
  metrics& metrics_;
  x::cdra_composite_region composite_{};
  x::cdra_region_id directory_[Capacity]{};
  m::size_t used_[Capacity]{};
  cdra_fragmentation fragmentation_{};
  m::size_t planned_elements_{};
  m::size_t write_segment_{};
  bench_value* write_current_{};
  m::size_t write_remaining_{};

  x::cdra_region load_segment(m::size_t index) noexcept {
    ++metrics_.segment_visits;
    ++metrics_.full_token_validations;
    auto result = environment_.allocator.composite_segment(composite_, index);
    if (!result) abort();
    return *result;
  }

  void destroy_values() noexcept {
    for (m::size_t segment = composite_.segment_count; segment > 0; --segment) {
      auto region = load_segment(segment - 1);
      auto* values = reinterpret_cast<bench_value*>(region.data);
      auto count = used_[segment - 1];
      while (count != 0) values[--count].~bench_value();
      used_[segment - 1] = 0;
    }
  }

 public:
  raw_composite_store(cdra_environment& environment, metrics& out) noexcept
      : environment_{environment}, metrics_{out} {
    metrics_.metadata_bytes = cdra::metadata_size;
    metrics_.bookkeeping_bytes =
        sizeof(composite_) + sizeof(used_) + sizeof(planned_elements_) +
        sizeof(write_segment_) + sizeof(write_current_) +
        sizeof(write_remaining_);
    metrics_.directory_capacity = Capacity;
    metrics_.directory_entry_bytes = sizeof(x::cdra_region_id);
    metrics_.directory_provisioned_bytes = Capacity * sizeof(x::cdra_region_id);
  }

  bool begin(m::size_t elements) noexcept {
    auto pages = pages_for_elements(elements);
    auto required = environment_.allocator.try_composite_segment_count(pages);
    if (!required) return false;
    if (*required > metrics_.directory_required_entries)
      metrics_.directory_required_entries = *required;
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += elements * sizeof(bench_value);
    metrics_.allocator_requested_bytes += pages * leaf_bytes;
    auto acquired = environment_.allocator.try_acquire_composite(
        pages, directory_, Capacity);
    if (!acquired) return false;
    composite_ = *acquired;
    planned_elements_ = elements;
    write_segment_ = 0;
    auto first = load_segment(0);
    write_current_ = reinterpret_cast<bench_value*>(first.data);
    write_remaining_ = first.size / sizeof(bench_value);
    auto bytes = pages * leaf_bytes;
    metrics_.returned_bytes += bytes;
    metrics_.committed_bytes += bytes;
    add_live(metrics_, bytes);
    metrics_.segments_returned += acquired->segment_count;
    if (acquired->segment_count > metrics_.directory_used_entries) {
      metrics_.directory_used_entries = acquired->segment_count;
      metrics_.directory_used_bytes =
          acquired->segment_count * sizeof(x::cdra_region_id);
    }
    return true;
  }

  bench_value* append(int value) noexcept {
    if (write_remaining_ == 0) {
      ++write_segment_;
      if (write_segment_ >= composite_.segment_count) return nullptr;
      auto region = load_segment(write_segment_);
      write_current_ = reinterpret_cast<bench_value*>(region.data);
      write_remaining_ = region.size / sizeof(bench_value);
    }
    auto* result = write_current_;
    ::new (static_cast<void*>(result)) bench_value(value);
    ++write_current_;
    --write_remaining_;
    ++used_[write_segment_];
    ++metrics_.elements_constructed;
    return result;
  }

  bool seal() const noexcept {
    m::size_t total = 0;
    for (m::size_t segment = 0; segment < composite_.segment_count; ++segment)
      total += used_[segment];
    return total == planned_elements_;
  }

  bool sequential_checksum(uint64_t& checksum) noexcept {
    m::size_t remaining = planned_elements_;
    for (m::size_t segment = 0;
         segment < composite_.segment_count && remaining != 0; ++segment) {
      auto region = load_segment(segment);
      auto* values = reinterpret_cast<bench_value*>(region.data);
      auto count = used_[segment] < remaining ? used_[segment] : remaining;
      for (m::size_t index = 0; index < count; ++index)
        checksum += static_cast<uint64_t>(values[index].value);
      remaining -= count;
    }
    return remaining == 0;
  }

  bench_value* at(m::size_t index) noexcept {
    if (index >= planned_elements_) return nullptr;
    ++metrics_.indexed_lookups;
    auto remaining = index;
    for (m::size_t segment = 0; segment < composite_.segment_count; ++segment) {
      ++metrics_.indexed_segment_scans;
      auto region = load_segment(segment);
      auto capacity = region.size / sizeof(bench_value);
      if (remaining < capacity)
        return reinterpret_cast<bench_value*>(region.data) + remaining;
      remaining -= capacity;
    }
    return nullptr;
  }

  bool release() noexcept {
    auto bytes = composite_.size;
    destroy_values();
    if (!environment_.allocator.release_composite(composite_)) return false;
    metrics_.live_bytes -= bytes;
    ++metrics_.release_calls;
    planned_elements_ = 0;
    write_segment_ = 0;
    write_current_ = nullptr;
    write_remaining_ = 0;
    return true;
  }

  bool setup_fragmentation() noexcept {
    return fragmentation_.setup(environment_, metrics_);
  }
  bool teardown_fragmentation() noexcept {
    return fragmentation_.teardown(environment_);
  }

  void observe_largest_free() noexcept {
    auto snapshot = environment_.allocator.snapshot();
    metrics_.largest_free_bytes =
        snapshot.has_free_region
            ? cdra::capacity_for_order(snapshot.largest_free_order)
            : 0;
  }

  bool finish() noexcept {
    x::cdra_region_id late_directory[1]{};
    auto late =
        environment_.allocator.try_acquire_composite(1024, late_directory, 1);
    metrics_.late_large_success = late ? 1 : 0;
    if (late && !environment_.allocator.release_composite(*late)) return false;
    auto snapshot = environment_.allocator.snapshot();
    metrics_.visited_units = snapshot.composite_visited_nodes;
    metrics_.splits = snapshot.split_operations;
    metrics_.coalesces = snapshot.coalesce_operations;
    auto root = environment_.allocator.try_claim_exact({cdra::height, 0});
    metrics_.full_recovery = root ? 1 : 0;
    if (root && !environment_.allocator.release(*root)) return false;
    return metrics_.late_large_success != 0 && metrics_.full_recovery != 0;
  }
};

class page_scatter_store {
  page_environment& environment_;
  metrics& metrics_;
  page_allocator::page_run runs_[32]{};
  m::size_t used_[32]{};
  page_fragmentation fragmentation_{};
  m::size_t run_count_{};
  m::size_t planned_elements_{};
  m::size_t write_run_{};
  bench_value* write_current_{};
  m::size_t write_remaining_{};
  m::size_t scans_{};
  page_hook_scope hooks_{scans_};

  bench_value* run_pointer(m::size_t index) const noexcept {
    return reinterpret_cast<bench_value*>(
        environment_.arena.data() +
        static_cast<m::size_t>(runs_[index].start) * leaf_bytes);
  }

  m::size_t run_capacity(m::size_t index) const noexcept {
    return static_cast<m::size_t>(runs_[index].count) * elements_per_leaf;
  }

  void destroy_values() noexcept {
    for (m::size_t run = run_count_; run > 0; --run) {
      auto* values = run_pointer(run - 1);
      auto count = used_[run - 1];
      while (count != 0) values[--count].~bench_value();
      used_[run - 1] = 0;
    }
  }

 public:
  page_scatter_store(page_environment& environment, metrics& out) noexcept
      : environment_{environment}, metrics_{out} {
    metrics_.metadata_bytes = page_allocator::metadata_size;
    metrics_.bookkeeping_bytes =
        sizeof(run_count_) + sizeof(planned_elements_) + sizeof(used_) +
        sizeof(write_run_) + sizeof(write_current_) + sizeof(write_remaining_);
    metrics_.directory_capacity = 32;
    metrics_.directory_entry_bytes = sizeof(page_allocator::page_run);
    metrics_.directory_provisioned_bytes =
        32 * sizeof(page_allocator::page_run);
  }

  bool begin(m::size_t elements) noexcept {
    auto pages = pages_for_elements(elements);
    m::size_t allocated = pages;
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += elements * sizeof(bench_value);
    metrics_.allocator_requested_bytes += pages * leaf_bytes;
    run_count_ = environment_.allocator.allocate(allocated, runs_, 32);
    if (allocated != pages || run_count_ == 0) {
      for (m::size_t run = 0; run < run_count_; ++run)
        environment_.allocator.deallocate(runs_[run].start, runs_[run].count);
      run_count_ = 0;
      return false;
    }
    planned_elements_ = elements;
    write_run_ = 0;
    write_current_ = run_pointer(0);
    write_remaining_ = run_capacity(0);
    auto bytes = pages * leaf_bytes;
    metrics_.returned_bytes += bytes;
    metrics_.committed_bytes += bytes;
    add_live(metrics_, bytes);
    metrics_.segments_returned += run_count_;
    if (run_count_ > metrics_.directory_used_entries) {
      metrics_.directory_used_entries = run_count_;
      metrics_.directory_used_bytes =
          run_count_ * sizeof(page_allocator::page_run);
    }
    if (run_count_ > metrics_.directory_required_entries)
      metrics_.directory_required_entries = run_count_;
    return true;
  }

  bench_value* append(int value) noexcept {
    if (write_remaining_ == 0) {
      ++write_run_;
      if (write_run_ >= run_count_) return nullptr;
      write_current_ = run_pointer(write_run_);
      write_remaining_ = run_capacity(write_run_);
    }
    auto* result = write_current_;
    ::new (static_cast<void*>(result)) bench_value(value);
    ++write_current_;
    --write_remaining_;
    ++used_[write_run_];
    ++metrics_.elements_constructed;
    return result;
  }

  bool seal() const noexcept {
    m::size_t total = 0;
    for (m::size_t run = 0; run < run_count_; ++run) total += used_[run];
    return total == planned_elements_;
  }

  bool sequential_checksum(uint64_t& checksum) noexcept {
    ++metrics_.cursor_creations;
    m::size_t remaining = planned_elements_;
    for (m::size_t run = 0; run < run_count_ && remaining != 0; ++run) {
      if (run != 0) ++metrics_.cursor_segment_transitions;
      ++metrics_.segment_visits;
      auto count = used_[run] < remaining ? used_[run] : remaining;
      auto* values = run_pointer(run);
      for (m::size_t index = 0; index < count; ++index)
        checksum += static_cast<uint64_t>(values[index].value);
      remaining -= count;
    }
    return remaining == 0;
  }

  bench_value* at(m::size_t index) noexcept {
    if (index >= planned_elements_) return nullptr;
    ++metrics_.indexed_lookups;
    auto remaining = index;
    for (m::size_t run = 0; run < run_count_; ++run) {
      ++metrics_.indexed_segment_scans;
      auto capacity = run_capacity(run);
      if (remaining < capacity) return run_pointer(run) + remaining;
      remaining -= capacity;
    }
    return nullptr;
  }

  bool release() noexcept {
    auto bytes = pages_for_elements(planned_elements_) * leaf_bytes;
    destroy_values();
    for (m::size_t run = 0; run < run_count_; ++run)
      environment_.allocator.deallocate(runs_[run].start, runs_[run].count);
    metrics_.live_bytes -= bytes;
    ++metrics_.release_calls;
    run_count_ = 0;
    planned_elements_ = 0;
    write_run_ = 0;
    write_current_ = nullptr;
    write_remaining_ = 0;
    return true;
  }

  bool setup_fragmentation() noexcept {
    return fragmentation_.setup(environment_, metrics_);
  }
  bool teardown_fragmentation() noexcept {
    return fragmentation_.teardown(environment_);
  }

  void observe_largest_free() noexcept {
    metrics_.largest_free_bytes =
        environment_.allocator.largest_free_run_for_test() * leaf_bytes;
  }

  bool finish() noexcept {
    m::size_t pages = 1024;
    page_allocator::page_run late_runs[32]{};
    auto late_count = environment_.allocator.allocate(pages, late_runs, 32);
    metrics_.late_large_success = pages == 1024 ? 1 : 0;
    for (m::size_t run = 0; run < late_count; ++run)
      environment_.allocator.deallocate(late_runs[run].start,
                                        late_runs[run].count);
    metrics_.visited_units = scans_;
    auto recovered = environment_.allocator.try_allocate_exact(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
    metrics_.full_recovery = recovered ? 1 : 0;
    if (recovered)
      environment_.allocator.deallocate(
          page_allocator::page_t{0},
          static_cast<page_allocator::page_t>(page_count));
    return metrics_.late_large_success != 0 && metrics_.full_recovery != 0;
  }
};

class chain_allocation_store {
  chain_environment& environment_;
  metrics& metrics_;
  bench_value* data_{};
  m::size_t planned_elements_{};
  m::size_t constructed_{};
  m::size_t actual_bytes_{};
  m::size_t scans_{};
  page_hook_scope hooks_{scans_};

 public:
  chain_allocation_store(chain_environment& environment, metrics& out) noexcept
      : environment_{environment}, metrics_{out} {
    metrics_.metadata_bytes =
        page_allocator::metadata_size + chain_allocator::metadata_size;
    metrics_.bookkeeping_bytes = sizeof(chain_allocator) + sizeof(data_) +
                                 sizeof(planned_elements_) +
                                 sizeof(constructed_) + sizeof(actual_bytes_);
  }

  bool begin(m::size_t elements) noexcept {
    auto bytes = elements * sizeof(bench_value);
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += bytes;
    metrics_.allocator_requested_bytes += bytes;
    auto acquired = environment_.allocator.try_allocate(
        static_cast<chain_allocator::size_type>(bytes));
    if (!acquired) return false;
    data_ = reinterpret_cast<bench_value*>(acquired.memory.data);
    planned_elements_ = elements;
    constructed_ = 0;
    actual_bytes_ = static_cast<m::size_t>(acquired.memory.count);
    metrics_.returned_bytes += actual_bytes_;
    metrics_.committed_bytes += actual_bytes_;
    add_live(metrics_, actual_bytes_);
    ++metrics_.segments_returned;
    return true;
  }

  bench_value* append(int value) noexcept {
    if (constructed_ >= planned_elements_) return nullptr;
    auto* result = data_ + constructed_;
    ::new (static_cast<void*>(result)) bench_value(value);
    ++constructed_;
    ++metrics_.elements_constructed;
    return result;
  }

  bool seal() const noexcept { return constructed_ == planned_elements_; }

  bool sequential_checksum(uint64_t& checksum) noexcept {
    ++metrics_.cursor_creations;
    ++metrics_.segment_visits;
    for (m::size_t index = 0; index < constructed_; ++index)
      checksum += static_cast<uint64_t>(data_[index].value);
    return true;
  }

  bench_value* at(m::size_t index) noexcept {
    if (index >= constructed_) return nullptr;
    ++metrics_.indexed_lookups;
    ++metrics_.indexed_segment_scans;
    return data_ + index;
  }

  bool release() noexcept {
    while (constructed_ != 0) data_[--constructed_].~bench_value();
    environment_.allocator.deallocate(
        reinterpret_cast<m::byte*>(data_),
        static_cast<chain_allocator::size_type>(actual_bytes_));
    metrics_.live_bytes -= actual_bytes_;
    ++metrics_.release_calls;
    data_ = nullptr;
    planned_elements_ = 0;
    actual_bytes_ = 0;
    return true;
  }

  void observe_largest_free() noexcept {
    auto snapshot = environment_.allocator.debug_memory_stats_snapshot();
    metrics_.largest_free_bytes = snapshot.largest_free_hole_bytes;
    auto pages = environment_.pages.largest_free_run_for_test() * leaf_bytes;
    if (pages > metrics_.largest_free_bytes)
      metrics_.largest_free_bytes = pages;
  }

  bool finish() noexcept {
    auto acquired = environment_.allocator.try_allocate(
        static_cast<chain_allocator::size_type>(1024 * leaf_bytes));
    metrics_.late_large_success = acquired ? 1 : 0;
    if (acquired)
      environment_.allocator.deallocate(acquired.memory.data,
                                        acquired.memory.count);
    metrics_.visited_units = scans_;
    auto recovered = environment_.pages.try_allocate_exact(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
    metrics_.full_recovery = recovered ? 1 : 0;
    if (recovered)
      environment_.pages.deallocate(
          page_allocator::page_t{0},
          static_cast<page_allocator::page_t>(page_count));
    return metrics_.late_large_success != 0 && metrics_.full_recovery != 0;
  }
};

class cdra_single_store {
  cdra_environment& environment_;
  metrics& metrics_;
  x::cdra_region region_{};
  bench_value* data_{};
  m::size_t planned_elements_{};
  m::size_t constructed_{};

 public:
  cdra_single_store(cdra_environment& environment, metrics& out) noexcept
      : environment_{environment}, metrics_{out} {
    metrics_.metadata_bytes = cdra::metadata_size;
    metrics_.bookkeeping_bytes =
        sizeof(region_) + sizeof(planned_elements_) + sizeof(constructed_);
  }

  bool begin(m::size_t elements) noexcept {
    auto pages = pages_for_elements(elements);
    auto order = order_for_pages(pages);
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += elements * sizeof(bench_value);
    metrics_.allocator_requested_bytes += pages * leaf_bytes;
    auto acquired = environment_.allocator.try_acquire(
        {order, order, order, x::cdra_placement::pack_for_coalescing});
    if (!acquired) return false;
    region_ = *acquired;
    data_ = reinterpret_cast<bench_value*>(region_.data);
    planned_elements_ = elements;
    constructed_ = 0;
    metrics_.returned_bytes += region_.size;
    metrics_.committed_bytes += region_.size;
    add_live(metrics_, region_.size);
    ++metrics_.segments_returned;
    return true;
  }

  bench_value* append(int value) noexcept {
    if (constructed_ >= planned_elements_) return nullptr;
    auto* result = data_ + constructed_;
    ::new (static_cast<void*>(result)) bench_value(value);
    ++constructed_;
    ++metrics_.elements_constructed;
    return result;
  }

  bool seal() const noexcept { return constructed_ == planned_elements_; }

  bool sequential_checksum(uint64_t& checksum) noexcept {
    ++metrics_.cursor_creations;
    ++metrics_.segment_visits;
    for (m::size_t index = 0; index < constructed_; ++index)
      checksum += static_cast<uint64_t>(data_[index].value);
    return true;
  }

  bench_value* at(m::size_t index) noexcept {
    if (index >= constructed_) return nullptr;
    ++metrics_.indexed_lookups;
    ++metrics_.indexed_segment_scans;
    return data_ + index;
  }

  bool release() noexcept {
    while (constructed_ != 0) data_[--constructed_].~bench_value();
    auto bytes = region_.size;
    if (!environment_.allocator.release(region_)) return false;
    metrics_.live_bytes -= bytes;
    ++metrics_.release_calls;
    region_ = {};
    data_ = nullptr;
    planned_elements_ = 0;
    return true;
  }

  void observe_largest_free() noexcept {
    auto snapshot = environment_.allocator.snapshot();
    metrics_.largest_free_bytes =
        snapshot.has_free_region
            ? cdra::capacity_for_order(snapshot.largest_free_order)
            : 0;
  }

  bool finish() noexcept {
    auto late = environment_.allocator.try_acquire(
        {10, 10, 10, x::cdra_placement::pack_for_coalescing});
    metrics_.late_large_success = late ? 1 : 0;
    if (late && !environment_.allocator.release(*late)) return false;
    auto snapshot = environment_.allocator.snapshot();
    metrics_.visited_units = snapshot.visited_nodes;
    metrics_.splits = snapshot.split_operations;
    metrics_.coalesces = snapshot.coalesce_operations;
    auto root = environment_.allocator.try_claim_exact({cdra::height, 0});
    metrics_.full_recovery = root ? 1 : 0;
    if (root && !environment_.allocator.release(*root)) return false;
    return metrics_.late_large_success != 0 && metrics_.full_recovery != 0;
  }
};

class chain_container_store {
  using container = m::chain<bench_value, chain_allocator>;

  chain_environment& environment_;
  metrics& metrics_;
  alignas(container) unsigned char storage_[sizeof(container)]{};
  container* values_{};
  m::size_t planned_elements_{};
  m::size_t before_actual_{};
  m::size_t actual_bytes_{};
  m::size_t base_bookkeeping_{};
  m::size_t peak_dynamic_bookkeeping_{};
  m::size_t scans_{};
  page_hook_scope hooks_{scans_};

 public:
  chain_container_store(chain_environment& environment, metrics& out) noexcept
      : environment_{environment}, metrics_{out} {
    metrics_.metadata_bytes =
        page_allocator::metadata_size + chain_allocator::metadata_size;
    base_bookkeeping_ =
        sizeof(container) + sizeof(page_allocator) + sizeof(chain_allocator);
    metrics_.bookkeeping_bytes = base_bookkeeping_;
  }

  bool begin(m::size_t elements) noexcept {
    before_actual_ = environment_.allocator.debug_current_live_actual_bytes();
    values_ =
        ::new (static_cast<void*>(storage_)) container{environment_.allocator};
    planned_elements_ = elements;
    auto bytes = elements * sizeof(bench_value);
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += bytes;
    metrics_.allocator_requested_bytes += bytes;
    if (!values_->try_reserve(elements)) return false;
    auto now = environment_.allocator.debug_current_live_actual_bytes();
    actual_bytes_ = now - before_actual_;
    metrics_.returned_bytes += actual_bytes_;
    metrics_.committed_bytes += actual_bytes_;
    add_live(metrics_, actual_bytes_);
    return true;
  }

  bench_value* append(int value) noexcept {
    auto inserted = values_->try_emplace_back_no_grow(value);
    if (!inserted) return nullptr;
    ++metrics_.elements_constructed;
    return (*inserted).stable_ptr();
  }

  bool seal() const noexcept { return values_->size() == planned_elements_; }

  bool sequential_checksum(uint64_t& checksum) noexcept {
    ++metrics_.cursor_creations;
    auto storage = values_->debug_storage_stats_snapshot();
    metrics_.segment_visits += storage.live_piece_count;
    for (auto& value : *values_) checksum += static_cast<uint64_t>(value.value);
    return true;
  }

  bench_value* at(m::size_t index) noexcept {
    if (index >= values_->size()) return nullptr;
    ++metrics_.indexed_lookups;
    auto iterator = values_->begin();
    for (m::size_t current = 0; current < index; ++current) {
      ++iterator;
      ++metrics_.indexed_segment_scans;
    }
    ++metrics_.indexed_segment_scans;
    return iterator.stable_ptr();
  }

  bool release() noexcept {
    auto storage = values_->debug_storage_stats_snapshot();
    metrics_.segments_returned += storage.live_piece_count;
    if (storage.live_piece_count > metrics_.directory_used_entries)
      metrics_.directory_used_entries = storage.live_piece_count;
    auto dynamic_bookkeeping = storage.live_rope_node_bytes +
                               storage.free_interval_record_slot_bytes +
                               storage.known_metadata_slot_bytes;
    if (dynamic_bookkeeping > peak_dynamic_bookkeeping_)
      peak_dynamic_bookkeeping_ = dynamic_bookkeeping;
    metrics_.bookkeeping_bytes = base_bookkeeping_ + peak_dynamic_bookkeeping_;
    values_->~container();
    values_ = nullptr;
    metrics_.live_bytes -= actual_bytes_;
    ++metrics_.release_calls;
    planned_elements_ = 0;
    actual_bytes_ = 0;
    return true;
  }

  void observe_largest_free() noexcept {
    auto snapshot = environment_.allocator.debug_memory_stats_snapshot();
    metrics_.largest_free_bytes = snapshot.largest_free_hole_bytes;
    auto pages = environment_.pages.largest_free_run_for_test() * leaf_bytes;
    if (pages > metrics_.largest_free_bytes)
      metrics_.largest_free_bytes = pages;
  }

  bool finish() noexcept {
    auto acquired = environment_.allocator.try_allocate(
        static_cast<chain_allocator::size_type>(1024 * leaf_bytes));
    metrics_.late_large_success = acquired ? 1 : 0;
    if (acquired)
      environment_.allocator.deallocate(acquired.memory.data,
                                        acquired.memory.count);
    metrics_.visited_units = scans_;
    auto recovered = environment_.pages.try_allocate_exact(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
    metrics_.full_recovery = recovered ? 1 : 0;
    if (recovered)
      environment_.pages.deallocate(
          page_allocator::page_t{0},
          static_cast<page_allocator::page_t>(page_count));
    return metrics_.late_large_success != 0 && metrics_.full_recovery != 0;
  }
};

template <class Store>
static bool construct_sequence(Store& store, m::size_t base, m::size_t elements,
                               bench_value*& first,
                               bench_value*& last) noexcept {
  if constexpr (requires {
                  store.construct_sequence(base, elements, first, last);
                }) {
    return store.construct_sequence(base, elements, first, last);
  } else {
    for (m::size_t index = 0; index < elements; ++index) {
      auto* inserted = store.append(static_cast<int>(base + index));
      if (!inserted) return false;
      if (index == 0) first = inserted;
      last = inserted;
    }
    return true;
  }
}

template <class Store>
static bool lifecycle_workload(Store& store, metrics& out,
                               m::size_t iterations) noexcept {
  auto cycles = iterations / 128;
  if (cycles == 0) cycles = 1;
  auto elements = standard_element_count();
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!store.begin(elements)) return false;
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    if (!construct_sequence(store, cycle * elements, elements, first, last))
      return false;
    if (!store.seal() || !first || !last ||
        first->value != static_cast<int>(cycle * elements) ||
        last->value != static_cast<int>((cycle + 1) * elements - 1)) {
      ++out.saved_pointer_failures;
      return false;
    }
    out.checksum += static_cast<uint64_t>(first->value);
    out.checksum += static_cast<uint64_t>(last->value);
    if (cycle + 1 == cycles) store.observe_largest_free();
    if (!store.release()) return false;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles * elements * 2;
  return store.finish();
}

template <class Store>
static bool cursor_workload(Store& store, metrics& out,
                            m::size_t iterations) noexcept {
  auto cycles = iterations / 128;
  if (cycles == 0) cycles = 1;
  auto elements = standard_element_count();
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!store.begin(elements)) return false;
    bench_value* saved = nullptr;
    bench_value* last = nullptr;
    if (!construct_sequence(store, 0, elements, saved, last)) return false;
    if (!store.seal() || !saved || saved->value != 0) return false;
    if (!store.sequential_checksum(out.checksum)) return false;
    if (saved->value != 0) {
      ++out.saved_pointer_failures;
      return false;
    }
    if (cycle + 1 == cycles) store.observe_largest_free();
    if (!store.release()) return false;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles * elements * 3;
  return store.finish();
}

template <class Store>
static bool indexed_workload(Store& store, metrics& out,
                             m::size_t iterations) noexcept {
  auto cycles = iterations / 256;
  if (cycles == 0) cycles = 1;
  auto probes = iterations * 8;
  if (probes < 1024) probes = 1024;
  auto elements = standard_element_count();
  uint64_t random = 0x9e3779b97f4a7c15u;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!store.begin(elements)) return false;
    bench_value* saved = nullptr;
    bench_value* last = nullptr;
    if (!construct_sequence(store, 0, elements, saved, last)) return false;
    if (!store.seal() || !saved) return false;
    for (m::size_t probe = 0; probe < probes; ++probe) {
      random ^= random << 7;
      random ^= random >> 9;
      auto index = static_cast<m::size_t>(random % elements);
      auto* value = store.at(index);
      if (!value || value->value != static_cast<int>(index)) return false;
      out.checksum += static_cast<uint64_t>(value->value);
    }
    if (saved->value != 0) {
      ++out.saved_pointer_failures;
      return false;
    }
    if (cycle + 1 == cycles) store.observe_largest_free();
    if (!store.release()) return false;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles * (elements * 2 + probes);
  return store.finish();
}

template <class Store>
static bool fragmented_workload(Store& store, metrics& out,
                                m::size_t iterations) noexcept {
  auto cycles = iterations / 128;
  if (cycles == 0) cycles = 1;
  auto elements = fragment_element_count();
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!store.setup_fragmentation() || !store.begin(elements)) return false;
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    if (!construct_sequence(store, 0, elements, first, last)) return false;
    if (!store.seal() || !store.sequential_checksum(out.checksum)) return false;
    if (!first || !last || first->value != 0 ||
        last->value != static_cast<int>(elements - 1))
      return false;
    if (!store.release()) return false;
    store.observe_largest_free();
    if (!store.teardown_fragmentation()) return false;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles * elements * 3;
  return store.finish();
}

template <m::size_t Capacity>
static bool rejection_workload(builder_store<Capacity>& store, metrics& out,
                               m::size_t iterations) noexcept {
  auto cycles = iterations / 128;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!store.setup_fragmentation() ||
        !store.expected_tight_rejection(fragment_element_count()))
      return false;
    store.observe_largest_free();
    if (!store.teardown_fragmentation()) return false;
  }
  out.elapsed_ns = now_ns() - start;
  out.operations = cycles;
  return out.rejection_observed == cycles && store.finish();
}

template <class Store>
static bool dispatch_standard(const char* workload, Store& store, metrics& out,
                              m::size_t iterations) noexcept {
  if (strings_equal(workload, "lifecycle"))
    return lifecycle_workload(store, out, iterations);
  if (strings_equal(workload, "cursor_walk"))
    return cursor_workload(store, out, iterations);
  if (strings_equal(workload, "indexed_lookup"))
    return indexed_workload(store, out, iterations);
  return false;
}

static void print_header() noexcept {
  puts(
      "schema\tworkload\tvariant\toperations\telapsed_ns\t"
      "elements_constructed\trequested_bytes\tallocator_requested_bytes\t"
      "returned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\t"
      "copied_bytes\tcopy_move_constructors\tdestructor_calls\t"
      "saved_pointer_failures\tmetadata_bytes\tbookkeeping_bytes\t"
      "directory_used_entries\tdirectory_required_entries\t"
      "directory_capacity\tdirectory_entry_bytes\tdirectory_used_bytes\t"
      "directory_provisioned_bytes\tsegments_returned\tsegment_visits\t"
      "full_token_validations\tcursor_creations\t"
      "cursor_segment_transitions\tindexed_lookups\t"
      "indexed_segment_scans\tlargest_free_bytes\tlate_large_success\t"
      "visited_units\tsplits\tcoalesces\tallocation_calls\trelease_calls\t"
      "fragmentation_claims\trejection_observed\tfull_recovery\tchecksum");
}

static void print_result(const char* workload, const char* variant,
                         const metrics& out) noexcept {
  printf("cdra-builder-v1\t%s\t%s", workload, variant);
  printf("\t%zu", static_cast<size_t>(out.operations));
  printf("\t%zu", static_cast<size_t>(out.elapsed_ns));
  printf("\t%zu", static_cast<size_t>(out.elements_constructed));
  printf("\t%zu", static_cast<size_t>(out.requested_bytes));
  printf("\t%zu", static_cast<size_t>(out.allocator_requested_bytes));
  printf("\t%zu", static_cast<size_t>(out.returned_bytes));
  printf("\t%zu", static_cast<size_t>(out.committed_bytes));
  printf("\t%zu", static_cast<size_t>(out.live_bytes));
  printf("\t%zu", static_cast<size_t>(out.peak_owned_bytes));
  printf("\t%zu", static_cast<size_t>(out.copied_bytes));
  printf("\t%zu", static_cast<size_t>(out.copy_move_constructors));
  printf("\t%zu", static_cast<size_t>(out.destructor_calls));
  printf("\t%zu", static_cast<size_t>(out.saved_pointer_failures));
  printf("\t%zu", static_cast<size_t>(out.metadata_bytes));
  printf("\t%zu", static_cast<size_t>(out.bookkeeping_bytes));
  printf("\t%zu", static_cast<size_t>(out.directory_used_entries));
  printf("\t%zu", static_cast<size_t>(out.directory_required_entries));
  printf("\t%zu", static_cast<size_t>(out.directory_capacity));
  printf("\t%zu", static_cast<size_t>(out.directory_entry_bytes));
  printf("\t%zu", static_cast<size_t>(out.directory_used_bytes));
  printf("\t%zu", static_cast<size_t>(out.directory_provisioned_bytes));
  printf("\t%zu", static_cast<size_t>(out.segments_returned));
  printf("\t%zu", static_cast<size_t>(out.segment_visits));
  printf("\t%zu", static_cast<size_t>(out.full_token_validations));
  printf("\t%zu", static_cast<size_t>(out.cursor_creations));
  printf("\t%zu", static_cast<size_t>(out.cursor_segment_transitions));
  printf("\t%zu", static_cast<size_t>(out.indexed_lookups));
  printf("\t%zu", static_cast<size_t>(out.indexed_segment_scans));
  printf("\t%zu", static_cast<size_t>(out.largest_free_bytes));
  printf("\t%zu", static_cast<size_t>(out.late_large_success));
  printf("\t%zu", static_cast<size_t>(out.visited_units));
  printf("\t%zu", static_cast<size_t>(out.splits));
  printf("\t%zu", static_cast<size_t>(out.coalesces));
  printf("\t%zu", static_cast<size_t>(out.allocation_calls));
  printf("\t%zu", static_cast<size_t>(out.release_calls));
  printf("\t%zu", static_cast<size_t>(out.fragmentation_claims));
  printf("\t%zu", static_cast<size_t>(out.rejection_observed));
  printf("\t%zu", static_cast<size_t>(out.full_recovery));
  printf("\t%llu\n", static_cast<unsigned long long>(out.checksum));
}

static void usage(const char* program) noexcept {
  fprintf(stderr,
          "usage: %s VARIANT WORKLOAD [ITERATIONS]\n"
          "variants: builder4 builder32 raw_composite4 raw_composite32 "
          "page_scatter chain_allocator chain_int cdra_single "
          "builder4_reject\n"
          "workloads: lifecycle cursor_walk indexed_lookup "
          "fragmented_fallback\n",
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

  bench_value::reset_counters();
  metrics out{};
  bool success = false;
  if (strings_equal(variant, "builder4")) {
    cdra_environment environment{};
    builder_store<4> store{environment, out};
    success = strings_equal(workload, "fragmented_fallback")
                  ? false
                  : dispatch_standard(workload, store, out, iterations);
  } else if (strings_equal(variant, "builder32")) {
    cdra_environment environment{};
    builder_store<32> store{environment, out};
    success = strings_equal(workload, "fragmented_fallback")
                  ? fragmented_workload(store, out, iterations)
                  : dispatch_standard(workload, store, out, iterations);
  } else if (strings_equal(variant, "raw_composite4")) {
    cdra_environment environment{};
    raw_composite_store<4> store{environment, out};
    success = strings_equal(workload, "fragmented_fallback")
                  ? false
                  : dispatch_standard(workload, store, out, iterations);
  } else if (strings_equal(variant, "raw_composite32")) {
    cdra_environment environment{};
    raw_composite_store<32> store{environment, out};
    success = strings_equal(workload, "fragmented_fallback")
                  ? fragmented_workload(store, out, iterations)
                  : dispatch_standard(workload, store, out, iterations);
  } else if (strings_equal(variant, "page_scatter")) {
    page_environment environment{};
    page_scatter_store store{environment, out};
    success = strings_equal(workload, "fragmented_fallback")
                  ? fragmented_workload(store, out, iterations)
                  : dispatch_standard(workload, store, out, iterations);
  } else if (strings_equal(variant, "chain_allocator")) {
    chain_environment environment{};
    chain_allocation_store store{environment, out};
    success = strings_equal(workload, "fragmented_fallback")
                  ? false
                  : dispatch_standard(workload, store, out, iterations);
  } else if (strings_equal(variant, "chain_int") &&
             !strings_equal(workload, "indexed_lookup") &&
             !strings_equal(workload, "fragmented_fallback")) {
    chain_environment environment{};
    chain_container_store store{environment, out};
    success = dispatch_standard(workload, store, out, iterations);
  } else if (strings_equal(variant, "cdra_single")) {
    cdra_environment environment{};
    cdra_single_store store{environment, out};
    success = strings_equal(workload, "fragmented_fallback")
                  ? false
                  : dispatch_standard(workload, store, out, iterations);
  } else if (strings_equal(variant, "builder4_reject") &&
             strings_equal(workload, "fragmented_fallback")) {
    cdra_environment environment{};
    builder_store<4> store{environment, out};
    success = rejection_workload(store, out, iterations);
  } else {
    usage(argv[0]);
    return EXIT_FAILURE;
  }

  out.copy_move_constructors = bench_value::copy_move_constructors;
  out.destructor_calls = bench_value::destructors;
  if (!success || out.live_bytes != 0 || out.copy_move_constructors != 0 ||
      (out.rejection_observed == 0 &&
       (out.elements_constructed != bench_value::direct_constructors ||
        out.destructor_calls != out.elements_constructed))) {
    fprintf(stderr,
            "planned-builder benchmark failed: variant=%s workload=%s "
            "constructed=%zu direct=%zu destroyed=%zu live=%zu\n",
            variant, workload, static_cast<size_t>(out.elements_constructed),
            static_cast<size_t>(bench_value::direct_constructors),
            static_cast<size_t>(out.destructor_calls),
            static_cast<size_t>(out.live_bytes));
    return EXIT_FAILURE;
  }

  print_header();
  print_result(workload, variant, out);
  return EXIT_SUCCESS;
}
