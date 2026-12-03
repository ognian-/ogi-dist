#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ogi/chain.hpp>
#include <ogi/flat_map.hpp>
#include <ogi/hash_map.hpp>
#include <ogi/memory.hpp>

namespace m = ogi;

namespace {

using page_alloc_t = m::page_allocator<32, 14>;
using base_chain_alloc_t = m::chain_allocator<page_alloc_t>;

static m::size_t checked_add(m::size_t a, m::size_t b,
                             char const* label) noexcept {
  if (a > ~m::size_t{0} - b) {
    fprintf(stderr, "size overflow computing %s\n", label);
    abort();
  }
  return a + b;
}

static m::size_t checked_sub(m::size_t a, m::size_t b,
                             char const* label) noexcept {
  if (a < b) {
    fprintf(stderr, "size underflow computing %s\n", label);
    abort();
  }
  return a - b;
}

static m::size_t checked_mul(m::size_t a, m::size_t b,
                             char const* label) noexcept {
  if (b != 0 && a > ~m::size_t{0} / b) {
    fprintf(stderr, "size overflow computing %s\n", label);
    abort();
  }
  return a * b;
}

static void add_into(m::size_t& dst, m::size_t v,
                     char const* label) noexcept {
  dst = checked_add(dst, v, label);
}

template <class Inner>
struct counting_chain_allocator {
  using size_type = typename Inner::size_type;
  using segment = typename Inner::segment;
  using debug_memory_stats = typename Inner::debug_memory_stats;

  static constexpr m::size_t min_hole_size = Inner::min_hole_size;
  static constexpr m::size_t allocation_granularity =
      Inner::allocation_granularity;
  static constexpr m::size_t max_allocation_request_bytes =
      Inner::max_allocation_request_bytes;
  static constexpr m::size_t metadata_alignment = Inner::metadata_alignment;
  static constexpr m::size_t metadata_size = Inner::metadata_size;

  Inner inner;
  m::size_t allocate_calls{};
  m::size_t deallocate_calls{};
  m::size_t requested_bytes{};
  m::size_t actual_bytes{};
  m::size_t deallocated_bytes{};

  template <class PageAlloc>
  counting_chain_allocator(PageAlloc& alloc, char* metadata) noexcept
      : inner{alloc, metadata} {}

  segment allocate(size_type n) noexcept {
    ++allocate_calls;
    requested_bytes = checked_add(requested_bytes,
                                  static_cast<m::size_t>(n),
                                  "chain wrapper requested bytes");
    auto seg = inner.allocate(n);
    actual_bytes = checked_add(actual_bytes, static_cast<m::size_t>(seg.count),
                               "chain wrapper actual bytes");
    return seg;
  }

  void deallocate(m::byte* p, size_type n) noexcept {
    ++deallocate_calls;
    deallocated_bytes = checked_add(deallocated_bytes,
                                    static_cast<m::size_t>(n),
                                    "chain wrapper deallocated bytes");
    inner.deallocate(p, n);
  }

  debug_memory_stats debug_memory_stats_snapshot() const noexcept {
    return inner.debug_memory_stats_snapshot();
  }

  bool debug_validate_state() const noexcept {
    return inner.debug_validate_state();
  }
};

using counted_chain_alloc_t = counting_chain_allocator<base_chain_alloc_t>;
static_assert(m::ChainAllocator<counted_chain_alloc_t>);

struct counting_page_allocator {
  using page_t = typename page_alloc_t::page_t;
  static constexpr page_t nil_page = page_alloc_t::nil_page;
  static constexpr m::size_t bits = page_alloc_t::bits;
  static constexpr m::size_t page_shift = page_alloc_t::page_shift;
  static constexpr m::size_t page_size = page_alloc_t::page_size;

  page_alloc_t* inner{};
  m::size_t allocate_calls{};
  m::size_t deallocate_calls{};
  m::size_t requested_bytes{};
  m::size_t actual_bytes{};
  m::size_t deallocated_bytes{};

  explicit counting_page_allocator(page_alloc_t& alloc) noexcept
      : inner{&alloc} {}

  m::byte* base() const noexcept { return inner->base(); }

  page_t allocate(page_t count) noexcept {
    ++allocate_calls;
    auto bytes = checked_mul(static_cast<m::size_t>(count), page_size,
                             "page wrapper allocate bytes");
    requested_bytes = checked_add(requested_bytes, bytes,
                                  "page wrapper requested bytes");
    auto page = inner->allocate(count);
    if (page != nil_page)
      actual_bytes = checked_add(actual_bytes, bytes,
                                 "page wrapper actual bytes");
    return page;
  }

  void deallocate(page_t start, page_t count) noexcept {
    ++deallocate_calls;
    auto bytes = checked_mul(static_cast<m::size_t>(count), page_size,
                             "page wrapper deallocate bytes");
    deallocated_bytes = checked_add(deallocated_bytes, bytes,
                                    "page wrapper deallocated bytes");
    inner->deallocate(start, count);
  }

