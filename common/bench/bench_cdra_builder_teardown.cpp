// Reuse the established 4 GiB arena, allocator/page controls, metrics, and
// recovery probes. The embedded entry points are not called.
#define OGI_CDRA_BUILDER_FAST_PATH_NO_MAIN 1
#include "bench_cdra_builder_fast_path.cpp"
#undef OGI_CDRA_BUILDER_FAST_PATH_NO_MAIN

namespace {

struct trivial_value {
  int value{};
};

static_assert(sizeof(trivial_value) == sizeof(bench_value));
static_assert(m::is_trivially_destructible_v<trivial_value>);
static_assert(!m::is_trivially_destructible_v<bench_value>);

using trivial_builder = x::cdra_planned_builder<trivial_value, cdra>;

constexpr m::size_t teardown_directory_capacity = 8;
constexpr m::size_t cache_payload_elements = 3 * elements_per_leaf - 17;

struct teardown_metrics {
  fast_metrics fast{};
  m::size_t planned_elements{};
  m::size_t logical_destroyed_elements{};
  m::size_t accounted_elements{};
  m::size_t builder_constructed_elements{};
  m::size_t builder_destroyed_elements{};
  m::size_t destruction_segment_visits{};
  m::size_t destruction_element_visits{};
  m::size_t accounting_publications{};
  m::size_t state_resets{};
  m::size_t corrupt_rejections{};
};

static m::size_t elements_for_scale(const char* scale) noexcept {
  if (strings_equal(scale, "small")) return elements_per_leaf / 4 + 3;
  if (strings_equal(scale, "cache")) return cache_payload_elements;
  if (strings_equal(scale, "standard")) return standard_elements;
  return 0;
}

static m::size_t element_cycles(m::size_t elements,
                                m::size_t iterations) noexcept {
  auto target = iterations * m::size_t{8192};
  auto cycles = target / elements;
  if (cycles == 0) cycles = 1;
  if (cycles > 4096) cycles = 4096;
  return cycles;
}

static m::size_t call_cycles(m::size_t iterations) noexcept {
  auto cycles = iterations / 8;
  return cycles == 0 ? 1 : cycles;
}

template <bool WithFrontier>
class trivial_builder_context {
 public:
  cdra_environment<WithFrontier> environment{};

 private:
  fast_metrics& out_;
  trivial_builder builder_{};
  x::cdra_region_id directory_[teardown_directory_capacity]{};
  x::cdra_snapshot before_{};
  m::size_t planned_elements_{};
  m::size_t current_bytes_{};
  trivial_value* first_{};
  trivial_value* last_{};

 public:
  explicit trivial_builder_context(fast_metrics& out) noexcept
      : out_{out}, before_{environment.allocator.snapshot()} {
    initialize_cdra_metrics<WithFrontier>(out_.common);
    out_.common.bookkeeping_bytes += sizeof(trivial_builder);
    out_.common.directory_capacity = teardown_directory_capacity;
    out_.common.directory_provisioned_bytes =
        teardown_directory_capacity * sizeof(x::cdra_region_id);
  }

  bool begin(m::size_t elements) noexcept {
    auto layout = trivial_builder::layout_for(elements);
    if (!layout ||
        !builder_.initialize(environment.allocator, elements, directory_,
                             teardown_directory_capacity))
      return false;
    planned_elements_ = elements;
    current_bytes_ = layout->allocated_bytes;
    first_ = nullptr;
    last_ = nullptr;
    ++out_.common.allocation_calls;
    out_.common.requested_bytes += elements * sizeof(trivial_value);
    out_.common.allocator_requested_bytes += current_bytes_;
    out_.common.returned_bytes += current_bytes_;
    out_.common.committed_bytes += current_bytes_;
    add_live(out_.common, current_bytes_);
    record_directory(out_, builder_.segment_count());
    for (m::size_t index = 0; index < builder_.segment_count(); ++index)
      out_.common.checksum += directory_[index].order + directory_[index].index;
    return true;
  }

