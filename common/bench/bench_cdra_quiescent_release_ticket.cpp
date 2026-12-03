#ifndef OGI_CDRA_QUIESCENT_RELEASE_TICKET
#define OGI_CDRA_QUIESCENT_RELEASE_TICKET 0
#endif

// Reuse the established 4 GiB CDRA arena, builder value instrumentation,
// clock, topology metrics, and recovery probes. Embedded entry points are not
// called.
#define OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN 1
#include "bench_cdra_builder_teardown.cpp"
#undef OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN

namespace {

using ticket_builder = x::cdra_planned_builder<bench_value, cdra>;

constexpr m::size_t ticket_directory_capacity = 16;
constexpr m::size_t ticket_live_elements = 17;

// This musl lane resolves clock_gettime through a syscall costing roughly
// 1.35 microseconds. Use the invariant x86 TSC for the measured interval and
// calibrate it once against CLOCK_MONOTONIC outside every workload.
static uint64_t ticket_calibration_ticks{};
static m::size_t ticket_calibration_ns{};

static uint64_t ticket_now_ticks() noexcept {
  uint32_t low{};
  uint32_t high{};
  __asm__ __volatile__("lfence\n\trdtsc\n\tlfence"
                       : "=a"(low), "=d"(high)
                       :
                       : "memory");
  return (static_cast<uint64_t>(high) << 32) | low;
}

static bool calibrate_ticket_clock() noexcept {
  constexpr m::size_t calibration_window_ns = 20 * 1000 * 1000;
  auto start_ns = now_ns();
  auto start_ticks = ticket_now_ticks();
  m::size_t end_ns{};
  do {
    end_ns = now_ns();
  } while (end_ns - start_ns < calibration_window_ns);
  auto end_ticks = ticket_now_ticks();
  ticket_calibration_ticks = end_ticks - start_ticks;
  ticket_calibration_ns = end_ns - start_ns;
  return ticket_calibration_ticks != 0 && ticket_calibration_ns != 0;
}

static m::size_t ticket_ticks_to_ns(uint64_t ticks) noexcept {
  auto converted = static_cast<long double>(ticks) *
                   static_cast<long double>(ticket_calibration_ns) /
                   static_cast<long double>(ticket_calibration_ticks);
  return converted < 1 ? 1 : static_cast<m::size_t>(converted);
}

struct ticket_scale {
  m::size_t prefix_leaves{};
  m::size_t tail_leaves{};
  unsigned tail_order{};
};

struct ticket_metrics {
  metrics common{};
  m::size_t prefix_leaves{};
  m::size_t tail_leaves{};
  m::size_t total_leaves{};
  m::size_t decision_released_leaves{};
  m::size_t decision_released_bytes{};
  m::size_t live_elements{};
  m::size_t operation_constructors{};
  m::size_t operation_copy_moves{};
  m::size_t operation_destructors{};
  m::size_t retained_pointer_failures{};
  m::size_t live_value_failures{};
  m::size_t generation_start{};
  m::size_t generation_end{};
  m::size_t generation_delta{};
  m::size_t ticket_refresh_attempts{};
  m::size_t ticket_refresh_successes{};
  m::size_t ticket_release_attempts{};
  m::size_t ticket_release_successes{};
  m::size_t ticket_fast_releases{};
  m::size_t ticket_stale_rejections{};
  m::size_t ticket_fallback_releases{};
  m::size_t ticket_target_state_reads{};
  m::size_t allocation_calls{};
  m::size_t release_calls{};
  m::size_t stale_mutations{};
  m::size_t full_recovery{};
  m::size_t timer_boundaries{};
  m::size_t allocator_bytes{sizeof(cdra)};
  m::size_t ticket_bytes{};
  uint64_t checksum{};
};

static bool ticket_scale_for(const char* name, ticket_scale& out) noexcept {
  if (strings_equal(name, "cache")) {
    out = {65, 64, 6};
    return true;
  }
  if (strings_equal(name, "standard")) {
    out = {513, 512, 9};
    return true;
  }
  return false;
}

static m::size_t ticket_cycles(m::size_t iterations) noexcept {
  auto result = iterations / 8;
  return result == 0 ? 1 : result;
}

static x::cdra_request exact_order_request(unsigned order) noexcept {
  return {.min_order = order,
          .preferred_order = order,
          .max_order = order,
          .placement = x::cdra_placement::pack_for_coalescing,
          .growth_order = x::cdra_no_growth_order};
}

static void set_ticket_scale(ticket_metrics& out, ticket_scale scale) noexcept {
  out.prefix_leaves = scale.prefix_leaves;
  out.tail_leaves = scale.tail_leaves;
  out.total_leaves = scale.prefix_leaves + scale.tail_leaves;
  out.decision_released_leaves = scale.tail_leaves;
  out.decision_released_bytes = scale.tail_leaves * leaf_bytes;
  out.live_elements = ticket_live_elements;
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
  out.ticket_bytes = sizeof(x::cdra_quiescent_release_ticket);
#endif
}

static m::size_t ticket_delta(m::size_t after, m::size_t before) noexcept {
  return after >= before ? after - before : 0;
}

static void record_ticket_snapshot(ticket_metrics& out,
                                   const x::cdra_snapshot& before,
                                   const x::cdra_snapshot& after) noexcept {
  record_cdra_work(out.common, before, after);
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
  out.generation_start = before.topology_generation;
  out.generation_end = after.topology_generation;
  out.generation_delta =
      ticket_delta(after.topology_generation, before.topology_generation);
  out.ticket_refresh_attempts = ticket_delta(after.ticket_refresh_attempts,
                                             before.ticket_refresh_attempts);
  out.ticket_refresh_successes = ticket_delta(after.ticket_refresh_successes,
                                              before.ticket_refresh_successes);
  out.ticket_release_attempts = ticket_delta(after.ticket_release_attempts,
                                             before.ticket_release_attempts);
  out.ticket_release_successes = ticket_delta(after.ticket_release_successes,
                                              before.ticket_release_successes);
  out.ticket_fast_releases =
      ticket_delta(after.ticket_fast_releases, before.ticket_fast_releases);
  out.ticket_stale_rejections = ticket_delta(after.ticket_stale_rejections,
                                             before.ticket_stale_rejections);
  out.ticket_fallback_releases = ticket_delta(after.ticket_fallback_releases,
                                              before.ticket_fallback_releases);
  out.ticket_target_state_reads = ticket_delta(
      after.ticket_target_state_reads, before.ticket_target_state_reads);
#else
  (void)before;
  (void)after;
#endif
}

template <bool WithFrontier>
static bool ticket_finish(cdra_environment<WithFrontier>& environment,
                          ticket_metrics& out) noexcept {
  out.common.live_bytes = 0;
  if (!finish_cdra(environment, out.common)) return false;
  out.full_recovery = out.common.full_recovery;
  return out.full_recovery != 0;
}

template <bool WithFrontier>
class held_ticket_prefix {
  cdra_environment<WithFrontier>& environment_;
  x::cdra_region_id directory_[ticket_directory_capacity]{};
  x::cdra_composite_region composite_{};
  bench_value* value_{};
  int marker_{};

