#pragma once

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

namespace ogi_alloc_baselines {

using size_type = size_t;

inline size_type checked_add(size_type a, size_type b,
                             char const* label) noexcept {
  if (a > ~size_type{0} - b) {
    fprintf(stderr, "size overflow computing %s\n", label);
    abort();
  }
  return a + b;
}

inline size_type checked_sub(size_type a, size_type b,
                             char const* label) noexcept {
  if (a < b) {
    fprintf(stderr, "size underflow computing %s\n", label);
    abort();
  }
  return a - b;
}

inline size_type checked_mul(size_type a, size_type b,
                             char const* label) noexcept {
  if (b != 0 && a > ~size_type{0} / b) {
    fprintf(stderr, "size overflow computing %s\n", label);
    abort();
  }
  return a * b;
}

inline void add_into(size_type& dst, size_type v,
                     char const* label) noexcept {
  dst = checked_add(dst, v, label);
}

struct bench_options {
  size_type seed = 0xC001D00Du;
  size_type scale = 1;
  bool request_external_hash = false;
};

struct metric_value {
  bool available{};
  size_type value{};
};

inline metric_value some(size_type v) noexcept { return {true, v}; }
inline metric_value none() noexcept { return {false, 0}; }

struct metric_row {
  char const* baseline{};
  char const* container{};
  char const* workload{};
  char const* path{};

  metric_value input{};
  metric_value final{};
  metric_value payload_live{};
  metric_value current_live_actual_bytes{};
  metric_value allocator_footprint_bytes{};
  metric_value free_hole_count{};
  metric_value free_hole_bytes{};
  metric_value largest_free_hole_bytes{};
  metric_value sub_min_hole_waste_estimate{};
  metric_value live_piece_count{};
  metric_value live_rope_node_count{};
  metric_value elapsed_ns{};
  metric_value checksum{};
};

inline size_type now_ns() noexcept {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<size_type>(ts.tv_sec) * size_type{1000000000} +
         static_cast<size_type>(ts.tv_nsec);
}

inline bool starts_with(char const* s, char const* prefix) noexcept {
  while (*prefix) {
    if (*s != *prefix) return false;
    ++s;
    ++prefix;
  }
  return true;
}

inline bool parse_size_arg(char const* s, size_type& out) noexcept {
  if (!s || *s == 0) return false;
  size_type value = 0;
  bool saw_digit = false;
  while (*s >= '0' && *s <= '9') {
    saw_digit = true;
    auto digit = static_cast<size_type>(*s - '0');
    if (value > (~size_type{0} - digit) / 10) return false;
    value = value * 10 + digit;
    ++s;
  }
  if (*s != 0 || !saw_digit) return false;
  out = value;
  return true;
}

inline size_type scaled_count(size_type base, bench_options const& options,
                              char const* label) noexcept {
  return checked_mul(base, options.scale, label);
}

inline size_type append_count(bench_options const& options) noexcept {
  return scaled_count(8192, options, "append count");
}

inline size_type random_count(bench_options const& options) noexcept {
  return scaled_count(1024, options, "random-insert count");
}

inline size_type erase_count(bench_options const& options) noexcept {
  return scaled_count(8192, options, "erase-heavy count");
}

inline size_type mutate_count(bench_options const& options) noexcept {
  return scaled_count(1024, options, "mutate/index count");
}

inline size_type map_count(bench_options const& options) noexcept {
  return scaled_count(2048, options, "map count");
}

inline size_type small_container_count(bench_options const& options) noexcept {
  return scaled_count(256, options, "small-container count");
}

inline constexpr size_type small_container_size = 8;

struct prng {
  unsigned long long state;

  explicit prng(size_type seed) noexcept
      : state{static_cast<unsigned long long>(seed ? seed : size_type{1})} {}

  size_type next() noexcept {
    unsigned long long x = state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    state = x;
    return static_cast<size_type>(x);
  }

