#include <algorithm>
#include <deque>
#include <list>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__has_include)
#  if __has_include(<memory_resource>)
#    include <memory_resource>
#    define OGI_BENCH_HAS_MEMORY_RESOURCE 1
#  else
#    define OGI_BENCH_HAS_MEMORY_RESOURCE 0
#  endif
#else
#  define OGI_BENCH_HAS_MEMORY_RESOURCE 0
#endif

#include "bench_alloc_baselines_shared.hpp"

namespace b = ogi_alloc_baselines;

namespace {

template <class Seq>
static b::size_type checksum_std_int_sequence(Seq const& seq) {
  b::size_type sum = 1469598103934665603ull;
  for (auto const& v : seq) sum = b::mix_checksum(sum, b::int_token(v));
  return b::nonzero_checksum(sum);
}

template <class Map>
static b::size_type checksum_std_pair_range(Map const& map) {
  b::size_type sum = 1469598103934665603ull;
  for (auto const& e : map) {
    sum = b::mix_checksum(sum, b::int_token(e.first));
    sum = b::mix_checksum(sum, b::int_token(e.second));
  }
  return b::nonzero_checksum(sum);
}

template <class Seq>
static void reserve_if_supported(Seq& seq, b::size_type n) {
  if constexpr (requires(Seq& s, b::size_type count) { s.reserve(count); })
    seq.reserve(n);
}

template <class Seq>
static auto seq_iter_at(Seq& seq, b::size_type pos) {
  auto it = seq.begin();
  if constexpr (requires { it + pos; }) {
    return it + pos;
  } else {
    for (b::size_type i = 0; i < pos; ++i) ++it;
    return it;
  }
}

template <class Seq>
static void seq_insert_at(Seq& seq, b::size_type pos, int value) {
  seq.insert(seq_iter_at(seq, pos), value);
}

template <class Seq>
static int seq_value_at(Seq& seq, b::size_type pos) {
  return *seq_iter_at(seq, pos);
}

template <class Seq>
static int seq_erase_at(Seq& seq, b::size_type pos) {
  auto it = seq_iter_at(seq, pos);
  int value = *it;
  seq.erase(it);
  return value;
}

template <class Seq>
static void seq_push_front(Seq& seq, int value) {
  if constexpr (requires(Seq& s, int v) { s.push_front(v); })
    seq.push_front(value);
  else
    seq.insert(seq.begin(), value);
}

template <class Seq>
static b::metric_row run_sequence_append(char const* baseline,
                                         char const* container, Seq& seq,
                                         b::size_type count,
                                         int const* values) {
  auto start = b::now_ns();
  reserve_if_supported(seq, count);
  for (b::size_type i = 0; i < count; ++i) seq.push_back(values[i]);
  auto elapsed = b::now_ns() - start;
  auto payload = b::checked_mul(seq.size(), sizeof(int), "std seq payload");
  return b::make_row(baseline, container, "append_heavy", "push_back", count,
                     seq.size(), payload, elapsed,
                     checksum_std_int_sequence(seq));
}

template <class Seq>
static b::metric_row run_sequence_random_insert(
    char const* baseline, char const* container, Seq& seq,
    b::size_type count, b::sequence_insert_op const* ops) {
  auto start = b::now_ns();
  for (b::size_type i = 0; i < count; ++i) {
    auto pos = ops[i].position;
    if (pos > seq.size()) abort();
    seq_insert_at(seq, pos, ops[i].value);
  }
  auto elapsed = b::now_ns() - start;
  auto payload = b::checked_mul(seq.size(), sizeof(int), "std seq payload");
  return b::make_row(baseline, container, "random_insert", "insert_at", count,
                     seq.size(), payload, elapsed,
                     checksum_std_int_sequence(seq));
}

template <class Seq>
static b::metric_row run_sequence_erase_heavy(
    char const* baseline, char const* container, Seq& seq,
    b::size_type count, int const* initial_values,
    b::size_type erase_op_count, b::sequence_erase_op const* erase_ops) {
  reserve_if_supported(seq, count);
  for (b::size_type i = 0; i < count; ++i) seq.push_back(initial_values[i]);

  b::size_type erased_checksum = 0;
  auto start = b::now_ns();
  for (b::size_type removed = 0; removed < erase_op_count; ++removed) {
    auto pos = erase_ops[removed].position;
    if (pos >= seq.size()) abort();
    auto erased = seq_erase_at(seq, pos);
    erased_checksum = b::mix_checksum(erased_checksum, b::int_token(erased));
  }
  auto elapsed = b::now_ns() - start;
  auto payload = b::checked_mul(seq.size(), sizeof(int), "std seq payload");
  return b::make_row(baseline, container, "erase_heavy", "interior_erase",
                     count, seq.size(), payload, elapsed,
                     checksum_std_int_sequence(seq) ^ erased_checksum);
}

template <class Seq>
static b::metric_row run_sequence_mutate_index(char const* baseline,
                                               char const* container,
                                               Seq& seq, b::size_type count,
                                               int const* values) {
  b::size_type observed = 0;
  auto start = b::now_ns();
  for (b::size_type i = 0; i < count; ++i) {
    seq_push_front(seq, values[i]);
    observed = b::mix_checksum(observed,
                               b::int_token(seq_value_at(seq, seq.size() / 2)));
  }
  auto elapsed = b::now_ns() - start;
  auto payload = b::checked_mul(seq.size(), sizeof(int), "std seq payload");
  return b::make_row(baseline, container, "mixed_mutate_then_index",
                     "insert_front_read_middle", count, seq.size(), payload,
                     elapsed, checksum_std_int_sequence(seq) ^ observed);
}

template <class Inner>
static b::metric_row run_sequence_many_small(char const* baseline,
                                             char const* container,
                                             b::size_type container_count,
                                             b::size_type elem_count,
                                             b::size_type seed) {
  std::vector<Inner> containers;
  b::size_type checksum = 0;
  auto start = b::now_ns();
  containers.reserve(container_count);
  for (b::size_type i = 0; i < container_count; ++i) {
    containers.emplace_back();
    auto& c = containers.back();
    reserve_if_supported(c, elem_count);
    for (b::size_type j = 0; j < elem_count; ++j) {
      auto value = b::make_value(i * elem_count + j, seed);
      c.push_back(value);
      checksum = b::mix_checksum(checksum, b::int_token(value));
    }
  }
  auto elapsed = b::now_ns() - start;
  auto final = b::checked_mul(container_count, elem_count, "many-small final");
  auto payload = b::checked_mul(final, sizeof(int), "many-small payload");
  return b::make_row(baseline, container, "many_small_container",
                     "shared_default_allocator", final, final, payload,
                     elapsed, checksum);
}

static void bench_std_sequences(b::bench_inputs const& inputs) {
  {
    std::vector<int> v;
    b::print_row(run_sequence_append("std", "vector", v, inputs.append_n,
                                     inputs.append_values));
  }
  {
    std::deque<int> d;
    b::print_row(run_sequence_append("std", "deque", d, inputs.append_n,
                                     inputs.append_values));
  }
  {
    std::list<int> l;
    b::print_row(run_sequence_append("std", "list", l, inputs.append_n,
                                     inputs.append_values));
  }

  {
    std::vector<int> v;
    b::print_row(run_sequence_random_insert(
        "std", "vector", v, inputs.random_insert_n,
        inputs.random_insert_ops));
  }
  {
    std::deque<int> d;
    b::print_row(run_sequence_random_insert(
        "std", "deque", d, inputs.random_insert_n,
        inputs.random_insert_ops));
  }
  {
    std::list<int> l;
    b::print_row(run_sequence_random_insert(
        "std", "list", l, inputs.random_insert_n,
        inputs.random_insert_ops));
  }

  {
    std::vector<int> v;
    b::print_row(run_sequence_erase_heavy(
        "std", "vector", v, inputs.erase_n, inputs.erase_initial_values,
        inputs.erase_op_count, inputs.erase_ops));
  }
  {
    std::deque<int> d;
    b::print_row(run_sequence_erase_heavy(
        "std", "deque", d, inputs.erase_n, inputs.erase_initial_values,
        inputs.erase_op_count, inputs.erase_ops));
  }
  {
    std::list<int> l;
    b::print_row(run_sequence_erase_heavy(
        "std", "list", l, inputs.erase_n, inputs.erase_initial_values,
        inputs.erase_op_count, inputs.erase_ops));
  }

  {
    std::vector<int> v;
    b::print_row(run_sequence_mutate_index(
        "std", "vector", v, inputs.mutate_n, inputs.mutate_values));
  }
  {
    std::deque<int> d;
    b::print_row(run_sequence_mutate_index(
        "std", "deque", d, inputs.mutate_n, inputs.mutate_values));
  }
  {
    std::list<int> l;
    b::print_row(run_sequence_mutate_index(
        "std", "list", l, inputs.mutate_n, inputs.mutate_values));
  }

  b::print_row(run_sequence_many_small<std::vector<int>>(
      "std", "vector", inputs.small_container_n,
      b::small_container_size, inputs.seed));
  b::print_row(run_sequence_many_small<std::deque<int>>(
      "std", "deque", inputs.small_container_n,
      b::small_container_size, inputs.seed));
  b::print_row(run_sequence_many_small<std::list<int>>(
      "std", "list", inputs.small_container_n,
      b::small_container_size, inputs.seed));
}

#if OGI_BENCH_HAS_MEMORY_RESOURCE
static b::size_type pmr_buffer_bytes(b::bench_inputs const& inputs) {
  auto seq_bytes = b::checked_mul(inputs.append_n, sizeof(int),
                                  "pmr sequence bytes");
  auto many_payload = b::checked_mul(
      b::checked_mul(inputs.small_container_n, b::small_container_size,
                     "pmr many-small elements"),
      sizeof(int), "pmr many-small payload");
  auto vector_slack = b::checked_mul(b::checked_add(seq_bytes, many_payload,
                                                    "pmr payload sum"),
                                     8, "pmr slack bytes");
  return b::checked_add(vector_slack, b::size_type{1} << 20,
                        "pmr buffer bytes");
}

template <class Resource>
static b::metric_row run_pmr_many_small(char const* baseline, Resource& resource,
                                        b::size_type container_count,
                                        b::size_type elem_count,
                                        b::size_type seed) {
  std::vector<std::pmr::vector<int>> containers;
  b::size_type checksum = 0;
  auto start = b::now_ns();
  containers.reserve(container_count);
  for (b::size_type i = 0; i < container_count; ++i) {
    containers.emplace_back(&resource);
    auto& c = containers.back();
    c.reserve(elem_count);
    for (b::size_type j = 0; j < elem_count; ++j) {
      auto value = b::make_value(i * elem_count + j, seed);
      c.push_back(value);
      checksum = b::mix_checksum(checksum, b::int_token(value));
    }
  }
  auto elapsed = b::now_ns() - start;
  auto final = b::checked_mul(container_count, elem_count,
                              "pmr many-small final");
  auto payload = b::checked_mul(final, sizeof(int), "pmr many-small payload");
  return b::make_row(baseline, "pmr::vector", "many_small_container",
                     "shared_memory_resource", final, final, payload, elapsed,
                     checksum);
}

template <class Resource>
static void bench_pmr_vector_rows(char const* baseline, Resource& resource,
                                  b::bench_inputs const& inputs) {
  {
    std::pmr::vector<int> v{&resource};
    b::print_row(run_sequence_append(baseline, "pmr::vector", v,
                                     inputs.append_n, inputs.append_values));
  }
  {
    std::pmr::vector<int> v{&resource};
    b::print_row(run_sequence_random_insert(
        baseline, "pmr::vector", v, inputs.random_insert_n,
        inputs.random_insert_ops));
  }
  {
    std::pmr::vector<int> v{&resource};
    b::print_row(run_sequence_erase_heavy(
        baseline, "pmr::vector", v, inputs.erase_n,
        inputs.erase_initial_values, inputs.erase_op_count, inputs.erase_ops));
  }
  {
    std::pmr::vector<int> v{&resource};
    b::print_row(run_sequence_mutate_index(
        baseline, "pmr::vector", v, inputs.mutate_n, inputs.mutate_values));
  }
  b::print_row(run_pmr_many_small(baseline, resource,
                                  inputs.small_container_n,
                                  b::small_container_size, inputs.seed));
}

static void bench_pmr_sequences(b::bench_inputs const& inputs) {
  auto bytes = pmr_buffer_bytes(inputs);
  {
    auto* buffer = b::checked_malloc(bytes);
    {
      std::pmr::monotonic_buffer_resource resource{buffer, bytes};
      bench_pmr_vector_rows("pmr_monotonic", resource, inputs);
    }
    free(buffer);
  }
  {
    std::pmr::unsynchronized_pool_resource resource{};
    bench_pmr_vector_rows("pmr_pool", resource, inputs);
  }
}
#else
static void bench_pmr_sequences(b::bench_inputs const& inputs) {
  char const* workloads[] = {"append_heavy", "random_insert", "erase_heavy",
                             "mixed_mutate_then_index",
                             "many_small_container"};
  char const* paths[] = {"push_back", "insert_at", "interior_erase",
                         "insert_front_read_middle",
                         "shared_memory_resource"};
  b::size_type row_inputs[] = {
      inputs.append_n, inputs.random_insert_n, inputs.erase_n,
      inputs.mutate_n,
      b::checked_mul(inputs.small_container_n, b::small_container_size,
                     "pmr unavailable many-small input")};
  for (b::size_type i = 0; i < 5; ++i) {
    b::print_row(b::make_unavailable_row("pmr_monotonic", "pmr::vector",
                                         workloads[i], paths[i],
                                         row_inputs[i]));
    b::print_row(b::make_unavailable_row("pmr_pool", "pmr::vector",
                                         workloads[i], paths[i],
                                         row_inputs[i]));
  }
}
#endif

static auto pair_lower_bound(std::vector<std::pair<int, int>>& entries,
                             int key) {
  return std::lower_bound(entries.begin(), entries.end(), key,
                          [](std::pair<int, int> const& e, int k) {
                            return e.first < k;
                          });
}

static void bench_vector_pair_rows(b::bench_inputs const& inputs) {
  auto count = inputs.map_n;
  {
    std::vector<std::pair<int, int>> entries;
    auto start = b::now_ns();
    entries.reserve(count);
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_sorted_entries[i];
      entries.push_back({e.key, e.value});
    }
    auto elapsed = b::now_ns() - start;
    auto payload = b::checked_mul(entries.size(), sizeof(std::pair<int, int>),
                                  "std vector_pair payload");
    b::print_row(b::make_row("std", "vector_pair", "append_heavy",
                             "push_sorted_pairs", count, entries.size(),
                             payload, elapsed,
                             checksum_std_pair_range(entries)));
  }
  {
    std::vector<std::pair<int, int>> entries;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_random_entries[i];
      auto it = pair_lower_bound(entries, e.key);
      if (it == entries.end() || it->first != e.key)
        entries.insert(it, {e.key, e.value});
    }
    auto elapsed = b::now_ns() - start;
    auto payload = b::checked_mul(entries.size(), sizeof(std::pair<int, int>),
                                  "std vector_pair payload");
    b::print_row(b::make_row("std", "vector_pair", "random_insert",
                             "lower_bound_insert", count, entries.size(),
                             payload, elapsed,
                             checksum_std_pair_range(entries)));
  }
  {
    std::vector<std::pair<int, int>> entries;
    entries.reserve(count);
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_sorted_entries[i];
      entries.push_back({e.key, e.value});
    }
    b::size_type erased_checksum = 0;
    auto start = b::now_ns();
    for (b::size_type i = 1; i < count; i += 3) {
      int key = static_cast<int>(i);
      auto it = pair_lower_bound(entries, key);
      if (it != entries.end() && it->first == key) {
        erased_checksum = b::mix_checksum(erased_checksum,
                                          b::int_token(it->second));
        entries.erase(it);
      }
    }
    auto elapsed = b::now_ns() - start;
    auto payload = b::checked_mul(entries.size(), sizeof(std::pair<int, int>),
                                  "std vector_pair payload");
    b::print_row(b::make_row("std", "vector_pair", "erase_heavy",
                             "erase_by_key", count, entries.size(), payload,
                             elapsed,
                             checksum_std_pair_range(entries) ^ erased_checksum));
  }
  {
    std::vector<std::pair<int, int>> entries;
    b::size_type observed = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_mixed_entries[i];
      auto it = pair_lower_bound(entries, e.key);
      if (it == entries.end() || it->first != e.key)
        entries.insert(it, {e.key, e.value});
      if (!entries.empty()) {
        auto const& mid = entries[entries.size() / 2];
        observed = b::mix_checksum(observed, b::int_token(mid.first));
        observed = b::mix_checksum(observed, b::int_token(mid.second));
      }
    }
    auto elapsed = b::now_ns() - start;
    auto payload = b::checked_mul(entries.size(), sizeof(std::pair<int, int>),
                                  "std vector_pair payload");
    b::print_row(b::make_row("std", "vector_pair",
                             "mixed_mutate_then_index", "insert_read_middle",
                             count, entries.size(), payload, elapsed,
                             checksum_std_pair_range(entries) ^ observed));
  }
  {
    auto containers = inputs.small_container_n;
    std::vector<std::vector<std::pair<int, int>>> outer;
    b::size_type checksum = 0;
    auto start = b::now_ns();
    outer.reserve(containers);
    for (b::size_type i = 0; i < containers; ++i) {
      outer.emplace_back();
      auto& v = outer.back();
      v.reserve(b::small_container_size);
      for (b::size_type j = 0; j < b::small_container_size; ++j) {
        int key = static_cast<int>(j);
        int value = static_cast<int>(i * b::small_container_size + j);
        v.push_back({key, value});
        checksum = b::mix_checksum(checksum, b::int_token(key));
        checksum = b::mix_checksum(checksum, b::int_token(value));
      }
    }
    auto elapsed = b::now_ns() - start;
    auto final = b::checked_mul(containers, b::small_container_size,
                                "std vector_pair many-small final");
    auto payload = b::checked_mul(final, sizeof(std::pair<int, int>),
                                  "std vector_pair many-small payload");
    b::print_row(b::make_row("std", "vector_pair", "many_small_container",
                             "nested_vectors", final, final, payload, elapsed,
                             checksum));
  }
}

