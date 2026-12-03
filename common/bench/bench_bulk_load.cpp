#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ogi/chain.hpp>
#include <ogi/flat_map.hpp>
#include <ogi/memory.hpp>
#include <ogi/u8text.hpp>

namespace m = ogi;

namespace {

using page_alloc_t = m::page_allocator<32, 14>;
using base_chain_alloc_t = m::chain_allocator<page_alloc_t>;

template <class Inner>
struct counting_chain_allocator {
  using size_type = typename Inner::size_type;
  using segment = typename Inner::segment;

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
    requested_bytes += static_cast<m::size_t>(n);
    auto seg = inner.allocate(n);
    actual_bytes += static_cast<m::size_t>(seg.count);
    return seg;
  }

  void deallocate(m::byte* p, size_type n) noexcept {
    ++deallocate_calls;
    deallocated_bytes += static_cast<m::size_t>(n);
    inner.deallocate(p, n);
  }

  void reset_counts() noexcept {
    allocate_calls = 0;
    deallocate_calls = 0;
    requested_bytes = 0;
    actual_bytes = 0;
    deallocated_bytes = 0;
  }

  m::size_t debug_current_live_requested_bytes() const noexcept {
    return inner.debug_current_live_requested_bytes();
  }

  m::size_t debug_current_live_actual_bytes() const noexcept {
    return inner.debug_current_live_actual_bytes();
  }

  m::size_t debug_total_requested_bytes() const noexcept {
    return inner.debug_total_requested_bytes();
  }

  m::size_t debug_total_actual_bytes() const noexcept {
    return inner.debug_total_actual_bytes();
  }
};

using counted_alloc_t = counting_chain_allocator<base_chain_alloc_t>;
static_assert(m::ChainAllocator<counted_alloc_t>);

using int_chain_t = m::chain<int, counted_alloc_t>;
using byte_chain_t = m::chain<m::uint8_t, counted_alloc_t>;
using map_entry_t = m::pair<int, int>;
using flat_map_t = m::flat_map<int, int, counted_alloc_t>;
using text_t = m::u8text<page_alloc_t, counted_alloc_t>;
using text_storage_t = m::storage<text_t>;
using text_view_t = m::view<text_t, m::locate_ref<text_storage_t>>;

struct bench_options {
  m::size_t chain_count = 65536;
  m::size_t map_count = 8192;
  m::size_t text_bytes = 65536;
  m::size_t chunk_count = 8;
};

struct bench_result {
  char const* group{};
  char const* workload{};
  char const* path{};
  m::size_t input_count{};
  m::size_t final_size{};
  m::size_t final_capacity{};
  m::size_t pieces{};
  m::size_t blocks{};
  m::size_t allocate_calls{};
  m::size_t deallocate_calls{};
  m::size_t producer_allocate_calls{};
  m::size_t wrapper_requested_bytes{};
  m::size_t wrapper_actual_bytes{};
  m::size_t live_requested_bytes{};
  m::size_t live_actual_bytes{};
  m::size_t checksum{};
  m::size_t elapsed_ns{};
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
         "[--text-bytes=N] [--chunk-count=N]\n",
         argv0);
  printf("Focused bulk-load benchmark for chain::reserve, flat_map builders, "
         "and u8text byte append.\n");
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
    } else if (starts_with(arg, "--text-bytes=")) {
      options.text_bytes = parse_size(arg + 13, options.text_bytes);
    } else if (starts_with(arg, "--chunk-count=")) {
      options.chunk_count = parse_size(arg + 14, options.chunk_count);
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
      options.text_bytes == 0 || options.chunk_count == 0) {
    fprintf(stderr, "all counts must be non-zero\n");
    return parse_result::error;
  }
  if (options.chunk_count > options.chain_count)
    options.chunk_count = options.chain_count;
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

struct bench_env {
  m::mapped_region<page_alloc_t::bits> region;
  aligned_metadata<page_alloc_t> pa_meta;
  page_alloc_t pa;
  aligned_metadata<counted_alloc_t> ca_meta;
  counted_alloc_t ca;

