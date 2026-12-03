// Reuse the established 4 GiB CDRA arena, value instrumentation, clock, and
// recovery probes.  The embedded entry point is not called.
#define OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN 1
#include "bench_cdra_builder_teardown.cpp"
#undef OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN

namespace {

#ifndef OGI_CDRA_BUILDER_EXACT_TAIL_CARVE
#define OGI_CDRA_BUILDER_EXACT_TAIL_CARVE 0
#endif

using trim_builder = x::cdra_planned_builder<bench_value, cdra>;

constexpr m::size_t trim_directory_capacity = 16;
constexpr m::size_t trim_live_elements = 17;

struct trim_scale {
  m::size_t planned_leaves{};
  m::size_t target_leaves{};
};

struct trim_metrics {
  m::size_t operations{};
  m::size_t elapsed_ns{};
  m::size_t planned_leaves{};
  m::size_t target_leaves{};
  m::size_t retained_leaves{};
  m::size_t released_leaves{};
  m::size_t planned_bytes{};
  m::size_t retained_bytes{};
  m::size_t released_bytes{};
  m::size_t original_segments{};
  m::size_t retained_segments{};
  m::size_t released_segments{};
  m::size_t planned_elements{};
  m::size_t target_elements{};
  m::size_t retained_element_capacity{};
  m::size_t unused_element_capacity{};
  m::size_t released_element_capacity{};
  m::size_t live_elements{};
  m::size_t operation_constructors{};
  m::size_t operation_copy_moves{};
  m::size_t operation_destructors{};
  m::size_t retained_pointer_failures{};
  m::size_t live_value_failures{};
  m::size_t allocation_calls{};
  m::size_t release_calls{};
  m::size_t rebuilds{};
  m::size_t ownership_validation_nodes{};
  m::size_t release_parent_nodes{};
  m::size_t builder_full_token_validations{};
  m::size_t full_recovery{};
  uint64_t checksum{};
  m::size_t timer_boundaries{};
};

static bool trim_scale_for(const char* scale, trim_scale& out) noexcept {
  if (strings_equal(scale, "small")) {
    out = {8, 5};
    return true;
  }
  if (strings_equal(scale, "cache")) {
    out = {128, 65};
    return true;
  }
  if (strings_equal(scale, "standard")) {
    out = {1024, 513};
    return true;
  }
  return false;
}

static m::size_t trim_cycles(m::size_t iterations) noexcept {
  auto cycles = iterations / 8;
  return cycles == 0 ? 1 : cycles;
}

static m::size_t counter_delta(m::size_t after, m::size_t before) noexcept {
  return after >= before ? after - before : 0;
}

static unsigned trim_floor_log2(m::size_t value) noexcept {
  unsigned order = 0;
  while (value > 1) {
    value >>= 1;
    ++order;
  }
  return order;
}

static bool expected_carve(const x::cdra_region_id* directory,
                           m::size_t segment_count, m::size_t target_leaves,
                           x::cdra_region_id* expected,
                           m::size_t& retained_segments) noexcept {
  if (segment_count != 1 || target_leaves == 0 ||
      directory[0].order > cdra::height ||
      target_leaves >= (m::size_t{1} << directory[0].order))
    return false;
  auto cursor = directory[0].index << directory[0].order;
  auto remaining = target_leaves;
  retained_segments = 0;
  while (remaining != 0) {
    if (retained_segments >= trim_directory_capacity) return false;
    auto order = trim_floor_log2(remaining);
    expected[retained_segments++] = {order, cursor >> order};
    auto leaves = m::size_t{1} << order;
    cursor += leaves;
    remaining -= leaves;
  }
  return retained_segments == 2;
}

static bool construct_live(trim_builder& builder, int marker,
                           bench_value*& first) noexcept {
  first = nullptr;
  for (m::size_t index = 0; index < trim_live_elements; ++index) {
    auto inserted = builder.try_emplace_back(marker + static_cast<int>(index));
    if (!inserted) return false;
    if (first == nullptr) first = *inserted;
  }
  return first != nullptr && first->value == marker;
}

template <bool WithFrontier>
static bool finish_trim_environment(cdra_environment<WithFrontier>& environment,
                                    trim_metrics& out) noexcept {
  metrics common{};
  if (!finish_cdra(environment, common)) return false;
  out.full_recovery = common.full_recovery;
  return out.full_recovery != 0;
}

template <bool WithFrontier>
static bool hold_phase(trim_metrics& out, trim_scale scale,
                       m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = trim_cycles(iterations);
  auto planned_elements = scale.planned_leaves * elements_per_leaf;
  auto target_elements = scale.target_leaves * elements_per_leaf - 17;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[trim_directory_capacity]{};
    trim_builder builder{};
    if (!builder.initialize(environment.allocator, planned_elements, directory,
                            trim_directory_capacity))
      return false;
    ++out.allocation_calls;
    auto original_segments = builder.segment_count();
    x::cdra_region_id expected_directory[trim_directory_capacity]{};
    m::size_t target_segments = 0;
    if (!expected_carve(directory, original_segments, scale.target_leaves,
                        expected_directory, target_segments))
      return false;
    bench_value* first = nullptr;
    auto marker = static_cast<int>(cycle & 0x3fffffffU);
    if (!construct_live(builder, marker, first)) return false;

    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;
    compiler_memory_barrier();
    auto start = now_ns();
    compiler_memory_barrier();
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();

    out.operation_constructors +=
        counter_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        counter_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        counter_delta(bench_value::destructors, destructors_before);
    if (builder.planned_size() != planned_elements ||
        builder.capacity() != scale.planned_leaves * elements_per_leaf ||
        builder.segment_count() != original_segments)
      return false;
    if (first == nullptr || first->value != marker) ++out.live_value_failures;

    if (cycle == 0) {
      out.original_segments = original_segments;
      out.retained_segments = original_segments;
      out.released_segments = 0;
    } else if (out.original_segments != original_segments) {
      return false;
    }
    out.checksum += target_segments + scale.target_leaves + first->value;
    if (!builder.try_release()) return false;
    ++out.release_calls;
  }

