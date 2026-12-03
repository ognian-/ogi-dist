// Reuse the established 4 GiB arena, builder/raw/page controls, metrics, and
// recovery probes. The embedded entry point is not called.
#define OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN 1
#include "bench_cdra_builder_teardown.cpp"
#undef OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN

namespace {

struct empty_release_metrics {
  teardown_metrics teardown{};
  m::size_t complete_validation_passes{};
  m::size_t validation_publications{};
};

#if defined(OGI_CDRA_BUILDER_EXPLICIT_ABANDON) && \
    OGI_CDRA_BUILDER_EXPLICIT_ABANDON
template <bool WithFrontier>
class explicit_abandon_context {
  trivial_builder_context<WithFrontier> context_;

 public:
  explicit explicit_abandon_context(fast_metrics& out) noexcept
      : context_{out} {}

  bool begin(m::size_t elements) noexcept { return context_.begin(elements); }
  bool construct(m::size_t elements) noexcept {
    return context_.construct(elements);
  }
  bool seal() noexcept { return context_.seal(); }
  bool release() noexcept { return context_.abandon_unconstructed(); }
  [[nodiscard]] m::size_t constructed_segment_count(
      m::size_t elements) const noexcept {
    return context_.constructed_segment_count(elements);
  }
  [[nodiscard]] x::cdra_builder_snapshot builder_snapshot() const noexcept {
    return context_.builder_snapshot();
  }
  bool finish() noexcept { return context_.finish(); }
};

template <bool WithFrontier>
static bool explicit_abandon_phase(empty_release_metrics& out,
                                   m::size_t elements,
                                   m::size_t iterations) noexcept {
  explicit_abandon_context<WithFrontier> context{out.teardown.fast};
  return builder_release_phase<explicit_abandon_context<WithFrontier>, true>(
      context, out.teardown, elements, 0, iterations, false);
}
#endif

template <bool WithFrontier, bool Duplicate>
static bool direct_empty_release(empty_release_metrics& out, m::size_t elements,
                                 m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto& teardown = out.teardown;
  auto& common = teardown.fast.common;
  initialize_cdra_metrics<WithFrontier>(common);
  common.bookkeeping_bytes += sizeof(x::cdra_composite_region);
  common.directory_capacity = teardown_directory_capacity;
  common.directory_provisioned_bytes =
      teardown_directory_capacity * sizeof(x::cdra_region_id);

  auto layout = trivial_builder::layout_for(elements);
  if (!layout || layout->leaf_count == 0) return false;
  auto cycles = call_cycles(iterations);
  auto before = environment.allocator.snapshot();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[teardown_directory_capacity]{};
    auto composite = environment.allocator.try_acquire_composite(
        layout->leaf_count, directory, teardown_directory_capacity);
    if (!composite) return false;

    ++common.allocation_calls;
    common.requested_bytes += elements * sizeof(trivial_value);
    common.allocator_requested_bytes += composite->size;
    common.returned_bytes += composite->size;
    common.committed_bytes += composite->size;
    add_live(common, composite->size);
    record_directory(teardown.fast, composite->segment_count);

    auto first_id = directory[0];
    auto first_offset = (first_id.index << first_id.order) * leaf_bytes;
    auto* expected_first = environment.arena.data() + first_offset;
    auto expected_bytes = (m::size_t{1} << first_id.order) * leaf_bytes;

    compiler_memory_barrier();
    auto start = now_ns();
    ++out.validation_publications;
    compiler_memory_barrier();
    if constexpr (Duplicate) {
      auto first = environment.allocator.composite_segment(*composite, 0);
      if (!first || first->data != expected_first ||
          first->size != expected_bytes)
        return false;
    }
    if (!environment.allocator.release_composite(*composite)) return false;
    accumulate_elapsed(teardown.fast, start);
    compiler_memory_barrier();

    out.complete_validation_passes += Duplicate ? 2 : 1;
    teardown.state_resets += 1;
    teardown.fast.builder_full_token_validations += 1;
    common.live_bytes -= layout->allocated_bytes;
    ++common.release_calls;
    common.checksum +=
        first_id.order + first_id.index + out.validation_publications;
    for (const auto& id : directory)
      if (id != x::cdra_region_id{}) return false;
  }