  bool construct(m::size_t elements) noexcept {
    if (elements > planned_elements_) return false;
    m::size_t constructed = 0;
    while (constructed != elements) {
      ++out_.construction_chunk_queries;
      auto chunk = builder_.try_construction_chunk();
      if (!chunk || chunk->logical_offset != constructed) return false;
      auto count = chunk->capacity;
      if (count > elements - constructed) count = elements - constructed;
      for (m::size_t index = 0; index < count; ++index)
        ::new (static_cast<void*>(chunk->data + index))
            trivial_value{static_cast<int>(constructed + index)};
      if (first_ == nullptr) first_ = chunk->data;
      last_ = chunk->data + count - 1;
      if (!builder_.commit_constructed(count)) return false;
      ++out_.construction_commits;
      out_.common.elements_constructed += count;
      constructed += count;
    }
    if (elements != 0) {
      if (first_->value != 0 || last_->value != static_cast<int>(elements - 1))
        return false;
      out_.common.checksum += static_cast<uint64_t>(first_->value) +
                              static_cast<uint64_t>(last_->value);
    }
    return true;
  }

  bool seal() noexcept { return static_cast<bool>(builder_.try_seal()); }

  bool release() noexcept {
    auto first_address = reinterpret_cast<m::uintptr_t>(first_);
    auto last_address = reinterpret_cast<m::uintptr_t>(last_);
    if (!builder_.try_release()) return false;
    if (first_ != nullptr &&
        (reinterpret_cast<m::uintptr_t>(first_) != first_address ||
         reinterpret_cast<m::uintptr_t>(last_) != last_address))
      ++out_.common.saved_pointer_failures;
    for (m::size_t index = 0; index < teardown_directory_capacity; ++index)
      if (directory_[index] != x::cdra_region_id{}) return false;
    out_.common.live_bytes -= current_bytes_;
    current_bytes_ = 0;
    planned_elements_ = 0;
    first_ = nullptr;
    last_ = nullptr;
    ++out_.common.release_calls;
    return true;
  }

#if defined(OGI_CDRA_BUILDER_EXPLICIT_ABANDON) && \
    OGI_CDRA_BUILDER_EXPLICIT_ABANDON
  bool abandon_unconstructed() noexcept {
    if (!builder_.try_abandon_unconstructed()) return false;
    for (m::size_t index = 0; index < teardown_directory_capacity; ++index)
      if (directory_[index] != x::cdra_region_id{}) return false;
    out_.common.live_bytes -= current_bytes_;
    current_bytes_ = 0;
    planned_elements_ = 0;
    first_ = nullptr;
    last_ = nullptr;
    ++out_.common.release_calls;
    return true;
  }
#endif

  [[nodiscard]] m::size_t segment_count() const noexcept {
    return builder_.segment_count();
  }

  [[nodiscard]] m::size_t constructed_segment_count(
      m::size_t elements) const noexcept {
    m::size_t count = 0;
    for (m::size_t index = 0; index < builder_.segment_count() && elements != 0;
         ++index) {
      auto capacity = ((m::size_t{1} << directory_[index].order) * leaf_bytes) /
                      sizeof(trivial_value);
      elements = elements > capacity ? elements - capacity : 0;
      ++count;
    }
    return elements == 0 ? count : 0;
  }

  [[nodiscard]] x::cdra_builder_snapshot builder_snapshot() const noexcept {
    return builder_.snapshot();
  }

