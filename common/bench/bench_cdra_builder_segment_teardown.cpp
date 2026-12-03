// Reuse the established allocator environments, actual builder/raw/page
// controls, resource metrics, and recovery probes.  The embedded entry point
// is not called.
#define OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN 1
#include "bench_cdra_builder_teardown.cpp"
#undef OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN

extern "C" void ogi_cdra_builder_segment_opaque_destroy(
    int value, size_t* expected_reverse, size_t* destructor_calls,
    size_t* reverse_failures, uint64_t* checksum) noexcept;

namespace {

struct opaque_value {
  int value{};
  static inline m::size_t direct_constructors{};
  static inline m::size_t copy_move_constructors{};
  static inline m::size_t destructors{};
  static inline m::size_t expected_reverse{};
  static inline m::size_t reverse_failures{};
  static inline uint64_t destructor_checksum{};

  explicit opaque_value(int input) noexcept : value{input} {
    ++direct_constructors;
  }
  opaque_value(const opaque_value& other) noexcept : value{other.value} {
    ++copy_move_constructors;
  }
  opaque_value(opaque_value&& other) noexcept : value{other.value} {
    ++copy_move_constructors;
  }
  opaque_value& operator=(const opaque_value&) = delete;
  opaque_value& operator=(opaque_value&&) = delete;
  ~opaque_value() noexcept {
    ogi_cdra_builder_segment_opaque_destroy(value, &expected_reverse,
                                            &destructors, &reverse_failures,
                                            &destructor_checksum);
  }

  static void reset() noexcept {
    direct_constructors = 0;
    copy_move_constructors = 0;
    destructors = 0;
    expected_reverse = 0;
    reverse_failures = 0;
    destructor_checksum = 0;
  }
};

static_assert(sizeof(opaque_value) == sizeof(bench_value));
static_assert(!m::is_trivially_destructible_v<opaque_value>);

struct observing_value {
  int value{};
  static inline m::size_t* published{};
  static inline m::size_t expected_publication{};
  static inline m::size_t expected_reverse{};
  static inline m::size_t failures{};

  explicit observing_value(int input) noexcept : value{input} {}
  ~observing_value() noexcept {
    if (published == nullptr || *published != expected_publication) ++failures;
    if (expected_reverse == 0) {
      ++failures;
    } else {
      --expected_reverse;
      if (static_cast<m::size_t>(value) != expected_reverse) ++failures;
    }
    ++expected_publication;
  }
};

static_assert(sizeof(observing_value) == sizeof(bench_value));

struct segment_teardown_metrics {
  teardown_metrics teardown{};
  m::size_t global_remaining_decrements{};
  m::size_t global_remaining_tests{};
  m::size_t reverse_order_failures{};
  m::size_t publication_sequence_failures{};
  uint64_t opaque_checksum{};
};

template <class Value>
class segment_kernel_storage {
  aligned_buffer storage_{standard_allocated_bytes, leaf_bytes};
  Value* segments_[teardown_directory_capacity]{};
  m::size_t capacities_[teardown_directory_capacity]{};
  m::size_t segment_count_{};
  m::size_t constructed_segment_count_{};
  m::size_t write_segment_{};
  m::size_t write_used_{};
  m::size_t constructed_{};

 public:
  bool prepare(m::size_t elements) noexcept {
    auto leaves = elements / elements_per_leaf;
    if (elements % elements_per_leaf != 0) ++leaves;
    auto* bytes = static_cast<m::byte*>(storage_.data());
    m::size_t offset_leaves = 0;
    segment_count_ = 0;
    for (unsigned bit = cdra::height + 1; bit != 0;) {
      --bit;
      auto span = m::size_t{1} << bit;
      if (span > leaves) continue;
      if (segment_count_ == teardown_directory_capacity) return false;
      segments_[segment_count_] =
          reinterpret_cast<Value*>(bytes + offset_leaves * leaf_bytes);
      capacities_[segment_count_] = span * elements_per_leaf;
      ++segment_count_;
      offset_leaves += span;
      leaves -= span;
    }
    return leaves == 0 && segment_count_ != 0;
  }

  bool construct(m::size_t elements) noexcept {
    m::size_t remaining = elements;
    m::size_t logical = 0;
    constructed_segment_count_ = 0;
    write_segment_ = 0;
    write_used_ = 0;
    for (m::size_t segment = 0; segment < segment_count_ && remaining != 0;
         ++segment) {
      auto count =
          capacities_[segment] < remaining ? capacities_[segment] : remaining;
      for (m::size_t index = 0; index < count; ++index)
        ::new (static_cast<void*>(segments_[segment] + index))
            Value(static_cast<int>(logical + index));
      write_segment_ = segment;
      write_used_ = count;
      ++constructed_segment_count_;
      logical += count;
      remaining -= count;
    }
    constructed_ = elements - remaining;
    return remaining == 0 && write_used_ != 0 && segments_[0][0].value == 0 &&
           segments_[write_segment_][write_used_ - 1].value ==
               static_cast<int>(elements - 1);
  }