  common.operations = cycles;
  teardown.planned_elements = cycles * elements;
  auto after = environment.allocator.snapshot();
  record_cdra_work(common, before, after);
  return out.validation_publications == cycles &&
         out.complete_validation_passes == cycles * (Duplicate ? 2 : 1) &&
         finish_cdra(environment, common);
}

static bool is_baseline_actual(const char* variant) noexcept {
  return strings_equal(variant, "actual_baseline_packed") ||
         strings_equal(variant, "actual_baseline_frontier") ||
         strings_equal(variant, "live_baseline");
}

static bool embedded_phase(const char* workload, const char* scale,
                           const char* variant, m::size_t iterations,
                           empty_release_metrics& out,
                           const char*& value_kind) noexcept {
#if defined(OGI_CDRA_BUILDER_EXPLICIT_ABANDON) && \
    OGI_CDRA_BUILDER_EXPLICIT_ABANDON
  if (strings_equal(workload, "release_empty") &&
      (strings_equal(variant, "actual_candidate_packed") ||
       strings_equal(variant, "actual_candidate_frontier"))) {
    auto elements = elements_for_scale(scale);
    if (elements == 0) return false;
    value_kind = "trivial";
    auto success =
        strings_equal(variant, "actual_candidate_packed")
            ? explicit_abandon_phase<false>(out, elements, iterations)
            : explicit_abandon_phase<true>(out, elements, iterations);
    if (!success) return false;
    auto releases = out.teardown.fast.common.release_calls;
    out.validation_publications =
        out.teardown.fast.builder_full_token_validations;
    out.complete_validation_passes = releases;
    return true;
  }
#endif
  const char* embedded_variant = nullptr;
  if (strings_equal(workload, "release_empty")) {
    if (strings_equal(variant, "actual_baseline_packed") ||
        strings_equal(variant, "actual_candidate_packed"))
      embedded_variant = "builder_trivial_packed";
    else if (strings_equal(variant, "actual_baseline_frontier") ||
             strings_equal(variant, "actual_candidate_frontier"))
      embedded_variant = "builder_trivial_frontier";
    else if (strings_equal(variant, "raw_packed") ||
             strings_equal(variant, "raw_frontier") ||
             strings_equal(variant, "page"))
      embedded_variant = variant;
  } else if (strings_equal(workload, "release_full") ||
             strings_equal(workload, "lifecycle")) {
    if (strings_equal(variant, "live_baseline") ||
        strings_equal(variant, "live_candidate"))
      embedded_variant = "builder_nontrivial_packed";
  }
  if (embedded_variant == nullptr) return false;
  if (!dispatch(workload, scale, embedded_variant, iterations, out.teardown,
                value_kind))
    return false;

  auto releases = out.teardown.fast.common.release_calls;
  auto builder_validations = out.teardown.fast.builder_full_token_validations;
  out.validation_publications = builder_validations;
  if (strings_equal(variant, "page")) {
    out.complete_validation_passes = 0;
  } else if (strings_equal(variant, "raw_packed") ||
             strings_equal(variant, "raw_frontier")) {
    out.complete_validation_passes = releases;
  } else if (strings_equal(workload, "release_empty")) {
    out.complete_validation_passes =
        releases * (is_baseline_actual(variant) ? 2 : 1);
  } else {
    // One validation while sealing, one builder pre-destruction validation,
    // and the allocator's release validation. This path is unchanged.
    out.complete_validation_passes = releases * 3;
  }
  return true;
}

static bool empty_dispatch(const char* workload, const char* scale,
                           const char* variant, m::size_t iterations,
                           empty_release_metrics& out,
                           const char*& value_kind) noexcept {
  auto elements = elements_for_scale(scale);
  if (elements == 0) return false;
  value_kind = "none";
  if (strings_equal(workload, "release_empty")) {
    if (strings_equal(variant, "direct_duplicate_packed"))
      return direct_empty_release<false, true>(out, elements, iterations);
    if (strings_equal(variant, "direct_single_packed"))
      return direct_empty_release<false, false>(out, elements, iterations);
    if (strings_equal(variant, "direct_duplicate_frontier"))
      return direct_empty_release<true, true>(out, elements, iterations);
    if (strings_equal(variant, "direct_single_frontier"))
      return direct_empty_release<true, false>(out, elements, iterations);
  }
  return embedded_phase(workload, scale, variant, iterations, out, value_kind);
}