  out.operations = cycles;
  out.planned_leaves = scale.planned_leaves;
  out.target_leaves = scale.target_leaves;
  out.retained_leaves = scale.planned_leaves;
  out.released_leaves = 0;
  out.planned_bytes = scale.planned_leaves * leaf_bytes;
  out.retained_bytes = out.planned_bytes;
  out.released_bytes = 0;
  out.planned_elements = planned_elements;
  out.target_elements = target_elements;
  out.retained_element_capacity = scale.planned_leaves * elements_per_leaf;
  out.unused_element_capacity = 0;
  out.released_element_capacity = 0;
  out.live_elements = trim_live_elements;
  return finish_trim_environment(environment, out);
}

template <bool WithFrontier>
static bool whole_segment_phase(trim_metrics& out, trim_scale scale,
                                m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = trim_cycles(iterations);
  auto planned_elements = scale.planned_leaves * elements_per_leaf;
  auto target_elements = scale.target_leaves * elements_per_leaf - 17;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[trim_directory_capacity]{};
    trim_builder builder{};
    if (!builder.initialize(environment.allocator, planned_elements, directory,
                            trim_directory_capacity))
      return false;
    ++out.allocation_calls;
    auto original_segments = builder.segment_count();
    x::cdra_region_id expected_directory[trim_directory_capacity]{};
    m::size_t exact_segments = 0;
    if (!expected_carve(directory, original_segments, scale.target_leaves,
                        expected_directory, exact_segments))
      return false;
    bench_value* first = nullptr;
    auto marker = static_cast<int>(cycle & 0x3fffffffU);
    if (!construct_live(builder, marker, first)) return false;
    auto* saved_first = first;
    auto allocator_before = environment.allocator.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;

    compiler_memory_barrier();
    auto start = now_ns();
    auto retained =
        environment.allocator.composite_segment(builder.composite_region(), 0);
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();
    if (!retained) return false;

    auto allocator_after = environment.allocator.snapshot();
    out.operation_constructors +=
        counter_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        counter_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        counter_delta(bench_value::destructors, destructors_before);
    out.ownership_validation_nodes +=
        counter_delta(allocator_after.ownership_validation_nodes,
                      allocator_before.ownership_validation_nodes);
    out.release_parent_nodes +=
        counter_delta(allocator_after.release_parent_nodes,
                      allocator_before.release_parent_nodes);
    if (retained->data != reinterpret_cast<m::byte*>(saved_first) ||
        retained->size != scale.planned_leaves * leaf_bytes)
      ++out.retained_pointer_failures;
    if (first == nullptr || first->value != marker) ++out.live_value_failures;
    if (builder.planned_size() != planned_elements ||
        builder.capacity() != scale.planned_leaves * elements_per_leaf ||
        builder.segment_count() != original_segments)
      return false;

    if (cycle == 0) {
      out.original_segments = original_segments;
      out.retained_segments = original_segments;
      out.released_segments = 0;
    } else if (out.original_segments != original_segments) {
      return false;
    }
    out.checksum += exact_segments + first->value + retained->size;
    if (!builder.try_release()) return false;
    ++out.release_calls;
  }

  out.operations = cycles;
  out.planned_leaves = scale.planned_leaves;
  out.target_leaves = scale.target_leaves;
  out.retained_leaves = scale.planned_leaves;
  out.released_leaves = 0;
  out.planned_bytes = scale.planned_leaves * leaf_bytes;
  out.retained_bytes = out.planned_bytes;
  out.released_bytes = 0;
  out.planned_elements = planned_elements;
  out.target_elements = target_elements;
  out.retained_element_capacity = scale.planned_leaves * elements_per_leaf;
  out.unused_element_capacity = 0;
  out.released_element_capacity = 0;
  out.live_elements = trim_live_elements;
  return finish_trim_environment(environment, out);
}

