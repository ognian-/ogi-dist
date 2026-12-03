#include "bench_alloc_baselines_shared.hpp"

#include <new>

#include <ogi/chain.hpp>
#include <ogi/flat_map.hpp>
#include <ogi/hash_map.hpp>
#include <ogi/memory.hpp>
#include <ogi/small_vector.hpp>

#ifndef OGI_BENCH_BASELINE_HASH_HAS_EXTERNAL
#  define OGI_BENCH_BASELINE_HASH_HAS_EXTERNAL 0
#endif

namespace m = ogi;
namespace b = ogi_alloc_baselines;

namespace {

using page_alloc_t = m::page_allocator<32, 14>;
using chain_alloc_t = m::chain_allocator<page_alloc_t>;
using int_chain_t = m::chain<int, chain_alloc_t>;
using small_vector_t = m::small_vector<int, 0, chain_alloc_t>;
using map_entry_t = m::pair<int, int>;
using flat_map_t = m::flat_map<int, int, chain_alloc_t>;

struct counting_page_allocator {
  using page_t = typename page_alloc_t::page_t;
  static constexpr page_t nil_page = page_alloc_t::nil_page;
  static constexpr b::size_type bits = page_alloc_t::bits;
  static constexpr b::size_type page_shift = page_alloc_t::page_shift;
  static constexpr b::size_type page_size = page_alloc_t::page_size;

  page_alloc_t* inner{};
  b::size_type allocate_calls{};
  b::size_type deallocate_calls{};
  b::size_type requested_bytes{};
  b::size_type actual_bytes{};
  b::size_type deallocated_bytes{};

  explicit counting_page_allocator(page_alloc_t& alloc) noexcept
      : inner{&alloc} {}

  m::byte* base() const noexcept { return inner->base(); }

  page_t allocate(page_t count) noexcept {
    ++allocate_calls;
    auto bytes = b::checked_mul(static_cast<b::size_type>(count), page_size,
                                "page allocate bytes");
    requested_bytes = b::checked_add(requested_bytes, bytes,
                                     "page requested bytes");
    auto page = inner->allocate(count);
    if (page != nil_page)
      actual_bytes = b::checked_add(actual_bytes, bytes, "page actual bytes");
    return page;
  }

  void deallocate(page_t start, page_t count) noexcept {
    ++deallocate_calls;
    auto bytes = b::checked_mul(static_cast<b::size_type>(count), page_size,
                                "page deallocate bytes");
    deallocated_bytes = b::checked_add(deallocated_bytes, bytes,
                                       "page deallocated bytes");
    inner->deallocate(start, count);
  }

  void deallocate(void* ptr, b::size_type bytes) noexcept {
    auto offset = static_cast<b::size_type>(static_cast<m::byte*>(ptr) - base());
    auto page = static_cast<page_t>(offset >> page_shift);
    auto pages = static_cast<page_t>((bytes + page_size - 1) >> page_shift);
    deallocate(page, pages);
  }

  m::span<m::byte, bits> alloc_bytes(b::size_type bytes) noexcept {
    using index_t = typename m::span<m::byte, bits>::index_t;
    if (bytes == 0) return {nullptr, index_t{0}};
    if (bytes > ~b::size_type{0} - (page_size - 1))
      return {nullptr, index_t{0}};

    ++allocate_calls;
    requested_bytes = b::checked_add(requested_bytes, bytes,
                                     "page requested bytes");

    auto pages = static_cast<page_t>((bytes + page_size - 1) >> page_shift);
    auto page = inner->allocate(pages);
    if (page == nil_page) return {nullptr, index_t{0}};

    auto total = b::checked_mul(static_cast<b::size_type>(pages), page_size,
                                "page actual bytes");
    actual_bytes = b::checked_add(actual_bytes, total, "page actual bytes");
    if constexpr (sizeof(index_t) < sizeof(b::size_type)) {
      if (total > static_cast<b::size_type>(~index_t{0})) {
        inner->deallocate(page, pages);
        deallocated_bytes = b::checked_add(deallocated_bytes, total,
                                           "page rollback bytes");
        return {nullptr, index_t{0}};
      }
    }
    return {base() + (static_cast<b::size_type>(page) << page_shift),
            static_cast<index_t>(total)};
  }

  template <class T>
  m::span<T, bits> alloc_typed(b::size_type n) noexcept {
    using index_t = typename m::span<T, bits>::index_t;
    if (n == 0) return {nullptr, index_t{0}};
    if constexpr (sizeof(T) > 1) {
      if (n > ~b::size_type{0} / sizeof(T)) return {nullptr, index_t{0}};
    }
    auto mem = alloc_bytes(b::checked_mul(n, sizeof(T), "typed page request"));
    if (!mem.data) return {nullptr, index_t{0}};
    auto count = static_cast<b::size_type>(mem.count) / sizeof(T);
    if constexpr (sizeof(index_t) < sizeof(b::size_type)) {
      if (count > static_cast<b::size_type>(~index_t{0}))
        return {nullptr, index_t{0}};
    }
    return {reinterpret_cast<T*>(mem.data), static_cast<index_t>(count)};
  }