 public:
  explicit held_ticket_prefix(
      cdra_environment<WithFrontier>& environment) noexcept
      : environment_{environment} {}

  bool begin(m::size_t leaves, int marker) noexcept {
    auto acquired = environment_.allocator.try_acquire_composite(
        leaves, directory_, ticket_directory_capacity);
    if (!acquired) return false;
    composite_ = *acquired;
    auto first = environment_.allocator.composite_segment(composite_, 0);
    if (!first) return false;
    value_ = ::new (static_cast<void*>(first->data)) bench_value(marker);
    marker_ = marker;
    return value_->value == marker_;
  }

  bool valid() const noexcept {
    return value_ != nullptr && value_->value == marker_;
  }

  bench_value* address() const noexcept { return value_; }

  bool finish() noexcept {
    if (!valid()) return false;
    value_->~bench_value();
    value_ = nullptr;
    if (!environment_.allocator.release_composite(composite_)) return false;
    for (const auto& id : directory_)
      if (id != x::cdra_region_id{}) return false;
    return true;
  }
};

template <bool WithFrontier, bool Candidate, bool Refresh>
static bool hot_release_phase(ticket_metrics& out, ticket_scale scale,
                              m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  set_ticket_scale(out, scale);
  held_ticket_prefix<WithFrontier> prefix{environment};
  if (!prefix.begin(scale.prefix_leaves, 0x51)) return false;
  auto before = environment.allocator.snapshot();
  auto constructors_before = bench_value::direct_constructors;
  auto copies_before = bench_value::copy_move_constructors;
  auto destructors_before = bench_value::destructors;
  auto cycles = ticket_cycles(iterations);
  auto request = exact_order_request(scale.tail_order);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    bench_value* saved = prefix.address();
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
    if constexpr (Candidate) {
      x::cdra_quiescent_release_ticket ticket{};
      m::expected<x::cdra_region, x::cdra_errc> acquired =
          m::unexpected{x::cdra_errc::invalid_region};
      if constexpr (Refresh) {
        acquired = environment.allocator.try_acquire(request);
        if (!acquired) return false;
      } else {
        acquired = environment.allocator.try_acquire_with_release_ticket(
            request, ticket);
        if (!acquired || !ticket) return false;
      }
      compiler_memory_barrier();
      auto start = ticket_now_ticks();
      if constexpr (Refresh) {
        if (!environment.allocator.try_refresh_release_ticket(*acquired,
                                                              ticket) ||
            !environment.allocator.release_with_ticket(
                *acquired, ticket, x::cdra_stale_ticket_policy::reject))
          return false;
      } else if (!environment.allocator.release_with_ticket(
                     *acquired, ticket, x::cdra_stale_ticket_policy::reject)) {
        return false;
      }
      out.common.elapsed_ns += ticket_now_ticks() - start;
      out.timer_boundaries += 2;
      compiler_memory_barrier();
      if (ticket) return false;
    } else
#endif
    {
      auto acquired = environment.allocator.try_acquire(request);
      if (!acquired) return false;
      compiler_memory_barrier();
      auto start = ticket_now_ticks();
      if (!environment.allocator.release(*acquired)) return false;
      out.common.elapsed_ns += ticket_now_ticks() - start;
      out.timer_boundaries += 2;
      compiler_memory_barrier();
    }
    if (prefix.address() != saved) ++out.retained_pointer_failures;
    if (!prefix.valid()) ++out.live_value_failures;
    ++out.allocation_calls;
    ++out.release_calls;
    out.checksum += static_cast<uint64_t>(saved->value) + cycle;
  }
  auto after = environment.allocator.snapshot();
  record_ticket_snapshot(out, before, after);
  out.common.operations = cycles;
  out.operation_constructors =
      ticket_delta(bench_value::direct_constructors, constructors_before);
  out.operation_copy_moves =
      ticket_delta(bench_value::copy_move_constructors, copies_before);
  out.operation_destructors =
      ticket_delta(bench_value::destructors, destructors_before);
  if (!prefix.finish()) return false;
  return ticket_finish(environment, out);
}