static void bench_unordered_map_rows(b::bench_inputs const& inputs) {
  auto count = inputs.map_n;
  using map_t = std::unordered_map<int, int>;
  {
    map_t map;
    auto start = b::now_ns();
    map.reserve(count);
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_sorted_entries[i];
      map.emplace(e.key, e.value);
    }
    auto elapsed = b::now_ns() - start;
    auto payload = b::checked_mul(map.size(), sizeof(typename map_t::value_type),
                                  "std unordered_map payload");
    b::print_row(b::make_row("std", "unordered_map", "append_heavy",
                             "reserve_emplace", count, map.size(), payload,
                             elapsed, checksum_std_pair_range(map)));
  }
  {
    map_t map;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_random_entries[i];
      map.emplace(e.key, e.value);
    }
    auto elapsed = b::now_ns() - start;
    auto payload = b::checked_mul(map.size(), sizeof(typename map_t::value_type),
                                  "std unordered_map payload");
    b::print_row(b::make_row("std", "unordered_map", "random_insert",
                             "emplace_random_keys", count, map.size(), payload,
                             elapsed, checksum_std_pair_range(map)));
  }
  {
    map_t map;
    map.reserve(count);
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_sorted_entries[i];
      map.emplace(e.key, e.value);
    }
    b::size_type erased_checksum = 0;
    auto start = b::now_ns();
    for (b::size_type i = 1; i < count; i += 3) {
      int key = static_cast<int>(i);
      auto it = map.find(key);
      if (it != map.end()) {
        erased_checksum = b::mix_checksum(erased_checksum,
                                          b::int_token(it->second));
        map.erase(it);
      }
    }
    auto elapsed = b::now_ns() - start;
    auto payload = b::checked_mul(map.size(), sizeof(typename map_t::value_type),
                                  "std unordered_map payload");
    b::print_row(b::make_row("std", "unordered_map", "erase_heavy",
                             "erase_by_key", count, map.size(), payload,
                             elapsed,
                             checksum_std_pair_range(map) ^ erased_checksum));
  }
  {
    map_t map;
    b::size_type observed = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_mixed_entries[i];
      map.emplace(e.key, e.value);
      auto it = map.find(e.key);
      if (it != map.end())
        observed = b::mix_checksum(observed, b::int_token(it->second));
    }
    auto elapsed = b::now_ns() - start;
    auto payload = b::checked_mul(map.size(), sizeof(typename map_t::value_type),
                                  "std unordered_map payload");
    b::print_row(b::make_row("std", "unordered_map",
                             "mixed_mutate_then_index", "insert_find", count,
                             map.size(), payload, elapsed,
                             checksum_std_pair_range(map) ^ observed));
  }
  {
    auto containers = inputs.small_container_n;
    std::vector<map_t> outer;
    b::size_type checksum = 0;
    auto start = b::now_ns();
    outer.reserve(containers);
    for (b::size_type i = 0; i < containers; ++i) {
      outer.emplace_back();
      auto& map = outer.back();
      map.reserve(b::small_container_size);
      for (b::size_type j = 0; j < b::small_container_size; ++j) {
        int key = static_cast<int>(j);
        int value = static_cast<int>(i * b::small_container_size + j);
        map.emplace(key, value);
        checksum = b::mix_checksum(checksum, b::int_token(key));
        checksum = b::mix_checksum(checksum, b::int_token(value));
      }
    }
    auto elapsed = b::now_ns() - start;
    auto final = b::checked_mul(containers, b::small_container_size,
                                "std unordered_map many-small final");
    auto payload = b::checked_mul(final, sizeof(typename map_t::value_type),
                                  "std unordered_map many-small payload");
    b::print_row(b::make_row("std", "unordered_map", "many_small_container",
                             "nested_maps", final, final, payload, elapsed,
                             checksum));
  }
}

}  // namespace

namespace ogi_alloc_baselines {

void run_std_baseline_rows(bench_inputs const& inputs) {
  bench_std_sequences(inputs);
  bench_pmr_sequences(inputs);
  bench_vector_pair_rows(inputs);
  bench_unordered_map_rows(inputs);
}

}  // namespace ogi_alloc_baselines
