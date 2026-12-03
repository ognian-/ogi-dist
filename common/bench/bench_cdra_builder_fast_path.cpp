// Reuse the established arena, allocator controls, metrics, and recovery
// probes.  The renamed entry point is never called; this translation unit adds
// only the phase-separated fast-path workloads below.
#define main ogi_cdra_topology_embedded_main
#include "bench_cdra_topology.cpp"
#undef main

namespace {

using builder_type = x::cdra_planned_builder<bench_value, cdra>;
constexpr m::size_t directory_capacity = 8;
constexpr m::size_t fragment_elements = 5 * elements_per_leaf;
constexpr m::size_t phase_elements = 3 * elements_per_leaf - 17;
constexpr m::size_t os_page_bytes = 4096;

struct fast_metrics {
  metrics common{};
  m::size_t builder_plan_attempts{};
  m::size_t builder_plan_successes{};
  m::size_t construction_chunk_queries{};
  m::size_t construction_commits{};
  m::size_t builder_full_token_validations{};
  m::size_t builder_cursor_creations{};
  m::size_t builder_cursor_transitions{};
  m::size_t builder_segment_inspections{};
  m::size_t coordinate_materializations{};
  m::size_t first_touch_bytes{};
  m::size_t timer_boundaries{};
};

static void accumulate_elapsed(fast_metrics& out, m::size_t start) noexcept {
  out.common.elapsed_ns += now_ns() - start;
  out.timer_boundaries += 2;
}

static void record_directory(fast_metrics& out, m::size_t count) noexcept {
  out.common.segments_returned += count;
  if (count > out.common.directory_used_entries)
    out.common.directory_used_entries = count;
}

template <bool WithFrontier, bool LegacyQuery>
class builder_context {
 public:
  static constexpr bool supports_fragmentation = true;
  static constexpr bool supports_reverse_destroy = false;

  cdra_environment<WithFrontier> environment{};

 private:
  fast_metrics& out_;
  builder_type builder_{};
  x::cdra_region_id directory_[directory_capacity]{};
  x::cdra_snapshot before_{};
  m::size_t planned_elements_{};
  m::size_t current_bytes_{};
  bool constructed_{};
  bool sealed_{};

 public:
  explicit builder_context(fast_metrics& out) noexcept
      : out_{out}, before_{environment.allocator.snapshot()} {
    initialize_cdra_metrics<WithFrontier>(out_.common);
    out_.common.bookkeeping_bytes += sizeof(builder_type);
    out_.common.directory_capacity = directory_capacity;
    out_.common.directory_provisioned_bytes =
        directory_capacity * sizeof(x::cdra_region_id);
  }

  bool begin(m::size_t elements) noexcept {
    auto layout = builder_type::layout_for(elements);
    if (!layout) return false;
    if constexpr (LegacyQuery) {
      auto count =
          builder_type::try_segment_count(environment.allocator, elements);
      if (!count || *count > directory_capacity) return false;
      out_.common.checksum += *count;
    }
    if (!builder_.initialize(environment.allocator, elements, directory_,
                             directory_capacity))
      return false;
    planned_elements_ = elements;
    current_bytes_ = layout->allocated_bytes;
    constructed_ = false;
    sealed_ = false;
    ++out_.common.allocation_calls;
    out_.common.requested_bytes += elements * sizeof(bench_value);
    out_.common.allocator_requested_bytes += current_bytes_;
    out_.common.returned_bytes += current_bytes_;
    out_.common.committed_bytes += current_bytes_;
    add_live(out_.common, current_bytes_);
    record_directory(out_, builder_.segment_count());
    for (m::size_t index = 0; index < builder_.segment_count(); ++index) {
      out_.common.checksum += directory_[index].order + directory_[index].index;
    }
    return true;
  }

  bool construct(m::size_t element_count) noexcept {
    if (element_count > planned_elements_) return false;
    m::size_t constructed = 0;
    while (constructed < element_count) {
      ++out_.construction_chunk_queries;
      auto chunk = builder_.try_construction_chunk();
      if (!chunk || chunk->logical_offset != constructed) return false;
      auto count = chunk->capacity;
      if (count > element_count - constructed)
        count = element_count - constructed;
      for (m::size_t index = 0; index < count; ++index)
        ::new (static_cast<void*>(chunk->data + index))
            bench_value(static_cast<int>(constructed + index));
      if (!builder_.commit_constructed(count)) return false;
      ++out_.construction_commits;
      out_.common.elements_constructed += count;
      constructed += count;
    }
    constructed_ = true;
    return true;
  }

  bool construct() noexcept { return construct(planned_elements_); }

  bool preconstruct_for_state_transition() noexcept {
    m::size_t remaining = planned_elements_;
    m::size_t logical = 0;
    for (m::size_t segment = 0;
         segment < builder_.segment_count() && remaining != 0; ++segment) {
      auto id = directory_[segment];
      auto offset = (id.index << id.order) * leaf_bytes;
      auto capacity =
          ((m::size_t{1} << id.order) * leaf_bytes) / sizeof(bench_value);
      auto count = capacity < remaining ? capacity : remaining;
      auto* values =
          reinterpret_cast<bench_value*>(environment.arena.data() + offset);
      for (m::size_t index = 0; index < count; ++index)
        ::new (static_cast<void*>(values + index))
            bench_value(static_cast<int>(logical + index));
      out_.common.elements_constructed += count;
      logical += count;
      remaining -= count;
    }
    return remaining == 0;
  }

