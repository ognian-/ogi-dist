// Reuse the established 4 GiB CDRA arena, value instrumentation, clock, and
// recovery probes. The embedded entry points are not called.
#define OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN 1
#include "bench_cdra_builder_teardown.cpp"
#undef OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN

namespace {

#ifndef OGI_CDRA_BUILDER_DETACHABLE_TAIL
#define OGI_CDRA_BUILDER_DETACHABLE_TAIL 0
#endif

using tail_builder = x::cdra_planned_builder<bench_value, cdra>;

constexpr m::size_t tail_directory_capacity = 16;
constexpr m::size_t tail_live_elements = 17;

struct tail_scale {
  m::size_t prefix_leaves{};
  m::size_t tail_leaves{};
  unsigned tail_order{};
};

struct tail_metrics {
  m::size_t operations{};
  m::size_t elapsed_ns{};
  m::size_t prefix_leaves{};
  m::size_t tail_leaves{};
  m::size_t total_leaves{};
  m::size_t retained_leaves{};
  m::size_t decision_released_leaves{};
  m::size_t retained_bytes{};
  m::size_t decision_released_bytes{};
  m::size_t prefix_segments{};
  m::size_t final_segments{};
  m::size_t prefix_planned_elements{};
  m::size_t tail_planned_elements{};
  m::size_t final_planned_elements{};
  m::size_t final_element_capacity{};
  m::size_t live_elements{};
  m::size_t operation_constructors{};
  m::size_t operation_copy_moves{};
  m::size_t operation_destructors{};
  m::size_t retained_pointer_failures{};
  m::size_t live_value_failures{};
  m::size_t allocation_calls{};
  m::size_t release_calls{};
  m::size_t ownership_validation_nodes{};
  m::size_t release_parent_nodes{};
  m::size_t acquire_searches{};
  m::size_t split_operations{};
  m::size_t coalesce_operations{};
  m::size_t builder_full_token_validations{};
  m::size_t full_recovery{};
  uint64_t checksum{};
  m::size_t timer_boundaries{};
};

static bool tail_scale_for(const char* scale, tail_scale& out) noexcept {
  if (strings_equal(scale, "cache")) {
    out = {65, 64, 6};
    return true;
  }
  if (strings_equal(scale, "standard")) {
    out = {513, 512, 9};
    return true;
  }
  return false;
}

static m::size_t tail_decision_cycles(m::size_t iterations) noexcept {
  auto cycles = iterations / 8;
  return cycles == 0 ? 1 : cycles;
}

static m::size_t tail_full_cycles(tail_scale scale,
                                  m::size_t iterations) noexcept {
  auto elements = (scale.prefix_leaves + scale.tail_leaves) * elements_per_leaf;
  auto target = iterations * m::size_t{4096};
  auto cycles = target / elements;
  if (cycles == 0) cycles = 1;
  if (cycles > 64) cycles = 64;
  return cycles;
}

static m::size_t tail_delta(m::size_t after, m::size_t before) noexcept {
  return after >= before ? after - before : 0;
}

static void record_allocator_delta(tail_metrics& out,
                                   const x::cdra_snapshot& before,
                                   const x::cdra_snapshot& after) noexcept {
  out.ownership_validation_nodes += tail_delta(
      after.ownership_validation_nodes, before.ownership_validation_nodes);
  out.release_parent_nodes +=
      tail_delta(after.release_parent_nodes, before.release_parent_nodes);
  out.acquire_searches +=
      tail_delta(after.acquire_searches, before.acquire_searches);
  out.split_operations +=
      tail_delta(after.split_operations, before.split_operations);
  out.coalesce_operations +=
      tail_delta(after.coalesce_operations, before.coalesce_operations);
}

static bool construct_count(tail_builder& builder, m::size_t count, int marker,
                            bench_value*& first, bench_value*& last) noexcept {
  auto target = builder.size() + count;
  while (builder.size() != target) {
    auto chunk = builder.try_construction_chunk();
    if (!chunk || chunk->logical_offset != builder.size()) return false;
    auto amount = chunk->capacity;
    if (amount > target - builder.size()) amount = target - builder.size();
    for (m::size_t index = 0; index < amount; ++index) {
      auto logical = chunk->logical_offset + index;
      ::new (static_cast<void*>(chunk->data + index))
          bench_value(marker + static_cast<int>(logical));
      if (first == nullptr) first = chunk->data + index;
      last = chunk->data + index;
    }
    if (!builder.commit_constructed(amount)) return false;
  }
  return first != nullptr && last != nullptr;
}

template <bool WithFrontier>
static bool finish_tail_environment(cdra_environment<WithFrontier>& environment,
                                    tail_metrics& out) noexcept {
  metrics common{};
  if (!finish_cdra(environment, common)) return false;
  out.full_recovery = common.full_recovery;
  return out.full_recovery != 0;
}

static void set_scale_metrics(tail_metrics& out, tail_scale scale) noexcept {
  out.prefix_leaves = scale.prefix_leaves;
  out.tail_leaves = scale.tail_leaves;
  out.total_leaves = scale.prefix_leaves + scale.tail_leaves;
  out.prefix_planned_elements =
      scale.prefix_leaves * elements_per_leaf - tail_live_elements;
  out.tail_planned_elements = scale.tail_leaves * elements_per_leaf;
  out.live_elements = tail_live_elements;
}

template <bool WithFrontier>
static bool hold_phase(tail_metrics& out, tail_scale scale,
                       m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = tail_decision_cycles(iterations);
  set_scale_metrics(out, scale);
  auto total_plan = out.total_leaves * elements_per_leaf - tail_live_elements;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[tail_directory_capacity]{};
    tail_builder builder{};
    auto allocator_before = environment.allocator.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;
    bench_value* first = nullptr;
    bench_value* last = nullptr;

    compiler_memory_barrier();
    auto start = now_ns();
    if (!builder.initialize(environment.allocator, total_plan, directory,
                            tail_directory_capacity) ||
        !construct_count(builder, tail_live_elements, static_cast<int>(cycle),
                         first, last) ||
        !builder.try_release())
      return false;
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();

    auto allocator_after = environment.allocator.snapshot();
    auto builder_after = builder.snapshot();
    record_allocator_delta(out, allocator_before, allocator_after);
    out.operation_constructors +=
        tail_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        tail_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        tail_delta(bench_value::destructors, destructors_before);
    out.builder_full_token_validations += builder_after.full_token_validations;
    ++out.allocation_calls;
    ++out.release_calls;
    if (first == nullptr || last == nullptr) ++out.live_value_failures;
    out.checksum += builder_after.constructed_elements +
                    builder_after.destroyed_elements + cycle;
  }
  out.operations = cycles;
  out.retained_leaves = out.total_leaves;
  out.retained_bytes = out.total_leaves * leaf_bytes;
  out.final_planned_elements = total_plan;
  out.final_element_capacity = out.total_leaves * elements_per_leaf;
  return finish_tail_environment(environment, out);
}