  bool finish() noexcept {
    auto after = environment.allocator.snapshot();
    record_cdra_work(out_.common, before_, after);
    auto snapshot = builder_.snapshot();
    out_.builder_plan_attempts = snapshot.plan_attempts;
    out_.builder_plan_successes = snapshot.plan_successes;
    out_.builder_full_token_validations = snapshot.full_token_validations;
    return !builder_.active() && finish_cdra(environment, out_.common);
  }
};

template <class Value>
class kernel_storage {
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
            Value{static_cast<int>(logical + index)};
      write_segment_ = segment;
      write_used_ = count;
      ++constructed_segment_count_;
      logical += count;
      remaining -= count;
    }
    constructed_ = elements - remaining;
    return remaining == 0 && segments_[0][0].value == 0 &&
           segments_[write_segment_][write_used_ - 1].value ==
               static_cast<int>(elements - 1);
  }

  template <bool Candidate>
  bool destroy(m::size_t& published) noexcept {
    auto remaining = constructed_;
    if (remaining == 0) return false;
    if constexpr (Candidate && m::is_trivially_destructible_v<Value>) {
      published += remaining;
    } else {
      auto destroyed = remaining;
      auto segment_index = write_segment_;
      auto used = write_used_;
      while (remaining != 0) {
        auto* begin = segments_[segment_index];
        while (used != 0 && remaining != 0) {
          --used;
          --remaining;
          if constexpr (!m::is_trivially_destructible_v<Value>)
            begin[used].~Value();
          if constexpr (!Candidate) ++published;
        }
        if (remaining == 0) break;
        if (segment_index == 0) return false;
        --segment_index;
        used = capacities_[segment_index];
      }
      if constexpr (Candidate) published += destroyed;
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

template <class Value, bool Candidate>
static bool kernel_phase(teardown_metrics& out, m::size_t elements,
                         m::size_t iterations) noexcept {
  kernel_storage<Value> storage{};
  if (!storage.prepare(elements)) return false;
  auto cycles = element_cycles(elements, iterations);
  m::size_t published = 0;
  m::size_t segment_visits = 0;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!storage.construct(elements)) return false;
    out.fast.common.checksum += storage.segment_count();
    auto visited = storage.constructed_segment_count();
    auto start = now_ns();
    if (!storage.template destroy<Candidate>(published)) return false;
    accumulate_elapsed(out.fast, start);
    segment_visits +=
        Candidate && m::is_trivially_destructible_v<Value> ? 0 : visited;
  }
  auto total = cycles * elements;
  if (published != total) return false;
  out.fast.common.operations = total;
  out.fast.common.requested_bytes = elements * sizeof(Value);
  auto leaves = elements / elements_per_leaf;
  if (elements % elements_per_leaf != 0) ++leaves;
  auto bytes = leaves * leaf_bytes;
  out.fast.common.allocator_requested_bytes = bytes;
  out.fast.common.returned_bytes = bytes;
  out.fast.common.committed_bytes = bytes;
  out.fast.common.peak_owned_bytes = bytes;
  out.fast.common.bookkeeping_bytes = sizeof(storage);
  out.fast.common.directory_capacity = teardown_directory_capacity;
  out.fast.common.directory_used_entries = storage.segment_count();
  out.fast.common.directory_provisioned_bytes =
      teardown_directory_capacity * sizeof(x::cdra_region_id);
  out.fast.common.segments_returned = storage.segment_count();
  out.fast.common.elements_constructed = total;
  out.planned_elements = cycles * elements;
  out.logical_destroyed_elements = total;
  out.accounted_elements = published;
  out.destruction_segment_visits = segment_visits;
  out.destruction_element_visits =
      Candidate && m::is_trivially_destructible_v<Value> ? 0 : total;
  out.accounting_publications = Candidate ? cycles : total;
  out.fast.common.largest_free_bytes = arena_bytes;
  out.fast.common.late_large_success = 1;
  out.fast.common.full_recovery = 1;
  return true;
}

__attribute__((noinline)) static void accounting_barrier() noexcept {
  compiler_memory_barrier();
}

template <bool NonTrivial, bool Candidate>
static bool accounting_phase(teardown_metrics& out, m::size_t elements,
                             m::size_t iterations) noexcept {
  auto cycles = element_cycles(elements, iterations);
  m::size_t published = 0;
  compiler_memory_barrier();
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if constexpr (Candidate) {
      if constexpr (NonTrivial)
        for (m::size_t index = 0; index < elements; ++index)
          accounting_barrier();
      published += elements;
    } else {
      for (m::size_t index = 0; index < elements; ++index) {
        if constexpr (NonTrivial) accounting_barrier();
        ++published;
      }
    }
  }
  compiler_memory_barrier();
  accumulate_elapsed(out.fast, start);
  auto total = cycles * elements;
  if (published != total) return false;
  out.fast.common.operations = total;
  out.fast.common.requested_bytes = total * sizeof(trivial_value);
  out.accounted_elements = published;
  out.accounting_publications = Candidate ? cycles : total;
  out.fast.common.largest_free_bytes = arena_bytes;
  out.fast.common.late_large_success = 1;
  out.fast.common.full_recovery = 1;
  out.fast.common.checksum = published;
  return true;
}