  size_type uniform(size_type bound) noexcept {
    return bound == 0 ? size_type{0} : next() % bound;
  }
};

inline void* checked_malloc(size_type bytes) noexcept {
  auto* p = malloc(bytes == 0 ? 1 : bytes);
  if (!p) {
    fprintf(stderr, "malloc failed (size=%zu)\n", bytes);
    abort();
  }
  return p;
}

inline int make_value(size_type i, size_type seed) noexcept {
  auto x = static_cast<unsigned long long>(i) * 1103515245ull +
           static_cast<unsigned long long>(seed) + 12345ull;
  return static_cast<int>(x & 0x3fffffffull);
}

inline int make_unique_key(size_type i, size_type seed) noexcept {
  auto x = static_cast<unsigned long long>(i) * 1103515245ull +
           (static_cast<unsigned long long>(seed) | 1ull);
  return static_cast<int>(x & 0x7fffffffull);
}

struct sequence_insert_op {
  size_type position{};
  int value{};
};

struct sequence_erase_op {
  size_type position{};
};

struct map_kv {
  int key{};
  int value{};
};

struct bench_inputs {
  size_type seed{};
  size_type scale{};

  size_type append_n{};
  int* append_values{};

  size_type random_insert_n{};
  sequence_insert_op* random_insert_ops{};

  size_type erase_n{};
  int* erase_initial_values{};
  size_type erase_op_count{};
  sequence_erase_op* erase_ops{};

  size_type mutate_n{};
  int* mutate_values{};

  size_type map_n{};
  map_kv* map_sorted_entries{};
  map_kv* map_random_entries{};
  map_kv* map_mixed_entries{};