  b::size_type current_live_actual_bytes() const noexcept {
    return b::checked_sub(actual_bytes, deallocated_bytes,
                          "page live actual bytes");
  }
};

static_assert(m::PageAllocator<counting_page_allocator>);
using hash_map_t = m::hash_map<int, int, counting_page_allocator>;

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
  aligned_metadata<chain_alloc_t> ca_meta;
  chain_alloc_t ca;

  chain_env() noexcept
      : region{b::size_type{1} << page_alloc_t::bits},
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
      : region{b::size_type{1} << page_alloc_t::bits},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        counted_pa{pa} {}
};

static map_entry_t* make_ogi_entries(b::map_kv const* src,
                                     b::size_type count) noexcept {
  auto* entries = static_cast<map_entry_t*>(
      b::checked_malloc(b::checked_mul(sizeof(map_entry_t), count,
                                       "ogi map entries")));
  for (b::size_type i = 0; i < count; ++i)
    ::new (static_cast<void*>(entries + i))
        map_entry_t{src[i].key, src[i].value};
  return entries;
}

static void fill_chain_allocator_stats(b::metric_row& r,
                                       chain_alloc_t const& ca) noexcept {
  if (!ca.debug_validate_state()) abort();
  auto stats = ca.debug_memory_stats_snapshot();
  r.current_live_actual_bytes = b::some(stats.current_live_actual_bytes);
  r.allocator_footprint_bytes = b::some(stats.backing_live_page_bytes);
  r.free_hole_count = b::some(stats.free_hole_count);
  r.free_hole_bytes = b::some(stats.free_hole_bytes);
  r.largest_free_hole_bytes = b::some(stats.largest_free_hole_bytes);
  r.sub_min_hole_waste_estimate = b::some(stats.sub_min_hole_waste_estimate);
}

static void fill_hash_allocator_stats(b::metric_row& r,
                                      counting_page_allocator const& pa)
    noexcept {
  auto live = pa.current_live_actual_bytes();
  r.current_live_actual_bytes = b::some(live);
  r.allocator_footprint_bytes = b::some(live);
  r.free_hole_count = b::some(0);
  r.free_hole_bytes = b::some(0);
  r.largest_free_hole_bytes = b::some(0);
  r.sub_min_hole_waste_estimate = b::some(0);
}

static void fill_chain_storage_stats(b::metric_row& r,
                                     int_chain_t const& c) noexcept {
  auto stats = c.debug_storage_stats_snapshot();
  if (!stats.committed_blocks_representable ||
      !stats.reserved_blocks_representable ||
      !stats.free_interval_metadata_valid) {
    fprintf(stderr, "chain storage stats observed impossible metadata\n");
    abort();
  }
  r.final = b::some(stats.size);
  r.payload_live = b::some(stats.payload_live_bytes);
  r.live_piece_count = b::some(stats.live_piece_count);
  r.live_rope_node_count = b::some(stats.live_rope_node_count);
}

static b::size_type checksum_chain(int_chain_t const& c) noexcept {
  b::size_type sum = 1469598103934665603ull;
  auto it = c.begin();
  auto last = c.end();
  for (; !(it == last); ++it) sum = b::mix_checksum(sum, b::int_token(*it));
  return b::nonzero_checksum(sum);
}

static b::size_type checksum_small_vector(small_vector_t const& v) noexcept {
  b::size_type sum = 1469598103934665603ull;
  for (b::size_type i = 0; i < v.size(); ++i)
    sum = b::mix_checksum(
        sum, b::int_token(v[static_cast<small_vector_t::size_type>(i)]));
  return b::nonzero_checksum(sum);
}

static b::size_type checksum_flat_map(flat_map_t const& fm) noexcept {
  b::size_type sum = 1469598103934665603ull;
  auto it = fm.begin();
  auto last = fm.end();
  for (; !(it == last); ++it) {
    sum = b::mix_checksum(sum, b::int_token(it->first));
    sum = b::mix_checksum(sum, b::int_token(it->second));
  }
  return b::nonzero_checksum(sum);
}

static b::size_type checksum_hash_map(hash_map_t const& hm) noexcept {
  b::size_type sum = 1469598103934665603ull;
  auto it = hm.begin();
  auto last = hm.end();
  for (; !(it == last); ++it) {
    sum = b::mix_checksum(sum, b::int_token(it->first));
    sum = b::mix_checksum(sum, b::int_token(it->second));
  }
  return b::nonzero_checksum(sum);
}