  bool commit_preconstructed() noexcept {
    m::size_t committed = 0;
    while (committed < planned_elements_) {
      ++out_.construction_chunk_queries;
      auto chunk = builder_.try_construction_chunk();
      if (!chunk || chunk->logical_offset != committed) return false;
      auto count = chunk->capacity;
      if (count > planned_elements_ - committed)
        count = planned_elements_ - committed;
      if (!builder_.commit_constructed(count)) return false;
      ++out_.construction_commits;
      committed += count;
    }
    constructed_ = true;
    return true;
  }

  bool seal() noexcept {
    if (!builder_.try_seal()) return false;
    sealed_ = true;
    return true;
  }

  bool cursor_create(m::size_t count) noexcept {
    for (m::size_t index = 0; index < count; ++index) {
      auto cursor = builder_.try_cursor();
      if (!cursor || cursor->remaining() != planned_elements_) return false;
      out_.common.checksum += cursor->remaining();
    }
    return true;
  }

  bool traverse(m::size_t passes) noexcept {
    for (m::size_t pass = 0; pass < passes; ++pass) {
      auto cursor = builder_.try_cursor();
      if (!cursor) return false;
      m::size_t visited = 0;
      while (*cursor) {
        auto chunk = cursor->chunk();
        if (!chunk || chunk->logical_offset != visited) return false;
        for (m::size_t index = 0; index < chunk->size; ++index)
          out_.common.checksum +=
              static_cast<uint64_t>(chunk->data[index].value);
        visited += chunk->size;
        if (!cursor->advance(chunk->size)) return false;
      }
      if (visited != planned_elements_) return false;
    }
    return true;
  }

  bool coordinate_materialize(m::size_t count) noexcept {
    if (builder_.segment_count() == 0) return false;
    for (m::size_t iteration = 0; iteration < count; ++iteration) {
      auto index = iteration % builder_.segment_count();
      auto id = directory_[index];
      auto leaf_offset = id.index << id.order;
      auto* data = environment.arena.data() + leaf_offset * leaf_bytes;
      auto capacity = (m::size_t{1} << id.order) * leaf_bytes;
      out_.common.checksum +=
          static_cast<uint64_t>(data - environment.arena.data()) + capacity;
      ++out_.coordinate_materializations;
    }
    return true;
  }

  bool validate(m::size_t count) noexcept {
    for (m::size_t iteration = 0; iteration < count; ++iteration) {
      auto segment = builder_.try_segment(iteration % builder_.segment_count());
      if (!segment || segment->capacity == 0) return false;
      out_.common.checksum += segment->capacity;
    }
    return true;
  }

  bool touch() noexcept {
    for (m::size_t segment = 0; segment < builder_.segment_count(); ++segment) {
      auto id = directory_[segment];
      auto offset = (id.index << id.order) * leaf_bytes;
      auto bytes = (m::size_t{1} << id.order) * leaf_bytes;
      auto* data = environment.arena.data() + offset;
      for (m::size_t byte_index = 0; byte_index < bytes;
           byte_index += os_page_bytes) {
        data[byte_index] = static_cast<m::byte>(segment + 1);
        out_.common.checksum += static_cast<unsigned char>(data[byte_index]);
        out_.first_touch_bytes += os_page_bytes;
      }
    }
    return true;
  }

  bool release() noexcept {
    auto* saved =
        builder_.segment_count() == 0
            ? nullptr
            : environment.arena.data() +
                  ((directory_[0].index << directory_[0].order) * leaf_bytes);
    if (!builder_.try_release()) return false;
    if (saved != nullptr && saved < environment.arena.data())
      ++out_.common.saved_pointer_failures;
    out_.common.live_bytes -= current_bytes_;
    current_bytes_ = 0;
    planned_elements_ = 0;
    constructed_ = false;
    sealed_ = false;
    ++out_.common.release_calls;
    return true;
  }

  bool finish() noexcept {
    auto after = environment.allocator.snapshot();
    record_cdra_work(out_.common, before_, after);
    auto snapshot = builder_.snapshot();
    out_.builder_plan_attempts = snapshot.plan_attempts;
    out_.builder_plan_successes = snapshot.plan_successes;
    out_.builder_full_token_validations = snapshot.full_token_validations;
    out_.builder_cursor_creations = snapshot.cursor_creations;
    out_.builder_cursor_transitions = snapshot.cursor_segment_transitions;
    out_.builder_segment_inspections = snapshot.segment_inspections;
    return !builder_.active() && !constructed_ && !sealed_ &&
           finish_cdra(environment, out_.common);
  }

  [[nodiscard]] x::cdra_builder_snapshot builder_snapshot() const noexcept {
    return builder_.snapshot();
  }

  [[nodiscard]] m::size_t segment_count() const noexcept {
    return builder_.segment_count();
  }