static void empty_print_header() noexcept {
  puts(
      "schema\tworkload\tscale\tvariant\tvalue_kind\toperations\t"
      "elapsed_ns\trequested_bytes\tallocated_bytes\tlive_bytes\t"
      "peak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\t"
      "directory_entries\tdirectory_capacity\tdirectory_bytes\tsegments\t"
      "planned_elements\tconstructed_elements\tdestroyed_elements\t"
      "copy_move_constructors\tdestructor_calls\tsaved_pointer_failures\t"
      "allocation_calls\trelease_calls\tallocator_plan_attempts\t"
      "ownership_validation_nodes\trelease_parent_nodes\tsplit_operations\t"
      "coalesce_operations\tbuilder_full_token_validations\t"
      "complete_validation_passes\tvalidation_publications\tstate_resets\t"
      "largest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\t"
      "timer_boundaries");
}

static void empty_print_result(const char* workload, const char* scale,
                               const char* variant, const char* value_kind,
                               const empty_release_metrics& out) noexcept {
  const auto& teardown = out.teardown;
  const auto& value = teardown.fast.common;
  printf("cdra-builder-empty-release-v1\t%s\t%s\t%s\t%s", workload, scale,
         variant, value_kind);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.operations),
         static_cast<size_t>(value.elapsed_ns),
         static_cast<size_t>(value.requested_bytes),
         static_cast<size_t>(value.allocator_requested_bytes),
         static_cast<size_t>(value.live_bytes),
         static_cast<size_t>(value.peak_owned_bytes));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.metadata_bytes),
         static_cast<size_t>(value.frontier_bytes),
         static_cast<size_t>(value.bookkeeping_bytes),
         static_cast<size_t>(value.directory_used_entries),
         static_cast<size_t>(value.directory_capacity),
         static_cast<size_t>(value.directory_provisioned_bytes),
         static_cast<size_t>(value.segments_returned));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(teardown.planned_elements),
         static_cast<size_t>(value.elements_constructed),
         static_cast<size_t>(teardown.logical_destroyed_elements),
         static_cast<size_t>(value.copy_move_constructors),
         static_cast<size_t>(value.destructor_calls),
         static_cast<size_t>(value.saved_pointer_failures));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.allocation_calls),
         static_cast<size_t>(value.release_calls),
         static_cast<size_t>(value.plan_attempts),
         static_cast<size_t>(value.ownership_validation_nodes),
         static_cast<size_t>(value.release_parent_nodes),
         static_cast<size_t>(value.split_operations),
         static_cast<size_t>(value.coalesce_operations));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(teardown.fast.builder_full_token_validations),
         static_cast<size_t>(out.complete_validation_passes),
         static_cast<size_t>(out.validation_publications),
         static_cast<size_t>(teardown.state_resets),
         static_cast<size_t>(value.largest_free_bytes));
  printf("\t%zu\t%zu\t%llu\t%zu\n",
         static_cast<size_t>(value.late_large_success),
         static_cast<size_t>(value.full_recovery),
         static_cast<unsigned long long>(value.checksum),
         static_cast<size_t>(teardown.fast.timer_boundaries));
}

