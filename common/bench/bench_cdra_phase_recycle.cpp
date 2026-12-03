#ifndef OGI_CDRA_PHASE_RECYCLE
#define OGI_CDRA_PHASE_RECYCLE 0
#endif

// Reuse the established 4 GiB arena, CDRA controls, and recovery probes.  The
// embedded entry point is renamed and never called.
#define main ogi_cdra_topology_embedded_main
#include "bench_cdra_topology.cpp"
#undef main

namespace {

using byte_builder = x::cdra_planned_builder<m::byte, cdra>;
using value_builder = x::cdra_planned_builder<bench_value, cdra>;
using phase_bump = m::bump_allocator<32>;

constexpr m::size_t phase_directory_capacity = 8;
constexpr m::size_t phase_value_count = 17;

static uint64_t phase_calibration_ticks{};
static m::size_t phase_calibration_ns{};

static uint64_t phase_now_ticks() noexcept {
  uint32_t low{};
  uint32_t high{};
  __asm__ __volatile__("lfence\n\trdtsc\n\tlfence"
                       : "=a"(low), "=d"(high)
                       :
                       : "memory");
  return (static_cast<uint64_t>(high) << 32) | low;
}

static bool phase_calibrate_clock() noexcept {
  constexpr m::size_t window_ns = 20 * 1000 * 1000;
  auto start_ns = now_ns();
  auto start_ticks = phase_now_ticks();
  m::size_t end_ns{};
  do {
    end_ns = now_ns();
  } while (end_ns - start_ns < window_ns);
  auto end_ticks = phase_now_ticks();
  phase_calibration_ticks = end_ticks - start_ticks;
  phase_calibration_ns = end_ns - start_ns;
  return phase_calibration_ticks != 0 && phase_calibration_ns != 0;
}

static m::size_t phase_ticks_to_ns(uint64_t ticks) noexcept {
  auto value = static_cast<long double>(ticks) *
               static_cast<long double>(phase_calibration_ns) /
               static_cast<long double>(phase_calibration_ticks);
  return value < 1 ? 1 : static_cast<m::size_t>(value);
}

struct phase_shape {
  m::size_t envelope_leaves{};
  unsigned envelope_order{};
  m::size_t live_leaves{};
};

static bool phase_shape_for(const char* scale, const char* occupancy,
                            phase_shape& out) noexcept {
  if (strings_equal(scale, "cache")) {
    out.envelope_leaves = 256;
    out.envelope_order = 8;
    if (strings_equal(occupancy, "half")) out.live_leaves = 128;
    else if (strings_equal(occupancy, "high")) out.live_leaves = 205;
    else return false;
    return true;
  }
  if (strings_equal(scale, "standard")) {
    out.envelope_leaves = 2048;
    out.envelope_order = 11;
    if (strings_equal(occupancy, "half")) out.live_leaves = 1024;
    else if (strings_equal(occupancy, "high")) out.live_leaves = 1639;
    else return false;
    return true;
  }
  return false;
}

static unsigned phase_floor_log2(m::size_t value) noexcept {
  unsigned result = 0;
  while (value > 1) {
    value >>= 1;
    ++result;
  }
  return result;
}

static m::size_t phase_coordinates(m::size_t leaves,
                                   x::cdra_region_id* output) noexcept {
  m::size_t count = 0;
  m::size_t cursor = 0;
  while (leaves != 0) {
    auto order = phase_floor_log2(leaves);
    output[count++] = {order, cursor >> order};
    auto piece = m::size_t{1} << order;
    cursor += piece;
    leaves -= piece;
  }
  return count;
}

static uint64_t phase_hash_bytes(const void* storage, m::size_t bytes) noexcept {
  auto* data = static_cast<const unsigned char*>(storage);
  uint64_t hash = 1469598103934665603ULL;
  for (m::size_t index = 0; index < bytes; ++index) {
    hash ^= data[index];
    hash *= 1099511628211ULL;
  }
  return hash;
}

struct phase_metrics {
  metrics common{};
  m::size_t envelope_leaves{};
  m::size_t live_leaves{};
  m::size_t segment_count{};
  m::size_t inner_cycles{};
  m::size_t recycle_calls{};
  m::size_t peak_reserved_bytes{};
  m::size_t peak_live_bytes{};
  m::size_t reserved_per_live_milli{};
  m::size_t directory_bytes{};
  m::size_t allocator_bytes{sizeof(cdra)};
  m::size_t builder_bytes{};
  m::size_t bump_bytes{};
  m::size_t operation_constructors{};
  m::size_t operation_copy_moves{};
  m::size_t operation_destructors{};
  m::size_t stable_address_failures{};
  m::size_t live_value_failures{};
  m::size_t global_mutation_failures{};
  m::size_t full_recovery{};
  m::size_t timer_boundaries{};
  uint64_t checksum{};
};

static m::size_t phase_delta(m::size_t after, m::size_t before) noexcept {
  return after >= before ? after - before : 0;
}

static void phase_record_lifetimes(phase_metrics& out,
                                   m::size_t constructors,
                                   m::size_t copies,
                                   m::size_t destructors) noexcept {
  out.operation_constructors =
      phase_delta(bench_value::direct_constructors, constructors);
  out.operation_copy_moves =
      phase_delta(bench_value::copy_move_constructors, copies);
  out.operation_destructors =
      phase_delta(bench_value::destructors, destructors);
}

template <bool WithFrontier>
static bool phase_finish(cdra_environment<WithFrontier>& environment,
                         x::cdra_region marker,
                         phase_metrics& out) noexcept {
  if (marker.data == nullptr || marker.data[0] != static_cast<m::byte>(0x5a)) {
    ++out.live_value_failures;
    return false;
  }
  if (!environment.allocator.release(marker)) return false;
  if (!finish_cdra(environment, out.common)) return false;
  out.full_recovery = out.common.full_recovery;
  return out.full_recovery != 0;
}

template <bool WithFrontier>
static x::cdra_region phase_marker(
    cdra_environment<WithFrontier>& environment) noexcept {
  auto marker =
      environment.allocator.try_claim_exact({0, cdra::leaf_count - 1});
  if (!marker) return {};
  marker->data[0] = static_cast<m::byte>(0x5a);
  return *marker;
}

static bool phase_commit_bytes(byte_builder& builder, m::size_t bytes,
                               m::byte*& first, phase_metrics& out,
                               m::size_t salt) noexcept {
  m::size_t committed = 0;
  while (committed < bytes) {
    auto chunk = builder.try_construction_chunk();
    if (!chunk || chunk->capacity == 0 || chunk->logical_offset != committed)
      return false;
    auto count = chunk->capacity;
    if (count > bytes - committed) count = bytes - committed;
    if (first == nullptr) first = chunk->data;
    chunk->data[0] = static_cast<m::byte>(salt & 0xffu);
    chunk->data[count - 1] = static_cast<m::byte>((salt ^ 0x5au) & 0xffu);
    out.checksum += static_cast<unsigned char>(chunk->data[0]);
    out.checksum += static_cast<unsigned char>(chunk->data[count - 1]);
    if (!builder.commit_constructed(count)) return false;
    committed += count;
  }
  return true;
}

#if OGI_CDRA_PHASE_RECYCLE
template <bool WithFrontier>
static bool phase_no_global_mutation_probe(
    cdra_environment<WithFrontier>& environment, phase_shape shape,
    phase_metrics& out) noexcept {
  x::cdra_region_id directory[phase_directory_capacity]{};
  byte_builder builder{};
  auto envelope_bytes = shape.envelope_leaves * leaf_bytes;
  if (!builder.initialize(environment.allocator, envelope_bytes, directory,
                          phase_directory_capacity))
    return false;
  m::byte* first = nullptr;
  if (!phase_commit_bytes(builder, leaf_bytes, first, out, 7)) return false;
  auto metadata_before =
      phase_hash_bytes(environment.metadata.data(), cdra::metadata_size);
  auto frontier_before =
      WithFrontier
          ? phase_hash_bytes(environment.frontier.data(), cdra::frontier_size)
          : uint64_t{};
  if (!builder.try_recycle()) return false;
  auto metadata_after =
      phase_hash_bytes(environment.metadata.data(), cdra::metadata_size);
  auto frontier_after =
      WithFrontier
          ? phase_hash_bytes(environment.frontier.data(), cdra::frontier_size)
          : uint64_t{};
  if (metadata_before != metadata_after || frontier_before != frontier_after)
    ++out.global_mutation_failures;
  return builder.try_release().has_value();
}
#endif

template <bool WithFrontier>
static bool phase_retained_bytes(phase_metrics& out, phase_shape shape,
                                 m::size_t reuse,
                                 m::size_t iterations) noexcept {
#if !OGI_CDRA_PHASE_RECYCLE
  (void)out;
  (void)shape;
  (void)reuse;
  (void)iterations;
  return false;
#else
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  auto marker = phase_marker(environment);
  if (!marker) return false;
  if (!phase_no_global_mutation_probe(environment, shape, out)) return false;
  auto before = environment.allocator.snapshot();
  auto phases = iterations / reuse;
  if (phases == 0) phases = 1;
  auto envelope_bytes = shape.envelope_leaves * leaf_bytes;
  auto live_bytes = shape.live_leaves * leaf_bytes;
  m::byte* stable = nullptr;

  compiler_memory_barrier();
  auto start = phase_now_ticks();
  for (m::size_t phase = 0; phase < phases; ++phase) {
    x::cdra_region_id directory[phase_directory_capacity]{};
    byte_builder builder{};
    if (!builder.initialize(environment.allocator, envelope_bytes, directory,
                            phase_directory_capacity) ||
        builder.segment_count() != 1)
      return false;
    for (m::size_t generation = 0; generation < reuse; ++generation) {
      m::byte* current = nullptr;
      if (!phase_commit_bytes(builder, live_bytes, current, out,
                              phase * reuse + generation))
        return false;
      if (stable == nullptr) stable = current;
      else if (stable != current) ++out.stable_address_failures;
      if (!builder.try_recycle()) return false;
      ++out.recycle_calls;
    }
    if (!builder.try_release()) return false;
  }
  auto elapsed = phase_now_ticks() - start;
  compiler_memory_barrier();

  out.common.elapsed_ns = elapsed;
  out.common.operations = phases;
  out.envelope_leaves = shape.envelope_leaves;
  out.live_leaves = shape.live_leaves;
  out.segment_count = 1;
  out.inner_cycles = phases * reuse;
  out.common.allocation_calls = phases;
  out.common.release_calls = phases;
  out.peak_reserved_bytes = envelope_bytes;
  out.peak_live_bytes = live_bytes;
  out.reserved_per_live_milli = envelope_bytes * 1000 / live_bytes;
  out.directory_bytes =
      phase_directory_capacity * sizeof(x::cdra_region_id);
  out.builder_bytes = sizeof(byte_builder);
  out.timer_boundaries = 2;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  return phase_finish(environment, marker, out);
#endif
}

template <bool WithFrontier>
static bool phase_rebuild_bytes(phase_metrics& out, phase_shape shape,
                                m::size_t reuse,
                                m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  auto marker = phase_marker(environment);
  if (!marker) return false;
  auto before = environment.allocator.snapshot();
  auto phases = iterations / reuse;
  if (phases == 0) phases = 1;
  auto live_bytes = shape.live_leaves * leaf_bytes;
  m::byte* stable = nullptr;
  m::size_t observed_segments = 0;

  compiler_memory_barrier();
  auto start = phase_now_ticks();
  for (m::size_t phase = 0; phase < phases; ++phase) {
    for (m::size_t generation = 0; generation < reuse; ++generation) {
      x::cdra_region_id directory[phase_directory_capacity]{};
      byte_builder builder{};
      if (!builder.initialize(environment.allocator, live_bytes, directory,
                              phase_directory_capacity))
        return false;
      observed_segments = builder.segment_count();
      m::byte* current = nullptr;
      if (!phase_commit_bytes(builder, live_bytes, current, out,
                              phase * reuse + generation))
        return false;
      if (stable == nullptr) stable = current;
      else if (stable != current) ++out.stable_address_failures;
      if (!builder.try_release()) return false;
    }
  }
  auto elapsed = phase_now_ticks() - start;
  compiler_memory_barrier();

  out.common.elapsed_ns = elapsed;
  out.common.operations = phases;
  out.envelope_leaves = shape.envelope_leaves;
  out.live_leaves = shape.live_leaves;
  out.segment_count = observed_segments;
  out.inner_cycles = phases * reuse;
  out.common.allocation_calls = out.inner_cycles;
  out.common.release_calls = out.inner_cycles;
  out.peak_reserved_bytes = live_bytes;
  out.peak_live_bytes = live_bytes;
  out.reserved_per_live_milli = 1000;
  out.directory_bytes =
      phase_directory_capacity * sizeof(x::cdra_region_id);
  out.builder_bytes = sizeof(byte_builder);
  out.timer_boundaries = 2;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  return phase_finish(environment, marker, out);
}

template <bool WithFrontier>
static bool phase_exact_bytes(phase_metrics& out, phase_shape shape,
                              m::size_t reuse,
                              m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  auto marker = phase_marker(environment);
  if (!marker) return false;
  auto before = environment.allocator.snapshot();
  auto phases = iterations / reuse;
  if (phases == 0) phases = 1;
  auto live_bytes = shape.live_leaves * leaf_bytes;
  x::cdra_region_id expected[phase_directory_capacity]{};
  auto count = phase_coordinates(shape.live_leaves, expected);
  if (count == 0 || count > phase_directory_capacity) return false;
  m::byte* stable = nullptr;

  compiler_memory_barrier();
  auto start = phase_now_ticks();
  for (m::size_t phase = 0; phase < phases; ++phase) {
    for (m::size_t generation = 0; generation < reuse; ++generation) {
      x::cdra_region_id directory[phase_directory_capacity]{};
      for (m::size_t segment = 0; segment < count; ++segment) {
        auto claimed = environment.allocator.try_claim_exact(expected[segment]);
        if (!claimed) return false;
        directory[segment] = expected[segment];
      }
      auto first = environment.allocator.address_of(directory[0]);
      if (!first) return false;
      if (stable == nullptr) stable = *first;
      else if (stable != *first) ++out.stable_address_failures;
      (*first)[0] = static_cast<m::byte>((phase + generation) & 0xffu);
      out.checksum += static_cast<unsigned char>((*first)[0]);
      x::cdra_composite_region composite{directory, count,
                                         phase_directory_capacity,
                                         shape.live_leaves, live_bytes};
      if (!environment.allocator.release_composite(composite)) return false;
    }
  }
  auto elapsed = phase_now_ticks() - start;
  compiler_memory_barrier();

  out.common.elapsed_ns = elapsed;
  out.common.operations = phases;
  out.envelope_leaves = shape.envelope_leaves;
  out.live_leaves = shape.live_leaves;
  out.segment_count = count;
  out.inner_cycles = phases * reuse;
  out.common.allocation_calls = out.inner_cycles;
  out.common.release_calls = out.inner_cycles;
  out.peak_reserved_bytes = live_bytes;
  out.peak_live_bytes = live_bytes;
  out.reserved_per_live_milli = 1000;
  out.directory_bytes =
      phase_directory_capacity * sizeof(x::cdra_region_id);
  out.timer_boundaries = 2;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  return phase_finish(environment, marker, out);
}

template <bool WithFrontier>
static bool phase_bump_bytes(phase_metrics& out, phase_shape shape,
                             m::size_t reuse,
                             m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  auto marker = phase_marker(environment);
  if (!marker) return false;
  auto before = environment.allocator.snapshot();
  auto phases = iterations / reuse;
  if (phases == 0) phases = 1;
  auto envelope_bytes = shape.envelope_leaves * leaf_bytes;
  auto live_bytes = shape.live_leaves * leaf_bytes;
  m::byte* stable = nullptr;

  compiler_memory_barrier();
  auto start = phase_now_ticks();
  for (m::size_t phase = 0; phase < phases; ++phase) {
    auto region =
        environment.allocator.try_claim_exact({shape.envelope_order, 0});
    if (!region || region->size != envelope_bytes) return false;
    phase_bump bump{m::writable_memory<32>{
        region->data, static_cast<phase_bump::size_type>(region->size)}};
    for (m::size_t generation = 0; generation < reuse; ++generation) {
      auto block = bump.allocate(static_cast<phase_bump::size_type>(live_bytes));
      if (block.data == nullptr || block.count != live_bytes) return false;
      if (stable == nullptr) stable = block.data;
      else if (stable != block.data) ++out.stable_address_failures;
      block.data[0] = static_cast<m::byte>((phase + generation) & 0xffu);
      block.data[live_bytes - 1] =
          static_cast<m::byte>((phase + generation + 0x5a) & 0xffu);
      out.checksum += static_cast<unsigned char>(block.data[0]);
      out.checksum += static_cast<unsigned char>(block.data[live_bytes - 1]);
      bump.reset();
      ++out.recycle_calls;
    }
    if (!environment.allocator.release(*region)) return false;
  }
  auto elapsed = phase_now_ticks() - start;
  compiler_memory_barrier();

  out.common.elapsed_ns = elapsed;
  out.common.operations = phases;
  out.envelope_leaves = shape.envelope_leaves;
  out.live_leaves = shape.live_leaves;
  out.segment_count = 1;
  out.inner_cycles = phases * reuse;
  out.common.allocation_calls = phases;
  out.common.release_calls = phases;
  out.peak_reserved_bytes = envelope_bytes;
  out.peak_live_bytes = live_bytes;
  out.reserved_per_live_milli = envelope_bytes * 1000 / live_bytes;
  out.bump_bytes = sizeof(phase_bump);
  out.timer_boundaries = 2;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  return phase_finish(environment, marker, out);
}

template <bool WithFrontier, bool Retained>
static bool phase_values(phase_metrics& out, phase_shape shape,
                         m::size_t reuse, m::size_t iterations) noexcept {
#if !OGI_CDRA_PHASE_RECYCLE
  if constexpr (Retained) {
    (void)out;
    (void)shape;
    (void)reuse;
    (void)iterations;
    return false;
  }
#endif
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  auto marker = phase_marker(environment);
  if (!marker) return false;
  auto before = environment.allocator.snapshot();
  auto phases = iterations / reuse;
  if (phases == 0) phases = 1;
  auto envelope_bytes = shape.envelope_leaves * leaf_bytes;
  auto planned_elements = envelope_bytes / sizeof(bench_value);
  bench_value* stable = nullptr;
  auto constructors = bench_value::direct_constructors;
  auto copies = bench_value::copy_move_constructors;
  auto destructors = bench_value::destructors;

  compiler_memory_barrier();
  auto start = phase_now_ticks();
  for (m::size_t phase = 0; phase < phases; ++phase) {
    if constexpr (Retained) {
#if OGI_CDRA_PHASE_RECYCLE
      x::cdra_region_id directory[phase_directory_capacity]{};
      value_builder builder{};
      if (!builder.initialize(environment.allocator, planned_elements,
                              directory, phase_directory_capacity))
        return false;
      for (m::size_t generation = 0; generation < reuse; ++generation) {
        bench_value* last = nullptr;
        for (m::size_t index = 0; index < phase_value_count; ++index) {
          auto value = builder.try_emplace_back(
              static_cast<int>(phase * reuse + generation + index));
          if (!value) return false;
          last = *value;
          if (index == 0) {
            if (stable == nullptr) stable = *value;
            else if (stable != *value) ++out.stable_address_failures;
          }
        }
        if (last == nullptr || last->value !=
                                   static_cast<int>(phase * reuse + generation +
                                                    phase_value_count - 1))
          ++out.live_value_failures;
        if (!builder.try_recycle()) return false;
        ++out.recycle_calls;
      }
      if (!builder.try_release()) return false;
#endif
    } else {
      for (m::size_t generation = 0; generation < reuse; ++generation) {
        x::cdra_region_id directory[phase_directory_capacity]{};
        value_builder builder{};
        if (!builder.initialize(environment.allocator, planned_elements,
                                directory, phase_directory_capacity))
          return false;
        bench_value* last = nullptr;
        for (m::size_t index = 0; index < phase_value_count; ++index) {
          auto value = builder.try_emplace_back(
              static_cast<int>(phase * reuse + generation + index));
          if (!value) return false;
          last = *value;
          if (index == 0) {
            if (stable == nullptr) stable = *value;
            else if (stable != *value) ++out.stable_address_failures;
          }
        }
        if (last == nullptr || last->value !=
                                   static_cast<int>(phase * reuse + generation +
                                                    phase_value_count - 1))
          ++out.live_value_failures;
        if (!builder.try_release()) return false;
      }
    }
  }
  auto elapsed = phase_now_ticks() - start;
  compiler_memory_barrier();

  out.common.elapsed_ns = elapsed;
  out.common.operations = phases;
  out.envelope_leaves = shape.envelope_leaves;
  out.live_leaves = 1;
  out.segment_count = 1;
  out.inner_cycles = phases * reuse;
  out.common.allocation_calls = Retained ? phases : out.inner_cycles;
  out.common.release_calls = Retained ? phases : out.inner_cycles;
  out.peak_reserved_bytes = envelope_bytes;
  out.peak_live_bytes = phase_value_count * sizeof(bench_value);
  out.reserved_per_live_milli =
      envelope_bytes * 1000 / out.peak_live_bytes;
  out.directory_bytes =
      phase_directory_capacity * sizeof(x::cdra_region_id);
  out.builder_bytes = sizeof(value_builder);
  out.timer_boundaries = 2;
  phase_record_lifetimes(out, constructors, copies, destructors);
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  return phase_finish(environment, marker, out);
}

static bool phase_dispatch(const char* variant, phase_shape shape,
                           m::size_t reuse, m::size_t iterations,
                           phase_metrics& out) noexcept {
  if (strings_equal(variant, "phase_packed"))
    return phase_retained_bytes<false>(out, shape, reuse, iterations);
  if (strings_equal(variant, "phase_frontier"))
    return phase_retained_bytes<true>(out, shape, reuse, iterations);
  if (strings_equal(variant, "rebuild_packed"))
    return phase_rebuild_bytes<false>(out, shape, reuse, iterations);
  if (strings_equal(variant, "rebuild_frontier"))
    return phase_rebuild_bytes<true>(out, shape, reuse, iterations);
  if (strings_equal(variant, "exact_packed"))
    return phase_exact_bytes<false>(out, shape, reuse, iterations);
  if (strings_equal(variant, "exact_frontier"))
    return phase_exact_bytes<true>(out, shape, reuse, iterations);
  if (strings_equal(variant, "bump_packed"))
    return phase_bump_bytes<false>(out, shape, reuse, iterations);
  if (strings_equal(variant, "bump_frontier"))
    return phase_bump_bytes<true>(out, shape, reuse, iterations);
  if (strings_equal(variant, "value_phase_packed"))
    return phase_values<false, true>(out, shape, reuse, iterations);
  if (strings_equal(variant, "value_phase_frontier"))
    return phase_values<true, true>(out, shape, reuse, iterations);
  if (strings_equal(variant, "value_rebuild_packed"))
    return phase_values<false, false>(out, shape, reuse, iterations);
  if (strings_equal(variant, "value_rebuild_frontier"))
    return phase_values<true, false>(out, shape, reuse, iterations);
  return false;
}

static const char* phase_workload(const char* variant) noexcept {
  return ::strncmp(variant, "value_", 6) == 0 ? "value" : "byte";
}

static void phase_print_header() noexcept {
  puts(
      "schema\tworkload\tscale\toccupancy\treuse\tvariant\toperations\t"
      "elapsed_ns\tenvelope_leaves\tlive_leaves\tsegment_count\t"
      "inner_cycles\tallocation_calls\trelease_calls\trecycle_calls\t"
      "peak_reserved_bytes\tpeak_live_bytes\treserved_per_live_milli\t"
      "plan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\t"
      "claim_preflight_nodes\tclaim_commit_nodes\t"
      "ownership_validation_nodes\trelease_parent_nodes\tsplit_operations\t"
      "coalesce_operations\tdirectory_bytes\tallocator_bytes\tbuilder_bytes\t"
      "bump_bytes\toperation_constructors\toperation_copy_moves\t"
      "operation_destructors\tstable_address_failures\tlive_value_failures\t"
      "global_mutation_failures\tfull_recovery\tchecksum\ttimer_boundaries");
}

static void phase_print_result(const char* variant, const char* scale,
                               const char* occupancy, m::size_t reuse,
                               const phase_metrics& out) noexcept {
  printf("cdra-phase-recycle-v1\t%s\t%s\t%s\t%zu\t%s",
         phase_workload(variant), scale, occupancy,
         static_cast<size_t>(reuse), variant);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.common.operations),
         static_cast<size_t>(out.common.elapsed_ns),
         static_cast<size_t>(out.envelope_leaves),
         static_cast<size_t>(out.live_leaves),
         static_cast<size_t>(out.segment_count),
         static_cast<size_t>(out.inner_cycles),
         static_cast<size_t>(out.common.allocation_calls),
         static_cast<size_t>(out.common.release_calls),
         static_cast<size_t>(out.recycle_calls));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.peak_reserved_bytes),
         static_cast<size_t>(out.peak_live_bytes),
         static_cast<size_t>(out.reserved_per_live_milli),
         static_cast<size_t>(out.common.plan_attempts),
         static_cast<size_t>(out.common.envelope_visited_nodes),
         static_cast<size_t>(out.common.fallback_visited_nodes),
         static_cast<size_t>(out.common.claim_preflight_nodes),
         static_cast<size_t>(out.common.claim_commit_nodes),
         static_cast<size_t>(out.common.ownership_validation_nodes),
         static_cast<size_t>(out.common.release_parent_nodes),
         static_cast<size_t>(out.common.split_operations),
         static_cast<size_t>(out.common.coalesce_operations));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.directory_bytes),
         static_cast<size_t>(out.allocator_bytes),
         static_cast<size_t>(out.builder_bytes),
         static_cast<size_t>(out.bump_bytes),
         static_cast<size_t>(out.operation_constructors),
         static_cast<size_t>(out.operation_copy_moves),
         static_cast<size_t>(out.operation_destructors),
         static_cast<size_t>(out.stable_address_failures),
         static_cast<size_t>(out.live_value_failures),
         static_cast<size_t>(out.global_mutation_failures));
  printf("\t%zu\t%llu\t%zu\n", static_cast<size_t>(out.full_recovery),
         static_cast<unsigned long long>(out.checksum),
         static_cast<size_t>(out.timer_boundaries));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strings_equal(argv[1], "--feature")) {
    printf("%d\n", OGI_CDRA_PHASE_RECYCLE ? 1 : 0);
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strings_equal(argv[1], "--layouts")) {
    printf("%zu\t%zu\t%zu\t%zu\t%zu\n", sizeof(cdra),
           sizeof(byte_builder), sizeof(phase_bump), sizeof(x::cdra_region),
           sizeof(x::cdra_composite_region));
    return EXIT_SUCCESS;
  }
  if (argc < 5 || argc > 6) {
    fprintf(stderr,
            "usage: %s VARIANT SCALE OCCUPANCY REUSE [ITERATIONS]\n",
            argv[0]);
    return EXIT_FAILURE;
  }
  phase_shape shape{};
  auto reuse = parse_size(argv[4]);
  auto iterations = argc == 6 ? parse_size(argv[5]) : m::size_t{256};
  if (!phase_shape_for(argv[2], argv[3], shape) || reuse == 0 ||
      iterations == 0 || !phase_calibrate_clock())
    return EXIT_FAILURE;

  bench_value::reset();
  phase_metrics out{};
  auto success = phase_dispatch(argv[1], shape, reuse, iterations, out);
  if (!success || out.common.operations == 0 || out.common.elapsed_ns == 0 ||
      out.timer_boundaries != 2 || out.operation_copy_moves != 0 ||
      out.operation_constructors != out.operation_destructors ||
      out.stable_address_failures != 0 || out.live_value_failures != 0 ||
      out.global_mutation_failures != 0 || out.full_recovery == 0 ||
      bench_value::copy_move_constructors != 0 ||
      bench_value::direct_constructors != bench_value::destructors) {
    fprintf(stderr, "CDRA phase-recycle benchmark invariant failure\n");
    return EXIT_FAILURE;
  }
  out.common.elapsed_ns = phase_ticks_to_ns(out.common.elapsed_ns);
  phase_print_header();
  phase_print_result(argv[1], argv[2], argv[3], reuse, out);
  return EXIT_SUCCESS;
}