  void deallocate(void* ptr, m::size_t bytes) noexcept {
    auto offset = static_cast<m::size_t>(static_cast<m::byte*>(ptr) - base());
    auto page = static_cast<page_t>(offset >> page_shift);
    auto pages = static_cast<page_t>((bytes + page_size - 1) >> page_shift);
    deallocate(page, pages);
  }

  m::span<m::byte, bits> alloc_bytes(m::size_t bytes) noexcept {
    using index_t = typename m::span<m::byte, bits>::index_t;
    if (bytes == 0) return {nullptr, index_t{0}};
    if (bytes > ~m::size_t{0} - (page_size - 1))
      return {nullptr, index_t{0}};

    ++allocate_calls;
    requested_bytes = checked_add(requested_bytes, bytes,
                                  "page wrapper requested bytes");

    auto pages = static_cast<page_t>((bytes + page_size - 1) >> page_shift);
    auto page = inner->allocate(pages);
    if (page == nil_page) return {nullptr, index_t{0}};

    auto total = checked_mul(static_cast<m::size_t>(pages), page_size,
                             "page wrapper actual bytes");
    actual_bytes = checked_add(actual_bytes, total,
                               "page wrapper actual bytes");
    if constexpr (sizeof(index_t) < sizeof(m::size_t)) {
      if (total > static_cast<m::size_t>(~index_t{0})) {
        inner->deallocate(page, pages);
        deallocated_bytes = checked_add(deallocated_bytes, total,
                                        "page wrapper rollback bytes");
        return {nullptr, index_t{0}};
      }
    }
    return {base() + (static_cast<m::size_t>(page) << page_shift),
            static_cast<index_t>(total)};
  }

  template <class T>
  m::span<T, bits> alloc_typed(m::size_t n) noexcept {
    using index_t = typename m::span<T, bits>::index_t;
    if (n == 0) return {nullptr, index_t{0}};
    if constexpr (sizeof(T) > 1) {
      if (n > ~m::size_t{0} / sizeof(T)) return {nullptr, index_t{0}};
    }
    auto mem = alloc_bytes(checked_mul(n, sizeof(T), "typed page request"));
    if (!mem.data) return {nullptr, index_t{0}};
    auto count = static_cast<m::size_t>(mem.count) / sizeof(T);
    if constexpr (sizeof(index_t) < sizeof(m::size_t)) {
      if (count > static_cast<m::size_t>(~index_t{0}))
        return {nullptr, index_t{0}};
    }
    return {reinterpret_cast<T*>(mem.data), static_cast<index_t>(count)};
  }

  m::size_t current_live_actual_bytes() const noexcept {
    return checked_sub(actual_bytes, deallocated_bytes,
                       "page wrapper live bytes");
  }
};

static_assert(m::PageAllocator<counting_page_allocator>);

using int_chain_t = m::chain<int, counted_chain_alloc_t>;
using map_entry_t = m::pair<int, int>;
using flat_map_t = m::flat_map<int, int, counted_chain_alloc_t>;
using hash_map_t = m::hash_map<int, int, counting_page_allocator>;

struct bench_options {
  m::size_t chain_count = 32768;
  m::size_t map_count = 8192;
  m::size_t small_count = 8;
  m::size_t container_count = 1024;
  m::size_t seed = 0xC001D00Du;
};

struct metric_row {
  char const* group{};
  char const* workload{};
  char const* path{};
  m::size_t input{};
  m::size_t final{};
  m::size_t payload_live{};
  m::size_t live_req{};
  m::size_t live_actual{};
  m::size_t backing_live_pages{};
  m::size_t allocator_footprint_bytes{};
  m::size_t active_slab_pages{};
  m::size_t large_pages{};
  m::size_t promoted_slab_pages{};
  m::size_t total_req{};
  m::size_t total_actual{};
  m::size_t slack_est{};
  m::size_t largest_chain_block{};
  m::size_t blocks{};
  m::size_t reserved_blocks{};
  m::size_t pieces{};
  m::size_t live_rope_nodes{};
  m::size_t known_metadata_slots{};
  m::size_t node_wm_bytes{};
  m::size_t free_holes{};
  m::size_t free_hole_bytes{};
  m::size_t largest_free_hole{};
  m::size_t sub_min_waste{};
  m::size_t reclaimed_pages{};
  m::size_t treap_rebuilds{};
  m::size_t treap_tail_flushes{};
  m::size_t max_rebuild_pieces{};
  m::size_t allocator_calls{};
  m::size_t deallocator_calls{};
  m::size_t elapsed_ns{};
  m::size_t checksum{};
};

static m::size_t now_ns() noexcept {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<m::size_t>(ts.tv_sec) * m::size_t{1000000000} +
         static_cast<m::size_t>(ts.tv_nsec);
}

static double ns_to_seconds(m::size_t ns) noexcept {
  return static_cast<double>(ns) / 1000000000.0;
}

static bool starts_with(char const* s, char const* prefix) noexcept {
  while (*prefix) {
    if (*s != *prefix) return false;
    ++s;
    ++prefix;
  }
  return true;
}

static m::size_t parse_size(char const* s, m::size_t fallback) noexcept {
  if (!s || *s == 0) return fallback;
  m::size_t value = 0;
  bool saw_digit = false;
  while (*s >= '0' && *s <= '9') {
    saw_digit = true;
    auto digit = static_cast<m::size_t>(*s - '0');
    if (value > (~m::size_t{0} - digit) / 10) return fallback;
    value = value * 10 + digit;
    ++s;
  }
  if (*s != 0 || !saw_digit) return fallback;
  return value;
}

static void print_usage(char const* argv0) noexcept {
  printf("usage: %s [--chain-count=N] [--map-count=N] "
         "[--small-count=N] [--container-count=N] [--seed=N]\n",
         argv0);
  printf("Focused allocation-observability benchmark. Build target "
         "ogi_common_bench_alloc_observability explicitly and run manually.\n");
}

enum class parse_result { run, help, error };

static parse_result parse_args(int argc, char** argv,
                               bench_options& options) noexcept {
  for (int i = 1; i < argc; ++i) {
    char const* arg = argv[i];
    if (starts_with(arg, "--chain-count=")) {
      options.chain_count = parse_size(arg + 14, options.chain_count);
    } else if (starts_with(arg, "--map-count=")) {
      options.map_count = parse_size(arg + 12, options.map_count);
    } else if (starts_with(arg, "--small-count=")) {
      options.small_count = parse_size(arg + 14, options.small_count);
    } else if (starts_with(arg, "--container-count=")) {
      options.container_count = parse_size(arg + 18, options.container_count);
    } else if (starts_with(arg, "--seed=")) {
      options.seed = parse_size(arg + 7, options.seed);
    } else if (starts_with(arg, "--help")) {
      print_usage(argv[0]);
      return parse_result::help;
    } else {
      fprintf(stderr, "unknown argument: %s\n", arg);
      print_usage(argv[0]);
      return parse_result::error;
    }
  }

  if (options.chain_count == 0 || options.map_count == 0 ||
      options.small_count == 0 || options.container_count == 0) {
    fprintf(stderr, "all benchmark counts must be non-zero\n");
    return parse_result::error;
  }
  return parse_result::run;
}

template <class A>
class aligned_metadata {
  char* ptr_{};

