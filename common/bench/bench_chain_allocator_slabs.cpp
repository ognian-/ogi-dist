#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ogi/chain.hpp>
#include <ogi/memory.hpp>
#include <ogi/small_vector.hpp>

namespace m = ogi;

namespace {

using page_alloc_t = m::page_allocator<32, 14>;
using default_ca_t = m::chain_allocator<page_alloc_t>;
using no_slab_ca_t =
    m::chain_allocator<page_alloc_t, m::chain_allocator_no_slab_policy>;

struct bench_options {
  m::size_t raw_count = 4096;
  m::size_t vector_count = 2048;
  m::size_t vector_elems = 8;
  m::size_t chain_count = 1024;
  m::size_t chain_bytes = 32;
  m::size_t mixed_small_count = 2048;
  m::size_t mixed_large_count = 128;
  m::size_t mixed_large_bytes = page_alloc_t::page_size / 2;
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
  printf(
      "usage: %s [--raw-count=N] [--vector-count=N] [--vector-elems=N] "
      "[--chain-count=N] [--chain-bytes=N] [--mixed-small=N] "
      "[--mixed-large=N] [--mixed-large-bytes=N]\n",
      argv0);
  printf(
      "Focused chain_allocator slab/no-slab benchmark.  It is not registered "
      "with CTest; build target ogi_common_bench_chain_allocator_slabs "
      "explicitly and run the binary manually.\n");
}

enum class parse_result { run, help, error };

static parse_result parse_args(int argc, char** argv,
                               bench_options& options) noexcept {
  for (int i = 1; i < argc; ++i) {
    char const* arg = argv[i];
    if (starts_with(arg, "--raw-count=")) {
      options.raw_count = parse_size(arg + 12, options.raw_count);
    } else if (starts_with(arg, "--vector-count=")) {
      options.vector_count = parse_size(arg + 15, options.vector_count);
    } else if (starts_with(arg, "--vector-elems=")) {
      options.vector_elems = parse_size(arg + 15, options.vector_elems);
    } else if (starts_with(arg, "--chain-count=")) {
      options.chain_count = parse_size(arg + 14, options.chain_count);
    } else if (starts_with(arg, "--chain-bytes=")) {
      options.chain_bytes = parse_size(arg + 14, options.chain_bytes);
    } else if (starts_with(arg, "--mixed-small=")) {
      options.mixed_small_count =
          parse_size(arg + 14, options.mixed_small_count);
    } else if (starts_with(arg, "--mixed-large=")) {
      options.mixed_large_count =
          parse_size(arg + 14, options.mixed_large_count);
    } else if (starts_with(arg, "--mixed-large-bytes=")) {
      options.mixed_large_bytes =
          parse_size(arg + 20, options.mixed_large_bytes);
    } else if (starts_with(arg, "--help")) {
      print_usage(argv[0]);
      return parse_result::help;
    } else {
      fprintf(stderr, "unknown argument: %s\n", arg);
      print_usage(argv[0]);
      return parse_result::error;
    }
  }

  if (options.raw_count == 0 || options.vector_count == 0 ||
      options.vector_elems == 0 || options.chain_count == 0 ||
      options.chain_bytes == 0 || options.mixed_small_count == 0 ||
      options.mixed_large_count == 0 || options.mixed_large_bytes == 0) {
    fprintf(stderr, "all benchmark counts must be non-zero\n");
    return parse_result::error;
  }
  if (options.mixed_large_bytes <= default_ca_t::debug_slab_max_slot_bytes()) {
    fprintf(stderr,
            "--mixed-large-bytes must be above the default slab maximum "
            "(%zu)\n",
            default_ca_t::debug_slab_max_slot_bytes());
    return parse_result::error;
  }
  auto max_request = static_cast<m::size_t>(~(default_ca_t::size_type{0}));
  if (options.mixed_large_bytes > max_request) {
    fprintf(stderr, "--mixed-large-bytes exceeds allocator size_type\n");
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

template <class CA>
struct bench_env {
  m::mapped_region<page_alloc_t::bits> region;
  aligned_metadata<page_alloc_t> pa_meta;
  page_alloc_t pa;
  aligned_metadata<CA> ca_meta;
  CA ca;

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
  auto* p = malloc(bytes);
  if (!p) {
    fprintf(stderr, "malloc failed (size=%zu)\n", bytes);
    abort();
  }
  return p;
}

template <class CA>
static void print_metrics(char const* workload, char const* allocator_label,
                          CA const& ca, m::size_t payload_bytes,
                          m::size_t elapsed_ns) noexcept {
  printf(
      "%-22s %-9s payload_bytes=%12zu allocator_requested_bytes=%12zu "
      "actual_live_bytes=%12zu active_slab_pages=%6zu "
      "promoted_slab_pages=%6zu large_pages=%6zu free_holes=%6zu "
      "elapsed=%.6fs\n",
      workload, allocator_label, payload_bytes,
      ca.debug_current_live_requested_bytes(),
      ca.debug_current_live_actual_bytes(), ca.debug_active_slab_pages(),
      ca.debug_promoted_slab_pages(), ca.debug_large_page_count(),
      ca.debug_free_hole_count(), ns_to_seconds(elapsed_ns));
}

template <class CA>
static void bench_raw_tiny(char const* allocator_label,
                           bench_options const& options) noexcept {
  bench_env<CA> env;
  using segment = typename CA::segment;
  auto* segs = static_cast<segment*>(checked_malloc(
      checked_mul(sizeof(segment), options.raw_count, "raw segment array")));

  auto const start = now_ns();
  for (m::size_t i = 0; i < options.raw_count; ++i) {
    segs[i] = env.ca.allocate(1);
    segs[i].data[0] = static_cast<m::byte>(i);
  }
  auto const elapsed = now_ns() - start;

  print_metrics("raw_tiny", allocator_label, env.ca, options.raw_count,
                elapsed);

  for (m::size_t i = 0; i < options.raw_count; ++i)
    env.ca.deallocate(segs[i].data, segs[i].count);
  free(segs);
}

template <class CA>
static void bench_small_vectors(char const* allocator_label,
                                bench_options const& options) noexcept {
  bench_env<CA> env;
  using vec_t = m::small_vector<m::uint32_t, 0, CA>;
  auto* storage = static_cast<vec_t*>(checked_malloc(
      checked_mul(sizeof(vec_t), options.vector_count, "small_vector array")));

  auto const start = now_ns();
  for (m::size_t i = 0; i < options.vector_count; ++i) {
    ::new (static_cast<void*>(storage + i)) vec_t(env.ca);
    for (m::size_t j = 0; j < options.vector_elems; ++j)
      storage[i].push_back(static_cast<m::uint32_t>(i + j));
  }
  auto const elapsed = now_ns() - start;

  auto requested = checked_mul(
      checked_mul(options.vector_count, options.vector_elems,
                  "small_vector payload elements"),
      static_cast<m::size_t>(sizeof(m::uint32_t)),
      "small_vector payload bytes");
  print_metrics("small_vectors", allocator_label, env.ca, requested, elapsed);

  for (m::size_t i = 0; i < options.vector_count; ++i) storage[i].~vec_t();
  free(storage);
}

template <class CA>
static void bench_chains(char const* allocator_label,
                         bench_options const& options) noexcept {
  bench_env<CA> env;
  using chain_t = m::chain<m::uint8_t, CA>;
  auto* storage = static_cast<chain_t*>(checked_malloc(
      checked_mul(sizeof(chain_t), options.chain_count, "chain array")));

  auto const start = now_ns();
  for (m::size_t i = 0; i < options.chain_count; ++i) {
    ::new (static_cast<void*>(storage + i)) chain_t(env.ca);
    for (m::size_t j = 0; j < options.chain_bytes; ++j)
      storage[i].push_back(static_cast<m::uint8_t>(j));
  }
  auto const elapsed = now_ns() - start;

  auto requested = checked_mul(options.chain_count, options.chain_bytes,
                               "chain payload bytes");
  print_metrics("small_chains", allocator_label, env.ca, requested, elapsed);

  for (m::size_t i = 0; i < options.chain_count; ++i) storage[i].~chain_t();
  free(storage);
}

enum class small_state : m::uint8_t { live_whole, freed, suffix_freed };

template <class CA>
static void bench_mixed(char const* allocator_label,
                        bench_options const& options) noexcept {
  bench_env<CA> env;
  using segment = typename CA::segment;
  auto* small = static_cast<segment*>(checked_malloc(checked_mul(
      sizeof(segment), options.mixed_small_count, "mixed small array")));
  auto* large = static_cast<segment*>(checked_malloc(checked_mul(
      sizeof(segment), options.mixed_large_count, "mixed large array")));
  auto* states = static_cast<small_state*>(checked_malloc(checked_mul(
      sizeof(small_state), options.mixed_small_count, "mixed state array")));

  auto const start = now_ns();
  for (m::size_t i = 0; i < options.mixed_small_count; ++i) {
    small[i] = env.ca.allocate(1);
    small[i].data[0] = static_cast<m::byte>(i);
    states[i] = small_state::live_whole;
  }
  for (m::size_t i = 0; i < options.mixed_large_count; ++i) {
    large[i] = env.ca.allocate(
        static_cast<typename CA::size_type>(options.mixed_large_bytes));
    large[i].data[0] = static_cast<m::byte>(i);
  }

  for (m::size_t i = 0; i < options.mixed_small_count; i += 4) {
    env.ca.deallocate(small[i].data, small[i].count);
    states[i] = small_state::freed;
  }
  for (m::size_t i = 1; i < options.mixed_small_count; i += 4) {
    auto half = static_cast<typename CA::size_type>(small[i].count / 2);
    env.ca.deallocate(small[i].data + half, half);
    states[i] = small_state::suffix_freed;
  }
  for (m::size_t i = 0; i < options.mixed_large_count; i += 2) {
    env.ca.deallocate(large[i].data, large[i].count);
  }
  auto const elapsed = now_ns() - start;

  auto requested_large = checked_mul(options.mixed_large_count,
                                     options.mixed_large_bytes,
                                     "mixed large requested bytes");
  auto requested = options.mixed_small_count + requested_large;
  if (requested < requested_large) {
    fprintf(stderr, "size overflow computing mixed requested bytes\n");
    abort();
  }
  print_metrics("mixed_small_large", allocator_label, env.ca, requested,
                elapsed);

  for (m::size_t i = 0; i < options.mixed_small_count; ++i) {
    if (states[i] == small_state::live_whole) {
      env.ca.deallocate(small[i].data, small[i].count);
    } else if (states[i] == small_state::suffix_freed) {
      auto half = static_cast<typename CA::size_type>(small[i].count / 2);
      env.ca.deallocate(small[i].data, half);
    }
  }
  for (m::size_t i = 1; i < options.mixed_large_count; i += 2) {
    env.ca.deallocate(large[i].data, large[i].count);
  }

  free(states);
  free(large);
  free(small);
}

template <class CA>
static void print_allocator_info(char const* label) noexcept {
  printf(
      "allocator %-9s slabs=%d page_size=%zu metadata_size=%zu "
      "metadata_alignment=%zu classes=%zu min_slot=%zu max_slot=%zu\n",
      label, static_cast<int>(CA::debug_slab_enabled()),
      page_alloc_t::page_size, CA::metadata_size, CA::metadata_alignment,
      CA::debug_slab_class_count(), CA::debug_slab_min_slot_bytes(),
      CA::debug_slab_max_slot_bytes());
}

static void run_all(bench_options const& options) noexcept {
  print_allocator_info<default_ca_t>("default");
  print_allocator_info<no_slab_ca_t>("no_slab");
#if OGI_CHAIN_ALLOCATOR_DEBUG
  printf("allocator_requested_bytes uses debug live-interval accounting.\n");
#else
  printf("allocator_requested_bytes is zero because OGI_CHAIN_ALLOCATOR_DEBUG is off.\n");
#endif
  printf(
      "\n%-22s %-9s %16s %26s %20s %18s %20s %12s %10s %12s\n",
      "workload", "allocator", "payload_bytes", "allocator_requested_bytes",
      "actual_live_bytes", "active_slab_pages", "promoted_slab_pages",
      "large_pages", "free_holes", "elapsed");

  bench_raw_tiny<default_ca_t>("default", options);
  bench_raw_tiny<no_slab_ca_t>("no_slab", options);
  bench_small_vectors<default_ca_t>("default", options);
  bench_small_vectors<no_slab_ca_t>("no_slab", options);
  bench_chains<default_ca_t>("default", options);
  bench_chains<no_slab_ca_t>("no_slab", options);
  bench_mixed<default_ca_t>("default", options);
  bench_mixed<no_slab_ca_t>("no_slab", options);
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
