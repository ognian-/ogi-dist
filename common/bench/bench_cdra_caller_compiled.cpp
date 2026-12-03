#ifndef OGI_CDRA_CALLER_COMPILED
#define OGI_CDRA_CALLER_COMPILED 0
#endif

// Reuse the established arena, allocator controls, metrics, and recovery
// probes. The embedded entry point is not called.
#define main ogi_cdra_topology_embedded_main
#include "bench_cdra_topology.cpp"
#undef main

#include <ogi/chain.hpp>

namespace {

using compiled_builder = x::cdra_planned_builder<bench_value, cdra>;
using compiled_chain_allocator = m::chain_allocator<page_allocator>;

constexpr m::size_t compiled_directory_capacity = 8;
constexpr m::size_t compiled_live_values = 17;

static uint64_t compiled_calibration_ticks{};
static m::size_t compiled_calibration_ns{};

static uint64_t compiled_now_ticks() noexcept {
  uint32_t low{};
  uint32_t high{};
  __asm__ __volatile__("lfence\n\trdtsc\n\tlfence"
                       : "=a"(low), "=d"(high)
                       :
                       : "memory");
  return (static_cast<uint64_t>(high) << 32) | low;
}

static bool calibrate_compiled_clock() noexcept {
  constexpr m::size_t window_ns = 20 * 1000 * 1000;
  auto start_ns = now_ns();
  auto start_ticks = compiled_now_ticks();
  m::size_t end_ns{};
  do {
    end_ns = now_ns();
  } while (end_ns - start_ns < window_ns);
  auto end_ticks = compiled_now_ticks();
  compiled_calibration_ticks = end_ticks - start_ticks;
  compiled_calibration_ns = end_ns - start_ns;
  return compiled_calibration_ticks != 0 && compiled_calibration_ns != 0;
}

static m::size_t compiled_ticks_to_ns(uint64_t ticks) noexcept {
  auto value = static_cast<long double>(ticks) *
               static_cast<long double>(compiled_calibration_ns) /
               static_cast<long double>(compiled_calibration_ticks);
  return value < 1 ? 1 : static_cast<m::size_t>(value);
}

struct compiled_scale {
  m::size_t leaves{};
  unsigned envelope_order{};
};

static bool compiled_scale_for(const char* name,
                               compiled_scale& out) noexcept {
  if (strings_equal(name, "cache")) {
    out = {129, 8};
    return true;
  }
  if (strings_equal(name, "standard")) {
    out = {1025, 11};
    return true;
  }
  return false;
}

static unsigned compiled_floor_log2(m::size_t value) noexcept {
  unsigned result = 0;
  while (value > 1) {
    value >>= 1;
    ++result;
  }
  return result;
}

static m::size_t compiled_coordinates(
    x::cdra_region_id envelope, m::size_t leaves,
    x::cdra_region_id* output) noexcept {
  m::size_t count = 0;
  auto cursor = envelope.index << envelope.order;
  while (leaves != 0) {
    auto order = compiled_floor_log2(leaves);
    output[count++] = {order, cursor >> order};
    auto piece = m::size_t{1} << order;
    cursor += piece;
    leaves -= piece;
  }
  return count;
}

static m::size_t compiled_cycles(m::size_t iterations) noexcept {
  auto result = iterations / 8;
  return result == 0 ? 1 : result;
}

struct compiled_metrics {
  metrics common{};
  m::size_t leaf_count{};
  m::size_t segment_count{};
  m::size_t compile_calls{};
  m::size_t replay_calls{};
  m::size_t dynamic_calls{};
  m::size_t reject_calls{};
  m::size_t program_bytes{};
  m::size_t lease_bytes{};
  m::size_t allocator_bytes{sizeof(cdra)};
  m::size_t builder_bytes{sizeof(compiled_builder)};
  m::size_t operation_constructors{};
  m::size_t operation_copy_moves{};
  m::size_t operation_destructors{};
  m::size_t stable_address_failures{};
  m::size_t live_value_failures{};
  m::size_t rejection_mutations{};
  m::size_t full_recovery{};
  m::size_t timer_boundaries{};
  uint64_t checksum{};
};

static m::size_t compiled_delta(m::size_t after, m::size_t before) noexcept {
  return after >= before ? after - before : 0;
}

static void compiled_record_lifetimes(compiled_metrics& out,
                                      m::size_t constructors,
                                      m::size_t copies,
                                      m::size_t destructors) noexcept {
  out.operation_constructors = compiled_delta(
      bench_value::direct_constructors, constructors);
  out.operation_copy_moves = compiled_delta(
      bench_value::copy_move_constructors, copies);
  out.operation_destructors = compiled_delta(bench_value::destructors,
                                             destructors);
}

template <bool WithFrontier>
static bool compiled_finish(cdra_environment<WithFrontier>& environment,
                            compiled_metrics& out) noexcept {
  if (!finish_cdra(environment, out.common)) return false;
  out.full_recovery = out.common.full_recovery;
  return out.full_recovery != 0;
}

static bool compiled_ids_match(const x::cdra_region_id* lhs,
                               const x::cdra_region_id* rhs,
                               m::size_t count) noexcept {
  for (m::size_t i = 0; i < count; ++i)
    if (lhs[i] != rhs[i]) return false;
  return true;
}

static bool compiled_directory_is_clear(const x::cdra_region_id* directory,
                                        m::size_t capacity) noexcept {
  for (m::size_t i = 0; i < capacity; ++i)
    if (directory[i] != x::cdra_region_id{}) return false;
  return true;
}

enum class compiled_allocator_mode {
  replay,
  first,
  dynamic,
  exact,
  region,
};

template <bool WithFrontier, compiled_allocator_mode Mode>
static bool compiled_allocator_phase(compiled_metrics& out,
                                     compiled_scale scale,
                                     m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  out.leaf_count = scale.leaves;
  x::cdra_region_id expected[compiled_directory_capacity]{};
  x::cdra_region_id program_directory[compiled_directory_capacity]{};
  auto envelope = x::cdra_region_id{scale.envelope_order, 1};
  auto segment_count = compiled_coordinates(envelope, scale.leaves, expected);
  if (segment_count == 0 || segment_count > compiled_directory_capacity)
    return false;
  out.segment_count = segment_count;

  auto marker = environment.allocator.try_claim_exact({0, 0});
  if (!marker) return false;
  auto* live = ::new (static_cast<void*>(marker->data)) bench_value(0x5a17);
  auto* live_address = live;

#if OGI_CDRA_CALLER_COMPILED
  x::cdra_allocation_program program{};
  if constexpr (Mode == compiled_allocator_mode::replay) {
    auto result = environment.allocator.try_compile_allocation_program(
        envelope, scale.leaves, program_directory,
        compiled_directory_capacity);
    if (!result || !compiled_ids_match(program_directory, expected,
                                       segment_count))
      return false;
    program = *result;
    out.program_bytes = sizeof(program) +
                        segment_count * sizeof(x::cdra_region_id);
  }
#else
  if constexpr (Mode == compiled_allocator_mode::replay ||
                Mode == compiled_allocator_mode::first)
    return false;
#endif

  m::byte* stable[compiled_directory_capacity]{};
  for (m::size_t i = 0; i < segment_count; ++i) {
    auto address = environment.allocator.address_of(expected[i]);
    if (!address) return false;
    stable[i] = *address;
  }

  auto constructors = bench_value::direct_constructors;
  auto copies = bench_value::copy_move_constructors;
  auto destructors = bench_value::destructors;
  auto before = environment.allocator.snapshot();
  auto cycles = compiled_cycles(iterations);
  compiler_memory_barrier();
  auto start = compiled_now_ticks();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if constexpr (Mode == compiled_allocator_mode::region) {
      auto region = environment.allocator.try_claim_exact(expected[0]);
      if (!region || region->data != stable[0] ||
          !environment.allocator.release(*region))
        return false;
      ++out.dynamic_calls;
    } else {
      x::cdra_region_id lease[compiled_directory_capacity]{};
      m::expected<x::cdra_composite_region, x::cdra_errc> acquired =
          m::unexpected{x::cdra_errc::invalid_region};
#if OGI_CDRA_CALLER_COMPILED
      if constexpr (Mode == compiled_allocator_mode::replay) {
        acquired = environment.allocator.try_acquire_compiled(
            program, lease, compiled_directory_capacity);
        ++out.replay_calls;
      } else if constexpr (Mode == compiled_allocator_mode::first) {
        auto fresh = environment.allocator.try_compile_allocation_program(
            envelope, scale.leaves, program_directory,
            compiled_directory_capacity);
        if (!fresh) return false;
        acquired = environment.allocator.try_acquire_compiled(
            *fresh, lease, compiled_directory_capacity);
        ++out.compile_calls;
        ++out.replay_calls;
        out.program_bytes = sizeof(*fresh) +
                            segment_count * sizeof(x::cdra_region_id);
      } else
#endif
      if constexpr (Mode == compiled_allocator_mode::dynamic) {
        acquired = environment.allocator.try_acquire_composite(
            scale.leaves, lease, compiled_directory_capacity);
        ++out.dynamic_calls;
      } else if constexpr (Mode == compiled_allocator_mode::exact) {
        for (m::size_t i = 0; i < segment_count; ++i) {
          lease[i] = expected[i];
          auto claimed = environment.allocator.try_claim_exact(expected[i]);
          if (!claimed) return false;
        }
        acquired = x::cdra_composite_region{
            lease, segment_count, compiled_directory_capacity, scale.leaves,
            scale.leaves * leaf_bytes};
        ++out.dynamic_calls;
      }
      if (!acquired || acquired->segment_count != segment_count ||
          !compiled_ids_match(lease, expected, segment_count))
        return false;
      for (m::size_t i = 0; i < segment_count; ++i) {
        auto address = environment.allocator.address_of(lease[i]);
        if (!address || *address != stable[i])
          ++out.stable_address_failures;
      }
      if (!environment.allocator.release_composite(*acquired) ||
          !compiled_directory_is_clear(lease, compiled_directory_capacity))
        return false;
      out.lease_bytes = sizeof(x::cdra_composite_region) +
                        compiled_directory_capacity *
                            sizeof(x::cdra_region_id);
    }
    if (live != live_address) ++out.stable_address_failures;
    if (live->value != 0x5a17) ++out.live_value_failures;
    out.checksum += static_cast<uint64_t>(cycle) +
                    static_cast<uint64_t>(live->value);
  }
  out.common.elapsed_ns = compiled_now_ticks() - start;
  compiler_memory_barrier();
  out.timer_boundaries = 2;
  out.common.operations = cycles;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  compiled_record_lifetimes(out, constructors, copies, destructors);

#if OGI_CDRA_CALLER_COMPILED
  if constexpr (Mode == compiled_allocator_mode::replay ||
                Mode == compiled_allocator_mode::first) {
    if (!compiled_ids_match(program_directory, expected, segment_count))
      return false;
  }
#endif
  if (live->value != 0x5a17) return false;
  live->~bench_value();
  if (!environment.allocator.release(*marker)) return false;
  return compiled_finish(environment, out);
}