template <bool WithFrontier, bool Candidate>
static bool exact_lifecycle_phase(ticket_metrics& out, ticket_scale scale,
                                  m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  set_ticket_scale(out, scale);
  held_ticket_prefix<WithFrontier> prefix{environment};
  if (!prefix.begin(scale.prefix_leaves, 0x52)) return false;
  auto before = environment.allocator.snapshot();
  auto cycles = ticket_cycles(iterations);
  auto request = exact_order_request(scale.tail_order);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    compiler_memory_barrier();
    auto start = ticket_now_ticks();
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
    if constexpr (Candidate) {
      x::cdra_quiescent_release_ticket ticket{};
      auto acquired = environment.allocator.try_acquire_with_release_ticket(
          request, ticket);
      if (!acquired || !ticket ||
          !environment.allocator.release_with_ticket(
              *acquired, ticket, x::cdra_stale_ticket_policy::reject) ||
          ticket)
        return false;
    } else
#endif
    {
      auto acquired = environment.allocator.try_acquire(request);
      if (!acquired || !environment.allocator.release(*acquired)) return false;
    }
    out.common.elapsed_ns += ticket_now_ticks() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();
    if (!prefix.valid()) ++out.live_value_failures;
    ++out.allocation_calls;
    ++out.release_calls;
    out.checksum += cycle + 1;
  }
  auto after = environment.allocator.snapshot();
  record_ticket_snapshot(out, before, after);
  out.common.operations = cycles;
  if (!prefix.finish()) return false;
  return ticket_finish(environment, out);
}