  size_type small_container_n{};
};

inline constexpr size_type sequence_random_insert_salt = 0x5167A11u;
inline constexpr size_type sequence_erase_salt = 0xE4A5Eu;
inline constexpr size_type map_random_insert_salt = 0xA55Au;
inline constexpr size_type map_mixed_insert_salt = 0xABCDu;

inline int* allocate_int_stream(size_type count, char const* label) noexcept {
  return static_cast<int*>(checked_malloc(checked_mul(sizeof(int), count,
                                                      label)));
}

inline map_kv* allocate_map_stream(size_type count, char const* label)
    noexcept {
  return static_cast<map_kv*>(checked_malloc(checked_mul(sizeof(map_kv), count,
                                                         label)));
}

inline void init_bench_inputs(bench_options const& options,
                              bench_inputs& out) noexcept {
  out = {};
  out.seed = options.seed;
  out.scale = options.scale;
  out.append_n = append_count(options);
  out.random_insert_n = random_count(options);
  out.erase_n = erase_count(options);
  out.erase_op_count = out.erase_n / 3;
  out.mutate_n = mutate_count(options);
  out.map_n = map_count(options);
  out.small_container_n = small_container_count(options);

  out.append_values = allocate_int_stream(out.append_n, "append values");
  for (size_type i = 0; i < out.append_n; ++i)
    out.append_values[i] = make_value(i, out.seed);

  out.random_insert_ops = static_cast<sequence_insert_op*>(checked_malloc(
      checked_mul(sizeof(sequence_insert_op), out.random_insert_n,
                  "random insert ops")));
  prng insert_rng{out.seed ^ sequence_random_insert_salt};
  size_type logical_size = 0;
  for (size_type i = 0; i < out.random_insert_n; ++i) {
    auto pos = logical_size == 0 ? size_type{0}
                                 : insert_rng.uniform(logical_size + 1);
    out.random_insert_ops[i] = {pos, make_value(i, out.seed)};
    ++logical_size;
  }

  out.erase_initial_values = allocate_int_stream(out.erase_n,
                                                 "erase initial values");
  for (size_type i = 0; i < out.erase_n; ++i)
    out.erase_initial_values[i] = make_value(i, out.seed);
  out.erase_ops = static_cast<sequence_erase_op*>(checked_malloc(
      checked_mul(sizeof(sequence_erase_op), out.erase_op_count,
                  "erase ops")));
  prng erase_rng{out.seed ^ sequence_erase_salt};
  logical_size = out.erase_n;
  size_type erase_written = 0;
  for (; erase_written < out.erase_op_count && logical_size > 2;
       ++erase_written) {
    out.erase_ops[erase_written] = {
        size_type{1} + erase_rng.uniform(logical_size - 2)};
    --logical_size;
  }
  out.erase_op_count = erase_written;

  out.mutate_values = allocate_int_stream(out.mutate_n, "mutate values");
  for (size_type i = 0; i < out.mutate_n; ++i)
    out.mutate_values[i] = make_value(i, out.seed);

  out.map_sorted_entries = allocate_map_stream(out.map_n,
                                               "map sorted entries");
  out.map_random_entries = allocate_map_stream(out.map_n,
                                               "map random entries");
  out.map_mixed_entries = allocate_map_stream(out.map_n,
                                              "map mixed entries");
  for (size_type i = 0; i < out.map_n; ++i) {
    int sorted_key = static_cast<int>(i);
    out.map_sorted_entries[i] = {sorted_key, sorted_key * 3 + 1};

    int random_key = make_unique_key(i, out.seed ^ map_random_insert_salt);
    out.map_random_entries[i] = {random_key, random_key * 3 + 1};

    int mixed_key = make_unique_key(i, out.seed ^ map_mixed_insert_salt);
    out.map_mixed_entries[i] = {mixed_key, mixed_key * 3 + 1};
  }
}

inline void destroy_bench_inputs(bench_inputs& inputs) noexcept {
  free(inputs.append_values);
  free(inputs.random_insert_ops);
  free(inputs.erase_initial_values);
  free(inputs.erase_ops);
  free(inputs.mutate_values);
  free(inputs.map_sorted_entries);
  free(inputs.map_random_entries);
  free(inputs.map_mixed_entries);
  inputs = {};
}

inline size_type mix_checksum(size_type sum, size_type v) noexcept {
  sum ^= v + size_type{0x9e3779b97f4a7c15ull} + (sum << 6) + (sum >> 2);
  sum *= size_type{1099511628211ull};
  return sum;
}

inline size_type int_token(int v) noexcept {
  return static_cast<size_type>(static_cast<unsigned int>(v));
}

inline size_type nonzero_checksum(size_type v) noexcept { return v ? v : 1; }

inline metric_row make_row(char const* baseline, char const* container,
                           char const* workload, char const* path,
                           size_type input, size_type final,
                           size_type payload_live, size_type elapsed_ns,
                           size_type checksum) noexcept {
  metric_row r{};
  r.baseline = baseline;
  r.container = container;
  r.workload = workload;
  r.path = path;
  r.input = some(input);
  r.final = some(final);
  r.payload_live = some(payload_live);
  r.elapsed_ns = some(elapsed_ns);
  r.checksum = some(nonzero_checksum(checksum));
  return r;
}

inline metric_row make_unavailable_row(char const* baseline,
                                       char const* container,
                                       char const* workload,
                                       char const* path,
                                       size_type input) noexcept {
  metric_row r{};
  r.baseline = baseline;
  r.container = container;
  r.workload = workload;
  r.path = path;
  r.input = some(input);
  r.final = none();
  r.payload_live = none();
  r.elapsed_ns = none();
  r.checksum = none();
  return r;
}

inline void print_value(metric_value v) noexcept {
  if (v.available)
    printf("%zu", v.value);
  else
    printf("n/a");
}

inline void print_header() noexcept {
  printf("baseline container workload path input final payload_live "
         "current_live_actual_bytes allocator_footprint_bytes "
         "free_hole_count free_hole_bytes largest_free_hole_bytes "
         "sub_min_hole_waste_estimate live_piece_count "
         "live_rope_node_count elapsed_ns checksum\n");
}

inline void print_row(metric_row const& r) noexcept {
  printf("%s %s %s %s ", r.baseline, r.container, r.workload, r.path);
  print_value(r.input);
  printf(" ");
  print_value(r.final);
  printf(" ");
  print_value(r.payload_live);
  printf(" ");
  print_value(r.current_live_actual_bytes);
  printf(" ");
  print_value(r.allocator_footprint_bytes);
  printf(" ");
  print_value(r.free_hole_count);
  printf(" ");
  print_value(r.free_hole_bytes);
  printf(" ");
  print_value(r.largest_free_hole_bytes);
  printf(" ");
  print_value(r.sub_min_hole_waste_estimate);
  printf(" ");
  print_value(r.live_piece_count);
  printf(" ");
  print_value(r.live_rope_node_count);
  printf(" ");
  print_value(r.elapsed_ns);
  printf(" ");
  print_value(r.checksum);
  printf("\n");
}

void run_std_baseline_rows(bench_inputs const& inputs);

}  // namespace ogi_alloc_baselines