  [[nodiscard]] m::size_t constructed_segment_count(
      m::size_t elements) const noexcept {
    m::size_t count = 0;
    for (m::size_t index = 0; index < builder_.segment_count() && elements != 0;
         ++index) {
      auto capacity = ((m::size_t{1} << directory_[index].order) * leaf_bytes) /
                      sizeof(bench_value);
      elements = elements > capacity ? elements - capacity : 0;
      ++count;
    }
    return elements == 0 ? count : 0;
  }
};

template <bool WithFrontier>
static bool builder_batch_phase(fast_metrics& out, m::size_t iterations,
                                bool seal_phase) noexcept {
  constexpr m::size_t batch_size = 128;
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  out.common.bookkeeping_bytes += batch_size * sizeof(builder_type);
  out.common.directory_capacity = directory_capacity;
  out.common.directory_provisioned_bytes =
      batch_size * directory_capacity * sizeof(x::cdra_region_id);
  auto layout = builder_type::layout_for(phase_elements);
  if (!layout) return false;
  auto before = environment.allocator.snapshot();
  auto rounds = iterations / 128;
  if (rounds == 0) rounds = 1;

  for (m::size_t round = 0; round < rounds; ++round) {
    builder_type builders[batch_size]{};
    x::cdra_region_id directories[batch_size][directory_capacity]{};

    for (m::size_t item = 0; item < batch_size; ++item) {
      if (!builders[item].initialize(environment.allocator, phase_elements,
                                     directories[item], directory_capacity))
        return false;
      ++out.common.allocation_calls;
      out.common.requested_bytes += phase_elements * sizeof(bench_value);
      out.common.allocator_requested_bytes += layout->allocated_bytes;
      out.common.returned_bytes += layout->allocated_bytes;
      out.common.committed_bytes += layout->allocated_bytes;
      add_live(out.common, layout->allocated_bytes);
      record_directory(out, builders[item].segment_count());

      if (seal_phase) {
        m::size_t constructed = 0;
        while (constructed < phase_elements) {
          ++out.construction_chunk_queries;
          auto chunk = builders[item].try_construction_chunk();
          if (!chunk || chunk->logical_offset != constructed) return false;
          auto count = chunk->capacity;
          if (count > phase_elements - constructed)
            count = phase_elements - constructed;
          for (m::size_t index = 0; index < count; ++index)
            ::new (static_cast<void*>(chunk->data + index))
                bench_value(static_cast<int>(constructed + index));
          if (!builders[item].commit_constructed(count)) return false;
          ++out.construction_commits;
          out.common.elements_constructed += count;
          constructed += count;
        }
      } else {
        m::size_t remaining = phase_elements;
        m::size_t logical = 0;
        for (m::size_t segment = 0;
             segment < builders[item].segment_count() && remaining != 0;
             ++segment) {
          auto id = directories[item][segment];
          auto offset = (id.index << id.order) * leaf_bytes;
          auto capacity =
              ((m::size_t{1} << id.order) * leaf_bytes) / sizeof(bench_value);
          auto count = capacity < remaining ? capacity : remaining;
          auto* values =
              reinterpret_cast<bench_value*>(environment.arena.data() + offset);
          for (m::size_t index = 0; index < count; ++index)
            ::new (static_cast<void*>(values + index))
                bench_value(static_cast<int>(logical + index));
          out.common.elements_constructed += count;
          logical += count;
          remaining -= count;
        }
        if (remaining != 0) return false;
      }
    }

    auto start = now_ns();
    if (seal_phase) {
      for (m::size_t item = 0; item < batch_size; ++item)
        if (!builders[item].try_seal()) return false;
    } else {
      for (m::size_t item = 0; item < batch_size; ++item) {
        m::size_t committed = 0;
        while (committed < phase_elements) {
          ++out.construction_chunk_queries;
          auto chunk = builders[item].try_construction_chunk();
          if (!chunk || chunk->logical_offset != committed) return false;
          auto count = chunk->capacity;
          if (count > phase_elements - committed)
            count = phase_elements - committed;
          if (!builders[item].commit_constructed(count)) return false;
          ++out.construction_commits;
          committed += count;
        }
      }
    }
    accumulate_elapsed(out, start);

    if (!seal_phase) {
      for (m::size_t item = 0; item < batch_size; ++item)
        if (!builders[item].try_seal()) return false;
    }
    for (m::size_t item = 0; item < batch_size; ++item) {
      if (!builders[item].try_release()) return false;
      out.common.live_bytes -= layout->allocated_bytes;
      ++out.common.release_calls;
      auto snapshot = builders[item].snapshot();
      out.builder_plan_attempts += snapshot.plan_attempts;
      out.builder_plan_successes += snapshot.plan_successes;
      out.builder_full_token_validations += snapshot.full_token_validations;
      out.builder_cursor_creations += snapshot.cursor_creations;
      out.builder_cursor_transitions += snapshot.cursor_segment_transitions;
      out.builder_segment_inspections += snapshot.segment_inspections;
    }
  }

  out.common.operations =
      seal_phase ? rounds * batch_size
                 : out.construction_chunk_queries + out.construction_commits;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  return finish_cdra(environment, out.common);
}

template <bool WithFrontier>
class raw_context {
 public:
  static constexpr bool supports_fragmentation = true;
  static constexpr bool supports_reverse_destroy = true;

  cdra_environment<WithFrontier> environment{};

 private:
  fast_metrics& out_;
  x::cdra_composite_region composite_{};
  x::cdra_region_id directory_[directory_capacity]{};
  bench_value* values_[directory_capacity]{};
  m::size_t used_[directory_capacity]{};
  m::size_t capacities_[directory_capacity]{};
  x::cdra_snapshot before_{};
  m::size_t planned_elements_{};
  bool destroyed_{};

 public:
  explicit raw_context(fast_metrics& out) noexcept
      : out_{out}, before_{environment.allocator.snapshot()} {
    initialize_cdra_metrics<WithFrontier>(out_.common);
    out_.common.bookkeeping_bytes += sizeof(composite_) + sizeof(values_) +
                                     sizeof(used_) + sizeof(capacities_);
    out_.common.directory_capacity = directory_capacity;
    out_.common.directory_provisioned_bytes =
        directory_capacity * sizeof(x::cdra_region_id);
  }