static bool construct_ticket_values(ticket_builder& builder, m::size_t count,
                                    int marker, bench_value*& first,
                                    bench_value*& last) noexcept {
  while (count != 0) {
    auto chunk = builder.try_construction_chunk();
    if (!chunk || chunk->capacity == 0) return false;
    auto amount = chunk->capacity < count ? chunk->capacity : count;
    for (m::size_t index = 0; index < amount; ++index) {
      auto* value = ::new (static_cast<void*>(chunk->data + index))
          bench_value(marker + static_cast<int>(chunk->logical_offset + index));
      if (first == nullptr) first = value;
      last = value;
    }
    if (!builder.commit_constructed(amount)) return false;
    count -= amount;
  }
  return first != nullptr && last != nullptr;
}

template <bool WithFrontier, bool Candidate, bool Rebuild>
static bool tail_lifecycle_phase(ticket_metrics& out, ticket_scale scale,
                                 m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  set_ticket_scale(out, scale);
  auto before = environment.allocator.snapshot();
  auto constructors_before = bench_value::direct_constructors;
  auto copies_before = bench_value::copy_move_constructors;
  auto destructors_before = bench_value::destructors;
  auto cycles = ticket_cycles(iterations);
  auto prefix_plan =
      scale.prefix_leaves * elements_per_leaf - ticket_live_elements;
  auto total_plan = out.total_leaves * elements_per_leaf - ticket_live_elements;
  auto request = exact_order_request(scale.tail_order);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id first_directory[ticket_directory_capacity]{};
    x::cdra_region_id second_directory[ticket_directory_capacity]{};
    ticket_builder first_builder{};
    ticket_builder second_builder{};
    bench_value* first = nullptr;
    bench_value* last = nullptr;
    auto marker = static_cast<int>(cycle * 64);
    compiler_memory_barrier();
    auto start = ticket_now_ticks();
    if constexpr (Rebuild) {
      if (!first_builder.initialize(environment.allocator, total_plan,
                                    first_directory,
                                    ticket_directory_capacity) ||
          !construct_ticket_values(first_builder, ticket_live_elements, marker,
                                   first, last) ||
          !first_builder.try_release())
        return false;
      first = nullptr;
      last = nullptr;
      if (!second_builder.initialize(environment.allocator, prefix_plan,
                                     second_directory,
                                     ticket_directory_capacity) ||
          !construct_ticket_values(second_builder, ticket_live_elements, marker,
                                   first, last) ||
          !second_builder.try_release())
        return false;
      out.allocation_calls += 2;
      out.release_calls += 2;
    } else {
      if (!first_builder.initialize(environment.allocator, prefix_plan,
                                    first_directory, ticket_directory_capacity))
        return false;
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
      if constexpr (Candidate) {
        x::cdra_quiescent_release_ticket ticket{};
        auto tail = environment.allocator.try_acquire_with_release_ticket(
            request, ticket);
        if (!tail || !ticket ||
            !construct_ticket_values(first_builder, ticket_live_elements,
                                     marker, first, last))
          return false;
        auto* saved = first;
        if (!environment.allocator.release_with_ticket(
                *tail, ticket, x::cdra_stale_ticket_policy::reject) ||
            ticket || first != saved || first->value != marker)
          return false;
      } else
#endif
      {
        auto tail = environment.allocator.try_acquire(request);
        if (!tail ||
            !construct_ticket_values(first_builder, ticket_live_elements,
                                     marker, first, last))
          return false;
        auto* saved = first;
        if (!environment.allocator.release(*tail) || first != saved ||
            first->value != marker)
          return false;
      }
      if (!first_builder.try_release()) return false;
      out.allocation_calls += 2;
      out.release_calls += 2;
    }
    out.common.elapsed_ns += ticket_now_ticks() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();
    out.checksum += static_cast<uint64_t>(marker) + cycle;
  }
  auto after = environment.allocator.snapshot();
  record_ticket_snapshot(out, before, after);
  out.common.operations = cycles;
  out.operation_constructors =
      ticket_delta(bench_value::direct_constructors, constructors_before);
  out.operation_copy_moves =
      ticket_delta(bench_value::copy_move_constructors, copies_before);
  out.operation_destructors =
      ticket_delta(bench_value::destructors, destructors_before);
  return ticket_finish(environment, out);
}