 public:
  aligned_metadata() noexcept {
    void* p = nullptr;
    auto alignment = A::metadata_alignment;
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    if (posix_memalign(&p, alignment, A::metadata_size) != 0) {
      fprintf(stderr, "metadata allocation failed (size=%zu align=%zu)\n",
              A::metadata_size, alignment);
      abort();
    }
    ptr_ = static_cast<char*>(p);
  }

  aligned_metadata(aligned_metadata const&) = delete;
  aligned_metadata& operator=(aligned_metadata const&) = delete;

  ~aligned_metadata() noexcept { free(ptr_); }

  char* data() const noexcept { return ptr_; }
};

struct chain_env {
  m::mapped_region<page_alloc_t::bits> region;
  aligned_metadata<page_alloc_t> pa_meta;
  page_alloc_t pa;
  aligned_metadata<counted_chain_alloc_t> ca_meta;
  counted_chain_alloc_t ca;

  chain_env() noexcept
      : region{m::size_t{1} << page_alloc_t::bits},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

struct hash_env {
  m::mapped_region<page_alloc_t::bits> region;
  aligned_metadata<page_alloc_t> pa_meta;
  page_alloc_t pa;
  counting_page_allocator counted_pa;

  hash_env() noexcept
      : region{m::size_t{1} << page_alloc_t::bits},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        counted_pa{pa} {}
};

struct prng {
  m::uint64_t state;

  explicit prng(m::size_t seed) noexcept
      : state{static_cast<m::uint64_t>(seed ? seed : m::size_t{1})} {}

  m::size_t next() noexcept {
    m::uint64_t x = state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    state = x;
    return static_cast<m::size_t>(x);
  }