template <bool WithFrontier>
static bool rebuild_phase(tail_metrics& out, tail_scale scale,
                          m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = tail_decision_cycles(iterations);
  set_scale_metrics(out, scale);
  auto total_plan = out.total_leaves * elements_per_leaf - tail_live_elements;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[tail_directory_capacity]{};
    tail_builder builder{};
    auto allocator_before = environment.allocator.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    auto marker = static_cast<int>(cycle);

    compiler_memory_barrier();
    auto start = now_ns();
    if (!builder.initialize(environment.allocator, total_plan, directory,
                            tail_directory_capacity) ||
        !construct_count(builder, tail_live_elements, marker, first, last))
      return false;
    auto* original_first = first;
    if (!builder.try_release() ||
        !builder.initialize(environment.allocator, out.prefix_planned_elements,
                            directory, tail_directory_capacity))
      return false;
    first = nullptr;
    last = nullptr;
    if (!construct_count(builder, tail_live_elements, marker, first, last) ||
        !builder.try_release())
      return false;
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();

    auto allocator_after = environment.allocator.snapshot();
    auto builder_after = builder.snapshot();
    record_allocator_delta(out, allocator_before, allocator_after);
    out.operation_constructors +=
        tail_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        tail_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        tail_delta(bench_value::destructors, destructors_before);
    out.builder_full_token_validations += builder_after.full_token_validations;
    out.allocation_calls += 2;
    out.release_calls += 2;
    if (first != original_first) ++out.retained_pointer_failures;
    if (first == nullptr || first->value != marker) ++out.live_value_failures;
    out.checksum += builder_after.constructed_elements +
                    builder_after.destroyed_elements + cycle;
  }
  out.operations = cycles;
  out.retained_leaves = scale.prefix_leaves;
  out.decision_released_leaves = scale.tail_leaves;
  out.retained_bytes = scale.prefix_leaves * leaf_bytes;
  out.decision_released_bytes = scale.tail_leaves * leaf_bytes;
  out.final_planned_elements = out.prefix_planned_elements;
  out.final_element_capacity = scale.prefix_leaves * elements_per_leaf;
  return finish_tail_environment(environment, out);
}