  bench_env() noexcept
      : region{m::size_t{1} << page_alloc_t::bits},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

static m::size_t checked_mul(m::size_t a, m::size_t b,
                             char const* label) noexcept {
  if (b != 0 && a > ~m::size_t{0} / b) {
    fprintf(stderr, "size overflow computing %s\n", label);
    abort();
  }
  return a * b;
}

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

static map_entry_t* make_duplicate_unsorted_entries(m::size_t count) noexcept {
  auto* entries = static_cast<map_entry_t*>(
      checked_malloc(checked_mul(sizeof(map_entry_t), count, "map entries")));
  auto unique = count / 8;
  if (unique == 0) unique = 1;
  for (m::size_t i = 0; i < count; ++i) {
    auto mixed = (i * m::size_t{1103515245} + m::size_t{12345}) % unique;
    int key = static_cast<int>(mixed);
    ::new (static_cast<void*>(entries + i))
        map_entry_t{key, static_cast<int>(i)};
  }
  return entries;
}

static char* make_ascii_buffer(m::size_t count) noexcept {
  auto* bytes = static_cast<char*>(checked_malloc(count));
  for (m::size_t i = 0; i < count; ++i)
    bytes[i] = static_cast<char>('a' + (i % 26));
  return bytes;
}

template <class Chain>
static m::size_t checksum_chain(Chain& c) noexcept {
  m::size_t sum = 0;
  for (auto it = c.begin(); it != c.end(); ++it)
    sum = sum * m::size_t{131} + static_cast<m::size_t>(*it);
  return sum;
}

static m::size_t checksum_flat_map(flat_map_t& fm) noexcept {
  m::size_t sum = 0;
  for (auto it = fm.begin(); it != fm.end(); ++it) {
    sum = sum * m::size_t{131} + static_cast<m::size_t>(it->first);
    sum = sum * m::size_t{131} + static_cast<m::size_t>(it->second);
  }
  return sum;
}

static bench_result capture_chain_result(char const* workload,
                                         char const* path,
                                         m::size_t input_count,
                                         int_chain_t& c,
                                         counted_alloc_t& ca,
                                         m::size_t producer_allocs,
                                         m::size_t elapsed_ns) noexcept {
  return {"chain",
          workload,
          path,
          input_count,
          c.size(),
          c.capacity(),
          c.debug_count_pieces(),
          c.debug_block_count(),
          0,
          0,
          producer_allocs,
          ca.requested_bytes,
          ca.actual_bytes,
          ca.debug_current_live_requested_bytes(),
          ca.debug_current_live_actual_bytes(),
          checksum_chain(c),
          elapsed_ns};
}

static bench_result capture_text_result(char const* workload,
                                        char const* path,
                                        m::size_t input_count,
                                        byte_chain_t& data,
                                        counted_alloc_t& ca,
                                        m::size_t elapsed_ns) noexcept {
  return {"u8text",
          workload,
          path,
          input_count,
          data.size(),
          data.capacity(),
          data.debug_count_pieces(),
          data.debug_block_count(),
          0,
          0,
          ca.allocate_calls,
          ca.requested_bytes,
          ca.actual_bytes,
          ca.debug_current_live_requested_bytes(),
          ca.debug_current_live_actual_bytes(),
          checksum_chain(data),
          elapsed_ns};
}

static void finish_counts(bench_result& r, counted_alloc_t const& ca) noexcept {
  r.allocate_calls = ca.allocate_calls;
  r.deallocate_calls = ca.deallocate_calls;
}

static void print_result(bench_result const& r) noexcept {
  printf("%-8s %-28s %-14s input=%8zu final=%8zu cap=%8zu "
         "pieces=%6zu blocks=%5zu alloc=%5zu dealloc=%5zu "
         "prod_alloc=%5zu live_req=%12zu live_actual=%12zu "
         "wrap_req=%12zu wrap_actual=%12zu checksum=%14zu elapsed=%.6fs\n",
         r.group, r.workload, r.path, r.input_count, r.final_size,
         r.final_capacity, r.pieces, r.blocks, r.allocate_calls,
         r.deallocate_calls, r.producer_allocate_calls,
         r.live_requested_bytes, r.live_actual_bytes,
         r.wrapper_requested_bytes, r.wrapper_actual_bytes, r.checksum,
         ns_to_seconds(r.elapsed_ns));
}

static void bench_chain_push_no_reserve(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.chain_count, 1);
  bench_env env;
  bench_result result;
  {
    int_chain_t c{env.ca};
    auto start = now_ns();
    for (m::size_t i = 0; i < options.chain_count; ++i) c.push_back(src[i]);
    auto elapsed = now_ns() - start;
    result = capture_chain_result("push_back", "no_reserve",
                                  options.chain_count, c, env.ca,
                                  env.ca.allocate_calls, elapsed);
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(src);
}

static void bench_chain_push_with_reserve(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.chain_count, 1);
  bench_env env;
  bench_result result;
  {
    int_chain_t c{env.ca};
    auto start = now_ns();
    c.reserve(options.chain_count);
    auto reserve_allocs = env.ca.allocate_calls;
    for (m::size_t i = 0; i < options.chain_count; ++i) c.push_back(src[i]);
    auto elapsed = now_ns() - start;
    result = capture_chain_result("push_back", "reserve_total",
                                  options.chain_count, c, env.ca,
                                  env.ca.allocate_calls - reserve_allocs,
                                  elapsed);
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(src);
}

static void bench_chain_chunked_append_range(
    bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.chain_count, 1);
  bench_env env;
  bench_result result;
  {
    int_chain_t c{env.ca};
    auto start = now_ns();
    c.reserve(options.chain_count);
    auto reserve_allocs = env.ca.allocate_calls;
    m::size_t offset = 0;
    for (m::size_t chunk = 0; chunk < options.chunk_count; ++chunk) {
      auto remaining = options.chain_count - offset;
      auto chunks_left = options.chunk_count - chunk;
      auto n = remaining / chunks_left;
      c.append_range(src + offset, n);
      offset += n;
    }
    auto elapsed = now_ns() - start;
    result = capture_chain_result("append_range_chunks", "reserve_total",
                                  options.chain_count, c, env.ca,
                                  env.ca.allocate_calls - reserve_allocs,
                                  elapsed);
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(src);
}

static void bench_chain_insert_end_after_reserve(
    bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.chain_count, 1);
  bench_env env;
  bench_result result;
  {
    int_chain_t c{env.ca};
    auto start = now_ns();
    c.reserve(options.chain_count);
    auto reserve_allocs = env.ca.allocate_calls;
    c.insert_range(c.end(), src, options.chain_count);
    auto elapsed = now_ns() - start;
    result = capture_chain_result("insert_range_end", "reserve_total",
                                  options.chain_count, c, env.ca,
                                  env.ca.allocate_calls - reserve_allocs,
                                  elapsed);
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(src);
}

static void bench_flat_map_repeated_ascending(
    bench_options const& options) noexcept {
  auto* entries = make_sorted_entries(options.map_count);
  bench_env env;
  bench_result result;
  {
    flat_map_t fm{env.ca};
    auto start = now_ns();
    for (m::size_t i = 0; i < options.map_count; ++i)
      fm.insert(entries[i].first, entries[i].second);
    auto elapsed = now_ns() - start;
    result = {"flatmap",
              "sorted_ascending",
              "insert_loop",
              options.map_count,
              fm.size(),
              fm.capacity(),
              0,
              0,
              0,
              0,
              env.ca.allocate_calls,
              env.ca.requested_bytes,
              env.ca.actual_bytes,
              env.ca.debug_current_live_requested_bytes(),
              env.ca.debug_current_live_actual_bytes(),
              checksum_flat_map(fm),
              elapsed};
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(entries);
}

static void bench_flat_map_from_sorted_unique(
    bench_options const& options) noexcept {
  auto* entries = make_sorted_entries(options.map_count);
  bench_env env;
  bench_result result;
  {
    auto input = m::span<const map_entry_t>{entries, options.map_count};
    auto start = now_ns();
    auto fm = flat_map_t::from_sorted_unique(env.ca, input);
    auto elapsed = now_ns() - start;
    result = {"flatmap",
              "sorted_unique",
              "from_sorted_unique",
              options.map_count,
              fm.size(),
              fm.capacity(),
              0,
              0,
              0,
              0,
              env.ca.allocate_calls,
              env.ca.requested_bytes,
              env.ca.actual_bytes,
              env.ca.debug_current_live_requested_bytes(),
              env.ca.debug_current_live_actual_bytes(),
              checksum_flat_map(fm),
              elapsed};
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(entries);
}

static void bench_flat_map_repeated_descending(
    bench_options const& options) noexcept {
  auto* entries = make_descending_entries(options.map_count);
  bench_env env;
  bench_result result;
  {
    flat_map_t fm{env.ca};
    auto start = now_ns();
    for (m::size_t i = 0; i < options.map_count; ++i)
      fm.insert(entries[i].first, entries[i].second);
    auto elapsed = now_ns() - start;
    result = {"flatmap",
              "descending",
              "insert_loop",
              options.map_count,
              fm.size(),
              fm.capacity(),
              0,
              0,
              0,
              0,
              env.ca.allocate_calls,
              env.ca.requested_bytes,
              env.ca.actual_bytes,
              env.ca.debug_current_live_requested_bytes(),
              env.ca.debug_current_live_actual_bytes(),
              checksum_flat_map(fm),
              elapsed};
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(entries);
}

static void bench_flat_map_from_unsorted(bench_options const& options) noexcept {
  auto* entries = make_descending_entries(options.map_count);
  bench_env env;
  bench_result result;
  {
    auto input = m::span<const map_entry_t>{entries, options.map_count};
    auto start = now_ns();
    auto fm = flat_map_t::from_unsorted(env.ca, input);
    auto elapsed = now_ns() - start;
    result = {"flatmap",
              "descending",
              "from_unsorted",
              options.map_count,
              fm.size(),
              fm.capacity(),
              0,
              0,
              0,
              0,
              env.ca.allocate_calls,
              env.ca.requested_bytes,
              env.ca.actual_bytes,
              env.ca.debug_current_live_requested_bytes(),
              env.ca.debug_current_live_actual_bytes(),
              checksum_flat_map(fm),
              elapsed};
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(entries);
}

static void bench_flat_map_duplicate_unsorted(
    bench_options const& options) noexcept {
  auto* entries = make_duplicate_unsorted_entries(options.map_count);
  bench_env env;
  bench_result result;
  {
    auto input = m::span<const map_entry_t>{entries, options.map_count};
    auto start = now_ns();
    auto fm = flat_map_t::from_unsorted(env.ca, input);
    auto elapsed = now_ns() - start;
    result = {"flatmap",
              "duplicate_heavy",
              "from_unsorted",
              options.map_count,
              fm.size(),
              fm.capacity(),
              0,
              0,
              0,
              0,
              env.ca.allocate_calls,
              env.ca.requested_bytes,
              env.ca.actual_bytes,
              env.ca.debug_current_live_requested_bytes(),
              env.ca.debug_current_live_actual_bytes(),
              checksum_flat_map(fm),
              elapsed};
  }
  finish_counts(result, env.ca);
  print_result(result);
  free(entries);
}

static void bench_u8text_scalar_loop(bench_options const& options) noexcept {
  auto* bytes = make_ascii_buffer(options.text_bytes);
  bench_env env;
  text_storage_t st{env.pa};
  text_view_t text{m::locate_ref<text_storage_t>{st}};
  auto start = now_ns();
  for (m::size_t i = 0; i < options.text_bytes; ++i)
    text.push_back(static_cast<m::uint8_t>(bytes[i]));
  auto elapsed = now_ns() - start;

  auto result = capture_text_result("ascii_bytes", "push_loop",
                                    options.text_bytes, st.data_,
                                    st.chain_alloc_, elapsed);
  st.data_.release_storage();
  finish_counts(result, st.chain_alloc_);
  print_result(result);
  free(bytes);
}

static void bench_u8text_append_n(bench_options const& options) noexcept {
  auto* bytes = make_ascii_buffer(options.text_bytes);
  bench_env env;
  text_storage_t st{env.pa};
  text_view_t text{m::locate_ref<text_storage_t>{st}};
  auto start = now_ns();
  text.append(bytes, options.text_bytes);
  auto elapsed = now_ns() - start;

  auto result = capture_text_result("ascii_bytes", "append_ptr_n",
                                    options.text_bytes, st.data_,
                                    st.chain_alloc_, elapsed);
  st.data_.release_storage();
  finish_counts(result, st.chain_alloc_);
  print_result(result);
  free(bytes);
}

static void run_all(bench_options const& options) noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
  printf("allocator live_req/live_actual columns use chain_allocator debug "
         "ownership accounting.\n");
#else
  printf("allocator live_req is zero in non-debug allocator builds; "
         "live_actual is derived from page counters.\n");
#endif
  printf("chain_count=%zu map_count=%zu text_bytes=%zu chunk_count=%zu\n",
         options.chain_count, options.map_count, options.text_bytes,
         options.chunk_count);
  printf("live byte columns are captured at final size; alloc/dealloc counts "
         "are captured after container teardown.\n");
  printf("%-8s %-28s %-14s %14s %13s %12s %12s %11s %11s %13s "
         "%13s %13s %13s %13s %13s %16s %12s\n",
         "group", "workload", "path", "input/final", "capacity",
         "pieces", "blocks", "alloc", "dealloc", "prod_alloc",
         "live_req", "live_actual", "wrap_req", "wrap_actual",
         "checksum", "", "elapsed");

  bench_chain_push_no_reserve(options);
  bench_chain_push_with_reserve(options);
  bench_chain_chunked_append_range(options);
  bench_chain_insert_end_after_reserve(options);

  bench_flat_map_repeated_ascending(options);
  bench_flat_map_from_sorted_unique(options);
  bench_flat_map_repeated_descending(options);
  bench_flat_map_from_unsorted(options);
  bench_flat_map_duplicate_unsorted(options);

  bench_u8text_scalar_loop(options);
  bench_u8text_append_n(options);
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