  bool begin(m::size_t elements) noexcept {
    auto pages = elements / elements_per_leaf;
    if (elements % elements_per_leaf != 0) ++pages;
    auto acquired = environment.allocator.try_acquire_composite(
        pages, directory_, directory_capacity);
    if (!acquired) return false;
    composite_ = *acquired;
    planned_elements_ = elements;
    destroyed_ = false;
    for (m::size_t segment = 0; segment < composite_.segment_count; ++segment) {
      auto id = directory_[segment];
      auto offset = (id.index << id.order) * leaf_bytes;
      auto bytes = (m::size_t{1} << id.order) * leaf_bytes;
      values_[segment] =
          reinterpret_cast<bench_value*>(environment.arena.data() + offset);
      capacities_[segment] = bytes / sizeof(bench_value);
      used_[segment] = 0;
    }
    ++out_.common.allocation_calls;
    out_.common.requested_bytes += elements * sizeof(bench_value);
    out_.common.allocator_requested_bytes += composite_.size;
    out_.common.returned_bytes += composite_.size;
    out_.common.committed_bytes += composite_.size;
    add_live(out_.common, composite_.size);
    record_directory(out_, composite_.segment_count);
    return true;
  }

  bool construct(m::size_t element_count) noexcept {
    if (element_count > planned_elements_) return false;
    m::size_t remaining = element_count;
    m::size_t logical = 0;
    for (m::size_t segment = 0;
         segment < composite_.segment_count && remaining != 0; ++segment) {
      auto count =
          capacities_[segment] < remaining ? capacities_[segment] : remaining;
      for (m::size_t index = 0; index < count; ++index)
        ::new (static_cast<void*>(values_[segment] + index))
            bench_value(static_cast<int>(logical + index));
      used_[segment] = count;
      logical += count;
      remaining -= count;
      ++out_.construction_chunk_queries;
      ++out_.construction_commits;
      out_.common.elements_constructed += count;
    }
    return remaining == 0;
  }

  bool construct() noexcept { return construct(planned_elements_); }

  bool seal() noexcept {
    m::size_t size = 0;
    for (m::size_t segment = 0; segment < composite_.segment_count; ++segment)
      size += used_[segment];
    return size == planned_elements_;
  }

  bool cursor_create(m::size_t count) noexcept {
    for (m::size_t index = 0; index < count; ++index) {
      auto first = environment.allocator.composite_segment(composite_, 0);
      if (!first) return false;
      out_.common.checksum += first->size;
      ++out_.builder_cursor_creations;
    }
    return true;
  }

  bool traverse(m::size_t passes) noexcept {
    for (m::size_t pass = 0; pass < passes; ++pass) {
      m::size_t remaining = planned_elements_;
      for (m::size_t segment = 0;
           segment < composite_.segment_count && remaining != 0; ++segment) {
        auto count = used_[segment] < remaining ? used_[segment] : remaining;
        for (m::size_t index = 0; index < count; ++index)
          out_.common.checksum +=
              static_cast<uint64_t>(values_[segment][index].value);
        remaining -= count;
        if (segment != 0) ++out_.builder_cursor_transitions;
      }
      if (remaining != 0) return false;
      ++out_.builder_cursor_creations;
    }
    return true;
  }

  bool coordinate_materialize(m::size_t count) noexcept {
    for (m::size_t iteration = 0; iteration < count; ++iteration) {
      auto index = iteration % composite_.segment_count;
      auto id = directory_[index];
      auto offset = (id.index << id.order) * leaf_bytes;
      auto bytes = (m::size_t{1} << id.order) * leaf_bytes;
      out_.common.checksum += offset + bytes;
      ++out_.coordinate_materializations;
    }
    return true;
  }

  bool validate(m::size_t count) noexcept {
    for (m::size_t iteration = 0; iteration < count; ++iteration) {
      auto region = environment.allocator.composite_segment(
          composite_, iteration % composite_.segment_count);
      if (!region) return false;
      out_.common.checksum += region->size;
    }
    return true;
  }

  bool touch() noexcept {
    for (m::size_t segment = 0; segment < composite_.segment_count; ++segment) {
      auto bytes = capacities_[segment] * sizeof(bench_value);
      auto* data = reinterpret_cast<m::byte*>(values_[segment]);
      for (m::size_t index = 0; index < bytes; index += os_page_bytes) {
        data[index] = static_cast<m::byte>(segment + 1);
        out_.common.checksum += static_cast<unsigned char>(data[index]);
        out_.first_touch_bytes += os_page_bytes;
      }
    }
    return true;
  }

  bool reverse_destroy() noexcept {
    for (m::size_t segment = composite_.segment_count; segment != 0;) {
      --segment;
      while (used_[segment] != 0)
        values_[segment][--used_[segment]].~bench_value();
    }
    destroyed_ = true;
    return true;
  }

  bool release() noexcept {
    if (!destroyed_ && !reverse_destroy()) return false;
    auto bytes = composite_.size;
    if (!environment.allocator.release_composite(composite_)) return false;
    out_.common.live_bytes -= bytes;
    ++out_.common.release_calls;
    composite_ = {};
    planned_elements_ = 0;
    destroyed_ = false;
    return true;
  }

  bool finish() noexcept {
    auto after = environment.allocator.snapshot();
    record_cdra_work(out_.common, before_, after);
    return composite_.segment_count == 0 &&
           finish_cdra(environment, out_.common);
  }
};

class page_context {
 public:
  static constexpr bool supports_fragmentation = true;
  static constexpr bool supports_reverse_destroy = true;

  page_environment environment{};

 private:
  fast_metrics& out_;
  page_allocator::page_run runs_[directory_capacity]{};
  bench_value* values_[directory_capacity]{};
  m::size_t capacities_[directory_capacity]{};
  m::size_t used_[directory_capacity]{};
  m::size_t run_count_{};
  m::size_t planned_elements_{};
  m::size_t bytes_{};
  bool destroyed_{};