template <bool WithFrontier, bool Compiled>
static bool compiled_builder_phase(compiled_metrics& out,
                                   compiled_scale scale,
                                   m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  out.leaf_count = scale.leaves;
  x::cdra_region_id expected[compiled_directory_capacity]{};
  x::cdra_region_id program_directory[compiled_directory_capacity]{};
  auto envelope = x::cdra_region_id{scale.envelope_order, 1};
  auto segment_count = compiled_coordinates(envelope, scale.leaves, expected);
  out.segment_count = segment_count;
  auto element_count =
      (scale.leaves - 1) * elements_per_leaf + compiled_live_values;

  auto marker = environment.allocator.try_claim_exact({0, 0});
  if (!marker) return false;
  marker->data[0] = static_cast<m::byte>(0x6b);

#if OGI_CDRA_CALLER_COMPILED
  x::cdra_allocation_program program{};
  if constexpr (Compiled) {
    auto result = environment.allocator.try_compile_allocation_program(
        envelope, scale.leaves, program_directory,
        compiled_directory_capacity);
    if (!result) return false;
    program = *result;
    out.program_bytes = sizeof(program) +
                        segment_count * sizeof(x::cdra_region_id);
  }
#else
  if constexpr (Compiled) return false;
#endif

  auto expected_first = environment.allocator.address_of(expected[0]);
  if (!expected_first) return false;
  auto constructors = bench_value::direct_constructors;
  auto copies = bench_value::copy_move_constructors;
  auto destructors = bench_value::destructors;
  auto before = environment.allocator.snapshot();
  auto cycles = compiled_cycles(iterations);
  compiler_memory_barrier();
  auto start = compiled_now_ticks();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id lease[compiled_directory_capacity]{};
    compiled_builder builder{};
#if OGI_CDRA_CALLER_COMPILED
    if constexpr (Compiled) {
      if (!builder.initialize_compiled(environment.allocator, program,
                                       element_count, lease,
                                       compiled_directory_capacity))
        return false;
      ++out.replay_calls;
    } else
#endif
    {
      if (!builder.initialize(environment.allocator, element_count, lease,
                              compiled_directory_capacity))
        return false;
      ++out.dynamic_calls;
    }
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    for (m::size_t i = 0; i < compiled_live_values; ++i) {
      auto value = builder.try_emplace_back(static_cast<int>(cycle + i));
      if (!value) return false;
      if (first == nullptr) first = *value;
      last = *value;
    }
    if (!first || !last || reinterpret_cast<m::byte*>(first) !=
                               *expected_first ||
        first->value != static_cast<int>(cycle) ||
        last->value != static_cast<int>(cycle + compiled_live_values - 1))
      return false;
    out.checksum += static_cast<uint64_t>(first->value) +
                    static_cast<uint64_t>(last->value);
    if (!builder.try_release() ||
        !compiled_directory_is_clear(lease, compiled_directory_capacity))
      return false;
    if (marker->data[0] != static_cast<m::byte>(0x6b))
      ++out.live_value_failures;
    out.lease_bytes = sizeof(compiled_builder) +
                      compiled_directory_capacity * sizeof(x::cdra_region_id);
  }
  out.common.elapsed_ns = compiled_now_ticks() - start;
  compiler_memory_barrier();
  out.timer_boundaries = 2;
  out.common.operations = cycles;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  compiled_record_lifetimes(out, constructors, copies, destructors);
  if (!environment.allocator.release(*marker)) return false;
  return compiled_finish(environment, out);
}