static b::metric_row make_chain_row(char const* workload, char const* path,
                                    b::size_type input, int_chain_t const& c,
                                    chain_alloc_t const& ca,
                                    b::size_type elapsed_ns,
                                    b::size_type extra_checksum = 0)
    noexcept {
  auto r = b::make_row("ogi", "chain", workload, path, input, c.size(),
                       b::checked_mul(c.size(), sizeof(int), "chain payload"),
                       elapsed_ns, checksum_chain(c) ^ extra_checksum);
  fill_chain_storage_stats(r, c);
  fill_chain_allocator_stats(r, ca);
  return r;
}

static b::metric_row make_small_vector_row(char const* workload,
                                           char const* path,
                                           b::size_type input,
                                           small_vector_t const& v,
                                           chain_alloc_t const& ca,
                                           b::size_type elapsed_ns,
                                           b::size_type extra_checksum = 0)
    noexcept {
  auto payload = b::checked_mul(v.size(), sizeof(int), "small_vector payload");
  auto r = b::make_row("ogi", "small_vector", workload, path, input, v.size(),
                       payload, elapsed_ns,
                       checksum_small_vector(v) ^ extra_checksum);
  fill_chain_allocator_stats(r, ca);
  return r;
}

static b::metric_row make_flat_map_row(char const* workload, char const* path,
                                       b::size_type input, flat_map_t const& fm,
                                       chain_alloc_t const& ca,
                                       b::size_type elapsed_ns,
                                       b::size_type extra_checksum = 0)
    noexcept {
  auto payload = b::checked_mul(fm.size(), sizeof(typename flat_map_t::entry_t),
                                "flat_map payload");
  auto r = b::make_row("ogi", "flat_map", workload, path, input, fm.size(),
                       payload, elapsed_ns,
                       checksum_flat_map(fm) ^ extra_checksum);
  fill_chain_allocator_stats(r, ca);
  return r;
}

static b::metric_row make_hash_map_row(char const* workload, char const* path,
                                       b::size_type input, hash_map_t const& hm,
                                       counting_page_allocator const& pa,
                                       b::size_type elapsed_ns,
                                       b::size_type extra_checksum = 0)
    noexcept {
  auto payload = b::checked_mul(hm.size(), sizeof(typename hash_map_t::entry_t),
                                "hash_map payload");
  auto r = b::make_row("ogi", "hash_map", workload, path, input, hm.size(),
                       payload, elapsed_ns,
                       checksum_hash_map(hm) ^ extra_checksum);
  fill_hash_allocator_stats(r, pa);
  return r;
}

static void bench_ogi_chain_append(b::bench_inputs const& inputs) {
  auto count = inputs.append_n;
  chain_env env;
  int_chain_t c{env.ca};

  auto start = b::now_ns();
  c.reserve(count);
  c.append_range(inputs.append_values, count);
  auto elapsed = b::now_ns() - start;

  b::print_row(make_chain_row("append_heavy", "reserve_append_range", count,
                              c, env.ca, elapsed));
}

static void bench_ogi_chain_random_insert(b::bench_inputs const& inputs) {
  auto count = inputs.random_insert_n;
  chain_env env;
  int_chain_t c{env.ca};

  auto start = b::now_ns();
  for (b::size_type i = 0; i < count; ++i) {
    auto const& op = inputs.random_insert_ops[i];
    if (op.position > c.size()) abort();
    auto it = op.position == c.size() ? c.end() : c.iter_at(op.position);
    c.emplace(it, op.value);
  }
  auto elapsed = b::now_ns() - start;

  b::print_row(make_chain_row("random_insert", "iter_at_emplace", count, c,
                              env.ca, elapsed));
}

static void bench_ogi_chain_erase_fragmentation(
    b::bench_inputs const& inputs) {
  auto count = inputs.erase_n;
  chain_env env;
  int_chain_t c{env.ca};
  b::size_type erased_checksum = 0;

  c.reserve(count);
  c.append_range(inputs.erase_initial_values, count);

  auto start = b::now_ns();
  for (b::size_type i = 0; i < inputs.erase_op_count; ++i) {
    auto pos = inputs.erase_ops[i].position;
    if (pos >= c.size()) abort();
    auto it = c.iter_at(pos);
    erased_checksum = b::mix_checksum(erased_checksum, b::int_token(*it));
    c.erase(it);
  }
  auto elapsed = b::now_ns() - start;
  b::print_row(make_chain_row("erase_heavy", "chain_fragmentation_pre_trim",
                              count, c, env.ca, elapsed, erased_checksum));

  start = b::now_ns();
  c.trim();
  c.consolidate();
  elapsed = b::now_ns() - start;
  b::print_row(make_chain_row("erase_heavy",
                              "chain_fragmentation_post_trim_consolidate",
                              count, c, env.ca, elapsed, erased_checksum));
}