 public:
  explicit page_context(fast_metrics& out) noexcept : out_{out} {
    out_.common.metadata_bytes = page_allocator::metadata_size;
    out_.common.bookkeeping_bytes = sizeof(page_allocator) + sizeof(values_) +
                                    sizeof(capacities_) + sizeof(used_);
    out_.common.directory_capacity = directory_capacity;
    out_.common.directory_provisioned_bytes =
        directory_capacity * sizeof(page_allocator::page_run);
  }

  bool begin(m::size_t elements) noexcept {
    auto pages = elements / elements_per_leaf;
    if (elements % elements_per_leaf != 0) ++pages;
    auto requested = pages;
    run_count_ =
        environment.allocator.allocate(requested, runs_, directory_capacity);
    if (requested != pages || run_count_ == 0) return false;
    planned_elements_ = elements;
    bytes_ = pages * leaf_bytes;
    destroyed_ = false;
    for (m::size_t run = 0; run < run_count_; ++run) {
      values_[run] = reinterpret_cast<bench_value*>(
          environment.arena.data() +
          static_cast<m::size_t>(runs_[run].start) * leaf_bytes);
      capacities_[run] =
          static_cast<m::size_t>(runs_[run].count) * elements_per_leaf;
      used_[run] = 0;
    }
    ++out_.common.allocation_calls;
    out_.common.requested_bytes += elements * sizeof(bench_value);
    out_.common.allocator_requested_bytes += bytes_;
    out_.common.returned_bytes += bytes_;
    out_.common.committed_bytes += bytes_;
    add_live(out_.common, bytes_);
    record_directory(out_, run_count_);
    return true;
  }

  bool construct(m::size_t element_count) noexcept {
    if (element_count > planned_elements_) return false;
    m::size_t remaining = element_count;
    m::size_t logical = 0;
    for (m::size_t run = 0; run < run_count_ && remaining != 0; ++run) {
      auto count = capacities_[run] < remaining ? capacities_[run] : remaining;
      for (m::size_t index = 0; index < count; ++index)
        ::new (static_cast<void*>(values_[run] + index))
            bench_value(static_cast<int>(logical + index));
      used_[run] = count;
      logical += count;
      remaining -= count;
      ++out_.construction_chunk_queries;
      ++out_.construction_commits;
      out_.common.elements_constructed += count;
    }
    return remaining == 0;
  }

  bool construct() noexcept { return construct(planned_elements_); }

  bool seal() noexcept { return true; }

  bool cursor_create(m::size_t count) noexcept {
    for (m::size_t index = 0; index < count; ++index) {
      auto* data = values_[index % run_count_];
      out_.common.checksum += static_cast<uint64_t>(
          reinterpret_cast<m::byte*>(data) - environment.arena.data());
      ++out_.builder_cursor_creations;
    }
    return true;
  }

  bool traverse(m::size_t passes) noexcept {
    for (m::size_t pass = 0; pass < passes; ++pass) {
      m::size_t remaining = planned_elements_;
      for (m::size_t run = 0; run < run_count_ && remaining != 0; ++run) {
        auto count = used_[run] < remaining ? used_[run] : remaining;
        for (m::size_t index = 0; index < count; ++index)
          out_.common.checksum +=
              static_cast<uint64_t>(values_[run][index].value);
        remaining -= count;
        if (run != 0) ++out_.builder_cursor_transitions;
      }
      if (remaining != 0) return false;
      ++out_.builder_cursor_creations;
    }
    return true;
  }

  bool coordinate_materialize(m::size_t count) noexcept {
    for (m::size_t iteration = 0; iteration < count; ++iteration) {
      auto run = iteration % run_count_;
      auto offset = static_cast<m::size_t>(runs_[run].start) * leaf_bytes;
      auto bytes = static_cast<m::size_t>(runs_[run].count) * leaf_bytes;
      out_.common.checksum += offset + bytes;
      ++out_.coordinate_materializations;
    }
    return true;
  }

  bool validate(m::size_t count) noexcept {
    return coordinate_materialize(count);
  }

  bool touch() noexcept {
    for (m::size_t run = 0; run < run_count_; ++run) {
      auto bytes = capacities_[run] * sizeof(bench_value);
      auto* data = reinterpret_cast<m::byte*>(values_[run]);
      for (m::size_t index = 0; index < bytes; index += os_page_bytes) {
        data[index] = static_cast<m::byte>(run + 1);
        out_.common.checksum += static_cast<unsigned char>(data[index]);
        out_.first_touch_bytes += os_page_bytes;
      }
    }
    return true;
  }

  bool reverse_destroy() noexcept {
    for (m::size_t run = run_count_; run != 0;) {
      --run;
      while (used_[run] != 0) values_[run][--used_[run]].~bench_value();
    }
    destroyed_ = true;
    return true;
  }

  bool release() noexcept {
    if (!destroyed_ && !reverse_destroy()) return false;
    for (m::size_t run = 0; run < run_count_; ++run)
      environment.allocator.deallocate(runs_[run].start, runs_[run].count);
    out_.common.live_bytes -= bytes_;
    ++out_.common.release_calls;
    run_count_ = 0;
    planned_elements_ = 0;
    bytes_ = 0;
    destroyed_ = false;
    return true;
  }