  m::size_t uniform(m::size_t bound) noexcept {
    return bound == 0 ? m::size_t{0} : next() % bound;
  }
};

static void* checked_malloc(m::size_t bytes) noexcept {
  auto* p = malloc(bytes == 0 ? 1 : bytes);
  if (!p) {
    fprintf(stderr, "malloc failed (size=%zu)\n", bytes);
    abort();
  }
  return p;
}

static int* make_int_buffer(m::size_t count, int base) noexcept {
  auto* values = static_cast<int*>(
      checked_malloc(checked_mul(sizeof(int), count, "int buffer")));
  for (m::size_t i = 0; i < count; ++i)
    values[i] = base + static_cast<int>(i);
  return values;
}

static map_entry_t* make_sorted_entries(m::size_t count) noexcept {
  auto* entries = static_cast<map_entry_t*>(
      checked_malloc(checked_mul(sizeof(map_entry_t), count, "map entries")));
  for (m::size_t i = 0; i < count; ++i) {
    int key = static_cast<int>(i);
    ::new (static_cast<void*>(entries + i)) map_entry_t{key, key * 3 + 1};
  }
  return entries;
}

static map_entry_t* make_descending_entries(m::size_t count) noexcept {
  auto* entries = static_cast<map_entry_t*>(
      checked_malloc(checked_mul(sizeof(map_entry_t), count, "map entries")));
  for (m::size_t i = 0; i < count; ++i) {
    int key = static_cast<int>(count - i - 1);
    ::new (static_cast<void*>(entries + i)) map_entry_t{key, key * 3 + 1};
  }
  return entries;
}

template <class Chain>
static m::size_t checksum_chain(Chain const& c) noexcept {
  m::size_t sum = 1469598103934665603ull;
  auto it = c.begin();
  auto last = c.end();
  for (; !(it == last); ++it) {
    auto v = *it;
    auto u = static_cast<m::size_t>(v >= 0 ? v : -v);
    sum ^= u;
    sum *= m::size_t{1099511628211ull};
  }
  return sum;
}

static m::size_t checksum_flat_map(flat_map_t const& fm) noexcept {
  m::size_t sum = 1469598103934665603ull;
  auto it = fm.begin();
  auto last = fm.end();
  for (; !(it == last); ++it) {
    sum ^= static_cast<m::size_t>(it->first >= 0 ? it->first : -it->first);
    sum *= m::size_t{1099511628211ull};
    sum ^= static_cast<m::size_t>(it->second >= 0 ? it->second : -it->second);
    sum *= m::size_t{1099511628211ull};
  }
  return sum;
}

static m::size_t checksum_hash_map(hash_map_t const& hm) noexcept {
  m::size_t sum = 1469598103934665603ull;
  auto it = hm.begin();
  auto last = hm.end();
  for (; !(it == last); ++it) {
    sum ^= static_cast<m::size_t>(it->first >= 0 ? it->first : -it->first);
    sum *= m::size_t{1099511628211ull};
    sum ^= static_cast<m::size_t>(it->second >= 0 ? it->second : -it->second);
    sum *= m::size_t{1099511628211ull};
  }
  return sum;
}

static void fill_chain_allocator_stats(metric_row& r,
                                       counted_chain_alloc_t const& ca) noexcept {
  if (!ca.debug_validate_state()) abort();
  auto stats = ca.debug_memory_stats_snapshot();
  r.live_req = stats.current_live_requested_bytes;
  r.live_actual = stats.current_live_actual_bytes;
  r.backing_live_pages = stats.backing_live_page_count;
  r.allocator_footprint_bytes = stats.backing_live_page_bytes;
  r.active_slab_pages = stats.active_slab_pages;
  r.large_pages = stats.large_page_count;
  r.promoted_slab_pages = stats.promoted_slab_pages;
  r.total_req = stats.total_requested_bytes;
  r.total_actual = stats.total_actual_bytes;
  r.slack_est = stats.current_live_slack_estimate;
  r.free_holes = stats.free_hole_count;
  r.free_hole_bytes = stats.free_hole_bytes;
  r.largest_free_hole = stats.largest_free_hole_bytes;
  r.sub_min_waste = stats.sub_min_hole_waste_estimate;
  r.reclaimed_pages = stats.reclaimed_page_count;
  r.allocator_calls = ca.allocate_calls;
  r.deallocator_calls = ca.deallocate_calls;
}

static void fill_chain_storage_stats(metric_row& r,
                                     int_chain_t const& c) noexcept {
  auto stats = c.debug_storage_stats_snapshot();
  if (!stats.committed_blocks_representable ||
      !stats.reserved_blocks_representable ||
      !stats.free_interval_metadata_valid) {
    fprintf(stderr, "chain storage stats observed impossible metadata\n");
    abort();
  }
  r.final = stats.size;
  r.payload_live = stats.payload_live_bytes;
  r.largest_chain_block = stats.largest_accepted_block_bytes;
  r.blocks = stats.committed_block_count;
  r.reserved_blocks = stats.reserved_block_count;
  r.pieces = stats.live_piece_count;
  r.live_rope_nodes = stats.live_rope_node_count;
  r.known_metadata_slots = stats.known_metadata_slot_count;
  r.node_wm_bytes = stats.node_wm_bytes;
}

static void fill_treap_stats(metric_row& r, int_chain_t const& c) noexcept {
  auto stats = c.debug_treap_stats_snapshot();
  r.treap_rebuilds = stats.rebuild_count;
  r.treap_tail_flushes = stats.tail_flush_count;
  r.max_rebuild_pieces = stats.max_rebuild_piece_count;
}

static metric_row make_chain_row(char const* workload, char const* path,
                                 m::size_t input, int_chain_t const& c,
                                 counted_chain_alloc_t const& ca,
                                 m::size_t elapsed_ns,
                                 m::size_t extra_checksum = 0) noexcept {
  metric_row r{};
  r.group = "chain";
  r.workload = workload;
  r.path = path;
  r.input = input;
  r.elapsed_ns = elapsed_ns;
  fill_chain_storage_stats(r, c);
  fill_treap_stats(r, c);
  fill_chain_allocator_stats(r, ca);
  r.checksum = checksum_chain(c) ^ extra_checksum;
  return r;
}

static metric_row make_allocator_row(char const* workload, char const* path,
                                     m::size_t input,
                                     counted_chain_alloc_t const& ca,
                                     m::size_t elapsed_ns,
                                     m::size_t checksum) noexcept {
  metric_row r{};
  r.group = "allocator";
  r.workload = workload;
  r.path = path;
  r.input = input;
  r.elapsed_ns = elapsed_ns;
  fill_chain_allocator_stats(r, ca);
  r.checksum = checksum;
  return r;
}

static metric_row make_flat_map_row(char const* workload, char const* path,
                                    m::size_t input, flat_map_t const& fm,
                                    counted_chain_alloc_t const& ca,
                                    m::size_t elapsed_ns) noexcept {
  metric_row r{};
  r.group = "flat_map";
  r.workload = workload;
  r.path = path;
  r.input = input;
  r.final = fm.size();
  r.payload_live = checked_mul(fm.size(), sizeof(typename flat_map_t::entry_t),
                               "flat_map payload bytes");
  r.elapsed_ns = elapsed_ns;
  fill_chain_allocator_stats(r, ca);
  r.checksum = checksum_flat_map(fm);
  return r;
}

static metric_row make_hash_map_row(char const* workload, char const* path,
                                    m::size_t input, hash_map_t const& hm,
                                    counting_page_allocator const& pa,
                                    m::size_t elapsed_ns) noexcept {
  metric_row r{};
  r.group = "hash_map";
  r.workload = workload;
  r.path = path;
  r.input = input;
  r.final = hm.size();
  r.payload_live = checked_mul(hm.size(), sizeof(typename hash_map_t::entry_t),
                               "hash_map payload bytes");
  r.live_actual = pa.current_live_actual_bytes();
  r.backing_live_pages = r.live_actual / counting_page_allocator::page_size;
  r.allocator_footprint_bytes = r.live_actual;
  r.total_req = pa.requested_bytes;
  r.total_actual = pa.actual_bytes;
  r.allocator_calls = pa.allocate_calls;
  r.deallocator_calls = pa.deallocate_calls;
  r.elapsed_ns = elapsed_ns;
  r.checksum = checksum_hash_map(hm);
  return r;
}

static void print_header() noexcept {
  printf("group workload path input final payload_live live_req live_actual "
         "actual_over_payload backing_live_pages allocator_footprint_bytes "
         "footprint_over_payload active_slab_pages large_pages "
         "promoted_slab_pages total_req total_actual slack_est "
         "largest_chain_block blocks reserved_blocks pieces live_rope_nodes "
         "known_metadata_slots node_wm_bytes free_holes free_hole_bytes "
         "largest_free_hole sub_min_waste reclaimed_pages treap_rebuilds "
         "treap_tail_flushes max_rebuild_pieces allocator_calls "
         "deallocator_calls elapsed checksum\n");
}

static void print_ratio_token(m::size_t numerator,
                              m::size_t denominator) noexcept {
  if (denominator == 0) {
    printf("n/a");
  } else {
    printf("%.6f", static_cast<double>(numerator) /
                         static_cast<double>(denominator));
  }
}

static void print_row(metric_row const& r) noexcept {
  printf("%s %s %s %zu %zu %zu %zu %zu ", r.group, r.workload, r.path,
         r.input, r.final, r.payload_live, r.live_req, r.live_actual);
  print_ratio_token(r.live_actual, r.payload_live);
  printf(" %zu %zu ", r.backing_live_pages, r.allocator_footprint_bytes);
  print_ratio_token(r.allocator_footprint_bytes, r.payload_live);
  printf(" %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu "
         "%zu %zu %zu %zu %zu %zu %zu %.9f %zu\n",
         r.active_slab_pages, r.large_pages, r.promoted_slab_pages,
         r.total_req, r.total_actual, r.slack_est, r.largest_chain_block,
         r.blocks, r.reserved_blocks, r.pieces, r.live_rope_nodes,
         r.known_metadata_slots, r.node_wm_bytes, r.free_holes,
         r.free_hole_bytes, r.largest_free_hole, r.sub_min_waste,
         r.reclaimed_pages, r.treap_rebuilds, r.treap_tail_flushes,
         r.max_rebuild_pieces, r.allocator_calls, r.deallocator_calls,
         ns_to_seconds(r.elapsed_ns), r.checksum);
}

static m::size_t capped_count(m::size_t requested, m::size_t cap) noexcept {
  return requested < cap ? requested : cap;
}

static void bench_chain_push_no_reserve(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.chain_count, 1);
  chain_env env;
  int_chain_t c{env.ca};