template <bool WithFrontier, bool Compiled>
static bool compiled_reject_phase(compiled_metrics& out,
                                  compiled_scale scale,
                                  m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  out.leaf_count = scale.leaves;
  x::cdra_region_id expected[compiled_directory_capacity]{};
  x::cdra_region_id program_directory[compiled_directory_capacity]{};
  auto envelope = x::cdra_region_id{scale.envelope_order, 0};
  auto segment_count = compiled_coordinates(envelope, scale.leaves, expected);
  out.segment_count = segment_count;
#if OGI_CDRA_CALLER_COMPILED
  x::cdra_allocation_program program{};
  if constexpr (Compiled) {
    auto result = environment.allocator.try_compile_allocation_program(
        envelope, scale.leaves, program_directory,
        compiled_directory_capacity);
    if (!result) return false;
    program = *result;
    out.program_bytes = sizeof(program) +
                        segment_count * sizeof(x::cdra_region_id);
  }
#else
  if constexpr (Compiled) return false;
#endif

  x::cdra_region blockers[64]{};
  m::size_t blocker_count = 0;
  auto inner = environment.allocator.try_claim_exact(
      {scale.envelope_order - 1, 1});
  if (!inner) return false;
  blockers[blocker_count++] = *inner;
  for (unsigned order = scale.envelope_order; order < cdra::height; ++order) {
    auto outside = environment.allocator.try_claim_exact({order, 1});
    if (!outside) return false;
    blockers[blocker_count++] = *outside;
  }
  auto constrained = environment.allocator.snapshot();
  if (constrained.free_bytes != (scale.leaves - 1) * leaf_bytes)
    return false;

  aligned_buffer metadata_before{cdra::metadata_size,
                                 cdra::metadata_alignment};
  ::memcpy(metadata_before.data(), environment.metadata.data(),
           cdra::metadata_size);
  aligned_buffer frontier_before{WithFrontier ? cdra::frontier_size : 1,
                                 cdra::frontier_alignment};
  if constexpr (WithFrontier)
    ::memcpy(frontier_before.data(), environment.frontier.data(),
             cdra::frontier_size);

  auto before = environment.allocator.snapshot();
  auto cycles = compiled_cycles(iterations);
  compiler_memory_barrier();
  auto start = compiled_now_ticks();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id lease[compiled_directory_capacity]{};
    for (auto& id : lease)
      id = {cdra::height + 1, static_cast<m::size_t>(-1)};
#if OGI_CDRA_CALLER_COMPILED
    if constexpr (Compiled) {
      auto rejected = environment.allocator.try_acquire_compiled(
          program, lease, compiled_directory_capacity);
      if (rejected || rejected.error() != x::cdra_errc::topology_unavailable)
        return false;
      ++out.replay_calls;
    } else
#endif
    {
      auto rejected = environment.allocator.try_acquire_composite(
          scale.leaves, lease, compiled_directory_capacity);
      if (rejected || rejected.error() != x::cdra_errc::capacity_exhausted)
        return false;
      ++out.dynamic_calls;
    }
    for (const auto& id : lease)
      if (id.order != cdra::height + 1 ||
          id.index != static_cast<m::size_t>(-1))
        ++out.rejection_mutations;
    ++out.reject_calls;
    out.checksum += cycle + 19;
  }
  out.common.elapsed_ns = compiled_now_ticks() - start;
  compiler_memory_barrier();
  out.timer_boundaries = 2;
  out.common.operations = cycles;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  if (::memcmp(metadata_before.data(), environment.metadata.data(),
               cdra::metadata_size) != 0)
    ++out.rejection_mutations;
  if constexpr (WithFrontier)
    if (::memcmp(frontier_before.data(), environment.frontier.data(),
                 cdra::frontier_size) != 0)
      ++out.rejection_mutations;

  while (blocker_count != 0)
    if (!environment.allocator.release(blockers[--blocker_count])) return false;
  return compiled_finish(environment, out);
}