  bool finish() noexcept {
    return run_count_ == 0 && finish_page(environment, out_.common);
  }
};

template <class Context>
static bool context_workload(const char* workload, Context& context,
                             fast_metrics& out, m::size_t iterations) noexcept {
  if (strings_equal(workload, "acquire")) {
    auto cycles = iterations / 8;
    if (cycles == 0) cycles = 1;
    for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
      auto start = now_ns();
      if (!context.begin(standard_elements)) return false;
      accumulate_elapsed(out, start);
      if (!context.release()) return false;
    }
    out.common.operations = cycles;
    return context.finish();
  }
  if (strings_equal(workload, "coordinate_materialize")) {
    if (!context.begin(standard_elements)) return false;
    auto cycles = iterations * 32;
    auto start = now_ns();
    if (!context.coordinate_materialize(cycles)) return false;
    accumulate_elapsed(out, start);
    out.common.operations = cycles;
    if (!context.release()) return false;
    return context.finish();
  }
  if (strings_equal(workload, "ownership_validate")) {
    if (!context.begin(standard_elements)) return false;
    auto cycles = iterations * 8;
    auto start = now_ns();
    if (!context.validate(cycles)) return false;
    accumulate_elapsed(out, start);
    out.common.operations = cycles;
    if (!context.release()) return false;
    return context.finish();
  }
  if (strings_equal(workload, "construct_cold") ||
      strings_equal(workload, "construct_warm")) {
    if (!context.begin(standard_elements)) return false;
    if (strings_equal(workload, "construct_warm") && !context.touch())
      return false;
    auto start = now_ns();
    if (!context.construct()) return false;
    accumulate_elapsed(out, start);
    out.common.operations = standard_elements;
    if (!context.seal() || !context.release()) return false;
    return context.finish();
  }
  if (strings_equal(workload, "construction_state")) {
    if constexpr (!requires {
                    context.preconstruct_for_state_transition();
                    context.commit_preconstructed();
                  }) {
      return false;
    } else {
      auto cycles = iterations / 16;
      if (cycles == 0) cycles = 1;
      for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
        if (!context.begin(phase_elements) ||
            !context.preconstruct_for_state_transition())
          return false;
        auto start = now_ns();
        if (!context.commit_preconstructed()) return false;
        accumulate_elapsed(out, start);
        if (!context.seal() || !context.release()) return false;
      }
      out.common.operations =
          out.construction_chunk_queries + out.construction_commits;
      return context.finish();
    }
  }
  if (strings_equal(workload, "seal")) {
    auto cycles = iterations / 128;
    if (cycles == 0) cycles = 1;
    for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
      if (!context.begin(phase_elements) || !context.construct()) return false;
      auto start = now_ns();
      if (!context.seal()) return false;
      accumulate_elapsed(out, start);
      if (!context.release()) return false;
    }
    out.common.operations = cycles;
    return context.finish();
  }
  if (strings_equal(workload, "cursor_create")) {
    if (!context.begin(standard_elements) || !context.construct() ||
        !context.seal())
      return false;
    auto cycles = iterations * 8;
    auto start = now_ns();
    if (!context.cursor_create(cycles)) return false;
    accumulate_elapsed(out, start);
    out.common.operations = cycles;
    if (!context.release()) return false;
    return context.finish();
  }
  if (strings_equal(workload, "cursor_traverse")) {
    if (!context.begin(standard_elements) || !context.construct() ||
        !context.seal())
      return false;
    auto passes = iterations / 128;
    if (passes == 0) passes = 1;
    auto start = now_ns();
    if (!context.traverse(passes)) return false;
    accumulate_elapsed(out, start);
    out.common.operations = passes * standard_elements;
    if (!context.release()) return false;
    return context.finish();
  }
  if (strings_equal(workload, "reverse_destroy")) {
    if constexpr (!Context::supports_reverse_destroy) {
      return false;
    } else {
      if (!context.begin(standard_elements) || !context.construct())
        return false;
      auto start = now_ns();
      if (!context.reverse_destroy()) return false;
      accumulate_elapsed(out, start);
      out.common.operations = standard_elements;
      if (!context.release()) return false;
      return context.finish();
    }
  }
  if (strings_equal(workload, "release_empty") ||
      strings_equal(workload, "release_constructed")) {
    auto cycles = strings_equal(workload, "release_empty") ? iterations / 8
                                                           : iterations / 128;
    if (cycles == 0) cycles = 1;
    auto elements = strings_equal(workload, "release_empty") ? standard_elements
                                                             : phase_elements;
    for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
      if (!context.begin(elements)) return false;
      if (strings_equal(workload, "release_constructed") &&
          !context.construct())
        return false;
      auto start = now_ns();
      if (!context.release()) return false;
      accumulate_elapsed(out, start);
    }
    out.common.operations =
        strings_equal(workload, "release_empty") ? cycles : cycles * elements;
    return context.finish();
  }
  if (strings_equal(workload, "first_touch")) {
    if (!context.begin(standard_elements)) return false;
    auto start = now_ns();
    if (!context.touch()) return false;
    accumulate_elapsed(out, start);
    out.common.operations = out.first_touch_bytes / os_page_bytes;
    if (!context.release()) return false;
    return context.finish();
  }
  if (strings_equal(workload, "lifecycle") ||
      strings_equal(workload, "cursor_lifecycle")) {
    auto cycles = iterations / 128;
    if (cycles == 0) cycles = 1;
    auto traverse = strings_equal(workload, "cursor_lifecycle");
    auto start = now_ns();
    for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
      if (!context.begin(standard_elements) || !context.construct() ||
          !context.seal())
        return false;
      if (traverse) {
        if (!context.traverse(1)) return false;
      } else {
        out.common.checksum += standard_elements;
      }
      if (!context.release()) return false;
    }
    accumulate_elapsed(out, start);
    out.common.operations = cycles * standard_elements * (traverse ? 3 : 2);
    return context.finish();
  }
  return false;
}