template <bool WithFrontier>
static bool rebuild_phase(trim_metrics& out, trim_scale scale,
                          m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = trim_cycles(iterations);
  auto planned_elements = scale.planned_leaves * elements_per_leaf;
  auto target_elements = scale.target_leaves * elements_per_leaf - 17;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[trim_directory_capacity]{};
    trim_builder builder{};
    if (!builder.initialize(environment.allocator, planned_elements, directory,
                            trim_directory_capacity))
      return false;
    ++out.allocation_calls;
    auto original_segments = builder.segment_count();
    x::cdra_region_id expected_directory[trim_directory_capacity]{};
    m::size_t target_segments = 0;
    if (!expected_carve(directory, original_segments, scale.target_leaves,
                        expected_directory, target_segments))
      return false;
    bench_value* first = nullptr;
    auto marker = static_cast<int>(cycle & 0x3fffffffU);
    if (!construct_live(builder, marker, first)) return false;
    auto* saved_first = first;
    auto allocator_before = environment.allocator.snapshot();
    auto builder_before = builder.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;

    compiler_memory_barrier();
    auto start = now_ns();
    if (!builder.try_release()) return false;
    if (!builder.initialize(environment.allocator, target_elements, directory,
                            trim_directory_capacity))
      return false;
    first = nullptr;
    if (!construct_live(builder, marker, first)) return false;
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();

    auto allocator_after = environment.allocator.snapshot();
    auto builder_after = builder.snapshot();
    out.operation_constructors +=
        counter_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        counter_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        counter_delta(bench_value::destructors, destructors_before);
    out.ownership_validation_nodes +=
        counter_delta(allocator_after.ownership_validation_nodes,
                      allocator_before.ownership_validation_nodes);
    out.release_parent_nodes +=
        counter_delta(allocator_after.release_parent_nodes,
                      allocator_before.release_parent_nodes);
    out.builder_full_token_validations +=
        counter_delta(builder_after.full_token_validations,
                      builder_before.full_token_validations);
    out.allocation_calls += 1;
    out.release_calls += 1;
    ++out.rebuilds;
    if (first != saved_first) ++out.retained_pointer_failures;
    if (first == nullptr || first->value != marker) ++out.live_value_failures;
    if (builder.planned_size() != target_elements ||
        builder.capacity() != scale.target_leaves * elements_per_leaf)
      return false;

    auto retained_segments = builder.segment_count();
    if (cycle == 0) {
      out.original_segments = original_segments;
      out.retained_segments = retained_segments;
      out.released_segments = original_segments;
    } else if (out.original_segments != original_segments ||
               out.retained_segments != retained_segments) {
      return false;
    }
    out.checksum += first->value + retained_segments + scale.target_leaves;
    if (!builder.try_release()) return false;
    ++out.release_calls;
  }

  out.operations = cycles;
  out.planned_leaves = scale.planned_leaves;
  out.target_leaves = scale.target_leaves;
  out.retained_leaves = scale.target_leaves;
  out.released_leaves = scale.planned_leaves - scale.target_leaves;
  out.planned_bytes = scale.planned_leaves * leaf_bytes;
  out.retained_bytes = scale.target_leaves * leaf_bytes;
  out.released_bytes = out.planned_bytes - out.retained_bytes;
  out.planned_elements = planned_elements;
  out.target_elements = target_elements;
  out.retained_element_capacity = scale.target_leaves * elements_per_leaf;
  out.unused_element_capacity = 17;
  out.released_element_capacity =
      (scale.planned_leaves - scale.target_leaves) * elements_per_leaf;
  out.live_elements = trim_live_elements;
  return finish_trim_environment(environment, out);
}