  auto start = now_ns();
  for (m::size_t i = 0; i < options.chain_count; ++i) c.push_back(src[i]);
  auto elapsed = now_ns() - start;

  print_row(make_chain_row("append", "push_no_reserve", options.chain_count,
                           c, env.ca, elapsed));
  free(src);
}

static void bench_chain_push_with_reserve(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.chain_count, 1);
  chain_env env;
  int_chain_t c{env.ca};

  auto start = now_ns();
  c.reserve(options.chain_count);
  for (m::size_t i = 0; i < options.chain_count; ++i) c.push_back(src[i]);
  auto elapsed = now_ns() - start;

  print_row(make_chain_row("append", "reserve_push", options.chain_count, c,
                           env.ca, elapsed));
  free(src);
}

static void bench_chain_append_range_reserve(
    bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.chain_count, 1);
  chain_env env;
  int_chain_t c{env.ca};

  auto start = now_ns();
  c.reserve(options.chain_count);
  c.append_range(src, options.chain_count);
  auto elapsed = now_ns() - start;

  print_row(make_chain_row("append", "reserve_append_range",
                           options.chain_count, c, env.ca, elapsed));
  free(src);
}

static void bench_chain_random_insert(bench_options const& options) noexcept {
  auto count = capped_count(options.chain_count, m::size_t{4096});
  chain_env env;
  int_chain_t c{env.ca};
  prng rng{options.seed ^ m::size_t{0xA11CEu}};

  auto start = now_ns();
  for (m::size_t i = 0; i < count; ++i) {
    auto pos = c.size() == 0 ? m::size_t{0} : rng.uniform(c.size() + 1);
    auto it = pos == c.size() ? c.end() : c.iter_at(pos);
    c.emplace(it, static_cast<int>(i));
  }
  auto elapsed = now_ns() - start;

  print_row(make_chain_row("random_insert", "iter_at_emplace", count, c,
                           env.ca, elapsed));
}

