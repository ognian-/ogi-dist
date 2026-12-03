#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ogi/chain.hpp>
#include <ogi/memory.hpp>

namespace m = ogi;

namespace {

using page_alloc_t = m::page_allocator<32, 14>;
using chain_alloc_t = m::chain_allocator<page_alloc_t>;

struct bench_options {
  m::size_t count = 32768;
  m::size_t base_count = 2048;
  m::size_t non_trivial_count = 8192;
  m::size_t stride_count = 32768;
};

struct copy_value {
  int value{};
  static inline m::size_t copies = 0;

  copy_value() noexcept = default;
  explicit copy_value(int v) noexcept : value{v} {}
  copy_value(copy_value const& o) noexcept : value{o.value} { ++copies; }
  copy_value(copy_value&& o) noexcept : value{o.value} { ++copies; }

  static void reset() noexcept { copies = 0; }
};

struct stride_iter {
  int* p{};

  int& operator*() const noexcept { return *p; }

  stride_iter& operator++() noexcept {
    p += 2;
    return *this;
  }

  friend bool operator==(stride_iter a, stride_iter b) noexcept {
    return a.p == b.p;
  }

  friend m::ptrdiff_t operator-(stride_iter a, stride_iter b) noexcept {
    return (a.p - b.p) / 2;
  }
};

struct stride_range {
  int* first{};
  int* last{};

  stride_iter begin() noexcept { return {first}; }
  stride_iter end() noexcept { return {last}; }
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
      "usage: %s [--count=N] [--base-count=N] "
      "[--non-trivial-count=N] [--stride-count=N]\n",
      argv0);
  printf(
      "Focused chain::insert_range benchmark.  Build target "
      "ogi_common_bench_chain_insert_range explicitly and run manually.\n");
}

enum class parse_result { run, help, error };

static parse_result parse_args(int argc, char** argv,
                               bench_options& options) noexcept {
  for (int i = 1; i < argc; ++i) {
    char const* arg = argv[i];
    if (starts_with(arg, "--count=")) {
      options.count = parse_size(arg + 8, options.count);
    } else if (starts_with(arg, "--base-count=")) {
      options.base_count = parse_size(arg + 13, options.base_count);
    } else if (starts_with(arg, "--non-trivial-count=")) {
      options.non_trivial_count =
          parse_size(arg + 20, options.non_trivial_count);
    } else if (starts_with(arg, "--stride-count=")) {
      options.stride_count = parse_size(arg + 15, options.stride_count);
    } else if (starts_with(arg, "--help")) {
      print_usage(argv[0]);
      return parse_result::help;
    } else {
      fprintf(stderr, "unknown argument: %s\n", arg);
      print_usage(argv[0]);
      return parse_result::error;
    }
  }

  if (options.count == 0 || options.base_count < 8 ||
      options.non_trivial_count == 0 || options.stride_count == 0) {
    fprintf(stderr,
            "counts must be non-zero, and --base-count must be at least 8\n");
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

static copy_value* make_copy_values(m::size_t count, int base) noexcept {
  auto* values = static_cast<copy_value*>(checked_malloc(
      checked_mul(sizeof(copy_value), count, "copy_value buffer")));
  for (m::size_t i = 0; i < count; ++i)
    ::new (static_cast<void*>(values + i))
        copy_value(base + static_cast<int>(i));
  return values;
}

static void destroy_copy_values(copy_value* values, m::size_t count) noexcept {
  for (m::size_t i = 0; i < count; ++i) values[i].~copy_value();
  free(values);
}

static int* make_stride_storage(m::size_t count, int base) noexcept {
  auto slots = checked_mul(count, m::size_t{2}, "stride storage slots");
  auto* values = static_cast<int*>(
      checked_malloc(checked_mul(sizeof(int), slots, "stride storage")));
  for (m::size_t i = 0; i < count; ++i) {
    values[i * 2] = base + static_cast<int>(i);
    values[i * 2 + 1] = -1;
  }
  return values;
}

template <class Chain>
static m::size_t checksum_int_chain(Chain& c) noexcept {
  m::size_t sum = 0;
  for (auto it = c.begin(); it != c.end(); ++it)
    sum += static_cast<m::size_t>(*it >= 0 ? *it : -*it);
  return sum;
}

static m::size_t checksum_copy_chain(
    m::chain<copy_value, chain_alloc_t>& c) noexcept {
  m::size_t sum = 0;
  for (auto it = c.begin(); it != c.end(); ++it)
    sum += static_cast<m::size_t>(it->value >= 0 ? it->value : -it->value);
  return sum;
}

static void print_result(char const* workload, char const* path,
                         m::size_t inserted_count, m::size_t final_size,
                         m::size_t pieces, m::size_t blocks,
                         chain_alloc_t const& ca, bool byte_copy,
                         m::size_t copies, m::size_t checksum,
                         m::size_t elapsed_ns) noexcept {
  printf(
      "%-24s %-8s inserted=%8zu final=%8zu pieces=%6zu blocks=%6zu "
      "requested=%12zu actual=%12zu byte_copy=%3s copies=%8zu "
      "checksum=%12zu elapsed=%.6fs\n",
      workload, path, inserted_count, final_size, pieces, blocks,
      ca.debug_current_live_requested_bytes(),
      ca.debug_current_live_actual_bytes(), byte_copy ? "yes" : "no", copies,
      checksum, ns_to_seconds(elapsed_ns));
}

template <class Chain>
static void scalar_insert_pointer(Chain& c, typename Chain::const_iterator pos,
                                  int const* src,
                                  m::size_t count) {
  for (m::size_t i = 0; i < count; ++i) {
    pos = typename Chain::const_iterator{c.emplace(pos, src[i])};
    ++pos;
  }
}

static void scalar_insert_copy_values(
    m::chain<copy_value, chain_alloc_t>& c,
    m::chain<copy_value, chain_alloc_t>::const_iterator pos,
    copy_value const* src, m::size_t count) {
  for (m::size_t i = 0; i < count; ++i) {
    pos = m::chain<copy_value, chain_alloc_t>::const_iterator{
        c.emplace(pos, src[i])};
    ++pos;
  }
}

static void scalar_insert_stride(m::chain<int, chain_alloc_t>& c,
                                 m::chain<int, chain_alloc_t>::const_iterator pos,
                                 stride_range r) {
  auto it = r.begin();
  auto last = r.end();
  for (; !(it == last); ++it) {
    pos = m::chain<int, chain_alloc_t>::const_iterator{c.emplace(pos, *it)};
    ++pos;
  }
}

static void bench_append_int_bulk(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.count, 1);
  bench_env<chain_alloc_t> env;
  m::chain<int, chain_alloc_t> c{env.ca};

  auto start = now_ns();
  c.insert_range(c.end(), src, options.count);
  auto elapsed = now_ns() - start;

  print_result("append_int", "bulk", options.count, c.size(),
               c.debug_count_nodes(), c.debug_block_count(), env.ca, true, 0,
               checksum_int_chain(c), elapsed);
  free(src);
}

static void bench_append_int_scalar(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.count, 1);
  bench_env<chain_alloc_t> env;
  m::chain<int, chain_alloc_t> c{env.ca};

  auto start = now_ns();
  scalar_insert_pointer(c, c.end(), src, options.count);
  auto elapsed = now_ns() - start;

  print_result("append_int", "scalar", options.count, c.size(),
               c.debug_count_nodes(), c.debug_block_count(), env.ca, false, 0,
               checksum_int_chain(c), elapsed);
  free(src);
}