#if OGI_CDRA_BUILDER_EXACT_TAIL_CARVE
template <bool WithFrontier>
static bool actual_trim_phase(trim_metrics& out, trim_scale scale,
                              m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = trim_cycles(iterations);
  auto planned_elements = scale.planned_leaves * elements_per_leaf;
  auto target_elements = scale.target_leaves * elements_per_leaf - 17;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[trim_directory_capacity]{};
    trim_builder builder{};
    if (!builder.initialize(environment.allocator, planned_elements, directory,
                            trim_directory_capacity))
      return false;
    ++out.allocation_calls;
    auto original_segments = builder.segment_count();
    x::cdra_region_id expected_directory[trim_directory_capacity]{};
    m::size_t expected_segments = 0;
    if (!expected_carve(directory, original_segments, scale.target_leaves,
                        expected_directory, expected_segments))
      return false;
    auto preview = environment.allocator.try_plan_composite_prefix_carve(
        builder.composite_region(), scale.target_leaves);
    if (!preview || preview->original_segments != 1 ||
        preview->retained_segments != expected_segments ||
        preview->wholly_released_segments != 0 ||
        preview->split_source_segments != 1 ||
        preview->directory_entries_added != 1 ||
        preview->directory_entries_removed != 0 ||
        preview->retained_leaves != scale.target_leaves ||
        preview->released_leaves != scale.planned_leaves - scale.target_leaves)
      return false;
    bench_value* first = nullptr;
    auto marker = static_cast<int>(cycle & 0x3fffffffU);
    if (!construct_live(builder, marker, first)) return false;
    auto* saved_first = first;
    auto allocator_before = environment.allocator.snapshot();
    auto builder_before = builder.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;

    compiler_memory_barrier();
    auto start = now_ns();
    auto trimmed = builder.try_trim_unconstructed_tail(target_elements);
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();
    if (!trimmed) return false;

    auto allocator_after = environment.allocator.snapshot();
    auto builder_after = builder.snapshot();
    out.operation_constructors +=
        counter_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        counter_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        counter_delta(bench_value::destructors, destructors_before);
    out.ownership_validation_nodes +=
        counter_delta(allocator_after.ownership_validation_nodes,
                      allocator_before.ownership_validation_nodes);
    out.release_parent_nodes +=
        counter_delta(allocator_after.release_parent_nodes,
                      allocator_before.release_parent_nodes);
    out.builder_full_token_validations +=
        counter_delta(builder_after.full_token_validations,
                      builder_before.full_token_validations);

    if (trimmed->composite.original_segments != original_segments ||
        trimmed->composite.retained_segments != expected_segments ||
        trimmed->composite.wholly_released_segments != 0 ||
        trimmed->composite.split_source_segments != 1 ||
        trimmed->composite.directory_entries_added != 1 ||
        trimmed->composite.directory_entries_removed != 0 ||
        trimmed->composite.retained_leaves != scale.target_leaves ||
        trimmed->composite.retained_bytes != scale.target_leaves * leaf_bytes ||
        trimmed->composite.released_leaves !=
            scale.planned_leaves - scale.target_leaves ||
        trimmed->composite.released_bytes !=
            (scale.planned_leaves - scale.target_leaves) * leaf_bytes ||
        trimmed->planned_size != target_elements ||
        trimmed->retained_element_capacity !=
            scale.target_leaves * elements_per_leaf ||
        trimmed->unused_element_capacity != 17 ||
        trimmed->released_element_capacity !=
            (scale.planned_leaves - scale.target_leaves) * elements_per_leaf ||
        builder.planned_size() != target_elements ||
        builder.capacity() != scale.target_leaves * elements_per_leaf ||
        builder.segment_count() != expected_segments ||
        builder.size() != trim_live_elements || !builder.active() ||
        builder.sealed())
      return false;

    for (m::size_t index = 0; index < expected_segments; ++index)
      if (directory[index] != expected_directory[index])
        ++out.retained_pointer_failures;
    for (m::size_t index = expected_segments; index < trim_directory_capacity;
         ++index)
      if (directory[index] != x::cdra_region_id{}) return false;
    if (first != saved_first) ++out.retained_pointer_failures;
    if (first == nullptr || first->value != marker) ++out.live_value_failures;

    if (cycle == 0) {
      out.original_segments = original_segments;
      out.retained_segments = expected_segments;
      out.released_segments = 0;
    } else if (out.original_segments != original_segments ||
               out.retained_segments != expected_segments) {
      return false;
    }
    out.checksum += first->value + expected_segments + scale.target_leaves;
    if (!builder.try_release()) return false;
    ++out.release_calls;
  }

  out.operations = cycles;
  out.planned_leaves = scale.planned_leaves;
  out.target_leaves = scale.target_leaves;
  out.retained_leaves = scale.target_leaves;
  out.released_leaves = scale.planned_leaves - scale.target_leaves;
  out.planned_bytes = scale.planned_leaves * leaf_bytes;
  out.retained_bytes = scale.target_leaves * leaf_bytes;
  out.released_bytes = out.planned_bytes - out.retained_bytes;
  out.planned_elements = planned_elements;
  out.target_elements = target_elements;
  out.retained_element_capacity = scale.target_leaves * elements_per_leaf;
  out.unused_element_capacity = 17;
  out.released_element_capacity =
      (scale.planned_leaves - scale.target_leaves) * elements_per_leaf;
  out.live_elements = trim_live_elements;
  return finish_trim_environment(environment, out);
}