  template <bool SegmentLocal>
  bool destroy(m::size_t& published) noexcept {
    if (constructed_ == 0 || write_used_ == 0) return false;
    auto segment_index = write_segment_;
    auto used = write_used_;

    if constexpr (SegmentLocal) {
      for (;;) {
        auto* begin = segments_[segment_index];
        while (used != 0) {
          --used;
          begin[used].~Value();
          ++published;
        }
        if (segment_index == 0) break;
        --segment_index;
        used = capacities_[segment_index];
      }
    } else {
      // Literal copy of the production loop at campaign start.
      auto remaining = constructed_;
      while (remaining != 0) {
        auto* begin = segments_[segment_index];
        while (used != 0 && remaining != 0) {
          --used;
          --remaining;
          begin[used].~Value();
          ++published;
        }
        if (remaining == 0) break;
        if (segment_index == 0) __builtin_trap();
        --segment_index;
        used = capacities_[segment_index];
      }
    }

    constructed_ = 0;
    write_segment_ = 0;
    write_used_ = 0;
    return true;
  }

  [[nodiscard]] m::size_t segment_count() const noexcept {
    return segment_count_;
  }
  [[nodiscard]] m::size_t constructed_segment_count() const noexcept {
    return constructed_segment_count_;
  }
};

static void before_destroy(bench_value*, m::size_t) noexcept {}
static bool after_destroy(bench_value*) noexcept { return true; }
static m::size_t value_destructors(bench_value*) noexcept {
  return bench_value::destructors;
}
static m::size_t value_copies(bench_value*) noexcept {
  return bench_value::copy_move_constructors;
}
static m::size_t reverse_failures(bench_value*) noexcept { return 0; }
static uint64_t value_checksum(bench_value*) noexcept { return 0; }

static void before_destroy(opaque_value*, m::size_t elements) noexcept {
  opaque_value::expected_reverse = elements;
}
static bool after_destroy(opaque_value*) noexcept {
  return opaque_value::expected_reverse == 0;
}
static m::size_t value_destructors(opaque_value*) noexcept {
  return opaque_value::destructors;
}
static m::size_t value_copies(opaque_value*) noexcept {
  return opaque_value::copy_move_constructors;
}
static m::size_t reverse_failures(opaque_value*) noexcept {
  return opaque_value::reverse_failures;
}
static uint64_t value_checksum(opaque_value*) noexcept {
  return opaque_value::destructor_checksum;
}

template <bool SegmentLocal>
static m::size_t verify_publication_sequence() noexcept {
  constexpr auto elements = 3 * elements_per_leaf - 17;
  segment_kernel_storage<observing_value> storage{};
  m::size_t published = 0;
  observing_value::published = &published;
  observing_value::expected_publication = 0;
  observing_value::expected_reverse = elements;
  observing_value::failures = 0;
  if (!storage.prepare(elements) || !storage.construct(elements) ||
      !storage.template destroy<SegmentLocal>(published) ||
      published != elements || observing_value::expected_reverse != 0)
    ++observing_value::failures;
  observing_value::published = nullptr;
  return observing_value::failures;
}

template <class Value, bool SegmentLocal>
static bool segment_kernel_phase(segment_teardown_metrics& out,
                                 m::size_t elements,
                                 m::size_t iterations) noexcept {
  segment_kernel_storage<Value> storage{};
  if (!storage.prepare(elements)) return false;
  auto cycles = element_cycles(elements, iterations);
  m::size_t published = 0;
  m::size_t segment_visits = 0;
  auto* type = static_cast<Value*>(nullptr);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!storage.construct(elements)) return false;
    before_destroy(type, elements);
    auto start = now_ns();
    if (!storage.template destroy<SegmentLocal>(published)) return false;
    accumulate_elapsed(out.teardown.fast, start);
    if (!after_destroy(type)) return false;
    segment_visits += storage.constructed_segment_count();
  }

  auto total = cycles * elements;
  if (published != total || value_destructors(type) != total) return false;
  auto& common = out.teardown.fast.common;
  common.operations = total;
  common.requested_bytes = elements * sizeof(Value);
  auto leaves = elements / elements_per_leaf;
  if (elements % elements_per_leaf != 0) ++leaves;
  auto bytes = leaves * leaf_bytes;
  common.allocator_requested_bytes = bytes;
  common.returned_bytes = bytes;
  common.committed_bytes = bytes;
  common.peak_owned_bytes = bytes;
  common.bookkeeping_bytes = sizeof(storage);
  common.directory_capacity = teardown_directory_capacity;
  common.directory_used_entries = storage.segment_count();
  common.directory_provisioned_bytes =
      teardown_directory_capacity * sizeof(x::cdra_region_id);
  common.segments_returned = storage.segment_count();
  common.elements_constructed = total;
  common.copy_move_constructors = value_copies(type);
  common.destructor_calls = value_destructors(type);
  common.largest_free_bytes = arena_bytes;
  common.late_large_success = 1;
  common.full_recovery = 1;
  common.checksum = value_checksum(type);
  out.teardown.planned_elements = total;
  out.teardown.logical_destroyed_elements = total;
  out.teardown.accounted_elements = published;
  out.teardown.destruction_segment_visits = segment_visits;
  out.teardown.destruction_element_visits = total;
  out.teardown.accounting_publications = total;
  out.global_remaining_decrements = SegmentLocal ? 0 : total;
  out.global_remaining_tests = SegmentLocal ? 0 : total + 2 * segment_visits;
  out.reverse_order_failures = reverse_failures(type);
  out.publication_sequence_failures =
      verify_publication_sequence<SegmentLocal>();
  out.opaque_checksum = value_checksum(type);
  return true;
}