static void bench_ogi_allocator_direct_sub_min(b::bench_inputs const& inputs) {
  chain_env env;
  auto request = static_cast<chain_alloc_t::size_type>(b::checked_mul(
      static_cast<b::size_type>(page_alloc_t::page_size), inputs.scale,
      "allocator-direct sub-min request"));
  auto tiny = static_cast<chain_alloc_t::size_type>(
      chain_alloc_t::min_hole_size - 1);
  auto offset_in_page = static_cast<chain_alloc_t::size_type>(
      chain_alloc_t::min_hole_size * 2);

  auto start = b::now_ns();
  auto seg = env.ca.allocate(request);
  b::size_type checksum = static_cast<b::size_type>(seg.count);
  for (b::size_type i = 0; i < inputs.scale; ++i) {
    auto page_offset = b::checked_mul(
        i, static_cast<b::size_type>(page_alloc_t::page_size),
        "allocator-direct sub-min page offset");
    auto offset = static_cast<chain_alloc_t::size_type>(b::checked_add(
        page_offset, static_cast<b::size_type>(offset_in_page),
        "allocator-direct sub-min offset"));
    env.ca.deallocate(seg.data + offset, tiny);
    checksum = b::mix_checksum(checksum, i);
    checksum = b::mix_checksum(checksum, static_cast<b::size_type>(tiny));
  }
  auto elapsed = b::now_ns() - start;

  auto waste = b::checked_mul(inputs.scale, static_cast<b::size_type>(tiny),
                              "allocator-direct sub-min waste");
  auto payload = b::checked_sub(static_cast<b::size_type>(seg.count), waste,
                                "allocator-direct payload");
  auto r = b::make_row("ogi", "chain_allocator", "erase_heavy",
                       "allocator_direct_sub_min",
                       static_cast<b::size_type>(seg.count), payload, payload,
                       elapsed, checksum);
  fill_chain_allocator_stats(r, env.ca);
  b::print_row(r);
}

static void bench_ogi_allocator_direct_free_holes(
    b::bench_inputs const& inputs) {
  chain_env env;
  auto page_bytes = static_cast<b::size_type>(page_alloc_t::page_size);
  auto request = static_cast<chain_alloc_t::size_type>(
      b::checked_mul(page_bytes, inputs.scale,
                     "allocator-direct free-hole request"));
  auto hole_size = static_cast<chain_alloc_t::size_type>(
      chain_alloc_t::min_hole_size * 2);
  auto first_offset = static_cast<b::size_type>(hole_size);
  auto stride = b::checked_mul(static_cast<b::size_type>(hole_size),
                               b::size_type{4},
                               "allocator-direct free-hole stride");
  auto holes_per_page = b::size_type{1};
  if (page_bytes > first_offset + static_cast<b::size_type>(hole_size)) {
    holes_per_page = b::checked_add(
        b::checked_sub(page_bytes,
                       b::checked_add(first_offset,
                                      static_cast<b::size_type>(hole_size),
                                      "allocator-direct free-hole span"),
                       "allocator-direct free-hole room") /
            stride,
        b::size_type{1}, "allocator-direct free-hole count");
  }
  if (holes_per_page > 64) holes_per_page = 64;
  auto hole_count = b::checked_mul(holes_per_page, inputs.scale,
                                   "allocator-direct free-hole total count");
  auto* probes = static_cast<chain_alloc_t::segment*>(b::checked_malloc(
      b::checked_mul(sizeof(chain_alloc_t::segment), hole_count,
                     "allocator-direct free-hole probes")));

  auto start = b::now_ns();
  auto seg = env.ca.allocate(request);
  b::size_type checksum = static_cast<b::size_type>(seg.count);
  for (b::size_type page = 0; page < inputs.scale; ++page) {
    auto page_base = b::checked_mul(page, page_bytes,
                                    "allocator-direct free-hole page base");
    for (b::size_type h = 0; h < holes_per_page; ++h) {
      auto offset = b::checked_add(
          page_base, b::checked_add(first_offset, b::checked_mul(h, stride,
                                                                 "allocator-direct free-hole local offset"),
                                    "allocator-direct free-hole offset"),
          "allocator-direct free-hole global offset");
      env.ca.deallocate(seg.data + static_cast<chain_alloc_t::size_type>(offset),
                        hole_size);
      checksum = b::mix_checksum(checksum, h + page * holes_per_page);
    }
  }

  for (b::size_type i = 0; i < hole_count; ++i) {
    probes[i] = env.ca.allocate(hole_size);
    checksum = b::mix_checksum(checksum,
                               static_cast<b::size_type>(probes[i].count));
  }
  for (b::size_type i = 0; i < hole_count; ++i)
    env.ca.deallocate(probes[i].data, probes[i].count);
  auto elapsed = b::now_ns() - start;

  auto hole_bytes = b::checked_mul(hole_count,
                                   static_cast<b::size_type>(hole_size),
                                   "allocator-direct free-hole bytes");
  auto payload = b::checked_sub(static_cast<b::size_type>(seg.count),
                                hole_bytes,
                                "allocator-direct free-hole payload");
  auto r = b::make_row("ogi", "chain_allocator", "erase_heavy",
                       "allocator_direct_free_holes",
                       static_cast<b::size_type>(seg.count), payload, payload,
                       elapsed, checksum);
  fill_chain_allocator_stats(r, env.ca);
  b::print_row(r);
  free(probes);
}