template <bool WithFrontier>
static bool whole_phase(tail_metrics& out, tail_scale scale,
                        m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = tail_decision_cycles(iterations);
  set_scale_metrics(out, scale);
  auto total_plan = out.total_leaves * elements_per_leaf - tail_live_elements;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[tail_directory_capacity]{};
    tail_builder builder{};
    if (!builder.initialize(environment.allocator, total_plan, directory,
                            tail_directory_capacity))
      return false;
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    if (!construct_count(builder, tail_live_elements, static_cast<int>(cycle),
                         first, last))
      return false;
    auto* saved = first;
    auto allocator_before = environment.allocator.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;

    compiler_memory_barrier();
    auto start = now_ns();
    auto validated =
        environment.allocator.composite_segment(builder.composite_region(), 0);
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();
    if (!validated || first != saved || first->value != static_cast<int>(cycle))
      return false;

    auto allocator_after = environment.allocator.snapshot();
    record_allocator_delta(out, allocator_before, allocator_after);
    out.operation_constructors +=
        tail_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        tail_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        tail_delta(bench_value::destructors, destructors_before);
    if (cycle == 0) out.prefix_segments = builder.segment_count();
    out.final_segments = builder.segment_count();
    out.checksum += validated->size + cycle;
    if (!builder.try_release()) return false;
    ++out.allocation_calls;
    ++out.release_calls;
  }
  out.operations = cycles;
  out.retained_leaves = out.total_leaves;
  out.retained_bytes = out.total_leaves * leaf_bytes;
  out.final_planned_elements = total_plan;
  out.final_element_capacity = out.total_leaves * elements_per_leaf;
  return finish_tail_environment(environment, out);
}

template <bool WithFrontier>
static bool ordinary_full_phase(tail_metrics& out, tail_scale scale,
                                m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = tail_full_cycles(scale, iterations);
  set_scale_metrics(out, scale);
  auto total_plan = out.total_leaves * elements_per_leaf - tail_live_elements;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[tail_directory_capacity]{};
    tail_builder builder{};
    auto allocator_before = environment.allocator.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;
    bench_value* first = nullptr;
    bench_value* last = nullptr;

    compiler_memory_barrier();
    auto start = now_ns();
    if (!builder.initialize(environment.allocator, total_plan, directory,
                            tail_directory_capacity) ||
        !construct_count(builder, total_plan, static_cast<int>(cycle), first,
                         last) ||
        !builder.try_release())
      return false;
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();

    auto allocator_after = environment.allocator.snapshot();
    auto builder_after = builder.snapshot();
    record_allocator_delta(out, allocator_before, allocator_after);
    out.operation_constructors +=
        tail_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        tail_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        tail_delta(bench_value::destructors, destructors_before);
    out.builder_full_token_validations += builder_after.full_token_validations;
    ++out.allocation_calls;
    ++out.release_calls;
    if (first == nullptr || last == nullptr) ++out.live_value_failures;
    out.checksum += builder_after.constructed_elements +
                    builder_after.destroyed_elements + cycle;
  }
  out.operations = cycles;
  out.retained_leaves = out.total_leaves;
  out.retained_bytes = out.total_leaves * leaf_bytes;
  out.final_planned_elements = total_plan;
  out.final_element_capacity = out.total_leaves * elements_per_leaf;
  return finish_tail_environment(environment, out);
}