template <bool WithFrontier>
static bool direct_trim_phase(trim_metrics& out, trim_scale scale,
                              m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = trim_cycles(iterations);
  auto planned_elements = scale.planned_leaves * elements_per_leaf;
  auto target_elements = scale.target_leaves * elements_per_leaf - 17;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[trim_directory_capacity]{};
    auto composite = environment.allocator.try_acquire_composite(
        scale.planned_leaves, directory, trim_directory_capacity);
    if (!composite) return false;
    ++out.allocation_calls;
    auto original_segments = composite->segment_count;
    x::cdra_region_id expected_directory[trim_directory_capacity]{};
    m::size_t expected_segments = 0;
    if (!expected_carve(directory, original_segments, scale.target_leaves,
                        expected_directory, expected_segments))
      return false;
    auto preview = environment.allocator.try_plan_composite_prefix_carve(
        *composite, scale.target_leaves);
    if (!preview || preview->retained_segments != expected_segments ||
        preview->directory_entries_added != 1 ||
        preview->split_source_segments != 1)
      return false;
    auto first_region = environment.allocator.composite_segment(*composite, 0);
    if (!first_region) return false;
    auto* first = reinterpret_cast<bench_value*>(first_region->data);
    auto marker = static_cast<int>(cycle & 0x3fffffffU);
    for (m::size_t index = 0; index < trim_live_elements; ++index)
      ::new (static_cast<void*>(first + index))
          bench_value(marker + static_cast<int>(index));
    auto* saved_first = first;
    auto allocator_before = environment.allocator.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;

    compiler_memory_barrier();
    auto start = now_ns();
    auto trimmed = environment.allocator.try_carve_composite_prefix(
        *composite, scale.target_leaves);
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();
    if (!trimmed) return false;

    auto allocator_after = environment.allocator.snapshot();
    out.operation_constructors +=
        counter_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        counter_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        counter_delta(bench_value::destructors, destructors_before);
    out.ownership_validation_nodes +=
        counter_delta(allocator_after.ownership_validation_nodes,
                      allocator_before.ownership_validation_nodes);
    out.release_parent_nodes +=
        counter_delta(allocator_after.release_parent_nodes,
                      allocator_before.release_parent_nodes);

    if (trimmed->original_segments != original_segments ||
        trimmed->retained_segments != expected_segments ||
        trimmed->wholly_released_segments != 0 ||
        trimmed->split_source_segments != 1 ||
        trimmed->directory_entries_added != 1 ||
        trimmed->directory_entries_removed != 0 ||
        trimmed->retained_leaves != scale.target_leaves ||
        trimmed->retained_bytes != scale.target_leaves * leaf_bytes ||
        trimmed->released_leaves !=
            scale.planned_leaves - scale.target_leaves ||
        trimmed->released_bytes !=
            (scale.planned_leaves - scale.target_leaves) * leaf_bytes ||
        composite->segment_count != expected_segments ||
        composite->leaf_count != scale.target_leaves ||
        composite->size != scale.target_leaves * leaf_bytes)
      return false;
    for (m::size_t index = 0; index < expected_segments; ++index)
      if (directory[index] != expected_directory[index])
        ++out.retained_pointer_failures;
    for (m::size_t index = expected_segments; index < trim_directory_capacity;
         ++index)
      if (directory[index] != x::cdra_region_id{}) return false;
    if (first != saved_first) ++out.retained_pointer_failures;
    if (first->value != marker) ++out.live_value_failures;

    if (cycle == 0) {
      out.original_segments = original_segments;
      out.retained_segments = expected_segments;
      out.released_segments = 0;
    } else if (out.original_segments != original_segments ||
               out.retained_segments != expected_segments) {
      return false;
    }
    out.checksum += first->value + expected_segments + scale.target_leaves;
    for (m::size_t index = trim_live_elements; index != 0; --index)
      first[index - 1].~bench_value();
    if (!environment.allocator.release_composite(*composite)) return false;
    ++out.release_calls;
  }

  out.operations = cycles;
  out.planned_leaves = scale.planned_leaves;
  out.target_leaves = scale.target_leaves;
  out.retained_leaves = scale.target_leaves;
  out.released_leaves = scale.planned_leaves - scale.target_leaves;
  out.planned_bytes = scale.planned_leaves * leaf_bytes;
  out.retained_bytes = scale.target_leaves * leaf_bytes;
  out.released_bytes = out.planned_bytes - out.retained_bytes;
  out.planned_elements = planned_elements;
  out.target_elements = target_elements;
  out.retained_element_capacity = scale.target_leaves * elements_per_leaf;
  out.unused_element_capacity = 17;
  out.released_element_capacity =
      (scale.planned_leaves - scale.target_leaves) * elements_per_leaf;
  out.live_elements = trim_live_elements;
  return finish_trim_environment(environment, out);
}
#endif