static void bench_ogi_chain_mutate_index(b::bench_inputs const& inputs) {
  auto count = inputs.mutate_n;
  chain_env env;
  int_chain_t c{env.ca};
  b::size_type observed = 0;

  auto start = b::now_ns();
  for (b::size_type i = 0; i < count; ++i) {
    c.push_front(inputs.mutate_values[i]);
    observed = b::mix_checksum(observed, b::int_token(c.at(c.size() / 2)));
  }
  auto elapsed = b::now_ns() - start;

  b::print_row(make_chain_row("mixed_mutate_then_index", "push_front_at_middle",
                              count, c, env.ca, elapsed, observed));
}

static void bench_ogi_chain_many_small(b::bench_inputs const& inputs) {
  chain_env env;
  auto containers = inputs.small_container_n;
  auto bytes = b::checked_mul(sizeof(int_chain_t), containers,
                              "many-small chain object array");
  auto* raw = static_cast<int_chain_t*>(b::checked_malloc(bytes));
  b::size_type checksum = 0;

  auto start = b::now_ns();
  for (b::size_type i = 0; i < containers; ++i) {
    ::new (static_cast<void*>(raw + i)) int_chain_t{env.ca};
    for (b::size_type j = 0; j < b::small_container_size; ++j) {
      auto value = b::make_value(i * b::small_container_size + j,
                                 inputs.seed);
      raw[i].push_back(value);
      checksum = b::mix_checksum(checksum, b::int_token(value));
    }
  }
  auto elapsed = b::now_ns() - start;

  auto final = b::checked_mul(containers, b::small_container_size,
                              "many-small chain final");
  auto r = b::make_row("ogi", "chain", "many_small_container",
                       "shared_chain_allocator", final, final,
                       b::checked_mul(final, sizeof(int),
                                      "many-small chain payload"),
                       elapsed, checksum);

  b::size_type pieces = 0;
  b::size_type nodes = 0;
  for (b::size_type i = 0; i < containers; ++i) {
    auto stats = raw[i].debug_storage_stats_snapshot();
    if (!stats.committed_blocks_representable ||
        !stats.reserved_blocks_representable ||
        !stats.free_interval_metadata_valid) {
      fprintf(stderr, "small-chain storage stats observed impossible metadata\n");
      abort();
    }
    b::add_into(pieces, stats.live_piece_count, "many-small chain pieces");
    b::add_into(nodes, stats.live_rope_node_count, "many-small chain nodes");
  }
  r.live_piece_count = b::some(pieces);
  r.live_rope_node_count = b::some(nodes);
  fill_chain_allocator_stats(r, env.ca);
  b::print_row(r);

  for (b::size_type i = 0; i < containers; ++i) raw[i].~int_chain_t();
  free(raw);
}

static void bench_ogi_chain_rows(b::bench_inputs const& inputs) {
  bench_ogi_chain_append(inputs);
  bench_ogi_chain_random_insert(inputs);
  bench_ogi_chain_erase_fragmentation(inputs);
  bench_ogi_allocator_direct_sub_min(inputs);
  bench_ogi_allocator_direct_free_holes(inputs);
  bench_ogi_chain_mutate_index(inputs);
  bench_ogi_chain_many_small(inputs);
}