#if OGI_CDRA_BUILDER_DETACHABLE_TAIL
template <bool WithFrontier, bool Direct>
static bool surrender_phase(tail_metrics& out, tail_scale scale,
                            m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = tail_decision_cycles(iterations);
  set_scale_metrics(out, scale);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[tail_directory_capacity]{};
    x::cdra_builder_detachable_tail tail{};
    tail_builder builder{};
    if (!builder.initialize_with_detachable_tail(
            environment.allocator, out.prefix_planned_elements,
            out.tail_planned_elements, scale.tail_order, directory,
            tail_directory_capacity, tail))
      return false;
    if (cycle == 0) out.prefix_segments = builder.segment_count();
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    auto marker = static_cast<int>(cycle);
    if (!construct_count(builder, tail_live_elements, marker, first, last))
      return false;
    auto* saved = first;
    auto allocator_before = environment.allocator.snapshot();
    auto builder_before = builder.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;

    compiler_memory_barrier();
    auto start = now_ns();
    if constexpr (Direct) {
      if (!environment.allocator.release(tail.region)) return false;
      tail = {};
    } else {
      auto released = builder.try_surrender_detachable_tail(tail);
      if (!released || released->tail_leaves != scale.tail_leaves ||
          released->tail_bytes != scale.tail_leaves * leaf_bytes)
        return false;
    }
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();

    auto allocator_after = environment.allocator.snapshot();
    auto builder_after = builder.snapshot();
    record_allocator_delta(out, allocator_before, allocator_after);
    out.operation_constructors +=
        tail_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        tail_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        tail_delta(bench_value::destructors, destructors_before);
    out.builder_full_token_validations +=
        tail_delta(builder_after.full_token_validations,
                   builder_before.full_token_validations);
    if (tail || first != saved) ++out.retained_pointer_failures;
    if (first == nullptr || first->value != marker) ++out.live_value_failures;
    out.final_segments = builder.segment_count();
    out.checksum += first->value + out.final_segments + cycle;
    if (!builder.try_release()) return false;
    out.allocation_calls += 2;
    out.release_calls += 2;
  }
  out.operations = cycles;
  out.retained_leaves = scale.prefix_leaves;
  out.decision_released_leaves = scale.tail_leaves;
  out.retained_bytes = scale.prefix_leaves * leaf_bytes;
  out.decision_released_bytes = scale.tail_leaves * leaf_bytes;
  out.final_planned_elements = out.prefix_planned_elements;
  out.final_element_capacity = scale.prefix_leaves * elements_per_leaf;
  return finish_tail_environment(environment, out);
}

template <bool WithFrontier>
static bool surrender_lifecycle_phase(tail_metrics& out, tail_scale scale,
                                      m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = tail_decision_cycles(iterations);
  set_scale_metrics(out, scale);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[tail_directory_capacity]{};
    x::cdra_builder_detachable_tail tail{};
    tail_builder builder{};
    auto allocator_before = environment.allocator.snapshot();
    auto constructors_before = bench_value::direct_constructors;
    auto copies_before = bench_value::copy_move_constructors;
    auto destructors_before = bench_value::destructors;
    bench_value* first = nullptr;
    bench_value* last = nullptr;

    compiler_memory_barrier();
    auto start = now_ns();
    if (!builder.initialize_with_detachable_tail(
            environment.allocator, out.prefix_planned_elements,
            out.tail_planned_elements, scale.tail_order, directory,
            tail_directory_capacity, tail) ||
        !construct_count(builder, tail_live_elements, static_cast<int>(cycle),
                         first, last))
      return false;
    auto released = builder.try_surrender_detachable_tail(tail);
    if (!released || !builder.try_release()) return false;
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();

    auto allocator_after = environment.allocator.snapshot();
    auto builder_after = builder.snapshot();
    record_allocator_delta(out, allocator_before, allocator_after);
    out.operation_constructors +=
        tail_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        tail_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        tail_delta(bench_value::destructors, destructors_before);
    out.builder_full_token_validations += builder_after.full_token_validations;
    out.allocation_calls += 2;
    out.release_calls += 2;
    if (first == nullptr || last == nullptr) ++out.live_value_failures;
    out.checksum += builder_after.constructed_elements +
                    builder_after.destroyed_elements + cycle;
  }
  out.operations = cycles;
  out.retained_leaves = scale.prefix_leaves;
  out.decision_released_leaves = scale.tail_leaves;
  out.retained_bytes = scale.prefix_leaves * leaf_bytes;
  out.decision_released_bytes = scale.tail_leaves * leaf_bytes;
  out.final_planned_elements = out.prefix_planned_elements;
  out.final_element_capacity = scale.prefix_leaves * elements_per_leaf;
  return finish_tail_environment(environment, out);
}