static void append_base(m::chain<int, chain_alloc_t>& c,
                        m::size_t base_count) noexcept {
  auto* base = make_int_buffer(base_count, -static_cast<int>(base_count));
  c.append_range(base, base_count);
  free(base);
}

static void bench_mid_int_bulk(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.count, 100000);
  bench_env<chain_alloc_t> env;
  m::chain<int, chain_alloc_t> c{env.ca};
  append_base(c, options.base_count);

  auto start = now_ns();
  c.insert_range(c.iter_at(options.base_count / 2), src, options.count);
  auto elapsed = now_ns() - start;

  print_result("mid_int", "bulk", options.count, c.size(),
               c.debug_count_nodes(), c.debug_block_count(), env.ca, true, 0,
               checksum_int_chain(c), elapsed);
  free(src);
}

static void bench_mid_int_scalar(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.count, 100000);
  bench_env<chain_alloc_t> env;
  m::chain<int, chain_alloc_t> c{env.ca};
  append_base(c, options.base_count);

  auto start = now_ns();
  scalar_insert_pointer(c, c.iter_at(options.base_count / 2), src,
                        options.count);
  auto elapsed = now_ns() - start;

  print_result("mid_int", "scalar", options.count, c.size(),
               c.debug_count_nodes(), c.debug_block_count(), env.ca, false, 0,
               checksum_int_chain(c), elapsed);
  free(src);
}

static void setup_boundary(m::chain<int, chain_alloc_t>& c) {
  c.push_front(-1);
  c.push_back(-2);
}

static void bench_boundary_int_bulk(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.count, 200000);
  bench_env<chain_alloc_t> env;
  m::chain<int, chain_alloc_t> c{env.ca};
  setup_boundary(c);

  auto start = now_ns();
  c.insert_range(c.iter_at(1), src, options.count);
  auto elapsed = now_ns() - start;

  print_result("boundary_int", "bulk", options.count, c.size(),
               c.debug_count_nodes(), c.debug_block_count(), env.ca, true, 0,
               checksum_int_chain(c), elapsed);
  free(src);
}