template <bool WithFrontier>
static bool segment_query(fast_metrics& out, m::size_t iterations) noexcept {
  cdra_environment<WithFrontier> environment{};
  initialize_cdra_metrics<WithFrontier>(out.common);
  auto before = environment.allocator.snapshot();
  auto cycles = iterations * 16;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto count = builder_type::try_segment_count(environment.allocator,
                                                 standard_elements);
    if (!count || *count != 3) return false;
    out.common.checksum += *count;
  }
  accumulate_elapsed(out, start);
  out.common.operations = cycles;
  out.common.requested_bytes = cycles * standard_application_bytes;
  out.common.allocator_requested_bytes = cycles * standard_allocated_bytes;
  auto after = environment.allocator.snapshot();
  record_cdra_work(out.common, before, after);
  return finish_cdra(environment, out.common);
}

static bool layout_phase(fast_metrics& out, m::size_t iterations) noexcept {
  auto cycles = iterations * 64;
  auto start = now_ns();
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto layout = builder_type::layout_for(standard_elements + (cycle & 1));
    if (!layout || layout->leaf_count != standard_leaves) return false;
    out.common.checksum += layout->allocated_element_capacity;
  }
  accumulate_elapsed(out, start);
  out.common.operations = cycles;
  out.common.requested_bytes = cycles * standard_application_bytes;
  out.common.allocator_requested_bytes = cycles * standard_allocated_bytes;
  out.common.largest_free_bytes = arena_bytes;
  out.common.late_large_success = 1;
  out.common.full_recovery = 1;
  return true;
}

template <class Context, class Fragmentation>
static bool fragmented_acquire(Context& context, Fragmentation& fragmentation,
                               fast_metrics& out,
                               m::size_t iterations) noexcept {
  if (!fragmentation.setup(context.environment)) return false;
  auto cycles = iterations / 32;
  if (cycles == 0) cycles = 1;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto start = now_ns();
    if (!context.begin(fragment_elements)) return false;
    accumulate_elapsed(out, start);
    if (!context.release()) return false;
  }
  out.common.operations = cycles;
  if (!fragmentation.teardown(context.environment)) return false;
  return context.finish();
}

static bool fragmented_acquire_page(page_context& context, fast_metrics& out,
                                    m::size_t iterations) noexcept {
  page_fragmentation fragmentation{context.environment};
  if (!fragmentation.setup()) return false;
  auto cycles = iterations / 32;
  if (cycles == 0) cycles = 1;
  for (m::size_t cycle = 0; cycle < cycles; ++cycle) {
    auto start = now_ns();
    if (!context.begin(fragment_elements)) return false;
    accumulate_elapsed(out, start);
    if (!context.release()) return false;
  }
  out.common.operations = cycles;
  if (!fragmentation.teardown()) return false;
  return context.finish();
}

static void fast_print_header() noexcept {
  puts(
      "schema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\t"
      "allocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\t"
      "peak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\t"
      "directory_used_entries\tdirectory_capacity\t"
      "directory_provisioned_bytes\tsegments_returned\telements_constructed\t"
      "copy_move_constructors\tdestructor_calls\tsaved_pointer_failures\t"
      "allocation_calls\trelease_calls\tallocator_plan_attempts\t"
      "envelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\t"
      "claim_commit_nodes\trelease_parent_nodes\townership_validation_nodes\t"
      "split_operations\tcoalesce_operations\tlargest_free_bytes\t"
      "late_large_success\tfull_recovery\tchecksum\tbuilder_plan_attempts\t"
      "builder_plan_successes\tconstruction_chunk_queries\t"
      "construction_commits\tbuilder_full_token_validations\t"
      "builder_cursor_creations\tbuilder_cursor_transitions\t"
      "builder_segment_inspections\tcoordinate_materializations\t"
      "first_touch_bytes\ttimer_boundaries");
}

static void fast_print_result(const char* workload, const char* variant,
                              const fast_metrics& out) noexcept {
  const auto& value = out.common;
  printf("cdra-builder-fast-v1\t%s\t%s", workload, variant);
  printf("\t%zu\t%zu", static_cast<size_t>(value.operations),
         static_cast<size_t>(value.elapsed_ns));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.requested_bytes),
         static_cast<size_t>(value.allocator_requested_bytes),
         static_cast<size_t>(value.returned_bytes),
         static_cast<size_t>(value.committed_bytes),
         static_cast<size_t>(value.live_bytes),
         static_cast<size_t>(value.peak_owned_bytes),
         static_cast<size_t>(value.metadata_bytes));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.frontier_bytes),
         static_cast<size_t>(value.bookkeeping_bytes),
         static_cast<size_t>(value.directory_used_entries),
         static_cast<size_t>(value.directory_capacity),
         static_cast<size_t>(value.directory_provisioned_bytes),
         static_cast<size_t>(value.segments_returned),
         static_cast<size_t>(value.elements_constructed));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.copy_move_constructors),
         static_cast<size_t>(value.destructor_calls),
         static_cast<size_t>(value.saved_pointer_failures),
         static_cast<size_t>(value.allocation_calls),
         static_cast<size_t>(value.release_calls));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(value.plan_attempts),
         static_cast<size_t>(value.envelope_visited_nodes),
         static_cast<size_t>(value.fallback_visited_nodes),
         static_cast<size_t>(value.claim_preflight_nodes),
         static_cast<size_t>(value.claim_commit_nodes),
         static_cast<size_t>(value.release_parent_nodes),
         static_cast<size_t>(value.ownership_validation_nodes));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%llu",
         static_cast<size_t>(value.split_operations),
         static_cast<size_t>(value.coalesce_operations),
         static_cast<size_t>(value.largest_free_bytes),
         static_cast<size_t>(value.late_large_success),
         static_cast<size_t>(value.full_recovery),
         static_cast<unsigned long long>(value.checksum));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\n",
         static_cast<size_t>(out.builder_plan_attempts),
         static_cast<size_t>(out.builder_plan_successes),
         static_cast<size_t>(out.construction_chunk_queries),
         static_cast<size_t>(out.construction_commits),
         static_cast<size_t>(out.builder_full_token_validations),
         static_cast<size_t>(out.builder_cursor_creations),
         static_cast<size_t>(out.builder_cursor_transitions),
         static_cast<size_t>(out.builder_segment_inspections),
         static_cast<size_t>(out.coordinate_materializations),
         static_cast<size_t>(out.first_touch_bytes),
         static_cast<size_t>(out.timer_boundaries));
}