template <class Context, bool Trivial>
static bool builder_release_phase(Context& context, teardown_metrics& out,
                                  m::size_t planned, m::size_t constructed,
                                  m::size_t iterations,
                                  bool lifecycle) noexcept {
  auto cycles =
      element_cycles(constructed == 0 ? planned : constructed, iterations);
  if (constructed == 0) cycles = call_cycles(iterations);
  m::size_t segment_visits = 0;
  auto lifecycle_start = lifecycle ? now_ns() : 0;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!context.begin(planned)) return false;
    if (constructed != 0 && !context.construct(constructed)) return false;
    if (constructed == planned && !context.seal()) return false;
    if constexpr (!Trivial)
      segment_visits += context.constructed_segment_count(constructed);
    if (!lifecycle) {
      auto start = now_ns();
      if (!context.release()) return false;
      accumulate_elapsed(out.fast, start);
    } else if (!context.release()) {
      return false;
    }
  }
  if (lifecycle) accumulate_elapsed(out.fast, lifecycle_start);
  out.fast.common.operations = constructed == 0 ? cycles : cycles * constructed;
  out.planned_elements = cycles * planned;
  out.logical_destroyed_elements = cycles * constructed;
  out.accounted_elements = cycles * constructed;
  out.destruction_segment_visits = segment_visits;
  out.destruction_element_visits = Trivial ? 0 : cycles * constructed;
  out.accounting_publications =
      constructed == 0 ? 0 : (Trivial ? cycles : cycles * constructed);
  out.state_resets = cycles;
  if (!context.finish()) return false;
  auto snapshot = context.builder_snapshot();
  out.builder_constructed_elements = snapshot.constructed_elements;
  out.builder_destroyed_elements = snapshot.destroyed_elements;
  return out.builder_constructed_elements == cycles * constructed &&
         out.builder_destroyed_elements == cycles * constructed;
}

template <class Context>
static bool raw_release_phase(Context& context, teardown_metrics& out,
                              m::size_t planned, m::size_t constructed,
                              m::size_t iterations, bool lifecycle) noexcept {
  auto cycles =
      element_cycles(constructed == 0 ? planned : constructed, iterations);
  if (constructed == 0) cycles = call_cycles(iterations);
  auto lifecycle_start = lifecycle ? now_ns() : 0;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!context.begin(planned)) return false;
    if (constructed != 0 && !context.construct(constructed)) return false;
    if (constructed == planned && !context.seal()) return false;
    if (!lifecycle) {
      auto start = now_ns();
      if (!context.release()) return false;
      accumulate_elapsed(out.fast, start);
    } else if (!context.release()) {
      return false;
    }
  }
  if (lifecycle) accumulate_elapsed(out.fast, lifecycle_start);
  out.fast.common.operations = constructed == 0 ? cycles : cycles * constructed;
  out.planned_elements = cycles * planned;
  out.logical_destroyed_elements = cycles * constructed;
  out.accounted_elements = cycles * constructed;
  out.destruction_element_visits = cycles * constructed;
  return context.finish();
}

template <bool WithFrontier>
static bool validation_phase(teardown_metrics& out, m::size_t elements,
                             m::size_t iterations) noexcept {
  builder_context<WithFrontier, false> context{out.fast};
  if (!context.begin(elements)) return false;
  auto calls = iterations * 16;
  auto start = now_ns();
  if (!context.validate(calls)) return false;
  accumulate_elapsed(out.fast, start);
  out.fast.common.operations = calls;
  out.planned_elements = elements;
  if (!context.release() || !context.finish()) return false;
  out.state_resets = 1;
  auto snapshot = context.builder_snapshot();
  out.builder_constructed_elements = snapshot.constructed_elements;
  out.builder_destroyed_elements = snapshot.destroyed_elements;
  return snapshot.full_token_validations == calls + 1;
}