#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
template <bool WithFrontier, bool Fallback>
static bool stale_phase(ticket_metrics& out, ticket_scale scale,
                        m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  set_ticket_scale(out, scale);
  held_ticket_prefix<WithFrontier> prefix{environment};
  if (!prefix.begin(scale.prefix_leaves, 0x53)) return false;
  auto before = environment.allocator.snapshot();
  auto cycles = ticket_cycles(iterations);
  auto request = exact_order_request(scale.tail_order);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_quiescent_release_ticket ticket{};
    auto tail =
        environment.allocator.try_acquire_with_release_ticket(request, ticket);
    if (!tail || !ticket) return false;
    auto unrelated =
        environment.allocator.try_claim_exact({0, cdra::leaf_count - 1});
    if (!unrelated) return false;
    ++out.stale_mutations;
    compiler_memory_barrier();
    auto start = ticket_now_ticks();
    auto released = environment.allocator.release_with_ticket(
        *tail, ticket,
        Fallback ? x::cdra_stale_ticket_policy::validate_and_release
                 : x::cdra_stale_ticket_policy::reject);
    out.common.elapsed_ns += ticket_now_ticks() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();
    if constexpr (Fallback) {
      if (!released || ticket) return false;
    } else {
      if (released || released.error() != x::cdra_errc::stale_release_ticket ||
          !ticket || !environment.allocator.release(*tail))
        return false;
      ticket = {};
    }
    if (!environment.allocator.release(*unrelated) || !prefix.valid())
      return false;
    ++out.allocation_calls;
    ++out.release_calls;
    out.checksum += cycle + 7;
  }
  auto after = environment.allocator.snapshot();
  record_ticket_snapshot(out, before, after);
  out.common.operations = cycles;
  if (!prefix.finish()) return false;
  return ticket_finish(environment, out);
}
#endif

template <bool WithFrontier>
static bool composite_phase(ticket_metrics& out, ticket_scale scale,
                            m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  set_ticket_scale(out, scale);
  auto before = environment.allocator.snapshot();
  auto cycles = ticket_cycles(iterations);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[ticket_directory_capacity]{};
    compiler_memory_barrier();
    auto start = ticket_now_ticks();
    auto acquired = environment.allocator.try_acquire_composite(
        out.total_leaves, directory, ticket_directory_capacity);
    if (!acquired || !environment.allocator.release_composite(*acquired))
      return false;
    out.common.elapsed_ns += ticket_now_ticks() - start;
    out.timer_boundaries += 2;
    compiler_memory_barrier();
    for (const auto& id : directory)
      if (id != x::cdra_region_id{}) return false;
    ++out.allocation_calls;
    ++out.release_calls;
    out.checksum += cycle + 11;
  }
  auto after = environment.allocator.snapshot();
  record_ticket_snapshot(out, before, after);
  out.common.operations = cycles;
  return ticket_finish(environment, out);
}