template <bool WithFrontier, bool CompleteLifecycle>
static bool activate_phase(tail_metrics& out, tail_scale scale,
                           m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto cycles = tail_full_cycles(scale, iterations);
  set_scale_metrics(out, scale);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[tail_directory_capacity]{};
    x::cdra_builder_detachable_tail tail{};
    tail_builder builder{};
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    auto marker = static_cast<int>(cycle);
    x::cdra_snapshot allocator_before{};
    x::cdra_builder_snapshot builder_before{};
    m::size_t constructors_before{};
    m::size_t copies_before{};
    m::size_t destructors_before{};

    if constexpr (!CompleteLifecycle) {
      if (!builder.initialize_with_detachable_tail(
              environment.allocator, out.prefix_planned_elements,
              out.tail_planned_elements, scale.tail_order, directory,
              tail_directory_capacity, tail) ||
          !construct_count(builder, out.prefix_planned_elements, marker, first,
                           last))
        return false;
      allocator_before = environment.allocator.snapshot();
      builder_before = builder.snapshot();
      constructors_before = bench_value::direct_constructors;
      copies_before = bench_value::copy_move_constructors;
      destructors_before = bench_value::destructors;
    } else {
      allocator_before = environment.allocator.snapshot();
      constructors_before = bench_value::direct_constructors;
      copies_before = bench_value::copy_move_constructors;
      destructors_before = bench_value::destructors;
    }

    compiler_memory_barrier();
    auto start = now_ns();
    if constexpr (CompleteLifecycle) {
      if (!builder.initialize_with_detachable_tail(
              environment.allocator, out.prefix_planned_elements,
              out.tail_planned_elements, scale.tail_order, directory,
              tail_directory_capacity, tail) ||
          !construct_count(builder, out.prefix_planned_elements, marker, first,
                           last))
        return false;
    }
    auto activated = builder.try_activate_detachable_tail(tail);
    if (!activated || activated->tail_leaves != scale.tail_leaves || tail)
      return false;
    if constexpr (CompleteLifecycle) {
      if (!construct_count(builder, out.tail_planned_elements, marker, first,
                           last) ||
          !builder.try_release())
        return false;
    }
    out.elapsed_ns += now_ns() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();

    auto allocator_after = environment.allocator.snapshot();
    auto builder_after = builder.snapshot();
    record_allocator_delta(out, allocator_before, allocator_after);
    out.operation_constructors +=
        tail_delta(bench_value::direct_constructors, constructors_before);
    out.operation_copy_moves +=
        tail_delta(bench_value::copy_move_constructors, copies_before);
    out.operation_destructors +=
        tail_delta(bench_value::destructors, destructors_before);
    out.builder_full_token_validations +=
        tail_delta(builder_after.full_token_validations,
                   builder_before.full_token_validations);
    out.final_segments = CompleteLifecycle ? 0 : builder.segment_count();
    if (first == nullptr || last == nullptr) ++out.live_value_failures;
    out.checksum += activated->planned_size + activated->tail_bytes + cycle;
    if constexpr (!CompleteLifecycle) {
      if (!builder.try_release()) return false;
    }
    out.allocation_calls += 2;
    out.release_calls += 2;
  }
  out.operations = cycles;
  out.retained_leaves = out.total_leaves;
  out.retained_bytes = out.total_leaves * leaf_bytes;
  out.final_planned_elements =
      out.prefix_planned_elements + out.tail_planned_elements;
  out.final_element_capacity = out.total_leaves * elements_per_leaf;
  return finish_tail_environment(environment, out);
}
#endif