static void bench_chain_erase_trim_clear(bench_options const& options) noexcept {
  auto count = capped_count(options.chain_count, m::size_t{32768});
  auto* src = make_int_buffer(count, 1);
  chain_env env;
  int_chain_t c{env.ca};
  m::size_t erase_checksum = 0;

  auto start = now_ns();
  c.reserve(count);
  c.append_range(src, count);
  auto target = count / 3;
  auto it = c.begin();
  m::size_t index = 0;
  m::size_t removed = 0;
  while (!(it == c.end()) && removed < target) {
    if ((index % 3) == 0) {
      erase_checksum = erase_checksum * m::size_t{131} +
                       static_cast<m::size_t>(*it >= 0 ? *it : -*it);
      it = c.erase(it);
      ++removed;
    } else {
      ++it;
    }
    ++index;
  }
  auto elapsed = now_ns() - start;
  print_row(make_chain_row("erase_heavy", "pre_trim", count, c, env.ca,
                           elapsed, erase_checksum));

  start = now_ns();
  c.trim();
  elapsed = now_ns() - start;
  print_row(make_chain_row("erase_heavy", "post_trim", count, c, env.ca,
                           elapsed, erase_checksum));

  start = now_ns();
  c.clear();
  elapsed = now_ns() - start;
  print_row(make_chain_row("erase_heavy", "after_clear", count, c, env.ca,
                           elapsed, erase_checksum));
  free(src);
}

static void bench_allocator_sub_min_fragmentation() noexcept {
  chain_env env;
  auto request = static_cast<counted_chain_alloc_t::size_type>(
      page_alloc_t::page_size);
  auto start = now_ns();
  auto seg = env.ca.allocate(request);
  auto tiny = static_cast<counted_chain_alloc_t::size_type>(
      counted_chain_alloc_t::min_hole_size - 1);
  auto offset = static_cast<counted_chain_alloc_t::size_type>(
      counted_chain_alloc_t::min_hole_size * 2);
  env.ca.deallocate(seg.data + offset, tiny);
  auto elapsed = now_ns() - start;
  auto checksum = static_cast<m::size_t>(seg.count) ^
                  (static_cast<m::size_t>(offset) << 1) ^
                  (static_cast<m::size_t>(tiny) << 2);
  print_row(make_allocator_row("fragmentation", "sub_min_live",
                               static_cast<m::size_t>(seg.count), env.ca,
                               elapsed, checksum));

  start = now_ns();
  env.ca.deallocate(seg.data, offset);
  auto suffix = static_cast<counted_chain_alloc_t::size_type>(
      static_cast<m::size_t>(seg.count) - static_cast<m::size_t>(offset) -
      static_cast<m::size_t>(tiny));
  env.ca.deallocate(seg.data + offset + tiny, suffix);
  elapsed = now_ns() - start;
  checksum ^= env.ca.deallocate_calls;
  print_row(make_allocator_row("fragmentation", "after_reclaim",
                               static_cast<m::size_t>(seg.count), env.ca,
                               elapsed, checksum));
}