static void fast_usage(const char* program) noexcept {
  fprintf(
      stderr,
      "usage: %s VARIANT WORKLOAD [ITERATIONS]\n"
      "variants: builder_packed legacy_packed builder_frontier "
      "legacy_frontier raw_packed raw_frontier page\n"
      "workloads: layout segment_query acquire fragmented_acquire "
      "coordinate_materialize ownership_validate construct_cold "
      "construct_warm construction_state seal cursor_create cursor_traverse "
      "reverse_destroy release_empty release_constructed first_touch "
      "lifecycle cursor_lifecycle\n",
      program);
}

}  // namespace

#ifndef OGI_CDRA_BUILDER_FAST_PATH_NO_MAIN
int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc < 3 || argc > 4) {
    fast_usage(argv[0]);
    return EXIT_FAILURE;
  }
  auto* variant = argv[1];
  auto* workload = argv[2];
  auto iterations = argc == 4 ? parse_size(argv[3]) : m::size_t{512};
  if (iterations == 0) {
    fast_usage(argv[0]);
    return EXIT_FAILURE;
  }

  bench_value::reset();
  fast_metrics out{};
  bool success = false;
  if (strings_equal(workload, "layout") &&
      strings_equal(variant, "builder_packed")) {
    success = layout_phase(out, iterations);
  } else if (strings_equal(workload, "segment_query") &&
             strings_equal(variant, "builder_packed")) {
    success = segment_query<false>(out, iterations);
  } else if (strings_equal(workload, "segment_query") &&
             strings_equal(variant, "builder_frontier")) {
    success = segment_query<true>(out, iterations);
  } else if (strings_equal(variant, "builder_packed")) {
    if (strings_equal(workload, "construction_state")) {
      success = builder_batch_phase<false>(out, iterations, false);
    } else if (strings_equal(workload, "seal")) {
      success = builder_batch_phase<false>(out, iterations, true);
    } else {
      builder_context<false, false> context{out};
      if (strings_equal(workload, "fragmented_acquire")) {
        cdra_fragmentation<false> fragmentation{};
        success = fragmented_acquire(context, fragmentation, out, iterations);
      } else {
        success = context_workload(workload, context, out, iterations);
      }
    }
  } else if (strings_equal(variant, "legacy_packed")) {
    builder_context<false, true> context{out};
    if (strings_equal(workload, "fragmented_acquire")) {
      cdra_fragmentation<false> fragmentation{};
      success = fragmented_acquire(context, fragmentation, out, iterations);
    } else {
      success = context_workload(workload, context, out, iterations);
    }
  } else if (strings_equal(variant, "builder_frontier")) {
    if (strings_equal(workload, "construction_state")) {
      success = builder_batch_phase<true>(out, iterations, false);
    } else if (strings_equal(workload, "seal")) {
      success = builder_batch_phase<true>(out, iterations, true);
    } else {
      builder_context<true, false> context{out};
      if (strings_equal(workload, "fragmented_acquire")) {
        cdra_fragmentation<true> fragmentation{};
        success = fragmented_acquire(context, fragmentation, out, iterations);
      } else {
        success = context_workload(workload, context, out, iterations);
      }
    }
  } else if (strings_equal(variant, "legacy_frontier")) {
    builder_context<true, true> context{out};
    if (strings_equal(workload, "fragmented_acquire")) {
      cdra_fragmentation<true> fragmentation{};
      success = fragmented_acquire(context, fragmentation, out, iterations);
    } else {
      success = context_workload(workload, context, out, iterations);
    }
  } else if (strings_equal(variant, "raw_packed")) {
    raw_context<false> context{out};
    if (strings_equal(workload, "fragmented_acquire")) {
      cdra_fragmentation<false> fragmentation{};
      success = fragmented_acquire(context, fragmentation, out, iterations);
    } else {
      success = context_workload(workload, context, out, iterations);
    }
  } else if (strings_equal(variant, "raw_frontier")) {
    raw_context<true> context{out};
    if (strings_equal(workload, "fragmented_acquire")) {
      cdra_fragmentation<true> fragmentation{};
      success = fragmented_acquire(context, fragmentation, out, iterations);
    } else {
      success = context_workload(workload, context, out, iterations);
    }
  } else if (strings_equal(variant, "page")) {
    page_context context{out};
    success = strings_equal(workload, "fragmented_acquire")
                  ? fragmented_acquire_page(context, out, iterations)
                  : context_workload(workload, context, out, iterations);
  }

  out.common.copy_move_constructors = bench_value::copy_move_constructors;
  out.common.destructor_calls = bench_value::destructors;
  if (!success ||
      out.common.elements_constructed != bench_value::direct_constructors ||
      out.common.copy_move_constructors != 0 ||
      out.common.destructor_calls != out.common.elements_constructed ||
      out.common.live_bytes != 0 || out.common.late_large_success == 0 ||
      out.common.full_recovery == 0 || out.common.operations == 0 ||
      out.common.elapsed_ns == 0) {
    fprintf(stderr, "CDRA builder fast-path benchmark invariant failure\n");
    return EXIT_FAILURE;
  }
  fast_print_header();
  fast_print_result(workload, variant, out);
  return EXIT_SUCCESS;
}
#endif