static void bench_boundary_int_scalar(bench_options const& options) noexcept {
  auto* src = make_int_buffer(options.count, 200000);
  bench_env<chain_alloc_t> env;
  m::chain<int, chain_alloc_t> c{env.ca};
  setup_boundary(c);

  auto start = now_ns();
  scalar_insert_pointer(c, c.iter_at(1), src, options.count);
  auto elapsed = now_ns() - start;

  print_result("boundary_int", "scalar", options.count, c.size(),
               c.debug_count_nodes(), c.debug_block_count(), env.ca, false, 0,
               checksum_int_chain(c), elapsed);
  free(src);
}

static void bench_non_trivial_bulk(bench_options const& options) noexcept {
  auto* src = make_copy_values(options.non_trivial_count, 300000);
  bench_env<chain_alloc_t> env;
  m::chain<copy_value, chain_alloc_t> c{env.ca};
  copy_value base_values[8];
  for (m::size_t i = 0; i < 8; ++i)
    base_values[i].value = static_cast<int>(i);
  c.append_range(base_values, 8);

  copy_value::reset();
  auto start = now_ns();
  c.insert_range(c.iter_at(4), src, options.non_trivial_count);
  auto elapsed = now_ns() - start;
  auto copies = copy_value::copies;

  print_result("non_trivial_copy", "bulk", options.non_trivial_count,
               c.size(), c.debug_count_nodes(), c.debug_block_count(), env.ca,
               false, copies, checksum_copy_chain(c), elapsed);
  destroy_copy_values(src, options.non_trivial_count);
}

static void bench_non_trivial_scalar(bench_options const& options) noexcept {
  auto* src = make_copy_values(options.non_trivial_count, 300000);
  bench_env<chain_alloc_t> env;
  m::chain<copy_value, chain_alloc_t> c{env.ca};
  copy_value base_values[8];
  for (m::size_t i = 0; i < 8; ++i)
    base_values[i].value = static_cast<int>(i);
  c.append_range(base_values, 8);

  copy_value::reset();
  auto start = now_ns();
  scalar_insert_copy_values(c, c.iter_at(4), src,
                            options.non_trivial_count);
  auto elapsed = now_ns() - start;
  auto copies = copy_value::copies;

  print_result("non_trivial_copy", "scalar", options.non_trivial_count,
               c.size(), c.debug_count_nodes(), c.debug_block_count(), env.ca,
               false, copies, checksum_copy_chain(c), elapsed);
  destroy_copy_values(src, options.non_trivial_count);
}

static void bench_sized_stride_bulk(bench_options const& options) noexcept {
  auto* storage = make_stride_storage(options.stride_count, 400000);
  bench_env<chain_alloc_t> env;
  m::chain<int, chain_alloc_t> c{env.ca};
  append_base(c, options.base_count);
  auto stride_slots =
      checked_mul(options.stride_count, m::size_t{2}, "stride range end");
  stride_range r{storage, storage + stride_slots};

  auto start = now_ns();
  c.insert_range(c.iter_at(options.base_count / 2), r);
  auto elapsed = now_ns() - start;

  print_result("sized_stride", "bulk", options.stride_count, c.size(),
               c.debug_count_nodes(), c.debug_block_count(), env.ca, false, 0,
               checksum_int_chain(c), elapsed);
  free(storage);
}

static void bench_sized_stride_scalar(bench_options const& options) noexcept {
  auto* storage = make_stride_storage(options.stride_count, 400000);
  bench_env<chain_alloc_t> env;
  m::chain<int, chain_alloc_t> c{env.ca};
  append_base(c, options.base_count);
  auto stride_slots =
      checked_mul(options.stride_count, m::size_t{2}, "stride range end");
  stride_range r{storage, storage + stride_slots};

  auto start = now_ns();
  scalar_insert_stride(c, c.iter_at(options.base_count / 2), r);
  auto elapsed = now_ns() - start;

  print_result("sized_stride", "scalar", options.stride_count, c.size(),
               c.debug_count_nodes(), c.debug_block_count(), env.ca, false, 0,
               checksum_int_chain(c), elapsed);
  free(storage);
}

static void run_all(bench_options const& options) noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
  printf("allocator requested/actual byte columns use debug live accounting.\n");
#else
  printf("allocator requested byte column is zero because debug accounting is off.\n");
#endif
  printf("count=%zu base_count=%zu non_trivial_count=%zu stride_count=%zu\n",
         options.count, options.base_count, options.non_trivial_count,
         options.stride_count);
  printf(
      "%-24s %-8s %17s %11s %11s %10s %12s %12s %9s %14s %14s %12s\n",
      "workload", "path", "inserted", "final", "pieces", "blocks",
      "requested", "actual", "bytecopy", "copies", "checksum", "elapsed");

  bench_append_int_bulk(options);
  bench_append_int_scalar(options);
  bench_mid_int_bulk(options);
  bench_mid_int_scalar(options);
  bench_boundary_int_bulk(options);
  bench_boundary_int_scalar(options);
  bench_non_trivial_bulk(options);
  bench_non_trivial_scalar(options);
  bench_sized_stride_bulk(options);
  bench_sized_stride_scalar(options);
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