template <bool WithFrontier>
static bool dispatch_topology(const char* workload, const char* mode,
                              ticket_metrics& out, ticket_scale scale,
                              m::size_t iterations) noexcept {
  if (strings_equal(workload, "hot")) {
    if (strings_equal(mode, "ordinary"))
      return hot_release_phase<WithFrontier, false, false>(out, scale,
                                                           iterations);
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
    if (strings_equal(mode, "ticket"))
      return hot_release_phase<WithFrontier, true, false>(out, scale,
                                                          iterations);
#endif
  }
  if (strings_equal(workload, "exact_lifecycle")) {
    if (strings_equal(mode, "ordinary"))
      return exact_lifecycle_phase<WithFrontier, false>(out, scale, iterations);
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
    if (strings_equal(mode, "ticket"))
      return exact_lifecycle_phase<WithFrontier, true>(out, scale, iterations);
#endif
  }
  if (strings_equal(workload, "tail_lifecycle")) {
    if (strings_equal(mode, "ordinary"))
      return tail_lifecycle_phase<WithFrontier, false, false>(out, scale,
                                                              iterations);
    if (strings_equal(mode, "rebuild"))
      return tail_lifecycle_phase<WithFrontier, false, true>(out, scale,
                                                             iterations);
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
    if (strings_equal(mode, "ticket"))
      return tail_lifecycle_phase<WithFrontier, true, false>(out, scale,
                                                             iterations);
#endif
  }
#if OGI_CDRA_QUIESCENT_RELEASE_TICKET
  if (strings_equal(workload, "stale")) {
    if (strings_equal(mode, "reject"))
      return stale_phase<WithFrontier, false>(out, scale, iterations);
    if (strings_equal(mode, "fallback"))
      return stale_phase<WithFrontier, true>(out, scale, iterations);
  }
  if (strings_equal(workload, "refresh") && strings_equal(mode, "ticket"))
    return hot_release_phase<WithFrontier, true, true>(out, scale, iterations);
#endif
  if (strings_equal(workload, "composite_lifecycle") &&
      strings_equal(mode, "ordinary"))
    return composite_phase<WithFrontier>(out, scale, iterations);
  return false;
}

static bool ticket_dispatch(const char* workload, const char* variant,
                            const char* scale_name, m::size_t iterations,
                            ticket_metrics& out) noexcept {
  ticket_scale scale{};
  if (!ticket_scale_for(scale_name, scale)) return false;
  const char* mode = nullptr;
  bool frontier = false;
  if (strings_equal(variant, "disabled_packed") ||
      strings_equal(variant, "enabled_packed"))
    mode = "ordinary";
  else if (strings_equal(variant, "disabled_frontier") ||
           strings_equal(variant, "enabled_frontier")) {
    mode = "ordinary";
    frontier = true;
  } else if (strings_equal(variant, "ticket_packed"))
    mode = "ticket";
  else if (strings_equal(variant, "ticket_frontier")) {
    mode = "ticket";
    frontier = true;
  } else if (strings_equal(variant, "rebuild_packed"))
    mode = "rebuild";
  else if (strings_equal(variant, "rebuild_frontier")) {
    mode = "rebuild";
    frontier = true;
  } else if (strings_equal(variant, "reject_packed"))
    mode = "reject";
  else if (strings_equal(variant, "reject_frontier")) {
    mode = "reject";
    frontier = true;
  } else if (strings_equal(variant, "fallback_packed"))
    mode = "fallback";
  else if (strings_equal(variant, "fallback_frontier")) {
    mode = "fallback";
    frontier = true;
  }
  if (mode == nullptr) return false;
  return frontier
             ? dispatch_topology<true>(workload, mode, out, scale, iterations)
             : dispatch_topology<false>(workload, mode, out, scale, iterations);
}

static void ticket_print_header() noexcept {
  puts(
      "schema\tworkload\tscale\tvariant\toperations\telapsed_ns\t"
      "prefix_leaves\ttail_leaves\ttotal_leaves\t"
      "decision_released_leaves\tdecision_released_bytes\tlive_elements\t"
      "operation_constructors\toperation_copy_moves\toperation_destructors\t"
      "retained_pointer_failures\tlive_value_failures\tallocation_calls\t"
      "release_calls\townership_validation_nodes\trelease_parent_nodes\t"
      "claim_preflight_nodes\tclaim_commit_nodes\tsplit_operations\t"
      "coalesce_operations\tgeneration_start\tgeneration_end\t"
      "generation_delta\tticket_refresh_attempts\tticket_refresh_successes\t"
      "ticket_release_attempts\tticket_release_successes\t"
      "ticket_fast_releases\tticket_stale_rejections\t"
      "ticket_fallback_releases\tticket_target_state_reads\t"
      "stale_mutations\tfull_recovery\tchecksum\ttimer_boundaries\t"
      "allocator_bytes\tticket_bytes");
}