static bool trim_dispatch(const char* variant, const char* scale_name,
                          m::size_t iterations, trim_metrics& out) noexcept {
  trim_scale scale{};
  if (!trim_scale_for(scale_name, scale)) return false;
  if (strings_equal(variant, "hold_packed"))
    return hold_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "hold_frontier"))
    return hold_phase<true>(out, scale, iterations);
  if (strings_equal(variant, "whole_packed"))
    return whole_segment_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "whole_frontier"))
    return whole_segment_phase<true>(out, scale, iterations);
  if (strings_equal(variant, "rebuild_packed"))
    return rebuild_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "rebuild_frontier"))
    return rebuild_phase<true>(out, scale, iterations);
#if OGI_CDRA_BUILDER_EXACT_TAIL_CARVE
  if (strings_equal(variant, "actual_packed"))
    return actual_trim_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "actual_frontier"))
    return actual_trim_phase<true>(out, scale, iterations);
  if (strings_equal(variant, "direct_packed"))
    return direct_trim_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "direct_frontier"))
    return direct_trim_phase<true>(out, scale, iterations);
#endif
  return false;
}

static bool trim_result_valid(const char* variant,
                              const trim_metrics& out) noexcept {
  auto hold = ::strncmp(variant, "hold_", 5) == 0;
  auto whole = ::strncmp(variant, "whole_", 6) == 0;
  auto rebuild = ::strncmp(variant, "rebuild_", 8) == 0;
  auto actual = ::strncmp(variant, "actual_", 7) == 0;
  auto direct = ::strncmp(variant, "direct_", 7) == 0;
  if (out.operations == 0 || out.elapsed_ns == 0 ||
      out.timer_boundaries != out.operations * 2 || out.planned_leaves == 0 ||
      out.target_leaves == 0 ||
      out.planned_bytes != out.planned_leaves * leaf_bytes ||
      out.retained_bytes != out.retained_leaves * leaf_bytes ||
      out.released_bytes != out.released_leaves * leaf_bytes ||
      out.retained_leaves + out.released_leaves != out.planned_leaves ||
      out.live_elements != trim_live_elements ||
      out.operation_copy_moves != 0 || out.live_value_failures != 0 ||
      out.allocation_calls != out.release_calls || out.full_recovery == 0)
    return false;
  if (hold)
    return out.retained_leaves == out.planned_leaves &&
           out.released_leaves == 0 && out.released_segments == 0 &&
           out.operation_constructors == 0 && out.operation_destructors == 0 &&
           out.ownership_validation_nodes == 0 &&
           out.release_parent_nodes == 0 &&
           out.builder_full_token_validations == 0 && out.rebuilds == 0;
  if (whole)
    return out.retained_leaves == out.planned_leaves &&
           out.released_leaves == 0 && out.released_segments == 0 &&
           out.operation_constructors == 0 && out.operation_destructors == 0 &&
           out.retained_pointer_failures == 0 &&
           out.ownership_validation_nodes != 0 &&
           out.release_parent_nodes == 0 &&
           out.builder_full_token_validations == 0 && out.rebuilds == 0;
  if (rebuild)
    return out.retained_leaves == out.target_leaves &&
           out.released_leaves != 0 &&
           out.operation_constructors == out.operations * trim_live_elements &&
           out.operation_destructors == out.operations * trim_live_elements &&
           out.ownership_validation_nodes != 0 &&
           out.release_parent_nodes != 0 &&
           out.builder_full_token_validations == out.operations &&
           out.rebuilds == out.operations;
  if (actual || direct)
    return out.retained_leaves == out.target_leaves &&
           out.released_leaves != 0 && out.released_segments == 0 &&
           out.operation_constructors == 0 && out.operation_destructors == 0 &&
           out.retained_pointer_failures == 0 &&
           out.ownership_validation_nodes != 0 && out.rebuilds == 0 &&
           out.builder_full_token_validations == (actual ? out.operations : 0);
  return false;
}

