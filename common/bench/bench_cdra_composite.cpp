#define OGI_TEST_PAGE_ALLOCATOR_HOOKS 1

#include <ogi/experimental/cdra.hpp>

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

#ifndef OGI_CDRA_BENCH_LEAF_SHIFT
#define OGI_CDRA_BENCH_LEAF_SHIFT 14
#endif

constexpr m::size_t leaf_shift = OGI_CDRA_BENCH_LEAF_SHIFT;
static_assert(leaf_shift == 12 || leaf_shift == 14);
using page_allocator = m::page_allocator<32, leaf_shift>;
using chain_allocator = m::chain_allocator<page_allocator>;
using cdra = x::cooperative_dyadic_region_allocator<32, leaf_shift>;

constexpr m::size_t arena_bytes = m::size_t{1} << 32;
constexpr m::size_t leaf_bytes = m::size_t{1} << leaf_shift;
constexpr m::size_t page_count = arena_bytes / leaf_bytes;

struct metrics {
  m::size_t operations{};
  m::size_t elapsed_ns{};
  m::size_t requested_bytes{};
  m::size_t allocator_requested_bytes{};
  m::size_t returned_bytes{};
  m::size_t committed_bytes{};
  m::size_t live_bytes{};
  m::size_t peak_owned_bytes{};
  m::size_t peak_committed_bytes{};
  m::size_t copied_bytes{};
  m::size_t copy_move_constructors{};
  m::size_t saved_pointer_failures{};
  m::size_t metadata_bytes{};
  m::size_t bookkeeping_bytes{};
  m::size_t directory_used_entries{};
  m::size_t directory_capacity{};
  m::size_t directory_entry_bytes{};
  m::size_t directory_used_bytes{};
  m::size_t directory_provisioned_bytes{};
  m::size_t segments_returned{};
  m::size_t segment_visits{};
  m::size_t largest_free_bytes{};
  m::size_t late_large_success{};
  m::size_t visited_units{};
  m::size_t splits{};
  m::size_t coalesces{};
  m::size_t expansion_attempts{};
  m::size_t expansion_successes{};
  m::size_t allocation_calls{};
  m::size_t full_recovery{};
  uint64_t checksum{};
};

struct region_token {
  m::byte* data{};
  m::size_t capacity{};
  m::size_t requested{};
  m::size_t first{};
  m::size_t second{};
};

struct region_view {
  m::byte* data{};
  m::size_t size{};
};