struct compiled_chain_environment {
  aligned_arena arena{};
  aligned_buffer page_metadata{page_allocator::metadata_size,
                               page_allocator::metadata_alignment};
  page_allocator pages;
  aligned_buffer chain_metadata{compiled_chain_allocator::metadata_size,
                                compiled_chain_allocator::metadata_alignment};
  compiled_chain_allocator allocator;

  compiled_chain_environment() noexcept
      : pages{static_cast<char*>(page_metadata.data()), arena.data(),
              {m::page_advice_policy::skip}},
        allocator{pages, static_cast<char*>(chain_metadata.data())} {}
};

static bool compiled_chain_phase(compiled_metrics& out, compiled_scale scale,
                                 m::size_t iterations) noexcept {
  compiled_chain_environment environment{};
  out.leaf_count = scale.leaves;
  out.segment_count = 1;
  out.allocator_bytes = sizeof(page_allocator) +
                        sizeof(compiled_chain_allocator);
  auto cycles = compiled_cycles(iterations);
  auto bytes = scale.leaves * leaf_bytes;
  compiler_memory_barrier();
  auto start = compiled_now_ticks();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto acquired = environment.allocator.try_allocate(
        static_cast<compiled_chain_allocator::size_type>(bytes));
    if (!acquired) return false;
    auto* saved = acquired.memory.data;
    environment.allocator.deallocate(
        acquired.memory.data,
        static_cast<compiled_chain_allocator::size_type>(
            acquired.memory.count));
    if (saved == nullptr) ++out.stable_address_failures;
    ++out.dynamic_calls;
    out.checksum += cycle + 23;
  }
  out.common.elapsed_ns = compiled_now_ticks() - start;
  compiler_memory_barrier();
  out.timer_boundaries = 2;
  out.common.operations = cycles;
  auto recovered = environment.pages.try_allocate_exact(
      page_allocator::page_t{0},
      static_cast<page_allocator::page_t>(page_count));
  out.full_recovery = recovered ? 1 : 0;
  if (recovered)
    environment.pages.deallocate(
        page_allocator::page_t{0},
        static_cast<page_allocator::page_t>(page_count));
  return out.full_recovery != 0;
}