static bool tail_dispatch(const char* variant, const char* scale_name,
                          m::size_t iterations, tail_metrics& out) noexcept {
  tail_scale scale{};
  if (!tail_scale_for(scale_name, scale)) return false;
  if (strings_equal(variant, "hold_packed"))
    return hold_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "hold_frontier"))
    return hold_phase<true>(out, scale, iterations);
  if (strings_equal(variant, "rebuild_packed"))
    return rebuild_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "rebuild_frontier"))
    return rebuild_phase<true>(out, scale, iterations);
  if (strings_equal(variant, "whole_packed"))
    return whole_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "whole_frontier"))
    return whole_phase<true>(out, scale, iterations);
  if (strings_equal(variant, "ordinary_full_packed"))
    return ordinary_full_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "ordinary_full_frontier"))
    return ordinary_full_phase<true>(out, scale, iterations);
#if OGI_CDRA_BUILDER_DETACHABLE_TAIL
  if (strings_equal(variant, "surrender_packed"))
    return surrender_phase<false, false>(out, scale, iterations);
  if (strings_equal(variant, "surrender_frontier"))
    return surrender_phase<true, false>(out, scale, iterations);
  if (strings_equal(variant, "direct_packed"))
    return surrender_phase<false, true>(out, scale, iterations);
  if (strings_equal(variant, "direct_frontier"))
    return surrender_phase<true, true>(out, scale, iterations);
  if (strings_equal(variant, "lifecycle_surrender_packed"))
    return surrender_lifecycle_phase<false>(out, scale, iterations);
  if (strings_equal(variant, "lifecycle_surrender_frontier"))
    return surrender_lifecycle_phase<true>(out, scale, iterations);
  if (strings_equal(variant, "activate_packed"))
    return activate_phase<false, false>(out, scale, iterations);
  if (strings_equal(variant, "activate_frontier"))
    return activate_phase<true, false>(out, scale, iterations);
  if (strings_equal(variant, "lifecycle_activate_packed"))
    return activate_phase<false, true>(out, scale, iterations);
  if (strings_equal(variant, "lifecycle_activate_frontier"))
    return activate_phase<true, true>(out, scale, iterations);
#endif
  return false;
}

static bool tail_result_valid(const char* variant,
                              const tail_metrics& out) noexcept {
  auto surrendered = ::strncmp(variant, "surrender_", 10) == 0 ||
                     ::strncmp(variant, "direct_", 7) == 0 ||
                     ::strncmp(variant, "lifecycle_surrender_", 20) == 0;
  auto rebuild = ::strncmp(variant, "rebuild_", 8) == 0;
  auto decision_only = ::strncmp(variant, "surrender_", 10) == 0 ||
                       ::strncmp(variant, "direct_", 7) == 0 ||
                       ::strncmp(variant, "whole_", 6) == 0 ||
                       ::strncmp(variant, "activate_", 9) == 0;
  if (out.operations == 0 || out.elapsed_ns == 0 ||
      out.timer_boundaries != out.operations * 2 || out.prefix_leaves == 0 ||
      out.tail_leaves == 0 ||
      out.total_leaves != out.prefix_leaves + out.tail_leaves ||
      out.retained_bytes != out.retained_leaves * leaf_bytes ||
      out.decision_released_bytes !=
          out.decision_released_leaves * leaf_bytes ||
      out.operation_copy_moves != 0 || out.live_value_failures != 0 ||
      out.full_recovery == 0)
    return false;
  if ((surrendered || rebuild) &&
      (out.retained_leaves != out.prefix_leaves ||
       out.decision_released_leaves != out.tail_leaves))
    return false;
  if (!surrendered && !rebuild &&
      (out.retained_leaves != out.total_leaves ||
       out.decision_released_leaves != 0))
    return false;
  if (decision_only && out.operation_constructors != 0 &&
      ::strncmp(variant, "activate_", 9) != 0)
    return false;
  if ((::strncmp(variant, "surrender_", 10) == 0 ||
       ::strncmp(variant, "direct_", 7) == 0 ||
       ::strncmp(variant, "whole_", 6) == 0) &&
      out.operation_destructors != 0)
    return false;
  return true;
}