static void ticket_print_result(const char* workload, const char* scale,
                                const char* variant,
                                const ticket_metrics& out) noexcept {
  printf("cdra-quiescent-release-ticket-v1\t%s\t%s\t%s", workload, scale,
         variant);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.common.operations),
         static_cast<size_t>(out.common.elapsed_ns),
         static_cast<size_t>(out.prefix_leaves),
         static_cast<size_t>(out.tail_leaves),
         static_cast<size_t>(out.total_leaves),
         static_cast<size_t>(out.decision_released_leaves),
         static_cast<size_t>(out.decision_released_bytes),
         static_cast<size_t>(out.live_elements));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.operation_constructors),
         static_cast<size_t>(out.operation_copy_moves),
         static_cast<size_t>(out.operation_destructors),
         static_cast<size_t>(out.retained_pointer_failures),
         static_cast<size_t>(out.live_value_failures),
         static_cast<size_t>(out.allocation_calls),
         static_cast<size_t>(out.release_calls));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.common.ownership_validation_nodes),
         static_cast<size_t>(out.common.release_parent_nodes),
         static_cast<size_t>(out.common.claim_preflight_nodes),
         static_cast<size_t>(out.common.claim_commit_nodes),
         static_cast<size_t>(out.common.split_operations),
         static_cast<size_t>(out.common.coalesce_operations));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.generation_start),
         static_cast<size_t>(out.generation_end),
         static_cast<size_t>(out.generation_delta),
         static_cast<size_t>(out.ticket_refresh_attempts),
         static_cast<size_t>(out.ticket_refresh_successes),
         static_cast<size_t>(out.ticket_release_attempts),
         static_cast<size_t>(out.ticket_release_successes),
         static_cast<size_t>(out.ticket_fast_releases),
         static_cast<size_t>(out.ticket_stale_rejections),
         static_cast<size_t>(out.ticket_fallback_releases),
         static_cast<size_t>(out.ticket_target_state_reads));
  printf("\t%zu\t%zu\t%llu\t%zu\t%zu\t%zu\n",
         static_cast<size_t>(out.stale_mutations),
         static_cast<size_t>(out.full_recovery),
         static_cast<unsigned long long>(out.checksum),
         static_cast<size_t>(out.timer_boundaries),
         static_cast<size_t>(out.allocator_bytes),
         static_cast<size_t>(out.ticket_bytes));
}

static void ticket_usage(const char* program) noexcept {
  fprintf(stderr, "usage: %s WORKLOAD VARIANT SCALE [ITERATIONS]\n", program);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strings_equal(argv[1], "--allocator-bytes")) {
    printf("%zu\n", sizeof(cdra));
    return EXIT_SUCCESS;
  }
  if (argc < 4 || argc > 5) {
    ticket_usage(argv[0]);
    return EXIT_FAILURE;
  }
  auto iterations = argc == 5 ? parse_size(argv[4]) : m::size_t{512};
  if (iterations == 0) {
    ticket_usage(argv[0]);
    return EXIT_FAILURE;
  }

  if (!calibrate_ticket_clock()) {
    fprintf(stderr, "CDRA release-ticket clock calibration failed\n");
    return EXIT_FAILURE;
  }
  bench_value::reset();
  ticket_metrics out{};
  auto success = ticket_dispatch(argv[1], argv[2], argv[3], iterations, out);
  if (!success || out.common.operations == 0 || out.common.elapsed_ns == 0 ||
      out.timer_boundaries != out.common.operations * 2 ||
      out.operation_copy_moves != 0 || out.retained_pointer_failures != 0 ||
      out.live_value_failures != 0 || out.full_recovery == 0 ||
      bench_value::copy_move_constructors != 0 ||
      bench_value::direct_constructors != bench_value::destructors) {
    fprintf(stderr,
            "CDRA quiescent release-ticket benchmark invariant failure\n");
    return EXIT_FAILURE;
  }
  out.common.elapsed_ns = ticket_ticks_to_ns(out.common.elapsed_ns);
  ticket_print_header();
  ticket_print_result(argv[1], argv[3], argv[2], out);
  return EXIT_SUCCESS;
}