static void bench_ogi_small_vector_rows(b::bench_inputs const& inputs) {
  {
    auto count = inputs.append_n;
    chain_env env;
    small_vector_t v{env.ca};
    auto start = b::now_ns();
    v.reserve(static_cast<small_vector_t::size_type>(count));
    for (b::size_type i = 0; i < count; ++i)
      v.push_back(inputs.append_values[i]);
    auto elapsed = b::now_ns() - start;
    b::print_row(make_small_vector_row("append_heavy", "reserve_push_back",
                                       count, v, env.ca, elapsed));
  }
  {
    auto count = inputs.random_insert_n;
    chain_env env;
    small_vector_t v{env.ca};
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto const& op = inputs.random_insert_ops[i];
      if (op.position > v.size()) abort();
      v.emplace(v.begin() + static_cast<small_vector_t::size_type>(op.position),
                op.value);
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_small_vector_row("random_insert", "emplace_at", count,
                                       v, env.ca, elapsed));
  }
  {
    auto count = inputs.erase_n;
    chain_env env;
    small_vector_t v{env.ca};
    v.reserve(static_cast<small_vector_t::size_type>(count));
    for (b::size_type i = 0; i < count; ++i)
      v.push_back(inputs.erase_initial_values[i]);
    b::size_type erased_checksum = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < inputs.erase_op_count; ++i) {
      auto pos = inputs.erase_ops[i].position;
      if (pos >= v.size()) abort();
      erased_checksum = b::mix_checksum(
          erased_checksum,
          b::int_token(v[static_cast<small_vector_t::size_type>(pos)]));
      v.erase(v.begin() + static_cast<small_vector_t::size_type>(pos));
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_small_vector_row("erase_heavy", "interior_erase", count,
                                       v, env.ca, elapsed, erased_checksum));
  }
  {
    auto count = inputs.mutate_n;
    chain_env env;
    small_vector_t v{env.ca};
    b::size_type observed = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      v.emplace(v.begin(), inputs.mutate_values[i]);
      observed = b::mix_checksum(
          observed, b::int_token(v[static_cast<small_vector_t::size_type>(
                        static_cast<b::size_type>(v.size()) / 2)]));
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_small_vector_row("mixed_mutate_then_index",
                                       "insert_front_read_middle", count, v,
                                       env.ca, elapsed, observed));
  }
  {
    chain_env env;
    auto containers = inputs.small_container_n;
    auto bytes = b::checked_mul(sizeof(small_vector_t), containers,
                                "many-small small_vector object array");
    auto* raw = static_cast<small_vector_t*>(b::checked_malloc(bytes));
    b::size_type checksum = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < containers; ++i) {
      ::new (static_cast<void*>(raw + i)) small_vector_t{env.ca};
      raw[i].reserve(
          static_cast<small_vector_t::size_type>(b::small_container_size));
      for (b::size_type j = 0; j < b::small_container_size; ++j) {
        auto value = b::make_value(i * b::small_container_size + j,
                                   inputs.seed);
        raw[i].push_back(value);
        checksum = b::mix_checksum(checksum, b::int_token(value));
      }
    }
    auto elapsed = b::now_ns() - start;
    auto final = b::checked_mul(containers, b::small_container_size,
                                "many-small small_vector final");
    auto r = b::make_row("ogi", "small_vector", "many_small_container",
                         "shared_chain_allocator", final, final,
                         b::checked_mul(final, sizeof(int),
                                        "many-small small_vector payload"),
                         elapsed, checksum);
    fill_chain_allocator_stats(r, env.ca);
    b::print_row(r);
    for (b::size_type i = 0; i < containers; ++i) raw[i].~small_vector_t();
    free(raw);
  }
}

static void bench_ogi_flat_map_rows(b::bench_inputs const& inputs) {
  auto count = inputs.map_n;
  {
    auto* entries = make_ogi_entries(inputs.map_sorted_entries, count);
    chain_env env;
    auto input = m::span<const map_entry_t>{entries, count};
    auto start = b::now_ns();
    auto fm = flat_map_t::from_sorted_unique(env.ca, input);
    auto elapsed = b::now_ns() - start;
    b::print_row(make_flat_map_row("append_heavy", "from_sorted_unique",
                                   count, fm, env.ca, elapsed));
    free(entries);
  }
  {
    chain_env env;
    flat_map_t fm{env.ca};
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_random_entries[i];
      fm.insert(e.key, e.value);
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_flat_map_row("random_insert", "insert_random_keys",
                                   count, fm, env.ca, elapsed));
  }
  {
    chain_env env;
    flat_map_t fm{env.ca};
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_sorted_entries[i];
      fm.insert(e.key, e.value);
    }
    b::size_type erased_checksum = 0;
    auto start = b::now_ns();
    for (b::size_type i = 1; i < count; i += 3) {
      int key = static_cast<int>(i);
      auto it = fm.find(key);
      if (!(it == fm.end()))
        erased_checksum = b::mix_checksum(erased_checksum,
                                          b::int_token(it->second));
      fm.erase(key);
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_flat_map_row("erase_heavy", "erase_by_key", count, fm,
                                   env.ca, elapsed, erased_checksum));
  }
  {
    chain_env env;
    flat_map_t fm{env.ca};
    b::size_type observed = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_mixed_entries[i];
      fm.insert(e.key, e.value);
      if (!fm.empty()) {
        auto it = fm.begin();
        auto mid = fm.size() / 2;
        for (b::size_type j = 0; j < mid; ++j) ++it;
        observed = b::mix_checksum(observed, b::int_token(it->first));
        observed = b::mix_checksum(observed, b::int_token(it->second));
      }
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_flat_map_row("mixed_mutate_then_index",
                                   "insert_read_middle", count, fm, env.ca,
                                   elapsed, observed));
  }
  {
    chain_env env;
    auto containers = inputs.small_container_n;
    auto bytes = b::checked_mul(sizeof(flat_map_t), containers,
                                "many-small flat_map object array");
    auto* raw = static_cast<flat_map_t*>(b::checked_malloc(bytes));
    b::size_type checksum = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < containers; ++i) {
      ::new (static_cast<void*>(raw + i)) flat_map_t{env.ca};
      for (b::size_type j = 0; j < b::small_container_size; ++j) {
        int key = static_cast<int>(j);
        int value = static_cast<int>(i * b::small_container_size + j);
        raw[i].insert(key, value);
        checksum = b::mix_checksum(checksum, b::int_token(key));
        checksum = b::mix_checksum(checksum, b::int_token(value));
      }
    }
    auto elapsed = b::now_ns() - start;
    auto final = b::checked_mul(containers, b::small_container_size,
                                "many-small flat_map final");
    auto r = b::make_row("ogi", "flat_map", "many_small_container",
                         "shared_chain_allocator", final, final,
                         b::checked_mul(final,
                                        sizeof(typename flat_map_t::entry_t),
                                        "many-small flat_map payload"),
                         elapsed, checksum);
    fill_chain_allocator_stats(r, env.ca);
    b::print_row(r);
    for (b::size_type i = 0; i < containers; ++i) raw[i].~flat_map_t();
    free(raw);
  }
}