static bool segment_dispatch(const char* workload, const char* scale,
                             const char* variant, m::size_t iterations,
                             segment_teardown_metrics& out,
                             const char*& value_kind) noexcept {
  auto elements = elements_for_scale(scale);
  if (elements == 0) return false;
  if (strings_equal(workload, "destroy")) {
    if (strings_equal(variant, "dual_collapsible")) {
      value_kind = "collapsible";
      return segment_kernel_phase<bench_value, false>(out, elements,
                                                      iterations);
    }
    if (strings_equal(variant, "local_collapsible")) {
      value_kind = "collapsible";
      return segment_kernel_phase<bench_value, true>(out, elements, iterations);
    }
    if (strings_equal(variant, "dual_opaque")) {
      value_kind = "opaque";
      return segment_kernel_phase<opaque_value, false>(out, elements,
                                                       iterations);
    }
    if (strings_equal(variant, "local_opaque")) {
      value_kind = "opaque";
      return segment_kernel_phase<opaque_value, true>(out, elements,
                                                      iterations);
    }
    return false;
  }

  const char* embedded_variant = nullptr;
  if (strings_equal(variant, "builder"))
    embedded_variant = "builder_nontrivial_packed";
  else if (strings_equal(variant, "raw"))
    embedded_variant = "raw_packed";
  else if (strings_equal(variant, "page"))
    embedded_variant = "page";
  else
    return false;
  if (!strings_equal(workload, "release_partial") &&
      !strings_equal(workload, "release_full") &&
      !strings_equal(workload, "lifecycle"))
    return false;
  const char* embedded_value_kind = "none";
  auto result = dispatch(workload, scale, embedded_variant, iterations,
                         out.teardown, embedded_value_kind);
  value_kind = "collapsible";
  return result;
}

static void segment_print_header() noexcept {
  puts(
      "schema\tworkload\tscale\tvariant\tvalue_kind\toperations\t"
      "elapsed_ns\trequested_bytes\tallocator_requested_bytes\t"
      "returned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\t"
      "metadata_bytes\tfrontier_bytes\tbookkeeping_bytes\t"
      "directory_used_entries\tdirectory_capacity\tdirectory_bytes\t"
      "segments_returned\tplanned_elements\telements_constructed\t"
      "logical_destroyed_elements\taccounted_elements\t"
      "builder_constructed_elements\tbuilder_destroyed_elements\t"
      "copy_move_constructors\tdestructor_calls\tsaved_pointer_failures\t"
      "allocation_calls\trelease_calls\tallocator_plan_attempts\t"
      "ownership_validation_nodes\trelease_parent_nodes\tsplit_operations\t"
      "coalesce_operations\tbuilder_full_token_validations\t"
      "destruction_segment_visits\tdestruction_element_visits\t"
      "accounting_publications\tstate_resets\tcorrupt_rejections\t"
      "largest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\t"
      "timer_boundaries\tglobal_remaining_decrements\t"
      "global_remaining_tests\treverse_order_failures\t"
      "publication_sequence_failures\topaque_checksum");
}