static void bench_chain_mutate_index_every(
    bench_options const& options) noexcept {
  auto count = capped_count(options.chain_count, m::size_t{8192});
  chain_env env;
  int_chain_t c{env.ca};
  m::size_t observed = 0;

  auto start = now_ns();
  for (m::size_t i = 0; i < count; ++i) {
    c.push_front(static_cast<int>(i));
    observed = observed * m::size_t{131} +
               static_cast<m::size_t>(c.at(c.size() / 2));
  }
  auto elapsed = now_ns() - start;

  print_row(make_chain_row("mutate_then_index", "at_every_mutation", count, c,
                           env.ca, elapsed, observed));
}

static void bench_chain_mutate_index_batched(
    bench_options const& options) noexcept {
  auto count = capped_count(options.chain_count, m::size_t{8192});
  chain_env env;
  int_chain_t c{env.ca};
  m::size_t observed = 0;

  auto start = now_ns();
  for (m::size_t i = 0; i < count; ++i) c.push_front(static_cast<int>(i));
  observed = static_cast<m::size_t>(c.at(c.size() / 2));
  auto elapsed = now_ns() - start;

  print_row(make_chain_row("mutate_then_index", "batched_one_at", count, c,
                           env.ca, elapsed, observed));
}

static void bench_chain_tail_flush(bench_options const& options) noexcept {
  auto count = capped_count(options.chain_count, m::size_t{8192});
  if (count < 2) count = 2;
  chain_env env;
  int_chain_t c{env.ca};
  c.reserve(count);
  c.push_back(1);
  (void)c.at(0);
  c.debug_reset_treap_stats();

  auto start = now_ns();
  for (m::size_t i = 1; i < count; ++i) c.push_back(static_cast<int>(i + 1));
  auto observed = static_cast<m::size_t>(c.at(c.size() - 1));
  auto elapsed = now_ns() - start;

  print_row(make_chain_row("mutate_then_index", "tail_append_at", count, c,
                           env.ca, elapsed, observed));
}

static void bench_many_small_chains(bench_options const& options) noexcept {
  chain_env env;
  auto bytes = checked_mul(sizeof(int_chain_t), options.container_count,
                           "small chain object array");
  auto* raw = static_cast<int_chain_t*>(checked_malloc(bytes));
  m::size_t checksum = 0;

  auto start = now_ns();
  for (m::size_t i = 0; i < options.container_count; ++i) {
    ::new (static_cast<void*>(raw + i)) int_chain_t{env.ca};
    for (m::size_t j = 0; j < options.small_count; ++j) {
      auto value = static_cast<int>(i * options.small_count + j);
      raw[i].push_back(value);
      checksum = checksum * m::size_t{131} +
                 static_cast<m::size_t>(value >= 0 ? value : -value);
    }
  }
  auto elapsed = now_ns() - start;

  metric_row r{};
  r.group = "chain";
  r.workload = "many_small";
  r.path = "shared_allocator";
  r.input = checked_mul(options.container_count, options.small_count,
                        "many small input");
  r.elapsed_ns = elapsed;
  r.checksum = checksum;

  for (m::size_t i = 0; i < options.container_count; ++i) {
    auto stats = raw[i].debug_storage_stats_snapshot();
    if (!stats.committed_blocks_representable ||
        !stats.reserved_blocks_representable ||
        !stats.free_interval_metadata_valid) {
      fprintf(stderr, "small-chain storage stats observed impossible metadata\n");
      abort();
    }
    add_into(r.final, stats.size, "many small final size");
    add_into(r.payload_live, stats.payload_live_bytes,
             "many small payload bytes");
    if (stats.largest_accepted_block_bytes > r.largest_chain_block)
      r.largest_chain_block = stats.largest_accepted_block_bytes;
    add_into(r.blocks, stats.committed_block_count, "many small blocks");
    add_into(r.reserved_blocks, stats.reserved_block_count,
             "many small reserved blocks");
    add_into(r.pieces, stats.live_piece_count, "many small pieces");
    add_into(r.live_rope_nodes, stats.live_rope_node_count,
             "many small rope nodes");
    add_into(r.known_metadata_slots, stats.known_metadata_slot_count,
             "many small metadata slots");
    add_into(r.node_wm_bytes, stats.node_wm_bytes,
             "many small node watermark bytes");
    auto treap = raw[i].debug_treap_stats_snapshot();
    add_into(r.treap_rebuilds, treap.rebuild_count,
             "many small treap rebuilds");
    add_into(r.treap_tail_flushes, treap.tail_flush_count,
             "many small treap tail flushes");
    if (treap.max_rebuild_piece_count > r.max_rebuild_pieces)
      r.max_rebuild_pieces = treap.max_rebuild_piece_count;
  }
  fill_chain_allocator_stats(r, env.ca);
  print_row(r);

  for (m::size_t i = 0; i < options.container_count; ++i) raw[i].~int_chain_t();
  free(raw);
}

static void bench_flat_map_repeated_sorted(
    bench_options const& options) noexcept {
  auto* entries = make_sorted_entries(options.map_count);
  chain_env env;
  flat_map_t fm{env.ca};

  auto start = now_ns();
  for (m::size_t i = 0; i < options.map_count; ++i)
    fm.insert(entries[i].first, entries[i].second);
  auto elapsed = now_ns() - start;

  print_row(make_flat_map_row("sorted", "insert_loop", options.map_count, fm,
                              env.ca, elapsed));
  free(entries);
}