static void bench_ogi_hash_map_rows(b::bench_inputs const& inputs) {
  auto count = inputs.map_n;
  {
    hash_env env;
    hash_map_t hm{env.counted_pa};
    auto start = b::now_ns();
    hm.reserve(count);
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_sorted_entries[i];
      hm.insert(e.key, e.value);
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_hash_map_row("append_heavy", "reserve_insert", count,
                                   hm, env.counted_pa, elapsed));
  }
  {
    hash_env env;
    hash_map_t hm{env.counted_pa};
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_random_entries[i];
      hm.insert(e.key, e.value);
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_hash_map_row("random_insert", "insert_random_keys",
                                   count, hm, env.counted_pa, elapsed));
  }
  {
    hash_env env;
    hash_map_t hm{env.counted_pa};
    hm.reserve(count);
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_sorted_entries[i];
      hm.insert(e.key, e.value);
    }
    b::size_type erased_checksum = 0;
    auto start = b::now_ns();
    for (b::size_type i = 1; i < count; i += 3) {
      int key = static_cast<int>(i);
      auto it = hm.find(key);
      if (!(it == hm.end()))
        erased_checksum = b::mix_checksum(erased_checksum,
                                          b::int_token(it->second));
      hm.erase(key);
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_hash_map_row("erase_heavy", "erase_by_key", count, hm,
                                   env.counted_pa, elapsed, erased_checksum));
  }
  {
    hash_env env;
    hash_map_t hm{env.counted_pa};
    b::size_type observed = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < count; ++i) {
      auto e = inputs.map_mixed_entries[i];
      hm.insert(e.key, e.value);
      auto it = hm.find(e.key);
      if (!(it == hm.end()))
        observed = b::mix_checksum(observed, b::int_token(it->second));
    }
    auto elapsed = b::now_ns() - start;
    b::print_row(make_hash_map_row("mixed_mutate_then_index", "insert_find",
                                   count, hm, env.counted_pa, elapsed,
                                   observed));
  }
  {
    hash_env env;
    auto containers = inputs.small_container_n;
    auto bytes = b::checked_mul(sizeof(hash_map_t), containers,
                                "many-small hash_map object array");
    auto* raw = static_cast<hash_map_t*>(b::checked_malloc(bytes));
    b::size_type checksum = 0;
    auto start = b::now_ns();
    for (b::size_type i = 0; i < containers; ++i) {
      ::new (static_cast<void*>(raw + i)) hash_map_t{env.counted_pa};
      raw[i].reserve(b::small_container_size);
      for (b::size_type j = 0; j < b::small_container_size; ++j) {
        int key = static_cast<int>(j);
        int value = static_cast<int>(i * b::small_container_size + j);
        raw[i].insert(key, value);
        checksum = b::mix_checksum(checksum, b::int_token(key));
        checksum = b::mix_checksum(checksum, b::int_token(value));
      }
    }
    auto elapsed = b::now_ns() - start;
    auto final = b::checked_mul(containers, b::small_container_size,
                                "many-small hash_map final");
    auto r = b::make_row("ogi", "hash_map", "many_small_container",
                         "shared_page_allocator", final, final,
                         b::checked_mul(final,
                                        sizeof(typename hash_map_t::entry_t),
                                        "many-small hash_map payload"),
                         elapsed, checksum);
    fill_hash_allocator_stats(r, env.counted_pa);
    b::print_row(r);
    for (b::size_type i = 0; i < containers; ++i) raw[i].~hash_map_t();
    free(raw);
  }
}