template <bool WithFrontier>
static bool allocator_release_cdra(teardown_metrics& out, m::size_t elements,
                                   m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.fast.common);
  out.fast.common.directory_capacity = teardown_directory_capacity;
  out.fast.common.directory_provisioned_bytes =
      teardown_directory_capacity * sizeof(x::cdra_region_id);
  auto before = environment.allocator.snapshot();
  auto leaves = elements / elements_per_leaf;
  if (elements % elements_per_leaf != 0) ++leaves;
  auto cycles = call_cycles(iterations);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    x::cdra_region_id directory[teardown_directory_capacity]{};
    auto acquired = environment.allocator.try_acquire_composite(
        leaves, directory, teardown_directory_capacity);
    if (!acquired) return false;
    ++out.fast.common.allocation_calls;
    out.fast.common.requested_bytes += elements * sizeof(bench_value);
    out.fast.common.allocator_requested_bytes += acquired->size;
    out.fast.common.returned_bytes += acquired->size;
    out.fast.common.committed_bytes += acquired->size;
    add_live(out.fast.common, acquired->size);
    record_directory(out.fast, acquired->segment_count);
    auto start = now_ns();
    if (!environment.allocator.release_composite(*acquired)) return false;
    accumulate_elapsed(out.fast, start);
    out.fast.common.live_bytes -= leaves * leaf_bytes;
    ++out.fast.common.release_calls;
    for (const auto& id : directory)
      if (id != x::cdra_region_id{}) return false;
  }
  out.fast.common.operations = cycles;
  out.planned_elements = cycles * elements;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.fast.common, before, after);
  return finish_cdra(environment, out.fast.common);
}

static bool allocator_release_page(teardown_metrics& out, m::size_t elements,
                                   m::size_t iterations) noexcept {
  page_environment environment{};
  out.fast.common.metadata_bytes = page_allocator::metadata_size;
  out.fast.common.bookkeeping_bytes = sizeof(page_allocator);
  out.fast.common.directory_capacity = teardown_directory_capacity;
  out.fast.common.directory_provisioned_bytes =
      teardown_directory_capacity * sizeof(page_allocator::page_run);
  auto leaves = elements / elements_per_leaf;
  if (elements % elements_per_leaf != 0) ++leaves;
  auto cycles = call_cycles(iterations);
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    page_allocator::page_run runs[teardown_directory_capacity]{};
    auto requested = leaves;
    auto count = environment.allocator.allocate(requested, runs,
                                                teardown_directory_capacity);
    if (requested != leaves || count == 0) return false;
    ++out.fast.common.allocation_calls;
    out.fast.common.requested_bytes += elements * sizeof(bench_value);
    out.fast.common.allocator_requested_bytes += leaves * leaf_bytes;
    out.fast.common.returned_bytes += leaves * leaf_bytes;
    out.fast.common.committed_bytes += leaves * leaf_bytes;
    add_live(out.fast.common, leaves * leaf_bytes);
    record_directory(out.fast, count);
    auto start = now_ns();
    for (m::size_t run = 0; run < count; ++run)
      environment.allocator.deallocate(runs[run].start, runs[run].count);
    accumulate_elapsed(out.fast, start);
    out.fast.common.live_bytes -= leaves * leaf_bytes;
    ++out.fast.common.release_calls;
  }
  out.fast.common.operations = cycles;
  out.planned_elements = cycles * elements;
  return finish_page(environment, out.fast.common);
}

static bool builder_reset_phase(teardown_metrics& out,
                                m::size_t iterations) noexcept {
  trivial_builder_context<false> context{out.fast};
  auto cycles = iterations * 32;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    if (!context.begin(0)) return false;
    auto start = now_ns();
    if (!context.release()) return false;
    accumulate_elapsed(out.fast, start);
  }
  out.fast.common.operations = cycles;
  out.state_resets = cycles;
  if (!context.finish()) return false;
  auto snapshot = context.builder_snapshot();
  out.builder_constructed_elements = snapshot.constructed_elements;
  out.builder_destroyed_elements = snapshot.destroyed_elements;
  return snapshot.releases == cycles;
}