static bool compiled_dispatch(const char* variant, const char* scale_name,
                              m::size_t iterations,
                              compiled_metrics& out) noexcept {
  compiled_scale scale{};
  if (!compiled_scale_for(scale_name, scale)) return false;
  if (strings_equal(variant, "dynamic_packed"))
    return compiled_allocator_phase<false, compiled_allocator_mode::dynamic>(
        out, scale, iterations);
  if (strings_equal(variant, "dynamic_frontier"))
    return compiled_allocator_phase<true, compiled_allocator_mode::dynamic>(
        out, scale, iterations);
  if (strings_equal(variant, "exact_packed"))
    return compiled_allocator_phase<false, compiled_allocator_mode::exact>(
        out, scale, iterations);
  if (strings_equal(variant, "exact_frontier"))
    return compiled_allocator_phase<true, compiled_allocator_mode::exact>(
        out, scale, iterations);
  if (strings_equal(variant, "region_packed"))
    return compiled_allocator_phase<false, compiled_allocator_mode::region>(
        out, scale, iterations);
  if (strings_equal(variant, "region_frontier"))
    return compiled_allocator_phase<true, compiled_allocator_mode::region>(
        out, scale, iterations);
  if (strings_equal(variant, "builder_dynamic_packed"))
    return compiled_builder_phase<false, false>(out, scale, iterations);
  if (strings_equal(variant, "builder_dynamic_frontier"))
    return compiled_builder_phase<true, false>(out, scale, iterations);
  if (strings_equal(variant, "reject_dynamic_packed"))
    return compiled_reject_phase<false, false>(out, scale, iterations);
  if (strings_equal(variant, "reject_dynamic_frontier"))
    return compiled_reject_phase<true, false>(out, scale, iterations);
  if (strings_equal(variant, "chain_packed") ||
      strings_equal(variant, "chain_frontier"))
    return compiled_chain_phase(out, scale, iterations);
#if OGI_CDRA_CALLER_COMPILED
  if (strings_equal(variant, "compiled_packed"))
    return compiled_allocator_phase<false, compiled_allocator_mode::replay>(
        out, scale, iterations);
  if (strings_equal(variant, "compiled_frontier"))
    return compiled_allocator_phase<true, compiled_allocator_mode::replay>(
        out, scale, iterations);
  if (strings_equal(variant, "first_packed"))
    return compiled_allocator_phase<false, compiled_allocator_mode::first>(
        out, scale, iterations);
  if (strings_equal(variant, "first_frontier"))
    return compiled_allocator_phase<true, compiled_allocator_mode::first>(
        out, scale, iterations);
  if (strings_equal(variant, "builder_compiled_packed"))
    return compiled_builder_phase<false, true>(out, scale, iterations);
  if (strings_equal(variant, "builder_compiled_frontier"))
    return compiled_builder_phase<true, true>(out, scale, iterations);
  if (strings_equal(variant, "reject_compiled_packed"))
    return compiled_reject_phase<false, true>(out, scale, iterations);
  if (strings_equal(variant, "reject_compiled_frontier"))
    return compiled_reject_phase<true, true>(out, scale, iterations);
#endif
  return false;
}