static void trim_print_header() noexcept {
  puts(
      "schema\tscale\tvariant\toperations\telapsed_ns\tplanned_leaves\t"
      "target_leaves\tretained_leaves\treleased_leaves\tplanned_bytes\t"
      "retained_bytes\treleased_bytes\toriginal_segments\t"
      "retained_segments\treleased_segments\tplanned_elements\t"
      "target_elements\tretained_element_capacity\t"
      "unused_element_capacity\treleased_element_capacity\tlive_elements\t"
      "operation_constructors\toperation_copy_moves\t"
      "operation_destructors\tretained_pointer_failures\t"
      "live_value_failures\tallocation_calls\trelease_calls\trebuilds\t"
      "ownership_validation_nodes\trelease_parent_nodes\t"
      "builder_full_token_validations\tfull_recovery\tchecksum\t"
      "timer_boundaries");
}

static void trim_print_result(const char* scale, const char* variant,
                              const trim_metrics& out) noexcept {
  printf("cdra-builder-exact-tail-carve-v1\t%s\t%s", scale, variant);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.operations),
         static_cast<size_t>(out.elapsed_ns),
         static_cast<size_t>(out.planned_leaves),
         static_cast<size_t>(out.target_leaves),
         static_cast<size_t>(out.retained_leaves),
         static_cast<size_t>(out.released_leaves),
         static_cast<size_t>(out.planned_bytes),
         static_cast<size_t>(out.retained_bytes),
         static_cast<size_t>(out.released_bytes));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.original_segments),
         static_cast<size_t>(out.retained_segments),
         static_cast<size_t>(out.released_segments),
         static_cast<size_t>(out.planned_elements),
         static_cast<size_t>(out.target_elements),
         static_cast<size_t>(out.retained_element_capacity),
         static_cast<size_t>(out.unused_element_capacity),
         static_cast<size_t>(out.released_element_capacity),
         static_cast<size_t>(out.live_elements));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.operation_constructors),
         static_cast<size_t>(out.operation_copy_moves),
         static_cast<size_t>(out.operation_destructors),
         static_cast<size_t>(out.retained_pointer_failures),
         static_cast<size_t>(out.live_value_failures),
         static_cast<size_t>(out.allocation_calls),
         static_cast<size_t>(out.release_calls),
         static_cast<size_t>(out.rebuilds),
         static_cast<size_t>(out.ownership_validation_nodes));
  printf("\t%zu\t%zu\t%zu\t%llu\t%zu\n",
         static_cast<size_t>(out.release_parent_nodes),
         static_cast<size_t>(out.builder_full_token_validations),
         static_cast<size_t>(out.full_recovery),
         static_cast<unsigned long long>(out.checksum),
         static_cast<size_t>(out.timer_boundaries));
}

static void trim_usage(const char* program) noexcept {
  fprintf(stderr, "usage: %s VARIANT SCALE [ITERATIONS]\n", program);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc < 3 || argc > 4) {
    trim_usage(argv[0]);
    return EXIT_FAILURE;
  }
  auto iterations = argc == 4 ? parse_size(argv[3]) : m::size_t{512};
  if (iterations == 0) {
    trim_usage(argv[0]);
    return EXIT_FAILURE;
  }

  bench_value::reset();
  trim_metrics out{};
  auto success = trim_dispatch(argv[1], argv[2], iterations, out);
  if (!success || !trim_result_valid(argv[1], out) ||
      bench_value::copy_move_constructors != 0 ||
      bench_value::direct_constructors != bench_value::destructors) {
    fprintf(stderr,
            "CDRA builder exact-tail-carve benchmark invariant failure\n");
    return EXIT_FAILURE;
  }
  trim_print_header();
  trim_print_result(argv[2], argv[1], out);
  return EXIT_SUCCESS;
}