static void print_usage(char const* argv0) noexcept {
  printf("usage: %s [--seed=N] [--scale=N] "
         "[--baseline-hash={std|external}]\n",
         argv0);
  printf("Manual allocator/container baseline benchmark. The external "
         "SwissTable-class hash baseline is intentionally not linked by "
         "default and is deferred to the hash-map SIMD plan.\n");
}

enum class parse_result { run, help, error };

static parse_result parse_args(int argc, char** argv,
                               b::bench_options& options) noexcept {
  for (int i = 1; i < argc; ++i) {
    char const* arg = argv[i];
    if (b::starts_with(arg, "--seed=")) {
      if (!b::parse_size_arg(arg + 7, options.seed)) {
        fprintf(stderr, "invalid --seed value: %s\n", arg + 7);
        return parse_result::error;
      }
    } else if (b::starts_with(arg, "--scale=")) {
      if (!b::parse_size_arg(arg + 8, options.scale) || options.scale == 0) {
        fprintf(stderr, "invalid --scale value: %s\n", arg + 8);
        return parse_result::error;
      }
    } else if (b::starts_with(arg, "--baseline-hash=")) {
      char const* value = arg + 16;
      if (value[0] == 's' && value[1] == 't' && value[2] == 'd' &&
          value[3] == 0) {
        options.request_external_hash = false;
      } else if (value[0] == 'e' && value[1] == 'x' && value[2] == 't' &&
                 value[3] == 'e' && value[4] == 'r' && value[5] == 'n' &&
                 value[6] == 'a' && value[7] == 'l' && value[8] == 0) {
        options.request_external_hash = true;
      } else {
        fprintf(stderr, "invalid --baseline-hash value: %s\n", value);
        return parse_result::error;
      }
    } else if (arg[0] == '-' && arg[1] == '-' && arg[2] == 'h' &&
               arg[3] == 'e' && arg[4] == 'l' && arg[5] == 'p' &&
               arg[6] == 0) {
      print_usage(argv[0]);
      return parse_result::help;
    } else {
      fprintf(stderr, "unknown argument: %s\n", arg);
      print_usage(argv[0]);
      return parse_result::error;
    }
  }
  return parse_result::run;
}

static void print_banner(b::bench_options const& options,
                         b::bench_inputs const& inputs) noexcept {
  printf("# OGI_CONTAINER_OBSERVABILITY=%d\n", OGI_CONTAINER_OBSERVABILITY);
#if OGI_CHAIN_ALLOCATOR_DEBUG
  printf("# OGI_CHAIN_ALLOCATOR_DEBUG=1\n");
#else
  printf("# OGI_CHAIN_ALLOCATOR_DEBUG=0\n");
#endif
  printf("# seed=%zu scale=%zu\n", options.seed, options.scale);
  printf("# counts append=%zu random_insert=%zu erase=%zu mutate_index=%zu "
         "map=%zu many_small=%zux%zu\n",
         inputs.append_n, inputs.random_insert_n, inputs.erase_n,
         inputs.mutate_n, inputs.map_n, inputs.small_container_n,
         b::small_container_size);
  if (options.request_external_hash) {
#if OGI_BENCH_BASELINE_HASH_HAS_EXTERNAL
    printf("# --baseline-hash=external requested and an external hash "
           "backend is compiled in.\n");
#else
    printf("# --baseline-hash=external requested, but no "
           "OGI_BENCH_BASELINE_HASH external backend is compiled; "
           "SwissTable-class comparison is deferred to "
           "PLAN-ALLOC-HASHMAP-SIMD.md. Continuing with "
           "std::unordered_map.\n");
#endif
  } else {
    printf("# hash baseline: std::unordered_map (use --baseline-hash=external "
           "to request the deferred SwissTable-class comparison).\n");
  }
  printf("# std and pmr baselines print n/a for ogi allocator columns; "
         "ogi chain-backed rows report chain_allocator snapshots, and ogi "
         "hash_map rows report page-allocator live bytes with free-hole "
         "columns set to 0.\n");
}

static void run_all(b::bench_options const& options,
                    b::bench_inputs const& inputs) {
  print_banner(options, inputs);
  b::print_header();

  b::run_std_baseline_rows(inputs);
  bench_ogi_chain_rows(inputs);
  bench_ogi_small_vector_rows(inputs);
  bench_ogi_flat_map_rows(inputs);
  bench_ogi_hash_map_rows(inputs);
}

}  // namespace

int main(int argc, char** argv) {
  b::bench_options options;
  auto parsed = parse_args(argc, argv, options);
  if (parsed == parse_result::help) return EXIT_SUCCESS;
  if (parsed == parse_result::error) return EXIT_FAILURE;

  b::bench_inputs inputs;
  b::init_bench_inputs(options, inputs);
  run_all(options, inputs);
  b::destroy_bench_inputs(inputs);
  return EXIT_SUCCESS;
}