static bool dispatch(const char* workload, const char* scale,
                     const char* variant, m::size_t iterations,
                     teardown_metrics& out, const char*& value_kind) noexcept {
  auto elements = elements_for_scale(scale);
  if (strings_equal(workload, "builder_reset")) {
    if (!strings_equal(scale, "none") ||
        !strings_equal(variant, "builder_trivial_packed"))
      return false;
    value_kind = "trivial";
    return builder_reset_phase(out, iterations);
  }
  if (elements == 0) return false;

  if (strings_equal(workload, "destroy_trivial")) {
    value_kind = "trivial";
    if (strings_equal(variant, "legacy_kernel"))
      return kernel_phase<trivial_value, false>(out, elements, iterations);
    if (strings_equal(variant, "candidate_kernel"))
      return kernel_phase<trivial_value, true>(out, elements, iterations);
    return false;
  }
  if (strings_equal(workload, "destroy_nontrivial")) {
    value_kind = "nontrivial";
    if (strings_equal(variant, "legacy_kernel"))
      return kernel_phase<bench_value, false>(out, elements, iterations);
    if (strings_equal(variant, "candidate_kernel"))
      return kernel_phase<bench_value, true>(out, elements, iterations);
    return false;
  }
  if (strings_equal(workload, "account_trivial")) {
    value_kind = "trivial";
    if (strings_equal(variant, "legacy_kernel"))
      return accounting_phase<false, false>(out, elements, iterations);
    if (strings_equal(variant, "candidate_kernel"))
      return accounting_phase<false, true>(out, elements, iterations);
    return false;
  }
  if (strings_equal(workload, "account_nontrivial")) {
    value_kind = "nontrivial";
    if (strings_equal(variant, "legacy_kernel"))
      return accounting_phase<true, false>(out, elements, iterations);
    if (strings_equal(variant, "candidate_kernel"))
      return accounting_phase<true, true>(out, elements, iterations);
    return false;
  }
  if (strings_equal(workload, "validate")) {
    value_kind = "none";
    if (strings_equal(variant, "builder_packed"))
      return validation_phase<false>(out, elements, iterations);
    if (strings_equal(variant, "builder_frontier"))
      return validation_phase<true>(out, elements, iterations);
    return false;
  }
  if (strings_equal(workload, "allocator_release")) {
    value_kind = "none";
    if (strings_equal(variant, "raw_packed"))
      return allocator_release_cdra<false>(out, elements, iterations);
    if (strings_equal(variant, "raw_frontier"))
      return allocator_release_cdra<true>(out, elements, iterations);
    if (strings_equal(variant, "page"))
      return allocator_release_page(out, elements, iterations);
    return false;
  }

  auto is_empty = strings_equal(workload, "release_empty");
  auto is_partial = strings_equal(workload, "release_partial");
  auto is_full = strings_equal(workload, "release_full");
  auto is_lifecycle = strings_equal(workload, "lifecycle");
  if (!is_empty && !is_partial && !is_full && !is_lifecycle) return false;
  auto constructed =
      is_empty ? m::size_t{0} : (is_partial ? elements / 2 + 1 : elements);

  if (strings_equal(variant, "builder_trivial_packed")) {
    value_kind = "trivial";
    trivial_builder_context<false> context{out.fast};
    return builder_release_phase<trivial_builder_context<false>, true>(
        context, out, elements, constructed, iterations, is_lifecycle);
  }
  if (strings_equal(variant, "builder_nontrivial_packed")) {
    if (is_empty) return false;
    value_kind = "nontrivial";
    builder_context<false, false> context{out.fast};
    return builder_release_phase<builder_context<false, false>, false>(
        context, out, elements, constructed, iterations, is_lifecycle);
  }
  if (strings_equal(variant, "raw_packed")) {
    value_kind = constructed == 0 ? "none" : "nontrivial";
    raw_context<false> context{out.fast};
    return raw_release_phase(context, out, elements, constructed, iterations,
                             is_lifecycle);
  }
  if (strings_equal(variant, "page")) {
    value_kind = constructed == 0 ? "none" : "nontrivial";
    page_context context{out.fast};
    return raw_release_phase(context, out, elements, constructed, iterations,
                             is_lifecycle);
  }
  if (is_empty && strings_equal(variant, "builder_trivial_frontier")) {
    value_kind = "trivial";
    trivial_builder_context<true> context{out.fast};
    return builder_release_phase<trivial_builder_context<true>, true>(
        context, out, elements, 0, iterations, false);
  }
  if (is_empty && strings_equal(variant, "raw_frontier")) {
    value_kind = "none";
    raw_context<true> context{out.fast};
    return raw_release_phase(context, out, elements, 0, iterations, false);
  }
  return false;
}

static void teardown_print_header() noexcept {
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
      "timer_boundaries");
}