static bool empty_result_valid(const char* workload, const char* variant,
                               const empty_release_metrics& out) noexcept {
  const auto& common = out.teardown.fast.common;
  auto empty = strings_equal(workload, "release_empty");
  auto direct = ::strncmp(variant, "direct_", 7) == 0;
  auto builder = ::strncmp(variant, "actual_", 7) == 0 ||
                 ::strncmp(variant, "live_", 5) == 0;
  return common.operations != 0 && common.elapsed_ns != 0 &&
         out.teardown.fast.timer_boundaries != 0 && common.live_bytes == 0 &&
         common.returned_bytes == common.committed_bytes &&
         common.copy_move_constructors == 0 &&
         common.saved_pointer_failures == 0 &&
         common.allocation_calls == common.release_calls &&
         common.late_large_success != 0 && common.full_recovery != 0 &&
         out.validation_publications ==
             out.teardown.fast.builder_full_token_validations &&
         (!empty || (common.elements_constructed == 0 &&
                     out.teardown.logical_destroyed_elements == 0 &&
                     common.destructor_calls == 0)) &&
         (empty || !builder ||
          (common.elements_constructed != 0 &&
           out.teardown.logical_destroyed_elements ==
               common.elements_constructed &&
           common.destructor_calls == common.elements_constructed)) &&
         (!direct ||
          (out.complete_validation_passes ==
               common.operations *
                   (strings_equal(variant, "direct_duplicate_packed") ||
                            strings_equal(variant, "direct_duplicate_frontier")
                        ? 2
                        : 1) &&
           out.validation_publications == common.operations));
}

static void empty_usage(const char* program) noexcept {
  fprintf(stderr, "usage: %s VARIANT WORKLOAD SCALE [ITERATIONS]\n", program);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc < 4 || argc > 5) {
    empty_usage(argv[0]);
    return EXIT_FAILURE;
  }
  auto iterations = argc == 5 ? parse_size(argv[4]) : m::size_t{512};
  if (iterations == 0) {
    empty_usage(argv[0]);
    return EXIT_FAILURE;
  }

  auto pair_packed_ab = strings_equal(argv[1], "direct_pair_packed_ab");
  auto pair_packed_ba = strings_equal(argv[1], "direct_pair_packed_ba");
  auto pair_frontier_ab = strings_equal(argv[1], "direct_pair_frontier_ab");
  auto pair_frontier_ba = strings_equal(argv[1], "direct_pair_frontier_ba");
  if (pair_packed_ab || pair_packed_ba || pair_frontier_ab ||
      pair_frontier_ba) {
    if (!strings_equal(argv[2], "release_empty")) return EXIT_FAILURE;
    auto packed = pair_packed_ab || pair_packed_ba;
    auto ab = pair_packed_ab || pair_frontier_ab;
    const char* duplicate =
        packed ? "direct_duplicate_packed" : "direct_duplicate_frontier";
    const char* single =
        packed ? "direct_single_packed" : "direct_single_frontier";
    const char* first = ab ? duplicate : single;
    const char* second = ab ? single : duplicate;
    empty_release_metrics first_out{};
    empty_release_metrics second_out{};
    const char* first_kind = "none";
    const char* second_kind = "none";
    if (!empty_dispatch(argv[2], argv[3], first, iterations, first_out,
                        first_kind) ||
        !empty_dispatch(argv[2], argv[3], second, iterations, second_out,
                        second_kind) ||
        !empty_result_valid(argv[2], first, first_out) ||
        !empty_result_valid(argv[2], second, second_out)) {
      fprintf(stderr,
              "CDRA paired empty-release benchmark invariant failure\n");
      return EXIT_FAILURE;
    }
    empty_print_header();
    empty_print_result(argv[2], argv[3], first, first_kind, first_out);
    empty_print_result(argv[2], argv[3], second, second_kind, second_out);
    return EXIT_SUCCESS;
  }

  bench_value::reset();
  empty_release_metrics out{};
  const char* value_kind = "none";
  auto success =
      empty_dispatch(argv[2], argv[3], argv[1], iterations, out, value_kind);
  out.teardown.fast.common.copy_move_constructors =
      bench_value::copy_move_constructors;
  out.teardown.fast.common.destructor_calls = bench_value::destructors;

  if (!success || !empty_result_valid(argv[2], argv[1], out)) {
    fprintf(stderr, "CDRA empty-release benchmark invariant failure\n");
    return EXIT_FAILURE;
  }

  empty_print_header();
  empty_print_result(argv[2], argv[3], argv[1], value_kind, out);
  return EXIT_SUCCESS;
}