static const char* compiled_workload(const char* variant) noexcept {
  if (::strncmp(variant, "builder_", 8) == 0) return "builder";
  if (::strncmp(variant, "reject_", 7) == 0) return "reject";
  if (::strncmp(variant, "first_", 6) == 0) return "first";
  if (::strncmp(variant, "chain_", 6) == 0) return "chain";
  if (::strncmp(variant, "region_", 7) == 0) return "region";
  return "lifecycle";
}

static void compiled_print_header() noexcept {
  puts(
      "schema\tworkload\tscale\tvariant\toperations\telapsed_ns\t"
      "leaf_count\tsegment_count\tcompile_calls\treplay_calls\tdynamic_calls\t"
      "reject_calls\tplan_attempts\tenvelope_visited_nodes\t"
      "fallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\t"
      "ownership_validation_nodes\trelease_parent_nodes\tsplit_operations\t"
      "coalesce_operations\tprogram_bytes\tlease_bytes\tallocator_bytes\t"
      "builder_bytes\toperation_constructors\toperation_copy_moves\t"
      "operation_destructors\tstable_address_failures\tlive_value_failures\t"
      "rejection_mutations\tfull_recovery\tchecksum\ttimer_boundaries");
}

static void compiled_print_result(const char* variant, const char* scale,
                                  const compiled_metrics& out) noexcept {
  printf("cdra-caller-compiled-v1\t%s\t%s\t%s",
         compiled_workload(variant), scale, variant);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.common.operations),
         static_cast<size_t>(out.common.elapsed_ns),
         static_cast<size_t>(out.leaf_count),
         static_cast<size_t>(out.segment_count),
         static_cast<size_t>(out.compile_calls),
         static_cast<size_t>(out.replay_calls),
         static_cast<size_t>(out.dynamic_calls),
         static_cast<size_t>(out.reject_calls));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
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
         static_cast<size_t>(out.program_bytes),
         static_cast<size_t>(out.lease_bytes),
         static_cast<size_t>(out.allocator_bytes),
         static_cast<size_t>(out.builder_bytes),
         static_cast<size_t>(out.operation_constructors),
         static_cast<size_t>(out.operation_copy_moves),
         static_cast<size_t>(out.operation_destructors),
         static_cast<size_t>(out.stable_address_failures),
         static_cast<size_t>(out.live_value_failures),
         static_cast<size_t>(out.rejection_mutations));
  printf("\t%zu\t%llu\t%zu\n",
         static_cast<size_t>(out.full_recovery),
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
    printf("%d\n", OGI_CDRA_CALLER_COMPILED ? 1 : 0);
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strings_equal(argv[1], "--layouts")) {
    printf("%zu\t%zu", sizeof(cdra), sizeof(compiled_builder));
#if OGI_CDRA_CALLER_COMPILED
    printf("\t%zu", sizeof(x::cdra_allocation_program));
#else
    printf("\t0");
#endif
    printf("\t%zu\n", sizeof(x::cdra_composite_region));
    return EXIT_SUCCESS;
  }
  if (argc < 3 || argc > 4) {
    fprintf(stderr, "usage: %s VARIANT SCALE [ITERATIONS]\n", argv[0]);
    return EXIT_FAILURE;
  }
  auto iterations = argc == 4 ? parse_size(argv[3]) : m::size_t{512};
  if (iterations == 0 || !calibrate_compiled_clock()) return EXIT_FAILURE;
  bench_value::reset();
  compiled_metrics out{};
  auto success = compiled_dispatch(argv[1], argv[2], iterations, out);
  if (!success || out.common.operations == 0 || out.common.elapsed_ns == 0 ||
      out.timer_boundaries != 2 || out.operation_copy_moves != 0 ||
      out.operation_constructors != out.operation_destructors ||
      out.stable_address_failures != 0 || out.live_value_failures != 0 ||
      out.rejection_mutations != 0 || out.full_recovery == 0 ||
      bench_value::copy_move_constructors != 0 ||
      bench_value::direct_constructors != bench_value::destructors) {
    fprintf(stderr, "CDRA caller-compiled benchmark invariant failure\n");
    return EXIT_FAILURE;
  }
  out.common.elapsed_ns = compiled_ticks_to_ns(out.common.elapsed_ns);
  compiled_print_header();
  compiled_print_result(argv[1], argv[2], out);
  return EXIT_SUCCESS;
}