static void bench_flat_map_from_sorted_unique(
    bench_options const& options) noexcept {
  auto* entries = make_sorted_entries(options.map_count);
  chain_env env;

  auto input = m::span<const map_entry_t>{entries, options.map_count};
  auto start = now_ns();
  auto fm = flat_map_t::from_sorted_unique(env.ca, input);
  auto elapsed = now_ns() - start;

  print_row(make_flat_map_row("sorted", "from_sorted_unique",
                              options.map_count, fm, env.ca, elapsed));
  free(entries);
}

static void bench_flat_map_repeated_descending(
    bench_options const& options) noexcept {
  auto* entries = make_descending_entries(options.map_count);
  chain_env env;
  flat_map_t fm{env.ca};

  auto start = now_ns();
  for (m::size_t i = 0; i < options.map_count; ++i)
    fm.insert(entries[i].first, entries[i].second);
  auto elapsed = now_ns() - start;

  print_row(make_flat_map_row("descending", "insert_loop", options.map_count,
                              fm, env.ca, elapsed));
  free(entries);
}

static void bench_flat_map_from_unsorted(bench_options const& options) noexcept {
  auto* entries = make_descending_entries(options.map_count);
  chain_env env;

  auto input = m::span<const map_entry_t>{entries, options.map_count};
  auto start = now_ns();
  auto fm = flat_map_t::from_unsorted(env.ca, input);
  auto elapsed = now_ns() - start;

  print_row(make_flat_map_row("descending", "from_unsorted",
                              options.map_count, fm, env.ca, elapsed));
  free(entries);
}

static void bench_hash_map_reserve_insert(
    bench_options const& options) noexcept {
  hash_env env;
  hash_map_t hm{env.counted_pa};

  auto start = now_ns();
  hm.reserve(options.map_count);
  for (m::size_t i = 0; i < options.map_count; ++i) {
    // Odd multiplier modulo 2^31 keeps keys unique for practical benchmark
    // counts while still avoiding an already-sorted insertion order.
    auto mixed = (i * m::size_t{1103515245} + options.seed) &
                 m::size_t{0x7fffffffu};
    int key = static_cast<int>(mixed);
    auto value_bits = (mixed * m::size_t{7} + m::size_t{3}) &
                      m::size_t{0x7fffffffu};
    int value = static_cast<int>(value_bits);
    hm.insert(key, value);
  }
  auto elapsed = now_ns() - start;

  print_row(make_hash_map_row("reserve_insert", "page_allocator",
                              options.map_count, hm, env.counted_pa,
                              elapsed));
}

static void run_all(bench_options const& options) noexcept {
  printf("# OGI_CONTAINER_OBSERVABILITY=%d\n", OGI_CONTAINER_OBSERVABILITY);
#if OGI_CHAIN_ALLOCATOR_DEBUG
  printf("# OGI_CHAIN_ALLOCATOR_DEBUG=1\n");
  printf("# requested-byte and slack columns use chain_allocator debug "
         "ownership accounting for chain-backed rows.\n");
#else
  printf("# OGI_CHAIN_ALLOCATOR_DEBUG=0\n");
  printf("# requested-byte and slack columns are zero for chain-backed rows.\n");
#endif
  printf("# chain_count=%zu map_count=%zu small_count=%zu "
         "container_count=%zu seed=%zu\n",
         options.chain_count, options.map_count, options.small_count,
         options.container_count, options.seed);
  printf("# random_insert is capped at 4096 operations; mutate/index and "
         "tail-flush rows are capped at 8192 operations; erase rows are "
         "capped at 32768 elements.\n");
  printf("# ratios are n/a when payload_live is zero. hash_map rows use a "
         "counting page-allocator wrapper; chain-specific columns are zero.\n");
  print_header();

  bench_chain_push_no_reserve(options);
  bench_chain_push_with_reserve(options);
  bench_chain_append_range_reserve(options);
  bench_chain_random_insert(options);
  bench_chain_erase_trim_clear(options);
  bench_allocator_sub_min_fragmentation();
  bench_chain_mutate_index_every(options);
  bench_chain_mutate_index_batched(options);
  bench_chain_tail_flush(options);
  bench_many_small_chains(options);

  bench_flat_map_repeated_sorted(options);
  bench_flat_map_from_sorted_unique(options);
  bench_flat_map_repeated_descending(options);
  bench_flat_map_from_unsorted(options);

  bench_hash_map_reserve_insert(options);
}

}  // namespace

int main(int argc, char** argv) {
  bench_options options;
  auto parsed = parse_args(argc, argv, options);
  if (parsed == parse_result::help) return EXIT_SUCCESS;
  if (parsed == parse_result::error) return EXIT_FAILURE;

  run_all(options);
  return EXIT_SUCCESS;
}