static void teardown_print_result(const char* workload, const char* scale,
                                  const char* variant, const char* value_kind,
                                  const teardown_metrics& out) noexcept {
  const auto& value = out.fast.common;
  printf("cdra-builder-teardown-v1\t%s\t%s\t%s\t%s", workload, scale, variant,
         value_kind);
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
         static_cast<size_t>(out.planned_elements),
         static_cast<size_t>(value.elements_constructed),
         static_cast<size_t>(out.logical_destroyed_elements),
         static_cast<size_t>(out.accounted_elements),
         static_cast<size_t>(out.builder_constructed_elements),
         static_cast<size_t>(out.builder_destroyed_elements));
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
         static_cast<size_t>(out.fast.builder_full_token_validations),
         static_cast<size_t>(out.destruction_segment_visits),
         static_cast<size_t>(out.destruction_element_visits),
         static_cast<size_t>(out.accounting_publications),
         static_cast<size_t>(out.state_resets),
         static_cast<size_t>(out.corrupt_rejections));
  printf("\t%zu\t%zu\t%zu\t%llu\t%zu\n",
         static_cast<size_t>(value.largest_free_bytes),
         static_cast<size_t>(value.late_large_success),
         static_cast<size_t>(value.full_recovery),
         static_cast<unsigned long long>(value.checksum),
         static_cast<size_t>(out.fast.timer_boundaries));
}

static void teardown_usage(const char* program) noexcept {
  fprintf(stderr,
          "usage: %s VARIANT WORKLOAD SCALE [ITERATIONS]\n"
          "scales: small cache standard; builder_reset uses none\n",
          program);
}

}  // namespace

#ifndef OGI_CDRA_BUILDER_TEARDOWN_NO_MAIN
int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc < 4 || argc > 5) {
    teardown_usage(argv[0]);
    return EXIT_FAILURE;
  }
  auto* variant = argv[1];
  auto* workload = argv[2];
  auto* scale = argv[3];
  auto iterations = argc == 5 ? parse_size(argv[4]) : m::size_t{512};
  if (iterations == 0) {
    teardown_usage(argv[0]);
    return EXIT_FAILURE;
  }

  bench_value::reset();
  teardown_metrics out{};
  const char* value_kind = "none";
  auto success =
      dispatch(workload, scale, variant, iterations, out, value_kind);
  out.fast.common.copy_move_constructors = bench_value::copy_move_constructors;
  out.fast.common.destructor_calls = bench_value::destructors;

  auto builder_variant = strings_equal(variant, "builder_packed") ||
                         strings_equal(variant, "builder_frontier") ||
                         strings_equal(variant, "builder_trivial_packed") ||
                         strings_equal(variant, "builder_trivial_frontier") ||
                         strings_equal(variant, "builder_nontrivial_packed");
  auto kernel_destroy = strings_equal(workload, "destroy_trivial") ||
                        strings_equal(workload, "destroy_nontrivial");
  auto accounting = strings_equal(workload, "account_trivial") ||
                    strings_equal(workload, "account_nontrivial");
  auto expects_destructors =
      strings_equal(value_kind, "nontrivial") && !accounting;
  if (!success || out.fast.common.operations == 0 ||
      out.fast.common.elapsed_ns == 0 || out.fast.timer_boundaries == 0 ||
      out.fast.common.live_bytes != 0 ||
      out.fast.common.returned_bytes != out.fast.common.committed_bytes ||
      out.fast.common.copy_move_constructors != 0 ||
      out.fast.common.saved_pointer_failures != 0 ||
      out.fast.common.late_large_success == 0 ||
      out.fast.common.full_recovery == 0 ||
      (expects_destructors && out.fast.common.destructor_calls !=
                                  out.fast.common.elements_constructed) ||
      (!expects_destructors && out.fast.common.destructor_calls != 0) ||
      (kernel_destroy &&
       (out.logical_destroyed_elements !=
            out.fast.common.elements_constructed ||
        out.accounted_elements != out.logical_destroyed_elements)) ||
      (builder_variant &&
       (out.builder_constructed_elements !=
            out.fast.common.elements_constructed ||
        out.builder_destroyed_elements != out.logical_destroyed_elements))) {
    fprintf(stderr, "CDRA builder teardown benchmark invariant failure\n");
    return EXIT_FAILURE;
  }

  teardown_print_header();
  teardown_print_result(workload, scale, variant, value_kind, out);
  return EXIT_SUCCESS;
}
#endif