struct cdra_token : region_token {
  unsigned growth_reservation_order{x::cdra_no_growth_order};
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

static void add_live(metrics& out, m::size_t bytes) noexcept {
  out.live_bytes += bytes;
  if (out.live_bytes > out.peak_owned_bytes)
    out.peak_owned_bytes = out.live_bytes;
}

static void add_committed(metrics& out, m::size_t bytes,
                          m::size_t& live_committed) noexcept {
  out.committed_bytes += bytes;
  live_committed += bytes;
  if (live_committed > out.peak_committed_bytes)
    out.peak_committed_bytes = live_committed;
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

class cdra_adapter {
  cdra_environment& environment_;
  metrics& metrics_;
  x::cdra_placement placement_;
  bool scoped_{};
  unsigned next_growth_order_{x::cdra_no_growth_order};
  m::size_t scope_cursor_[cdra::height + 1]{};
  m::size_t live_committed_{};

  auto acquire_declared(unsigned order) noexcept {
    x::cdra_request request{order, order, order,
                            x::cdra_placement::reserve_declared_right_growth,
                            next_growth_order_};
    if (!scoped_) return environment_.allocator.try_acquire(request);

    auto nodes = m::size_t{1} << (cdra::height - next_growth_order_);
    auto first = scope_cursor_[next_growth_order_] % nodes;
    for (m::size_t attempt = 0; attempt < nodes; ++attempt) {
      auto index = (first + attempt) % nodes;
      ++metrics_.allocation_calls;
      auto acquired = environment_.allocator.try_acquire_in(
          {next_growth_order_, index}, request);
      if (acquired) {
        scope_cursor_[next_growth_order_] = index + 1;
        return acquired;
      }
      if (acquired.error() != x::cdra_errc::capacity_exhausted &&
          acquired.error() != x::cdra_errc::topology_unavailable)
        return acquired;
    }
    return decltype(environment_.allocator.try_acquire(request)){
        m::unexpected{x::cdra_errc::capacity_exhausted}};
  }

 public:
  using token = cdra_token;

  cdra_adapter(cdra_environment& environment, metrics& result,
               x::cdra_placement placement, bool scoped = false) noexcept
      : environment_{environment},
        metrics_{result},
        placement_{placement},
        scoped_{scoped} {
    metrics_.metadata_bytes = cdra::metadata_size;
    metrics_.bookkeeping_bytes += sizeof(cdra);
    if (scoped_) metrics_.bookkeeping_bytes += sizeof(scope_cursor_);
  }

  bool acquire(token& token, m::size_t pages) noexcept {
    auto order = order_for_pages(pages);
    auto declared =
        placement_ == x::cdra_placement::reserve_declared_right_growth &&
        next_growth_order_ != x::cdra_no_growth_order;
    auto acquired =
        declared ? acquire_declared(order)
                 : environment_.allocator.try_acquire(
                       {order, order, order,
                        placement_ ==
                                x::cdra_placement::reserve_declared_right_growth
                            ? x::cdra_placement::pack_for_coalescing
                            : placement_});
    next_growth_order_ = x::cdra_no_growth_order;
    if (!scoped_ || !declared) ++metrics_.allocation_calls;
    metrics_.requested_bytes += pages * leaf_bytes;
    metrics_.allocator_requested_bytes += pages * leaf_bytes;
    if (!acquired) return false;
    token.data = acquired->data;
    token.capacity = acquired->size;
    token.requested = pages * leaf_bytes;
    token.first = acquired->id.order;
    token.second = acquired->id.index;
    token.growth_reservation_order = acquired->has_growth_reservation
                                         ? acquired->reservation.order
                                         : x::cdra_no_growth_order;
    metrics_.returned_bytes += token.capacity;
    ++metrics_.segments_returned;
    add_live(metrics_, token.capacity);
    add_committed(metrics_, acquired->reserved_size, live_committed_);
    return true;
  }

  void release(token& token) noexcept {
    auto has_reservation =
        token.growth_reservation_order != x::cdra_no_growth_order;
    auto reservation_order = has_reservation
                                 ? token.growth_reservation_order
                                 : static_cast<unsigned>(token.first);
    auto reservation_index =
        (token.second << static_cast<unsigned>(token.first)) >>
        reservation_order;
    auto reserved_capacity = cdra::capacity_for_order(reservation_order);
    x::cdra_region region{{static_cast<unsigned>(token.first), token.second},
                          token.data,
                          token.capacity,
                          {reservation_order, reservation_index},
                          reserved_capacity,
                          has_reservation};
    if (!environment_.allocator.release(region)) abort();
    metrics_.live_bytes -= token.capacity;
    live_committed_ -= reserved_capacity;
    token = {};
  }

  bool grow(token& token, m::size_t pages) noexcept {
    auto desired_order = order_for_pages(pages);
    auto old_pointer = token.data;
    auto old_requested = token.requested;
    auto old_capacity = token.capacity;
    auto has_reservation =
        token.growth_reservation_order != x::cdra_no_growth_order;
    auto reservation_order = has_reservation
                                 ? token.growth_reservation_order
                                 : static_cast<unsigned>(token.first);
    auto reservation_index =
        (token.second << static_cast<unsigned>(token.first)) >>
        reservation_order;
    auto reserved_capacity = cdra::capacity_for_order(reservation_order);
    x::cdra_region region{{static_cast<unsigned>(token.first), token.second},
                          token.data,
                          token.capacity,
                          {reservation_order, reservation_index},
                          reserved_capacity,
                          has_reservation};
    bool expanded = true;
    while (region.id.order < desired_order) {
      ++metrics_.allocation_calls;
      if (!environment_.allocator.try_expand_right(region)) {
        expanded = false;
        break;
      }
      auto increment = region.size - token.capacity;
      metrics_.returned_bytes += increment;
      add_live(metrics_, increment);
      if (region.reserved_size > reserved_capacity) {
        auto committed_increment = region.reserved_size - reserved_capacity;
        add_committed(metrics_, committed_increment, live_committed_);
        reserved_capacity = region.reserved_size;
      }
      token.capacity = region.size;
      token.first = region.id.order;
      token.second = region.id.index;
    }
    if (expanded) {
      auto new_requested = pages * leaf_bytes;
      metrics_.requested_bytes += new_requested - old_requested;
      metrics_.allocator_requested_bytes += new_requested - old_requested;
      token.requested = new_requested;
      token.data = region.data;
      return token.data == old_pointer;
    }

    cdra_token replacement{};
    if (!acquire(replacement, pages)) return false;
    replacement.data[0] = token.data[0];
    metrics_.copied_bytes += old_requested;
    if (replacement.data != old_pointer) ++metrics_.saved_pointer_failures;
    release(token);
    token = replacement;
    (void)old_capacity;
    return true;
  }

  void set_next_growth_ceiling(m::size_t pages) noexcept {
    next_growth_order_ = order_for_pages(pages);
  }

  void prepare_growth_auxiliary() noexcept {}

  m::size_t segment_count(const token&) const noexcept { return 1; }

  region_view segment(const token& value, m::size_t index) noexcept {
    if (index != 0) abort();
    ++metrics_.segment_visits;
    return {value.data, value.capacity};
  }

  void observe_largest_free() noexcept {
    auto snapshot = environment_.allocator.snapshot();
    metrics_.largest_free_bytes =
        snapshot.has_free_region
            ? cdra::capacity_for_order(snapshot.largest_free_order)
            : 0;
  }

  void finalize() noexcept {
    auto snapshot = environment_.allocator.snapshot();
    metrics_.visited_units = snapshot.visited_nodes;
    metrics_.splits = snapshot.split_operations;
    metrics_.coalesces = snapshot.coalesce_operations;
    metrics_.expansion_attempts = snapshot.expansion_attempts;
    metrics_.expansion_successes = snapshot.expansion_successes;
    if (metrics_.largest_free_bytes == 0)
      metrics_.largest_free_bytes =
          snapshot.has_free_region
              ? cdra::capacity_for_order(snapshot.largest_free_order)
              : 0;
    auto root = environment_.allocator.try_claim_exact({cdra::height, 0});
    metrics_.full_recovery = root ? 1 : 0;
    if (root && !environment_.allocator.release(*root)) abort();
  }
};

template <m::size_t Capacity>
struct composite_token : region_token {
  x::cdra_composite_region composite{};
  x::cdra_region_id directory[Capacity]{};
};

template <m::size_t Capacity>
class cdra_composite_adapter {
  cdra_environment& environment_;
  metrics& metrics_;
  m::size_t live_committed_{};

 public:
  using token = composite_token<Capacity>;

  cdra_composite_adapter(cdra_environment& environment,
                         metrics& result) noexcept
      : environment_{environment}, metrics_{result} {
    metrics_.metadata_bytes = cdra::metadata_size;
    metrics_.bookkeeping_bytes += sizeof(cdra);
    metrics_.directory_capacity = Capacity;
    metrics_.directory_entry_bytes = sizeof(x::cdra_region_id);
    metrics_.directory_provisioned_bytes = Capacity * sizeof(x::cdra_region_id);
  }

  bool acquire(token& out, m::size_t pages) noexcept {
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += pages * leaf_bytes;
    metrics_.allocator_requested_bytes += pages * leaf_bytes;
    auto acquired = environment_.allocator.try_acquire_composite(
        pages, out.directory, Capacity);
    if (!acquired) {
      auto needed = environment_.allocator.try_composite_segment_count(pages);
      fprintf(stderr,
              "composite acquisition failed: pages=%zu directory=%zu "
              "error=%u needed=%zu\n",
              static_cast<size_t>(pages), static_cast<size_t>(Capacity),
              static_cast<unsigned>(acquired.error()),
              static_cast<size_t>(needed ? *needed : 0));
      return false;
    }
    out.composite = *acquired;
    auto first = environment_.allocator.composite_segment(out.composite, 0);
    if (!first) abort();
    out.data = first->data;
    out.capacity = acquired->size;
    out.requested = pages * leaf_bytes;
    out.first = acquired->segment_count;
    metrics_.returned_bytes += acquired->size;
    add_live(metrics_, acquired->size);
    add_committed(metrics_, acquired->size, live_committed_);
    metrics_.segments_returned += acquired->segment_count;
    if (acquired->segment_count > metrics_.directory_used_entries) {
      metrics_.directory_used_entries = acquired->segment_count;
      metrics_.directory_used_bytes =
          acquired->segment_count * sizeof(x::cdra_region_id);
    }
    return true;
  }

  void release(token& value) noexcept {
    auto bytes = value.composite.size;
    if (!environment_.allocator.release_composite(value.composite)) abort();
    metrics_.live_bytes -= bytes;
    live_committed_ -= bytes;
    value = {};
  }

  x::cdra_region segment(const token& value, m::size_t index) noexcept {
    ++metrics_.segment_visits;
    auto result =
        environment_.allocator.composite_segment(value.composite, index);
    if (!result) abort();
    return *result;
  }

  m::size_t segment_count(const token& value) const noexcept {
    return value.composite.segment_count;
  }

  void observe_largest_free() noexcept {
    auto snapshot = environment_.allocator.snapshot();
    metrics_.largest_free_bytes =
        snapshot.has_free_region
            ? cdra::capacity_for_order(snapshot.largest_free_order)
            : 0;
  }

  void finalize() noexcept {
    auto snapshot = environment_.allocator.snapshot();
    metrics_.visited_units = snapshot.composite_visited_nodes;
    metrics_.splits = snapshot.split_operations;
    metrics_.coalesces = snapshot.coalesce_operations;
    if (metrics_.largest_free_bytes == 0) observe_largest_free();
    auto root = environment_.allocator.try_claim_exact({cdra::height, 0});
    metrics_.full_recovery = root ? 1 : 0;
    if (root && !environment_.allocator.release(*root)) abort();
  }
};

static void count_single_scan(void* context, m::size_t) noexcept {
  auto* count = static_cast<m::size_t*>(context);
  ++*count;
}

static void count_multi_scan(void* context, m::size_t) noexcept {
  auto* count = static_cast<m::size_t*>(context);
  ++*count;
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

template <bool ExactControl>
class page_adapter {
  page_environment& environment_;
  metrics& metrics_;
  m::size_t cursor_{};
  m::size_t next_alignment_pages_{};
  page_allocator::page_run protected_corridors_[32]{};
  m::size_t protected_count_{};
  m::size_t live_committed_{};
  m::size_t scans_{};
  page_hook_scope hooks_{scans_};

  static m::size_t words_touched(m::size_t start, m::size_t count) noexcept {
    return (start % 64 + count + 63) / 64;
  }

  bool overlaps_protected(m::size_t start, m::size_t count) const noexcept {
    auto end = start + count;
    for (m::size_t index = 0; index < protected_count_; ++index) {
      auto protected_start =
          static_cast<m::size_t>(protected_corridors_[index].start);
      auto protected_end =
          protected_start +
          static_cast<m::size_t>(protected_corridors_[index].count);
      if (start < protected_end && protected_start < end) return true;
    }
    return false;
  }

  m::size_t protected_pages_for(m::size_t start) const noexcept {
    for (m::size_t index = 0; index < protected_count_; ++index)
      if (static_cast<m::size_t>(protected_corridors_[index].start) == start)
        return static_cast<m::size_t>(protected_corridors_[index].count);
    return 0;
  }

  m::size_t remove_protected(m::size_t start) noexcept {
    for (m::size_t index = 0; index < protected_count_; ++index) {
      if (static_cast<m::size_t>(protected_corridors_[index].start) != start)
        continue;
      auto count = static_cast<m::size_t>(protected_corridors_[index].count);
      protected_corridors_[index] = protected_corridors_[--protected_count_];
      return count;
    }
    return 0;
  }

  bool exact_acquire(region_token& token, m::size_t pages) noexcept {
    auto alignment_pages =
        next_alignment_pages_ > pages ? next_alignment_pages_ : pages;
    auto alignment = m::size_t{1} << order_for_pages(alignment_pages);
    auto blocks = page_count / alignment;
    auto first_block = (cursor_ / alignment) % blocks;
    for (m::size_t attempt = 0; attempt < blocks; ++attempt) {
      auto block = (first_block + attempt) % blocks;
      auto start = block * alignment;
      auto protected_span = next_alignment_pages_ != 0 ? alignment : pages;
      if (overlaps_protected(start, protected_span)) continue;
      scans_ += words_touched(start, pages);
      if (!environment_.allocator.try_allocate_exact(
              static_cast<page_allocator::page_t>(start),
              static_cast<page_allocator::page_t>(pages)))
        continue;
      cursor_ = start + alignment;
      token.first = start;
      return true;
    }
    return false;
  }

 public:
  using token = region_token;

  page_adapter(page_environment& environment, metrics& result) noexcept
      : environment_{environment}, metrics_{result} {
    metrics_.metadata_bytes = page_allocator::metadata_size;
    metrics_.bookkeeping_bytes += sizeof(page_allocator);
    if constexpr (ExactControl)
      metrics_.bookkeeping_bytes +=
          sizeof(cursor_) + sizeof(next_alignment_pages_) +
          sizeof(protected_corridors_) + sizeof(protected_count_);
  }

  bool acquire(region_token& token, m::size_t pages) noexcept {
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += pages * leaf_bytes;
    metrics_.allocator_requested_bytes += pages * leaf_bytes;
    bool success = false;
    auto declared_pages = next_alignment_pages_;
    if constexpr (ExactControl) {
      if (declared_pages != 0 && protected_count_ == 32) return false;
      success = exact_acquire(token, pages);
    } else {
      auto page = environment_.allocator.allocate(
          static_cast<page_allocator::page_t>(pages));
      success = page != page_allocator::nil_page;
      token.first = static_cast<m::size_t>(page);
    }
    next_alignment_pages_ = 0;
    if (!success) {
      token = {};
      return false;
    }
    token.data = environment_.arena.data() + token.first * leaf_bytes;
    token.capacity = pages * leaf_bytes;
    token.requested = token.capacity;
    token.second = pages;
    metrics_.returned_bytes += token.capacity;
    ++metrics_.segments_returned;
    add_live(metrics_, token.capacity);
    if constexpr (ExactControl) {
      auto committed_pages = pages;
      if (declared_pages != 0) {
        committed_pages = m::size_t{1} << order_for_pages(declared_pages);
        protected_corridors_[protected_count_++] = {
            static_cast<page_allocator::page_t>(token.first),
            static_cast<page_allocator::page_t>(committed_pages)};
      }
      add_committed(metrics_, committed_pages * leaf_bytes, live_committed_);
    }
    return true;
  }

  void set_next_growth_ceiling(m::size_t pages) noexcept {
    if constexpr (ExactControl) next_alignment_pages_ = pages;
  }

  void release(region_token& token) noexcept {
    if constexpr (ExactControl) {
      auto committed_pages = remove_protected(token.first);
      if (committed_pages == 0) committed_pages = token.second;
      live_committed_ -= committed_pages * leaf_bytes;
    }
    environment_.allocator.deallocate(
        static_cast<page_allocator::page_t>(token.first),
        static_cast<page_allocator::page_t>(token.second));
    metrics_.live_bytes -= token.capacity;
    token = {};
  }

  bool grow(region_token& token, m::size_t pages) noexcept {
    auto old_pointer = token.data;
    auto old_requested = token.requested;
    auto additional = pages - token.second;
    if constexpr (ExactControl) {
      scans_ += words_touched(token.first + token.second, additional);
      ++metrics_.expansion_attempts;
      ++metrics_.allocation_calls;
      if (environment_.allocator.try_expand_right(
              static_cast<page_allocator::page_t>(token.first),
              static_cast<page_allocator::page_t>(token.second),
              static_cast<page_allocator::page_t>(additional))) {
        ++metrics_.expansion_successes;
        auto extra_bytes = additional * leaf_bytes;
        token.second = pages;
        token.capacity += extra_bytes;
        token.requested += extra_bytes;
        metrics_.requested_bytes += extra_bytes;
        metrics_.allocator_requested_bytes += extra_bytes;
        metrics_.returned_bytes += extra_bytes;
        add_live(metrics_, extra_bytes);
        if (protected_pages_for(token.first) == 0)
          add_committed(metrics_, extra_bytes, live_committed_);
        return token.data == old_pointer;
      }
    }

    region_token replacement{};
    if (!acquire(replacement, pages)) return false;
    replacement.data[0] = token.data[0];
    metrics_.copied_bytes += old_requested;
    if (replacement.data != old_pointer) ++metrics_.saved_pointer_failures;
    release(token);
    token = replacement;
    return true;
  }

  void prepare_growth_auxiliary() noexcept {
    if constexpr (ExactControl) cursor_ = page_count / 2;
  }

  m::size_t segment_count(const token&) const noexcept { return 1; }

  region_view segment(const token& value, m::size_t index) noexcept {
    if (index != 0) abort();
    ++metrics_.segment_visits;
    return {value.data, value.capacity};
  }

  void observe_largest_free() noexcept {
    metrics_.largest_free_bytes =
        environment_.allocator.largest_free_run_for_test() * leaf_bytes;
  }

  void finalize() noexcept {
    metrics_.visited_units = scans_;
    if (metrics_.largest_free_bytes == 0) observe_largest_free();
    auto recovered = environment_.allocator.try_allocate_exact(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
    metrics_.full_recovery = recovered ? 1 : 0;
    if (recovered)
      environment_.allocator.deallocate(
          page_allocator::page_t{0},
          static_cast<page_allocator::page_t>(page_count));
  }
};

struct scatter_token : region_token {
  page_allocator::page_run runs[32]{};
  m::size_t run_count{};
};

class page_scatter_adapter {
  page_environment& environment_;
  metrics& metrics_;
  m::size_t scans_{};
  page_hook_scope hooks_{scans_};

 public:
  using token = scatter_token;

  page_scatter_adapter(page_environment& environment, metrics& result) noexcept
      : environment_{environment}, metrics_{result} {
    metrics_.metadata_bytes = page_allocator::metadata_size;
    metrics_.bookkeeping_bytes += sizeof(page_allocator);
    metrics_.directory_capacity = 32;
    metrics_.directory_entry_bytes = sizeof(page_allocator::page_run);
    metrics_.directory_provisioned_bytes =
        32 * sizeof(page_allocator::page_run);
  }

  bool acquire(token& out, m::size_t pages) noexcept {
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += pages * leaf_bytes;
    metrics_.allocator_requested_bytes += pages * leaf_bytes;
    m::size_t allocated = pages;
    auto run_count = environment_.allocator.allocate(allocated, out.runs, 32);
    if (allocated != pages) {
      for (m::size_t run = 0; run < run_count; ++run)
        environment_.allocator.deallocate(out.runs[run].start,
                                          out.runs[run].count);
      out = {};
      return false;
    }
    out.run_count = run_count;
    out.data = environment_.arena.data() +
               static_cast<m::size_t>(out.runs[0].start) * leaf_bytes;
    out.capacity = pages * leaf_bytes;
    out.requested = out.capacity;
    metrics_.returned_bytes += out.capacity;
    metrics_.segments_returned += run_count;
    if (run_count > metrics_.directory_used_entries) {
      metrics_.directory_used_entries = run_count;
      metrics_.directory_used_bytes =
          run_count * sizeof(page_allocator::page_run);
    }
    add_live(metrics_, out.capacity);
    return true;
  }

  void release(token& value) noexcept {
    for (m::size_t run = 0; run < value.run_count; ++run)
      environment_.allocator.deallocate(value.runs[run].start,
                                        value.runs[run].count);
    metrics_.live_bytes -= value.capacity;
    value = {};
  }

  bool grow(token& value, m::size_t pages) noexcept {
    auto* old_pointer = value.data;
    auto old_requested = value.requested;
    token replacement{};
    if (!acquire(replacement, pages)) return false;
    replacement.data[0] = value.data[0];
    metrics_.copied_bytes += old_requested;
    if (replacement.data != old_pointer) ++metrics_.saved_pointer_failures;
    release(value);
    value = replacement;
    return true;
  }

  void set_next_growth_ceiling(m::size_t) noexcept {}

  void prepare_growth_auxiliary() noexcept {}

  m::size_t segment_count(const token& value) const noexcept {
    return value.run_count;
  }

  region_view segment(const token& value, m::size_t index) noexcept {
    if (index >= value.run_count) abort();
    ++metrics_.segment_visits;
    auto run = value.runs[index];
    return {environment_.arena.data() +
                static_cast<m::size_t>(run.start) * leaf_bytes,
            static_cast<m::size_t>(run.count) * leaf_bytes};
  }

  void observe_largest_free() noexcept {
    metrics_.largest_free_bytes =
        environment_.allocator.largest_free_run_for_test() * leaf_bytes;
  }

  void finalize() noexcept {
    metrics_.visited_units = scans_;
    if (metrics_.largest_free_bytes == 0) observe_largest_free();
    auto recovered = environment_.allocator.try_allocate_exact(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
    metrics_.full_recovery = recovered ? 1 : 0;
    if (recovered)
      environment_.allocator.deallocate(
          page_allocator::page_t{0},
          static_cast<page_allocator::page_t>(page_count));
  }
};

class chain_adapter {
  chain_environment& environment_;
  metrics& metrics_;
  m::size_t scans_{};
  page_hook_scope hooks_{scans_};

 public:
  using token = region_token;

  chain_adapter(chain_environment& environment, metrics& result) noexcept
      : environment_{environment}, metrics_{result} {
    metrics_.metadata_bytes =
        page_allocator::metadata_size + chain_allocator::metadata_size;
    metrics_.bookkeeping_bytes +=
        sizeof(page_allocator) + sizeof(chain_allocator);
  }

  bool acquire(region_token& token, m::size_t pages) noexcept {
    auto requested = pages * leaf_bytes;
    ++metrics_.allocation_calls;
    metrics_.requested_bytes += requested;
    metrics_.allocator_requested_bytes += requested;
    auto acquired = environment_.allocator.try_allocate(
        static_cast<chain_allocator::size_type>(requested));
    if (!acquired) return false;
    token = {acquired.memory.data,
             static_cast<m::size_t>(acquired.memory.count), requested, 0, 0};
    metrics_.returned_bytes += token.capacity;
    ++metrics_.segments_returned;
    add_live(metrics_, token.capacity);
    return true;
  }

  void release(region_token& token) noexcept {
    environment_.allocator.deallocate(
        token.data, static_cast<chain_allocator::size_type>(token.capacity));
    metrics_.live_bytes -= token.capacity;
    token = {};
  }

  bool grow(region_token& token, m::size_t pages) noexcept {
    auto old_pointer = token.data;
    auto old_requested = token.requested;
    region_token replacement{};
    if (!acquire(replacement, pages)) return false;
    replacement.data[0] = token.data[0];
    metrics_.copied_bytes += old_requested;
    if (replacement.data != old_pointer) ++metrics_.saved_pointer_failures;
    release(token);
    token = replacement;
    return true;
  }

  void set_next_growth_ceiling(m::size_t) noexcept {}

  void prepare_growth_auxiliary() noexcept {}

  m::size_t segment_count(const token&) const noexcept { return 1; }

  region_view segment(const token& value, m::size_t index) noexcept {
    if (index != 0) abort();
    ++metrics_.segment_visits;
    return {value.data, value.capacity};
  }

  void observe_largest_free() noexcept {
    auto snapshot = environment_.allocator.debug_memory_stats_snapshot();
    metrics_.largest_free_bytes = snapshot.largest_free_hole_bytes;
    auto page_run = environment_.pages.largest_free_run_for_test() * leaf_bytes;
    if (page_run > metrics_.largest_free_bytes)
      metrics_.largest_free_bytes = page_run;
  }

  void finalize() noexcept {
    metrics_.visited_units = scans_;
    if (metrics_.largest_free_bytes == 0) observe_largest_free();
    auto recovered = environment_.pages.try_allocate_exact(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
    metrics_.full_recovery = recovered ? 1 : 0;
    if (recovered)
      environment_.pages.deallocate(
          page_allocator::page_t{0},
          static_cast<page_allocator::page_t>(page_count));
  }
};

template <class Adapter>
static bool late_large_probe(Adapter& adapter, metrics& result,
                             m::size_t pages = 1024) noexcept {
  typename Adapter::token late{};
  bool success = adapter.acquire(late, pages);
  result.late_large_success = success ? 1 : 0;
  if (success) adapter.release(late);
  return success;
}

template <class Adapter>
static bool raw_order_workload(Adapter& adapter, metrics& result,
                               m::size_t iterations) noexcept {
  result.bookkeeping_bytes += sizeof(typename Adapter::token);
  auto start = now_ns();
  for (m::size_t iteration = 0; iteration < iterations; ++iteration) {
    // Order 17 is the largest coarse request representable by every baseline;
    // the full-root order remains covered by correctness/recovery probes.
    auto order = static_cast<unsigned>(iteration % 18);
    auto pages = m::size_t{1} << order;
    if ((iteration & 1) != 0 && order != 17) ++pages;
    typename Adapter::token token{};
    if (!adapter.acquire(token, pages)) return false;
    token.data[0] = static_cast<m::byte>(iteration);
    result.checksum += static_cast<uint64_t>(token.capacity ^ pages);
    adapter.release(token);
  }
  if (!late_large_probe(adapter, result)) return false;
  result.elapsed_ns = now_ns() - start;
  result.operations = iterations * 2 + 2;
  adapter.observe_largest_free();
  adapter.finalize();
  return result.live_bytes == 0 && result.full_recovery != 0;
}

template <class Adapter>
static bool chain_trace_workload(Adapter& adapter, metrics& result,
                                 m::size_t iterations) noexcept {
  typename Adapter::token tokens[64]{};
  unsigned char active[64]{};
  result.bookkeeping_bytes += sizeof(tokens) + sizeof(active);
  m::size_t cycles = iterations / 32;
  if (cycles == 0) cycles = 1;
  m::size_t measured = 0;
  static constexpr m::size_t sizes[] = {1, 2, 3, 5, 8, 13, 17, 33};

  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    for (m::size_t index = 0; index < 32; ++index) {
      auto pages = sizes[(index + cycle) % 8];
      if (!adapter.acquire(tokens[index], pages)) return false;
      active[index] = 1;
      tokens[index].data[0] = static_cast<m::byte>(index + 1);
    }
    for (m::size_t index = 1; index < 32; index += 3) {
      adapter.release(tokens[index]);
      active[index] = 0;
    }
    measured += now_ns() - start;
    adapter.observe_largest_free();
    start = now_ns();
    m::size_t replacement = 32;
    for (m::size_t index = 1; index < 32; index += 3) {
      if (!adapter.acquire(tokens[replacement], sizes[index % 8])) return false;
      tokens[replacement].data[0] = static_cast<m::byte>(replacement + 1);
      active[replacement++] = 1;
    }
    for (m::size_t index = 0; index < 64; ++index) {
      if (!active[index]) continue;
      result.checksum += static_cast<uint64_t>(tokens[index].data[0]);
      adapter.release(tokens[index]);
      active[index] = 0;
    }
  }
  if (!late_large_probe(adapter, result)) return false;
  measured += now_ns() - start;
  result.elapsed_ns = measured;
  result.operations = cycles * 86 + 2;
  adapter.finalize();
  return result.live_bytes == 0 && result.full_recovery != 0;
}

template <class Adapter>
static bool mixed_fragmentation_workload(Adapter& adapter, metrics& result,
                                         m::size_t iterations) noexcept {
  typename Adapter::token anchors[8]{};
  typename Adapter::token scratch[32]{};
  result.bookkeeping_bytes += sizeof(anchors) + sizeof(scratch);
  auto start = now_ns();
  for (m::size_t index = 0; index < 8; ++index) {
    adapter.set_next_growth_ceiling(32 + index * 8);
    if (!adapter.acquire(anchors[index], 8 + index * 2)) return false;
    anchors[index].data[0] = static_cast<m::byte>(0xa0 + index);
  }
  m::size_t rounds = iterations / 32;
  if (rounds == 0) rounds = 1;
  for (m::size_t round = 0; round < rounds; ++round) {
    for (m::size_t index = 0; index < 32; ++index) {
      auto pages = m::size_t{1} + ((index * 5 + round) % 11);
      if (!adapter.acquire(scratch[index], pages)) return false;
      scratch[index].data[0] = static_cast<m::byte>(index);
    }
    for (m::size_t offset = 0; offset < 32; ++offset) {
      auto index = (offset * 13) % 32;
      result.checksum += static_cast<uint64_t>(scratch[index].data[0]);
      adapter.release(scratch[index]);
    }
  }
  for (m::size_t index = 0; index < 4; ++index) {
    auto old = anchors[index].data;
    if (!adapter.grow(anchors[index], 32 + index * 8)) return false;
    if (anchors[index].data == old &&
        anchors[index].data[0] != static_cast<m::byte>(0xa0 + index))
      ++result.saved_pointer_failures;
  }
  auto measured = now_ns() - start;
  adapter.observe_largest_free();
  start = now_ns();
  if (!late_large_probe(adapter, result, 4096)) return false;
  for (m::size_t index = 0; index < 8; ++index) {
    result.checksum += static_cast<uint64_t>(anchors[index].data[0]);
    adapter.release(anchors[index]);
  }
  result.elapsed_ns = measured + now_ns() - start;
  result.operations = rounds * 64 + 22;
  adapter.finalize();
  return result.live_bytes == 0 && result.full_recovery != 0;
}

template <class Adapter>
static bool growth_corridor_workload(Adapter& adapter, metrics& result,
                                     m::size_t iterations) noexcept {
  typename Adapter::token owner{};
  typename Adapter::token auxiliary{};
  result.bookkeeping_bytes += sizeof(owner) + sizeof(auxiliary);
  m::size_t cycles = iterations / 16;
  if (cycles == 0) cycles = 1;
  m::size_t measured = 0;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    adapter.set_next_growth_ceiling(1024);
    if (!adapter.acquire(owner, 1)) return false;
    owner.data[0] = m::byte{0x6d};
    for (unsigned order = 1; order <= 10; ++order) {
      adapter.prepare_growth_auxiliary();
      if (!adapter.acquire(auxiliary, 1)) return false;
      auto* before = owner.data;
      if (!adapter.grow(owner, m::size_t{1} << order)) return false;
      if (owner.data == before && owner.data[0] != m::byte{0x6d})
        ++result.saved_pointer_failures;
      result.checksum += static_cast<uint64_t>(owner.capacity);
      adapter.release(auxiliary);
    }
    if (cycle + 1 == cycles) {
      measured += now_ns() - start;
      adapter.observe_largest_free();
      start = now_ns();
    }
    adapter.release(owner);
  }
  result.elapsed_ns = measured + now_ns() - start;
  result.operations = cycles * 32;
  result.late_large_success = 1;
  adapter.finalize();
  return result.live_bytes == 0 && result.full_recovery != 0;
}

template <class Adapter>
static bool region_segmented_append_workload(Adapter& adapter, metrics& result,
                                             m::size_t iterations,
                                             bool planned) noexcept;

template <class Adapter>
static bool segmented_append_workload(Adapter& adapter, metrics& result,
                                      m::size_t iterations) noexcept {
  return region_segmented_append_workload(adapter, result, iterations, false);
}

template <class Adapter>
static bool planned_segmented_append_workload(Adapter& adapter, metrics& result,
                                              m::size_t iterations) noexcept {
  return region_segmented_append_workload(adapter, result, iterations, true);
}

template <class Adapter>
static bool awkward_capacity_workload(Adapter& adapter, metrics& result,
                                      m::size_t iterations) noexcept {
  typename Adapter::token tokens[32]{};
  result.bookkeeping_bytes += sizeof(tokens);
  m::size_t cycles = iterations / 32;
  if (cycles == 0) cycles = 1;
  m::size_t measured = 0;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    for (m::size_t index = 0; index < 32; ++index) {
      auto order = static_cast<unsigned>(index % 9);
      auto pages = (m::size_t{1} << order) + 1;
      if (!adapter.acquire(tokens[index], pages)) return false;
      tokens[index].data[0] = static_cast<m::byte>(index);
    }
    measured += now_ns() - start;
    adapter.observe_largest_free();
    start = now_ns();
    for (m::size_t index = 32; index > 0; --index) {
      result.checksum += static_cast<uint64_t>(tokens[index - 1].capacity);
      adapter.release(tokens[index - 1]);
    }
  }
  if (!late_large_probe(adapter, result)) return false;
  result.elapsed_ns = measured + now_ns() - start;
  result.operations = cycles * 64 + 2;
  adapter.finalize();
  return result.live_bytes == 0 && result.full_recovery != 0;
}

template <class Adapter>
static bool region_segmented_append_workload(Adapter& adapter, metrics& result,
                                             m::size_t iterations,
                                             bool planned) noexcept {
  typename Adapter::token segments[64]{};
  m::size_t used[64]{};
  result.bookkeeping_bytes += sizeof(segments) + sizeof(used);
  auto target = iterations * 256;
  if (target < 32768) target = 32768;
  m::size_t segment_count = 0;
  m::size_t page_capacity = 1;
  m::size_t value = 0;
  int* saved = nullptr;

  auto start = now_ns();
  while (value < target) {
    auto requested_pages = page_capacity;
    if (planned) {
      auto remaining_bytes = (target - value) * sizeof(int);
      auto remaining_pages = (remaining_bytes + leaf_bytes - 1) / leaf_bytes;
      if (remaining_pages < requested_pages) requested_pages = remaining_pages;
    }
    if (segment_count == 64 || requested_pages == 0 ||
        !adapter.acquire(segments[segment_count], requested_pages))
      return false;

    auto& token = segments[segment_count];
    auto before = value;
    for (m::size_t piece = 0;
         piece < adapter.segment_count(token) && value < target; ++piece) {
      auto region = adapter.segment(token, piece);
      auto* integers = reinterpret_cast<int*>(region.data);
      auto available = region.size / sizeof(int);
      auto remaining = target - value;
      auto take = available < remaining ? available : remaining;
      if (!saved) saved = integers;
      for (m::size_t index = 0; index < take; ++index)
        integers[index] = static_cast<int>(value++);
    }
    used[segment_count] = value - before;
    ++segment_count;
    if (page_capacity < 1024) page_capacity <<= 1;
  }

  if (!saved || *saved != 0) ++result.saved_pointer_failures;
  for (m::size_t token_index = 0; token_index < segment_count; ++token_index) {
    auto remaining = used[token_index];
    auto& token = segments[token_index];
    for (m::size_t piece = 0;
         piece < adapter.segment_count(token) && remaining != 0; ++piece) {
      auto region = adapter.segment(token, piece);
      auto* integers = reinterpret_cast<int*>(region.data);
      auto available = region.size / sizeof(int);
      auto take = available < remaining ? available : remaining;
      for (m::size_t index = 0; index < take; ++index)
        result.checksum += static_cast<uint64_t>(integers[index]);
      remaining -= take;
    }
    if (remaining != 0) return false;
  }
  if (*saved != 0) ++result.saved_pointer_failures;
  for (m::size_t segment = segment_count; segment > 0; --segment)
    adapter.release(segments[segment - 1]);
  result.elapsed_ns = now_ns() - start;
  result.operations = target * 2;
  // Preserve the frozen application-level tail metric while retaining the
  // aggregate allocator-request total separately. The streaming builder
  // deliberately asks for an unused final geometric segment.
  result.requested_bytes = target * sizeof(int);
  result.late_large_success = 1;
  adapter.observe_largest_free();
  adapter.finalize();
  return result.live_bytes == 0 && result.full_recovery != 0 &&
         result.saved_pointer_failures == 0;
}

template <m::size_t Capacity>
static bool composite_segment_walk_workload(
    cdra_composite_adapter<Capacity>& adapter, metrics& result,
    m::size_t iterations) noexcept {
  typename cdra_composite_adapter<Capacity>::token tokens[16]{};
  result.bookkeeping_bytes += sizeof(tokens);
  static constexpr m::size_t sizes[] = {3, 5, 13, 17, 33, 7, 9, 21};
  auto cycles = iterations / 16;
  if (cycles == 0) cycles = 1;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    for (m::size_t index = 0; index < 16; ++index) {
      if (!adapter.acquire(tokens[index], sizes[(index + cycle) % 8]))
        return false;
      for (m::size_t piece = 0; piece < tokens[index].composite.segment_count;
           ++piece) {
        auto region = adapter.segment(tokens[index], piece);
        auto marker = static_cast<m::byte>((index + piece + cycle) & 0xffu);
        region.data[0] = marker;
        region.data[region.size - 1] =
            static_cast<m::byte>((index + piece + cycle + 1) & 0xffu);
      }
    }
    adapter.observe_largest_free();
    for (m::size_t index = 16; index > 0; --index) {
      auto& token = tokens[index - 1];
      for (m::size_t piece = 0; piece < token.composite.segment_count;
           ++piece) {
        auto region = adapter.segment(token, piece);
        result.checksum += static_cast<uint64_t>(region.data[0]);
        result.checksum += static_cast<uint64_t>(region.data[region.size - 1]);
      }
      adapter.release(token);
    }
  }
  if (!late_large_probe(adapter, result)) return false;
  result.elapsed_ns = now_ns() - start;
  result.operations = cycles * 32 + result.segment_visits + 2;
  adapter.finalize();
  return result.live_bytes == 0 && result.full_recovery != 0;
}

template <m::size_t Capacity>
static bool dispatch_composite_workload(
    const char* workload, cdra_composite_adapter<Capacity>& adapter,
    metrics& result, m::size_t iterations) noexcept {
  if (strings_equal(workload, "raw_order"))
    return raw_order_workload(adapter, result, iterations);
  if (strings_equal(workload, "chain_trace"))
    return chain_trace_workload(adapter, result, iterations);
  if (strings_equal(workload, "awkward_capacity"))
    return awkward_capacity_workload(adapter, result, iterations);
  if (strings_equal(workload, "segmented_append"))
    return segmented_append_workload(adapter, result, iterations);
  if (strings_equal(workload, "planned_segmented_append"))
    return planned_segmented_append_workload(adapter, result, iterations);
  if (strings_equal(workload, "segment_walk"))
    return composite_segment_walk_workload(adapter, result, iterations);
  return false;
}

template <class Adapter>
static bool dispatch_workload(const char* workload, Adapter& adapter,
                              metrics& result, m::size_t iterations) noexcept {
  if (strings_equal(workload, "raw_order"))
    return raw_order_workload(adapter, result, iterations);
  if (strings_equal(workload, "chain_trace"))
    return chain_trace_workload(adapter, result, iterations);
  if (strings_equal(workload, "mixed_fragmentation"))
    return mixed_fragmentation_workload(adapter, result, iterations);
  if (strings_equal(workload, "growth_corridor"))
    return growth_corridor_workload(adapter, result, iterations);
  if (strings_equal(workload, "segmented_append"))
    return segmented_append_workload(adapter, result, iterations);
  if (strings_equal(workload, "planned_segmented_append"))
    return planned_segmented_append_workload(adapter, result, iterations);
  if (strings_equal(workload, "awkward_capacity"))
    return awkward_capacity_workload(adapter, result, iterations);
  return false;
}

static bool chain_int_workload(chain_environment& environment, metrics& result,
                               m::size_t iterations) noexcept {
  using container = m::chain<int, chain_allocator>;
  result.metadata_bytes =
      page_allocator::metadata_size + chain_allocator::metadata_size;
  result.bookkeeping_bytes =
      sizeof(page_allocator) + sizeof(chain_allocator) + sizeof(container);
  auto target = iterations * 256;
  if (target < 32768) target = 32768;

  m::size_t before_actual =
      environment.allocator.debug_current_live_actual_bytes();
  auto start = now_ns();
  {
    container values{environment.allocator};
    int* saved = nullptr;
    for (m::size_t index = 0; index < target; ++index) {
      auto inserted = values.push_back(static_cast<int>(index));
      if (!saved) saved = &*inserted;
    }
    if (!saved || *saved != 0) ++result.saved_pointer_failures;
    for (auto& value : values) {
      result.checksum += static_cast<uint64_t>(value);
    }
    if (*saved != 0) ++result.saved_pointer_failures;
    auto storage = values.debug_storage_stats_snapshot();
    result.allocation_calls = storage.committed_block_count;
    result.bookkeeping_bytes += storage.live_rope_node_bytes +
                                storage.free_interval_record_slot_bytes +
                                storage.known_metadata_slot_bytes;
    auto actual = environment.allocator.debug_current_live_actual_bytes();
    actual = actual > before_actual ? actual - before_actual : actual;
    result.requested_bytes = target * sizeof(int);
    result.allocator_requested_bytes = result.requested_bytes;
    result.returned_bytes = actual;
    result.live_bytes = actual;
    result.peak_owned_bytes = actual;
  }
  result.elapsed_ns = now_ns() - start;
  result.operations = target * 2;
  result.live_bytes = 0;
  result.largest_free_bytes = arena_bytes;
  result.late_large_success = 1;
  auto recovered = environment.pages.try_allocate_exact(
      page_allocator::page_t{0},
      static_cast<page_allocator::page_t>(page_count));
  result.full_recovery = recovered ? 1 : 0;
  if (recovered)
    environment.pages.deallocate(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
  return result.saved_pointer_failures == 0 && result.full_recovery != 0;
}

static void print_header() noexcept {
  puts(
      "schema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\t"
      "allocator_requested_bytes\treturned_bytes\tcommitted_bytes\t"
      "live_bytes\tpeak_owned_bytes\tpeak_committed_bytes\tcopied_bytes\t"
      "copy_move_constructors\tsaved_pointer_failures\tmetadata_bytes\t"
      "bookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\t"
      "directory_entry_bytes\tdirectory_used_bytes\t"
      "directory_provisioned_bytes\tsegments_returned\tsegment_visits\t"
      "largest_free_bytes\tlate_large_success\tvisited_units\tsplits\t"
      "coalesces\texpansion_attempts\texpansion_successes\t"
      "allocation_calls\tfull_recovery\tchecksum");
}

static void print_result(const char* workload, const char* variant,
                         const metrics& result) noexcept {
  auto committed = result.committed_bytes == 0 ? result.returned_bytes
                                               : result.committed_bytes;
  auto peak_committed = result.peak_committed_bytes == 0
                            ? result.peak_owned_bytes
                            : result.peak_committed_bytes;
  printf("cdra-composite-v1\t%s\t%s", workload, variant);
  printf("\t%zu", static_cast<size_t>(result.operations));
  printf("\t%zu", static_cast<size_t>(result.elapsed_ns));
  printf("\t%zu", static_cast<size_t>(result.requested_bytes));
  printf("\t%zu", static_cast<size_t>(result.allocator_requested_bytes));
  printf("\t%zu", static_cast<size_t>(result.returned_bytes));
  printf("\t%zu", static_cast<size_t>(committed));
  printf("\t%zu", static_cast<size_t>(result.live_bytes));
  printf("\t%zu", static_cast<size_t>(result.peak_owned_bytes));
  printf("\t%zu", static_cast<size_t>(peak_committed));
  printf("\t%zu", static_cast<size_t>(result.copied_bytes));
  printf("\t%zu", static_cast<size_t>(result.copy_move_constructors));
  printf("\t%zu", static_cast<size_t>(result.saved_pointer_failures));
  printf("\t%zu", static_cast<size_t>(result.metadata_bytes));
  printf("\t%zu", static_cast<size_t>(result.bookkeeping_bytes));
  printf("\t%zu", static_cast<size_t>(result.directory_used_entries));
  printf("\t%zu", static_cast<size_t>(result.directory_capacity));
  printf("\t%zu", static_cast<size_t>(result.directory_entry_bytes));
  printf("\t%zu", static_cast<size_t>(result.directory_used_bytes));
  printf("\t%zu", static_cast<size_t>(result.directory_provisioned_bytes));
  printf("\t%zu", static_cast<size_t>(result.segments_returned));
  printf("\t%zu", static_cast<size_t>(result.segment_visits));
  printf("\t%zu", static_cast<size_t>(result.largest_free_bytes));
  printf("\t%zu", static_cast<size_t>(result.late_large_success));
  printf("\t%zu", static_cast<size_t>(result.visited_units));
  printf("\t%zu", static_cast<size_t>(result.splits));
  printf("\t%zu", static_cast<size_t>(result.coalesces));
  printf("\t%zu", static_cast<size_t>(result.expansion_attempts));
  printf("\t%zu", static_cast<size_t>(result.expansion_successes));
  printf("\t%zu", static_cast<size_t>(result.allocation_calls));
  printf("\t%zu", static_cast<size_t>(result.full_recovery));
  printf("\t%llu\n", static_cast<unsigned long long>(result.checksum));
}

static void usage(const char* program) noexcept {
  fprintf(stderr,
          "usage: %s VARIANT WORKLOAD [ITERATIONS]\n"
          "variants: page_direct page_control page_scatter chain_allocator "
          "cdra_pack cdra_declared composite4 composite32 chain_int\n"
          "workloads: raw_order chain_trace segmented_append "
          "planned_segmented_append awkward_capacity segment_walk\n",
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

  metrics result{};
  bool success = false;
  if (strings_equal(variant, "page_direct")) {
    page_environment environment{};
    page_adapter<false> adapter{environment, result};
    success = dispatch_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "page_control")) {
    page_environment environment{};
    page_adapter<true> adapter{environment, result};
    success = dispatch_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "page_scatter") &&
             !strings_equal(workload, "growth_corridor")) {
    page_environment environment{};
    page_scatter_adapter adapter{environment, result};
    success = dispatch_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "chain_allocator")) {
    chain_environment environment{};
    chain_adapter adapter{environment, result};
    success = dispatch_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "cdra_pack")) {
    cdra_environment environment{};
    cdra_adapter adapter{environment, result,
                         x::cdra_placement::pack_for_coalescing};
    success = dispatch_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "cdra_growth")) {
    cdra_environment environment{};
    cdra_adapter adapter{environment, result,
                         x::cdra_placement::preserve_right_growth};
    success = dispatch_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "cdra_declared")) {
    cdra_environment environment{};
    cdra_adapter adapter{environment, result,
                         x::cdra_placement::reserve_declared_right_growth};
    success = dispatch_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "cdra_declared_scoped")) {
    cdra_environment environment{};
    cdra_adapter adapter{environment, result,
                         x::cdra_placement::reserve_declared_right_growth,
                         true};
    success = dispatch_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "composite4")) {
    cdra_environment environment{};
    cdra_composite_adapter<4> adapter{environment, result};
    success =
        dispatch_composite_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "composite32")) {
    cdra_environment environment{};
    cdra_composite_adapter<32> adapter{environment, result};
    success =
        dispatch_composite_workload(workload, adapter, result, iterations);
  } else if (strings_equal(variant, "chain_int") &&
             (strings_equal(workload, "segmented_append") ||
              strings_equal(workload, "planned_segmented_append"))) {
    chain_environment environment{};
    success = chain_int_workload(environment, result, iterations);
  } else {
    usage(argv[0]);
    return EXIT_FAILURE;
  }

  if (!success) {
    fprintf(stderr, "benchmark workload failed: variant=%s workload=%s\n",
            variant, workload);
    return EXIT_FAILURE;
  }
  print_header();
  print_result(workload, variant, result);
  return EXIT_SUCCESS;
}