static void tail_print_header() noexcept {
  puts(
      "schema\tscale\tvariant\toperations\telapsed_ns\tprefix_leaves\t"
      "tail_leaves\ttotal_leaves\tretained_leaves\t"
      "decision_released_leaves\tretained_bytes\tdecision_released_bytes\t"
      "prefix_segments\tfinal_segments\tprefix_planned_elements\t"
      "tail_planned_elements\tfinal_planned_elements\t"
      "final_element_capacity\tlive_elements\toperation_constructors\t"
      "operation_copy_moves\toperation_destructors\t"
      "retained_pointer_failures\tlive_value_failures\tallocation_calls\t"
      "release_calls\townership_validation_nodes\trelease_parent_nodes\t"
      "acquire_searches\tsplit_operations\tcoalesce_operations\t"
      "builder_full_token_validations\tfull_recovery\tchecksum\t"
      "timer_boundaries");
}

static void tail_print_result(const char* scale, const char* variant,
                              const tail_metrics& out) noexcept {
  printf("cdra-builder-detachable-tail-v1\t%s\t%s", scale, variant);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.operations),
         static_cast<size_t>(out.elapsed_ns),
         static_cast<size_t>(out.prefix_leaves),
         static_cast<size_t>(out.tail_leaves),
         static_cast<size_t>(out.total_leaves),
         static_cast<size_t>(out.retained_leaves),
         static_cast<size_t>(out.decision_released_leaves),
         static_cast<size_t>(out.retained_bytes),
         static_cast<size_t>(out.decision_released_bytes));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.prefix_segments),
         static_cast<size_t>(out.final_segments),
         static_cast<size_t>(out.prefix_planned_elements),
         static_cast<size_t>(out.tail_planned_elements),
         static_cast<size_t>(out.final_planned_elements),
         static_cast<size_t>(out.final_element_capacity),
         static_cast<size_t>(out.live_elements),
         static_cast<size_t>(out.operation_constructors),
         static_cast<size_t>(out.operation_copy_moves));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.operation_destructors),
         static_cast<size_t>(out.retained_pointer_failures),
         static_cast<size_t>(out.live_value_failures),
         static_cast<size_t>(out.allocation_calls),
         static_cast<size_t>(out.release_calls),
         static_cast<size_t>(out.ownership_validation_nodes),
         static_cast<size_t>(out.release_parent_nodes),
         static_cast<size_t>(out.acquire_searches),
         static_cast<size_t>(out.split_operations));
  printf("\t%zu\t%zu\t%zu\t%llu\t%zu\n",
         static_cast<size_t>(out.coalesce_operations),
         static_cast<size_t>(out.builder_full_token_validations),
         static_cast<size_t>(out.full_recovery),
         static_cast<unsigned long long>(out.checksum),
         static_cast<size_t>(out.timer_boundaries));
}

static void tail_usage(const char* program) noexcept {
  fprintf(stderr, "usage: %s VARIANT SCALE [ITERATIONS]\n", program);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc < 3 || argc > 4) {
    tail_usage(argv[0]);
    return EXIT_FAILURE;
  }
  auto iterations = argc == 4 ? parse_size(argv[3]) : m::size_t{512};
  if (iterations == 0) {
    tail_usage(argv[0]);
    return EXIT_FAILURE;
  }

  bench_value::reset();
  tail_metrics out{};
  auto success = tail_dispatch(argv[1], argv[2], iterations, out);
  if (!success || !tail_result_valid(argv[1], out) ||
      bench_value::copy_move_constructors != 0 ||
      bench_value::direct_constructors != bench_value::destructors) {
    fprintf(stderr, "CDRA detachable-tail benchmark invariant failure\n");
    return EXIT_FAILURE;
  }
  tail_print_header();
  tail_print_result(argv[2], argv[1], out);
  return EXIT_SUCCESS;
}