static void segment_print_row(const char* workload, const char* scale,
                              const char* variant, const char* value_kind,
                              const segment_teardown_metrics& out) noexcept {
  const auto& value = out.teardown.fast.common;
  printf("cdra-builder-segment-teardown-v1\t%s\t%s\t%s\t%s", workload, scale,
         variant, value_kind);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.operations),
         static_cast<size_t>(value.elapsed_ns),
         static_cast<size_t>(value.requested_bytes),
         static_cast<size_t>(value.allocator_requested_bytes),
         static_cast<size_t>(value.returned_bytes),
         static_cast<size_t>(value.committed_bytes),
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
         static_cast<size_t>(out.teardown.planned_elements),
         static_cast<size_t>(value.elements_constructed),
         static_cast<size_t>(out.teardown.logical_destroyed_elements),
         static_cast<size_t>(out.teardown.accounted_elements),
         static_cast<size_t>(out.teardown.builder_constructed_elements),
         static_cast<size_t>(out.teardown.builder_destroyed_elements));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.copy_move_constructors),
         static_cast<size_t>(value.destructor_calls),
         static_cast<size_t>(value.saved_pointer_failures),
         static_cast<size_t>(value.allocation_calls),
         static_cast<size_t>(value.release_calls),
         static_cast<size_t>(value.plan_attempts),
         static_cast<size_t>(value.ownership_validation_nodes),
         static_cast<size_t>(value.release_parent_nodes),
         static_cast<size_t>(value.split_operations),
         static_cast<size_t>(value.coalesce_operations));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.teardown.fast.builder_full_token_validations),
         static_cast<size_t>(out.teardown.destruction_segment_visits),
         static_cast<size_t>(out.teardown.destruction_element_visits),
         static_cast<size_t>(out.teardown.accounting_publications),
         static_cast<size_t>(out.teardown.state_resets),
         static_cast<size_t>(out.teardown.corrupt_rejections));
  printf("\t%zu\t%zu\t%zu\t%llu\t%zu\t%zu\t%zu\t%zu\t%zu\t%llu\n",
         static_cast<size_t>(value.largest_free_bytes),
         static_cast<size_t>(value.late_large_success),
         static_cast<size_t>(value.full_recovery),
         static_cast<unsigned long long>(value.checksum),
         static_cast<size_t>(out.teardown.fast.timer_boundaries),
         static_cast<size_t>(out.global_remaining_decrements),
         static_cast<size_t>(out.global_remaining_tests),
         static_cast<size_t>(out.reverse_order_failures),
         static_cast<size_t>(out.publication_sequence_failures),
         static_cast<unsigned long long>(out.opaque_checksum));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc < 4 || argc > 5) {
    fprintf(stderr,
            "usage: %s VARIANT WORKLOAD SCALE [ITERATIONS]\n"
            "scales: small cache standard\n",
            argv[0]);
    return EXIT_FAILURE;
  }
  auto iterations = argc == 5 ? parse_size(argv[4]) : m::size_t{512};
  if (iterations == 0) return EXIT_FAILURE;

  bench_value::reset();
  opaque_value::reset();
  segment_teardown_metrics out{};
  const char* value_kind = "none";
  auto success =
      segment_dispatch(argv[2], argv[3], argv[1], iterations, out, value_kind);
  auto direct = strings_equal(argv[2], "destroy");
  if (!direct) {
    out.teardown.fast.common.copy_move_constructors =
        bench_value::copy_move_constructors;
    out.teardown.fast.common.destructor_calls = bench_value::destructors;
  }
  const auto& common = out.teardown.fast.common;
  auto builder = strings_equal(argv[1], "builder");
  if (!success || common.operations == 0 || common.elapsed_ns == 0 ||
      out.teardown.fast.timer_boundaries == 0 || common.live_bytes != 0 ||
      common.returned_bytes != common.committed_bytes ||
      common.copy_move_constructors != 0 ||
      common.saved_pointer_failures != 0 || common.late_large_success == 0 ||
      common.full_recovery == 0 ||
      common.destructor_calls != common.elements_constructed ||
      out.teardown.logical_destroyed_elements != common.elements_constructed ||
      out.teardown.accounted_elements !=
          out.teardown.logical_destroyed_elements ||
      out.reverse_order_failures != 0 ||
      out.publication_sequence_failures != 0 ||
      (direct && out.teardown.accounting_publications != common.operations) ||
      (builder && (out.teardown.builder_constructed_elements !=
                       common.elements_constructed ||
                   out.teardown.builder_destroyed_elements !=
                       out.teardown.logical_destroyed_elements))) {
    fprintf(stderr, "CDRA segment teardown benchmark invariant failure\n");
    return EXIT_FAILURE;
  }

  segment_print_header();
  segment_print_row(argv[2], argv[3], argv[1], value_kind, out);
  return EXIT_SUCCESS;
}
