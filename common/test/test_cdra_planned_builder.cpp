#include <ogi/experimental/cdra_planned_builder.hpp>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace m = ogi;
namespace x = ogi::experimental;

#define REQUIRE(expression)                                                  \
  do {                                                                       \
    if (!(expression)) {                                                     \
      fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expression); \
      return false;                                                          \
    }                                                                        \
  } while (false)

template <class Allocator>
struct builder_fixture {
  alignas(Allocator::leaf_size) m::byte arena[Allocator::arena_size]{};
  alignas(Allocator::metadata_alignment) unsigned char metadata
      [Allocator::metadata_size]{};
  Allocator allocator{};
  bool ready{};

  builder_fixture() noexcept {
    ready = static_cast<bool>(
        allocator.initialize(arena, sizeof(arena), metadata, sizeof(metadata)));
  }
};

template <class Allocator, bool WithFrontier>
struct builder_plan_fixture {
  alignas(Allocator::leaf_size) m::byte arena[Allocator::arena_size]{};
  alignas(Allocator::metadata_alignment) unsigned char metadata
      [Allocator::metadata_size]{};
  alignas(Allocator::frontier_alignment) unsigned char frontier
      [WithFrontier ? Allocator::frontier_size : 1]{};
  Allocator allocator{};
  bool ready{};

  builder_plan_fixture() noexcept {
    if constexpr (WithFrontier) {
      ready = static_cast<bool>(allocator.initialize_with_frontier(
          arena, sizeof(arena), metadata, sizeof(metadata), frontier,
          sizeof(frontier)));
    } else {
      ready = static_cast<bool>(allocator.initialize(
          arena, sizeof(arena), metadata, sizeof(metadata)));
    }
  }
};

struct three_bytes {
  unsigned char value[3];
};

template <bool WithFrontier>
static bool test_single_composite_preflight_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  using builder = x::cdra_planned_builder<int, allocator>;
  static_assert(allocator::leaf_count == 8);
  static_assert(builder::elements_per_leaf == 64);

  builder_plan_fixture<allocator, WithFrontier> fixed_fixture{};
  builder_plan_fixture<allocator, WithFrontier> legacy_fixture{};
  REQUIRE(fixed_fixture.ready && legacy_fixture.ready);

  constexpr m::size_t element_count = 3 * builder::elements_per_leaf;
  x::cdra_region_id fixed_directory[4]{};
  auto fixed_before = fixed_fixture.allocator.snapshot();
  builder fixed{};
  REQUIRE(fixed.initialize(fixed_fixture.allocator, element_count,
                           fixed_directory, 4));
  auto fixed_after = fixed_fixture.allocator.snapshot();
  REQUIRE(fixed_after.composite_plan_attempts -
              fixed_before.composite_plan_attempts ==
          1);

  auto legacy_before = legacy_fixture.allocator.snapshot();
  auto count =
      builder::try_segment_count(legacy_fixture.allocator, element_count);
  REQUIRE(count && *count == fixed.segment_count());
  x::cdra_region_id legacy_directory[4]{};
  builder legacy{};
  REQUIRE(legacy.initialize(legacy_fixture.allocator, element_count,
                            legacy_directory, 4));
  auto legacy_after = legacy_fixture.allocator.snapshot();
  REQUIRE(legacy_after.composite_plan_attempts -
              legacy_before.composite_plan_attempts ==
          2);
  REQUIRE(fixed.segment_count() == legacy.segment_count());
  REQUIRE(fixed.capacity() == legacy.capacity());
  for (m::size_t index = 0; index < fixed.segment_count(); ++index) {
    REQUIRE(fixed_directory[index] == legacy_directory[index]);
    auto fixed_segment = fixed.try_segment(index);
    auto legacy_segment = legacy.try_segment(index);
    REQUIRE(fixed_segment && legacy_segment);
    auto fixed_offset =
        reinterpret_cast<m::byte*>(fixed_segment->data) - fixed_fixture.arena;
    auto legacy_offset =
        reinterpret_cast<m::byte*>(legacy_segment->data) - legacy_fixture.arena;
    REQUIRE(fixed_offset == legacy_offset);
    REQUIRE(fixed_segment->capacity == legacy_segment->capacity);
  }
  REQUIRE(fixed.try_release());
  REQUIRE(legacy.try_release());

  unsigned char canonical[allocator::metadata_size]{};
  ::memcpy(canonical, fixed_fixture.metadata, sizeof(canonical));
  x::cdra_region_id short_directory[4]{};
  for (auto& id : short_directory)
    id = {allocator::height + 1, static_cast<m::size_t>(-1)};
  auto rejected_before = fixed_fixture.allocator.snapshot();
  builder rejected{};
  auto failure = rejected.initialize(fixed_fixture.allocator, element_count,
                                     short_directory, 1);
  REQUIRE(!failure);
  REQUIRE(failure.error().code == x::cdra_builder_errc::allocator_failure);
  REQUIRE(failure.error().allocator_error ==
          x::cdra_errc::insufficient_directory);
  auto rejected_after = fixed_fixture.allocator.snapshot();
  REQUIRE(rejected_after.composite_plan_attempts -
              rejected_before.composite_plan_attempts ==
          1);
  REQUIRE(::memcmp(canonical, fixed_fixture.metadata, sizeof(canonical)) == 0);
  for (const auto& id : short_directory)
    REQUIRE(id.order == allocator::height + 1 &&
            id.index == static_cast<m::size_t>(-1));
  if constexpr (WithFrontier) {
    auto frontier = fixed_fixture.allocator.try_frontier_snapshot();
    REQUIRE(frontier && frontier->free_bytes == allocator::arena_size);
  }
  REQUIRE(fixed_fixture.allocator.debug_validate_state());
  REQUIRE(legacy_fixture.allocator.debug_validate_state());
  return true;
}

static bool test_single_composite_preflight() noexcept {
  REQUIRE(test_single_composite_preflight_variant<false>());
  REQUIRE(test_single_composite_preflight_variant<true>());
  return true;
}

static bool test_layout_and_state_boundaries() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  using builder = x::cdra_planned_builder<int, allocator>;
  using unsupported = x::cdra_planned_builder<three_bytes, allocator>;

  static_assert(builder::supported_element_geometry);
  static_assert(builder::elements_per_leaf == 64);
  static_assert(!unsupported::supported_element_geometry);
  constexpr auto unsupported_layout = unsupported::layout_for(1);
  static_assert(!unsupported_layout);
  static_assert(unsupported_layout.error().code ==
                x::cdra_builder_errc::unsupported_element_geometry);

  constexpr auto empty = builder::layout_for(0);
  static_assert(empty && empty->leaf_count == 0 && empty->allocated_bytes == 0);
  constexpr auto one = builder::layout_for(1);
  static_assert(one && one->element_bytes == sizeof(int) &&
                one->leaf_count == 1 && one->allocated_bytes == 256 &&
                one->allocated_element_capacity == 64 &&
                one->unused_element_capacity == 63);
  constexpr auto exact_leaf = builder::layout_for(64);
  static_assert(exact_leaf && exact_leaf->leaf_count == 1 &&
                exact_leaf->unused_element_capacity == 0);
  constexpr auto next_leaf = builder::layout_for(65);
  static_assert(next_leaf && next_leaf->leaf_count == 2 &&
                next_leaf->allocated_element_capacity == 128);
  constexpr auto too_many = builder::layout_for(513);
  static_assert(!too_many);
  static_assert(too_many.error().code ==
                x::cdra_builder_errc::declared_capacity_exhausted);
  constexpr auto overflow = builder::layout_for(static_cast<m::size_t>(-1));
  static_assert(!overflow);
  static_assert(overflow.error().code ==
                x::cdra_builder_errc::arithmetic_overflow);
  constexpr auto directory = builder::directory_requirements(4);
  static_assert(directory &&
                directory->backing_bytes == sizeof(x::cdra_region_id) * 4 &&
                directory->slot_count == 4);

  allocator uninitialized{};
  REQUIRE(builder::try_segment_count(uninitialized, 1).error().code ==
          x::cdra_builder_errc::allocator_failure);
  builder uninitialized_builder{};
  x::cdra_region_id uninitialized_directory[2]{};
  auto uninitialized_result = uninitialized_builder.initialize(
      uninitialized, 1, uninitialized_directory, 2);
  REQUIRE(!uninitialized_result);
  REQUIRE(uninitialized_result.error().allocator_error ==
          x::cdra_errc::invalid_region);

  builder_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);

  builder value{};
  REQUIRE(!value.active());
  REQUIRE(value.try_emplace_back(1).error().code ==
          x::cdra_builder_errc::invalid_state);
  REQUIRE(value.try_seal().error().code == x::cdra_builder_errc::invalid_state);
  REQUIRE(value.try_at(0).error().code == x::cdra_builder_errc::invalid_state);
  REQUIRE(value.try_cursor().error().code ==
          x::cdra_builder_errc::invalid_state);
  REQUIRE(value.try_segment(0).error().code ==
          x::cdra_builder_errc::invalid_state);
  REQUIRE(value.try_release().error().code ==
          x::cdra_builder_errc::invalid_state);
  auto inactive_snapshot = value.snapshot();
  auto inactive_abandon = value.try_abandon_unconstructed();
  REQUIRE(!inactive_abandon);
  REQUIRE(inactive_abandon.error().code == x::cdra_builder_errc::invalid_state);
  REQUIRE(value.snapshot().plan_attempts == inactive_snapshot.plan_attempts);
  REQUIRE(value.snapshot().full_token_validations ==
          inactive_snapshot.full_token_validations);
  REQUIRE(value.snapshot().releases == inactive_snapshot.releases);

  REQUIRE(value.initialize(fixture.allocator, 0, nullptr, 0));
  REQUIRE(value.active() && !value.sealed());
  REQUIRE(value.planned_size() == 0 && value.size() == 0 &&
          value.capacity() == 0 && value.segment_count() == 0);
  REQUIRE(value.try_emplace_back(7).error().code ==
          x::cdra_builder_errc::declared_capacity_exhausted);
  REQUIRE(value.try_seal());
  auto empty_cursor = value.try_cursor();
  REQUIRE(empty_cursor && !static_cast<bool>(*empty_cursor));
  REQUIRE(empty_cursor->remaining() == 0);
  REQUIRE(empty_cursor->next().error().code ==
          x::cdra_builder_errc::invalid_index);
  REQUIRE(value.try_at(0).error().code == x::cdra_builder_errc::invalid_index);
  REQUIRE(value.try_release());
  REQUIRE(!value.active());
  REQUIRE(value.snapshot().plan_attempts == 1);
  REQUIRE(value.snapshot().plan_successes == 1);
  REQUIRE(value.snapshot().cursor_creations == 1);
  REQUIRE(value.snapshot().full_token_validations == 0);
  REQUIRE(value.snapshot().releases == 1);

  x::cdra_region_id unused_zero_directory[2]{{1, 7}, {2, 9}};
  REQUIRE(value.initialize(fixture.allocator, 0, unused_zero_directory, 2));
  REQUIRE(value.active() && !value.sealed());
  REQUIRE(value.try_abandon_unconstructed());
  REQUIRE(unused_zero_directory[0] == (x::cdra_region_id{1, 7}));
  REQUIRE(unused_zero_directory[1] == (x::cdra_region_id{2, 9}));
  REQUIRE(value.snapshot().full_token_validations == 0);
  REQUIRE(value.snapshot().releases == 2);

  REQUIRE(value.initialize(fixture.allocator, 0, unused_zero_directory, 2));
  REQUIRE(value.try_seal() && value.sealed());
  REQUIRE(value.try_abandon_unconstructed());
  REQUIRE(!value.active() && !value.sealed());
  REQUIRE(value.snapshot().plan_attempts == 3);
  REQUIRE(value.snapshot().plan_successes == 3);
  REQUIRE(value.snapshot().full_token_validations == 0);
  REQUIRE(value.snapshot().releases == 3);

  x::cdra_region_id one_entry[1]{};
  auto plans_before = fixture.allocator.snapshot().composite_plan_attempts;
  REQUIRE(value.initialize(fixture.allocator, 65, one_entry, 1));
  REQUIRE(fixture.allocator.snapshot().composite_plan_attempts - plans_before ==
          1);
  REQUIRE(value.initialize(fixture.allocator, 1, one_entry, 1).error().code ==
          x::cdra_builder_errc::invalid_state);
  REQUIRE(value.try_seal().error().code ==
          x::cdra_builder_errc::incomplete_construction);
  auto initial_chunk = value.try_construction_chunk();
  REQUIRE(initial_chunk && initial_chunk->logical_offset == 0 &&
          initial_chunk->capacity == 65);
  REQUIRE(value.commit_constructed(0).error().code ==
          x::cdra_builder_errc::invalid_index);
  REQUIRE(value.commit_constructed(66).error().code ==
          x::cdra_builder_errc::invalid_index);
  for (int index = 0; index < 65; ++index)
    REQUIRE(value.try_emplace_back(index));
  REQUIRE(value.try_emplace_back(65).error().code ==
          x::cdra_builder_errc::declared_capacity_exhausted);
  REQUIRE(value.try_seal());
  REQUIRE(value.try_seal().error().code == x::cdra_builder_errc::invalid_state);
  REQUIRE(value.snapshot().constructed_elements == 65);
  REQUIRE(value.snapshot().destroyed_elements == 0);
  auto live_before_abandon = value.snapshot();
  auto allocator_before_abandon = fixture.allocator.snapshot();
  auto rejected_abandon = value.try_abandon_unconstructed();
  REQUIRE(!rejected_abandon);
  REQUIRE(rejected_abandon.error().code == x::cdra_builder_errc::invalid_state);
  REQUIRE(value.active() && value.sealed() && value.size() == 65);
  REQUIRE(value.snapshot().full_token_validations ==
          live_before_abandon.full_token_validations);
  REQUIRE(value.snapshot().destroyed_elements ==
          live_before_abandon.destroyed_elements);
  REQUIRE(value.snapshot().releases == live_before_abandon.releases);
  auto allocator_after_abandon = fixture.allocator.snapshot();
  REQUIRE(allocator_after_abandon.ownership_validation_nodes ==
          allocator_before_abandon.ownership_validation_nodes);
  REQUIRE(allocator_after_abandon.release_parent_nodes ==
          allocator_before_abandon.release_parent_nodes);
  REQUIRE(value.try_release());
  REQUIRE(value.snapshot().constructed_elements == 65);
  REQUIRE(value.snapshot().destroyed_elements == 65);
  REQUIRE(fixture.allocator.snapshot().free_bytes == allocator::arena_size);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

struct tracked_value {
  int value{};

  static inline m::size_t constructed{};
  static inline m::size_t destroyed{};
  static inline int destruction_order[256]{};

  explicit tracked_value(int input) noexcept : value{input} { ++constructed; }
  tracked_value(const tracked_value&) = delete;
  tracked_value& operator=(const tracked_value&) = delete;
  ~tracked_value() noexcept {
    destruction_order[destroyed] = value;
    ++destroyed;
  }

  static void reset() noexcept {
    constructed = 0;
    destroyed = 0;
    ::memset(destruction_order, 0, sizeof(destruction_order));
  }
};

template <bool WithFrontier>
static bool test_explicit_abandon_rejects_live_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 7>;
  using builder = x::cdra_planned_builder<tracked_value, allocator>;
  constexpr m::size_t element_count = 3 * builder::elements_per_leaf - 7;
  constexpr m::size_t partial_count = builder::elements_per_leaf + 3;

  builder_plan_fixture<allocator, WithFrontier> fixture{};
  REQUIRE(fixture.ready);
  tracked_value::reset();
  x::cdra_region_id directory[4]{};
  x::cdra_region_id canonical_directory[4]{};
  builder value{};
  REQUIRE(value.initialize(fixture.allocator, element_count, directory, 4));
  for (m::size_t index = 0; index < partial_count; ++index)
    REQUIRE(value.try_emplace_back(static_cast<int>(index + 11)));
  REQUIRE(value.active() && !value.sealed() && value.size() == partial_count);
  auto next = value.try_construction_chunk();
  REQUIRE(next && next->logical_offset == partial_count);
  auto* next_pointer = next->data;
  auto next_capacity = next->capacity;

  unsigned char canonical_metadata[allocator::metadata_size]{};
  unsigned char
      canonical_frontier[WithFrontier ? allocator::frontier_size : 1]{};
  ::memcpy(canonical_metadata, fixture.metadata, sizeof(canonical_metadata));
  ::memcpy(canonical_frontier, fixture.frontier, sizeof(canonical_frontier));
  ::memcpy(canonical_directory, directory, sizeof(canonical_directory));
  directory[0] = {allocator::height + 1, 17};
  x::cdra_region_id corrupt_directory[4]{};
  ::memcpy(corrupt_directory, directory, sizeof(corrupt_directory));

  auto before = fixture.allocator.snapshot();
  auto builder_before = value.snapshot();
  auto rejected = value.try_abandon_unconstructed();
  REQUIRE(!rejected);
  REQUIRE(rejected.error().code == x::cdra_builder_errc::invalid_state);
  REQUIRE(rejected.error().allocator_error == x::cdra_errc::none);
  auto after = fixture.allocator.snapshot();
  REQUIRE(value.active() && !value.sealed() && value.size() == partial_count &&
          value.planned_size() == element_count);
  REQUIRE(value.snapshot().full_token_validations ==
          builder_before.full_token_validations);
  REQUIRE(value.snapshot().constructed_elements ==
          builder_before.constructed_elements);
  REQUIRE(value.snapshot().destroyed_elements ==
          builder_before.destroyed_elements);
  REQUIRE(value.snapshot().releases == builder_before.releases);
  REQUIRE(tracked_value::destroyed == 0);
  REQUIRE(after.ownership_validation_nodes ==
          before.ownership_validation_nodes);
  REQUIRE(after.release_parent_nodes == before.release_parent_nodes);
  REQUIRE(after.free_bytes == before.free_bytes);
  REQUIRE(::memcmp(canonical_metadata, fixture.metadata,
                   sizeof(canonical_metadata)) == 0);
  REQUIRE(::memcmp(canonical_frontier, fixture.frontier,
                   sizeof(canonical_frontier)) == 0);
  REQUIRE(::memcmp(corrupt_directory, directory, sizeof(directory)) == 0);
  auto retry_chunk = value.try_construction_chunk();
  REQUIRE(retry_chunk && retry_chunk->data == next_pointer &&
          retry_chunk->capacity == next_capacity &&
          retry_chunk->logical_offset == partial_count);

  directory[0] = canonical_directory[0];
  REQUIRE(value.try_release());
  REQUIRE(tracked_value::destroyed == partial_count);
  for (m::size_t index = 0; index < partial_count; ++index)
    REQUIRE(tracked_value::destruction_order[index] ==
            static_cast<int>(partial_count - index - 1 + 11));

  tracked_value::reset();
  REQUIRE(value.initialize(fixture.allocator, 7, directory, 4));
  for (int index = 0; index < 7; ++index)
    REQUIRE(value.try_emplace_back(index + 101));
  REQUIRE(value.try_seal());
  auto sealed_before = value.snapshot();
  auto sealed_rejected = value.try_abandon_unconstructed();
  REQUIRE(!sealed_rejected);
  REQUIRE(sealed_rejected.error().code == x::cdra_builder_errc::invalid_state);
  REQUIRE(value.active() && value.sealed() && value.size() == 7);
  REQUIRE(value.snapshot().full_token_validations ==
          sealed_before.full_token_validations);
  REQUIRE(value.snapshot().destroyed_elements ==
          sealed_before.destroyed_elements);
  REQUIRE(tracked_value::destroyed == 0);
  REQUIRE(value.try_release());
  REQUIRE(tracked_value::destroyed == 7);
  REQUIRE(value.snapshot().destroyed_elements ==
          sealed_before.destroyed_elements + 7);
  for (m::size_t index = 0; index < 7; ++index)
    REQUIRE(tracked_value::destruction_order[index] ==
            static_cast<int>(107 - index));

  REQUIRE(fixture.allocator.snapshot().free_bytes == allocator::arena_size);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

static bool test_explicit_abandon_rejects_live() noexcept {
  return test_explicit_abandon_rejects_live_variant<false>() &&
         test_explicit_abandon_rejects_live_variant<true>();
}

struct observing_value {
  int value{};

  static inline m::size_t destroyed{};
  static inline m::size_t observed_counts[512]{};
  static inline int destruction_order[512]{};

  explicit observing_value(int input) noexcept : value{input} {}
  observing_value(const observing_value&) = delete;
  observing_value& operator=(const observing_value&) = delete;
  ~observing_value() noexcept;
};

using observing_allocator = x::cooperative_dyadic_region_allocator<12, 8>;
using observing_builder =
    x::cdra_planned_builder<observing_value, observing_allocator>;
static observing_builder* observed_builder{};

observing_value::~observing_value() noexcept {
  observed_counts[destroyed] =
      observed_builder == nullptr
          ? static_cast<m::size_t>(-1)
          : observed_builder->snapshot().destroyed_elements;
  destruction_order[destroyed] = value;
  ++destroyed;
}

static bool test_nontrivial_publication_observability() noexcept {
  builder_fixture<observing_allocator> fixture{};
  REQUIRE(fixture.ready);
  observing_value::destroyed = 0;
  ::memset(observing_value::observed_counts, 0,
           sizeof(observing_value::observed_counts));
  ::memset(observing_value::destruction_order, 0,
           sizeof(observing_value::destruction_order));

  x::cdra_region_id directory[2]{};
  observing_builder value{};
  REQUIRE(value.initialize(fixture.allocator, 7, directory, 2));
  for (int index = 0; index < 7; ++index)
    REQUIRE(value.try_emplace_back(index));
  observed_builder = &value;
  REQUIRE(value.try_release());
  observed_builder = nullptr;

  REQUIRE(observing_value::destroyed == 7);
  REQUIRE(value.snapshot().destroyed_elements == 7);
  for (m::size_t index = 0; index < 7; ++index) {
    REQUIRE(observing_value::destruction_order[index] ==
            static_cast<int>(6 - index));
    REQUIRE(observing_value::observed_counts[index] == index);
  }
  REQUIRE(fixture.allocator.snapshot().free_bytes ==
          observing_allocator::arena_size);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

template <bool WithFrontier>
static bool test_segment_local_publication_boundaries_variant() noexcept {
  constexpr m::size_t per_leaf = observing_builder::elements_per_leaf;
  constexpr m::size_t planned = 7 * per_leaf - 1;
  constexpr m::size_t constructed_cases[] = {0,
                                             1,
                                             per_leaf - 1,
                                             per_leaf,
                                             per_leaf + 1,
                                             4 * per_leaf - 1,
                                             4 * per_leaf,
                                             4 * per_leaf + 1,
                                             6 * per_leaf - 1,
                                             6 * per_leaf,
                                             6 * per_leaf + 1,
                                             planned - 1,
                                             planned};
  static_assert(planned < 512);

  builder_plan_fixture<observing_allocator, WithFrontier> fixture{};
  REQUIRE(fixture.ready);
  for (auto constructed : constructed_cases) {
    observing_value::destroyed = 0;
    ::memset(observing_value::observed_counts, 0,
             sizeof(observing_value::observed_counts));
    ::memset(observing_value::destruction_order, 0,
             sizeof(observing_value::destruction_order));

    x::cdra_region_id directory[8]{};
    observing_builder value{};
    REQUIRE(value.initialize(fixture.allocator, planned, directory, 8));
    REQUIRE(value.segment_count() == 3);
    observing_value* first = nullptr;
    observing_value* last = nullptr;
    for (m::size_t index = 0; index < constructed; ++index) {
      auto added = value.try_emplace_back(static_cast<int>(index));
      REQUIRE(added);
      if (first == nullptr) first = *added;
      last = *added;
    }
    if (constructed != 0) {
      REQUIRE(first != nullptr && first->value == 0);
      REQUIRE(last != nullptr &&
              last->value == static_cast<int>(constructed - 1));
    }
    REQUIRE(value.snapshot().constructed_elements == constructed);
    REQUIRE(value.snapshot().destroyed_elements == 0);

    observed_builder = &value;
    REQUIRE(value.try_release());
    observed_builder = nullptr;
    REQUIRE(observing_value::destroyed == constructed);
    REQUIRE(value.snapshot().destroyed_elements == constructed);
    for (m::size_t index = 0; index < constructed; ++index) {
      REQUIRE(observing_value::destruction_order[index] ==
              static_cast<int>(constructed - index - 1));
      REQUIRE(observing_value::observed_counts[index] == index);
    }
    for (const auto& id : directory) REQUIRE(id == x::cdra_region_id{});
    auto snapshot = fixture.allocator.snapshot();
    REQUIRE(snapshot.free_bytes == observing_allocator::arena_size);
    REQUIRE(snapshot.largest_free_order == observing_allocator::height);
    REQUIRE(snapshot.frontier_consistent);
    REQUIRE(fixture.allocator.debug_validate_state());
  }
  return true;
}

static bool test_segment_local_publication_boundaries() noexcept {
  return test_segment_local_publication_boundaries_variant<false>() &&
         test_segment_local_publication_boundaries_variant<true>();
}

static bool test_lifecycle_cursor_and_move() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<12, 8>;
  using builder = x::cdra_planned_builder<tracked_value, allocator>;
  static_assert(builder::elements_per_leaf == 64);

  builder_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  tracked_value::reset();
  x::cdra_region_id directory[4]{};
  builder source{};
  REQUIRE(source.initialize(fixture.allocator, 150, directory, 4));
  REQUIRE(source.segment_count() == 2);
  REQUIRE(source.capacity() == 192);

  tracked_value* saved[4]{};
  for (int index = 0; index < 150; ++index) {
    auto added = source.try_emplace_back(index);
    REQUIRE(added && (*added)->value == index);
    if (index == 0) saved[0] = *added;
    if (index == 63) saved[1] = *added;
    if (index == 127) saved[2] = *added;
    if (index == 149) saved[3] = *added;
  }
  REQUIRE(tracked_value::constructed == 150);
  REQUIRE(tracked_value::destroyed == 0);
  REQUIRE(source.try_seal());

  auto first_segment = source.try_segment(0);
  auto second_segment = source.try_segment(1);
  REQUIRE(first_segment && second_segment);
  REQUIRE(first_segment->constructed_size == 128);
  REQUIRE(first_segment->planned_size == 128);
  REQUIRE(first_segment->capacity == 128);
  REQUIRE(second_segment->constructed_size == 22);
  REQUIRE(second_segment->planned_size == 22);
  REQUIRE(second_segment->capacity == 64);
  REQUIRE(first_segment->data == saved[0]);
  REQUIRE(second_segment->data == saved[2] + 1);
  REQUIRE(source.try_segment(2).error().code ==
          x::cdra_builder_errc::invalid_index);

  for (m::size_t index = 0; index < 150; index += 17) {
    auto element = source.try_at(index);
    REQUIRE(element && (*element)->value == static_cast<int>(index));
  }
  REQUIRE(source.try_at(150).error().code ==
          x::cdra_builder_errc::invalid_index);

  auto cursor = source.try_cursor();
  REQUIRE(cursor);
  m::size_t visited = 0;
  uint64_t checksum = 0;
  while (*cursor) {
    auto* element = cursor->get();
    REQUIRE(element && element->value == static_cast<int>(visited));
    checksum += static_cast<uint64_t>(element->value);
    ++visited;
    REQUIRE(cursor->next());
  }
  REQUIRE(visited == 150);
  REQUIRE(checksum == (149u * 150u) / 2u);
  REQUIRE(source.snapshot().cursor_segment_transitions == 1);

  auto chunk_cursor = source.try_cursor();
  REQUIRE(chunk_cursor);
  auto first_chunk = chunk_cursor->chunk();
  REQUIRE(first_chunk && first_chunk->logical_offset == 0 &&
          first_chunk->size == 128 && first_chunk->data == saved[0]);
  REQUIRE(chunk_cursor->advance(first_chunk->size));
  auto final_chunk = chunk_cursor->chunk();
  REQUIRE(final_chunk && final_chunk->logical_offset == 128 &&
          final_chunk->size == 22 && final_chunk->data == saved[2] + 1);
  REQUIRE(chunk_cursor->advance(final_chunk->size));
  REQUIRE(!static_cast<bool>(*chunk_cursor));
  REQUIRE(source.snapshot().cursor_segment_transitions == 2);

  auto original = directory[0];
  directory[0] = directory[1];
  auto rejected = source.try_release();
  REQUIRE(!rejected);
  REQUIRE(rejected.error().code == x::cdra_builder_errc::allocator_failure);
  REQUIRE(rejected.error().allocator_error == x::cdra_errc::invalid_release);
  REQUIRE(source.size() == 150);
  REQUIRE(tracked_value::destroyed == 0);
  directory[0] = original;

  builder moved{static_cast<builder&&>(source)};
  REQUIRE(!source.active());
  REQUIRE(moved.active() && moved.sealed() && moved.size() == 150);
  REQUIRE(cursor->next().error().code == x::cdra_builder_errc::invalid_state);
  for (m::size_t index = 0; index < 4; ++index)
    REQUIRE(saved[index] &&
            saved[index]->value == static_cast<int>(index == 0   ? 0
                                                    : index == 1 ? 63
                                                    : index == 2 ? 127
                                                                 : 149));

  REQUIRE(moved.try_release());
  REQUIRE(tracked_value::destroyed == 150);
  REQUIRE(moved.snapshot().constructed_elements == 150);
  REQUIRE(moved.snapshot().destroyed_elements == 150);
  for (m::size_t index = 0; index < 150; ++index)
    REQUIRE(tracked_value::destruction_order[index] ==
            static_cast<int>(149 - index));
  REQUIRE(directory[0] == x::cdra_region_id{});
  REQUIRE(directory[1] == x::cdra_region_id{});
  REQUIRE(fixture.allocator.snapshot().free_bytes == allocator::arena_size);
  REQUIRE(fixture.allocator.debug_validate_state());

  tracked_value::reset();
  {
    x::cdra_region_id partial_directory[4]{};
    builder partial{};
    REQUIRE(partial.initialize(fixture.allocator, 130, partial_directory, 4));
    auto chunk = partial.try_construction_chunk();
    REQUIRE(chunk && chunk->capacity == 128);
    for (int index = 0; index < 77; ++index)
      ::new (static_cast<void*>(chunk->data + index)) tracked_value(index);
    REQUIRE(partial.commit_constructed(77));
    auto remainder = partial.try_construction_chunk();
    REQUIRE(remainder && remainder->logical_offset == 77 &&
            remainder->capacity == 51 && remainder->data == chunk->data + 77);
  }
  REQUIRE(tracked_value::constructed == 77);
  REQUIRE(tracked_value::destroyed == 77);
  for (m::size_t index = 0; index < 77; ++index)
    REQUIRE(tracked_value::destruction_order[index] ==
            static_cast<int>(76 - index));
  REQUIRE(fixture.allocator.snapshot().free_bytes == allocator::arena_size);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

template <bool WithFrontier>
static bool test_corrupt_release_preserves_destruction_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 7>;
  using builder = x::cdra_planned_builder<tracked_value, allocator>;
  static_assert(allocator::leaf_count == 16);
  static_assert(builder::elements_per_leaf == 32);

  builder_plan_fixture<allocator, WithFrontier> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region blockers[8]{};
  for (m::size_t index = 0; index < 8; ++index) {
    auto blocker = fixture.allocator.try_claim_exact({0, index * 2});
    REQUIRE(blocker);
    blockers[index] = *blocker;
    blocker->data[0] = static_cast<m::byte>(0x40u + index);
  }

  constexpr m::size_t element_count = 5 * builder::elements_per_leaf - 7;
  tracked_value::reset();
  x::cdra_region_id directory[8]{};
  builder value{};
  REQUIRE(value.initialize(fixture.allocator, element_count, directory, 8));
  REQUIRE(value.segment_count() == 5);
  tracked_value* saved[5]{};
  m::size_t constructed = 0;
  m::size_t segment = 0;
  while (constructed != element_count) {
    auto chunk = value.try_construction_chunk();
    REQUIRE(chunk && chunk->logical_offset == constructed &&
            chunk->capacity != 0);
    auto count = chunk->capacity;
    if (count > element_count - constructed)
      count = element_count - constructed;
    saved[segment++] = chunk->data;
    for (m::size_t index = 0; index < count; ++index)
      ::new (static_cast<void*>(chunk->data + index))
          tracked_value(static_cast<int>(constructed + index));
    REQUIRE(value.commit_constructed(count));
    constructed += count;
  }
  REQUIRE(segment == 5);
  REQUIRE(value.try_seal());
  REQUIRE(value.snapshot().constructed_elements == element_count);
  REQUIRE(value.snapshot().destroyed_elements == 0);

  unsigned char canonical_metadata[allocator::metadata_size]{};
  unsigned char
      canonical_frontier[WithFrontier ? allocator::frontier_size : 1]{};
  x::cdra_region_id canonical_directory[8]{};
  ::memcpy(canonical_metadata, fixture.metadata, sizeof(canonical_metadata));
  ::memcpy(canonical_frontier, fixture.frontier, sizeof(canonical_frontier));
  ::memcpy(canonical_directory, directory, sizeof(canonical_directory));

  constexpr m::size_t corrupt_indices[] = {0, 2, 4};
  for (auto index : corrupt_indices) {
    directory[index] = {allocator::height + 1, index};
    auto validation_count = value.snapshot().full_token_validations;
    auto rejected = value.try_release();
    REQUIRE(!rejected);
    REQUIRE(rejected.error().code == x::cdra_builder_errc::allocator_failure);
    REQUIRE(rejected.error().allocator_error == x::cdra_errc::invalid_release);
    REQUIRE(value.active() && value.sealed() && value.size() == element_count);
    REQUIRE(value.snapshot().full_token_validations == validation_count + 1);
    REQUIRE(value.snapshot().constructed_elements == element_count);
    REQUIRE(value.snapshot().destroyed_elements == 0);
    REQUIRE(tracked_value::destroyed == 0);
    REQUIRE(::memcmp(canonical_metadata, fixture.metadata,
                     sizeof(canonical_metadata)) == 0);
    REQUIRE(::memcmp(canonical_frontier, fixture.frontier,
                     sizeof(canonical_frontier)) == 0);
    for (m::size_t probe = 0; probe < 5; ++probe)
      REQUIRE(saved[probe] &&
              saved[probe]->value ==
                  static_cast<int>(probe * builder::elements_per_leaf));
    directory[index] = canonical_directory[index];
    REQUIRE(::memcmp(canonical_directory, directory,
                     sizeof(canonical_directory)) == 0);
  }

  REQUIRE(value.try_release());
  REQUIRE(value.snapshot().destroyed_elements == element_count);
  REQUIRE(tracked_value::destroyed == element_count);
  for (m::size_t index = 0; index < element_count; ++index)
    REQUIRE(tracked_value::destruction_order[index] ==
            static_cast<int>(element_count - index - 1));
  for (const auto& id : directory) REQUIRE(id == x::cdra_region_id{});

  for (m::size_t index = 8; index != 0; --index) {
    REQUIRE(blockers[index - 1].data[0] ==
            static_cast<m::byte>(0x40u + index - 1));
    REQUIRE(fixture.allocator.release(blockers[index - 1]));
  }
  auto final = fixture.allocator.snapshot();
  REQUIRE(final.free_bytes == allocator::arena_size);
  REQUIRE(final.largest_free_order == allocator::height);
  REQUIRE(final.frontier_consistent);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

static bool test_corrupt_release_preserves_destruction() noexcept {
  return test_corrupt_release_preserves_destruction_variant<false>() &&
         test_corrupt_release_preserves_destruction_variant<true>();
}

template <bool WithFrontier>
static bool test_empty_release_validation_boundaries_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<12, 8>;
  using builder = x::cdra_planned_builder<int, allocator>;
  constexpr m::size_t per_leaf = builder::elements_per_leaf;
  constexpr m::size_t cases[] = {1, per_leaf, per_leaf + 1, 3 * per_leaf - 1,
                                 7 * per_leaf - 1};

  for (auto element_count : cases) {
    builder_plan_fixture<allocator, WithFrontier> builder_fixture{};
    builder_plan_fixture<allocator, WithFrontier> abandon_fixture{};
    builder_plan_fixture<allocator, WithFrontier> raw_fixture{};
    builder_plan_fixture<allocator, WithFrontier> duplicate_fixture{};
    REQUIRE(builder_fixture.ready && abandon_fixture.ready &&
            raw_fixture.ready && duplicate_fixture.ready);

    x::cdra_region_id builder_directory[8]{};
    x::cdra_region_id abandon_directory[8]{};
    x::cdra_region_id raw_directory[8]{};
    x::cdra_region_id duplicate_directory[8]{};
    builder value{};
    REQUIRE(value.initialize(builder_fixture.allocator, element_count,
                             builder_directory, 8));
    REQUIRE(value.active() && !value.sealed() && value.size() == 0 &&
            value.planned_size() == element_count);
    auto initial = value.try_construction_chunk();
    REQUIRE(initial && initial->logical_offset == 0 && initial->capacity != 0);
    auto* initial_pointer = initial->data;

    builder abandoned{};
    REQUIRE(abandoned.initialize(abandon_fixture.allocator, element_count,
                                 abandon_directory, 8));
    auto abandon_initial = abandoned.try_construction_chunk();
    REQUIRE(abandon_initial && abandon_initial->logical_offset == 0 &&
            abandon_initial->capacity == initial->capacity);
    auto* abandon_initial_pointer = abandon_initial->data;

    auto layout = builder::layout_for(element_count);
    REQUIRE(layout && layout->leaf_count != 0);
    auto raw = raw_fixture.allocator.try_acquire_composite(layout->leaf_count,
                                                           raw_directory, 8);
    auto duplicate = duplicate_fixture.allocator.try_acquire_composite(
        layout->leaf_count, duplicate_directory, 8);
    REQUIRE(raw && duplicate);
    REQUIRE(value.segment_count() == abandoned.segment_count() &&
            value.segment_count() == raw->segment_count &&
            raw->segment_count == duplicate->segment_count);
    REQUIRE(value.capacity() == layout->allocated_element_capacity);
    REQUIRE(abandoned.capacity() == value.capacity());
    for (m::size_t index = 0; index < value.segment_count(); ++index) {
      REQUIRE(builder_directory[index] == abandon_directory[index]);
      REQUIRE(builder_directory[index] == raw_directory[index]);
      REQUIRE(raw_directory[index] == duplicate_directory[index]);
    }

    auto builder_before = builder_fixture.allocator.snapshot();
    auto abandon_before = abandon_fixture.allocator.snapshot();
    auto raw_before = raw_fixture.allocator.snapshot();
    auto duplicate_before = duplicate_fixture.allocator.snapshot();
    REQUIRE(value.try_release());
    REQUIRE(abandoned.try_abandon_unconstructed());
    REQUIRE(raw_fixture.allocator.release_composite(*raw));
    auto first = duplicate_fixture.allocator.composite_segment(*duplicate, 0);
    REQUIRE(first);
    REQUIRE(duplicate_fixture.allocator.release_composite(*duplicate));
    auto builder_after = builder_fixture.allocator.snapshot();
    auto abandon_after = abandon_fixture.allocator.snapshot();
    auto raw_after = raw_fixture.allocator.snapshot();
    auto duplicate_after = duplicate_fixture.allocator.snapshot();

    auto builder_validation_nodes = builder_after.ownership_validation_nodes -
                                    builder_before.ownership_validation_nodes;
    auto abandon_validation_nodes = abandon_after.ownership_validation_nodes -
                                    abandon_before.ownership_validation_nodes;
    auto raw_validation_nodes = raw_after.ownership_validation_nodes -
                                raw_before.ownership_validation_nodes;
    auto duplicate_validation_nodes =
        duplicate_after.ownership_validation_nodes -
        duplicate_before.ownership_validation_nodes;
    REQUIRE(builder_validation_nodes == duplicate_validation_nodes);
    REQUIRE(duplicate_validation_nodes == 2 * raw_validation_nodes);
    REQUIRE(abandon_validation_nodes == raw_validation_nodes);
    REQUIRE(value.snapshot().full_token_validations == 1);
    REQUIRE(value.snapshot().constructed_elements == 0);
    REQUIRE(value.snapshot().destroyed_elements == 0);
    REQUIRE(value.snapshot().releases == 1);
    REQUIRE(!value.active() && !value.sealed() && value.size() == 0);
    REQUIRE(abandoned.snapshot().full_token_validations == 1);
    REQUIRE(abandoned.snapshot().constructed_elements == 0);
    REQUIRE(abandoned.snapshot().destroyed_elements == 0);
    REQUIRE(abandoned.snapshot().releases == 1);
    REQUIRE(!abandoned.active() && !abandoned.sealed() &&
            abandoned.size() == 0);
    REQUIRE(initial_pointer != nullptr);
    REQUIRE(abandon_initial_pointer != nullptr);
    for (const auto& id : builder_directory) REQUIRE(id == x::cdra_region_id{});
    for (const auto& id : abandon_directory) REQUIRE(id == x::cdra_region_id{});
    for (const auto& id : raw_directory) REQUIRE(id == x::cdra_region_id{});
    for (const auto& id : duplicate_directory)
      REQUIRE(id == x::cdra_region_id{});
    REQUIRE(builder_fixture.allocator.debug_validate_state());
    REQUIRE(abandon_fixture.allocator.debug_validate_state());
    REQUIRE(raw_fixture.allocator.debug_validate_state());
    REQUIRE(duplicate_fixture.allocator.debug_validate_state());
  }

  // One committed object is sufficient to exclude the empty fast path. Its
  // release has the same ownership-validation work as an explicit validation
  // followed by allocator release.
  builder_plan_fixture<allocator, WithFrontier> live_fixture{};
  builder_plan_fixture<allocator, WithFrontier> reference_fixture{};
  REQUIRE(live_fixture.ready && reference_fixture.ready);
  constexpr m::size_t live_plan = 7 * per_leaf - 1;
  x::cdra_region_id live_directory[8]{};
  x::cdra_region_id reference_directory[8]{};
  builder live{};
  REQUIRE(
      live.initialize(live_fixture.allocator, live_plan, live_directory, 8));
  auto inserted = live.try_emplace_back(73);
  REQUIRE(inserted && **inserted == 73);
  int* saved = *inserted;
  auto layout = builder::layout_for(live_plan);
  REQUIRE(layout);
  auto reference = reference_fixture.allocator.try_acquire_composite(
      layout->leaf_count, reference_directory, 8);
  REQUIRE(reference);
  auto live_before = live_fixture.allocator.snapshot();
  auto reference_before = reference_fixture.allocator.snapshot();
  REQUIRE(live.try_release());
  auto first = reference_fixture.allocator.composite_segment(*reference, 0);
  REQUIRE(first && reference_fixture.allocator.release_composite(*reference));
  auto live_after = live_fixture.allocator.snapshot();
  auto reference_after = reference_fixture.allocator.snapshot();
  REQUIRE(live_after.ownership_validation_nodes -
              live_before.ownership_validation_nodes ==
          reference_after.ownership_validation_nodes -
              reference_before.ownership_validation_nodes);
  REQUIRE(live.snapshot().full_token_validations == 1);
  REQUIRE(live.snapshot().constructed_elements == 1);
  REQUIRE(live.snapshot().destroyed_elements == 1);
  REQUIRE(live.snapshot().releases == 1);
  REQUIRE(saved != nullptr);
  REQUIRE(live_fixture.allocator.debug_validate_state());
  REQUIRE(reference_fixture.allocator.debug_validate_state());
  return true;
}

static bool test_empty_release_validation_boundaries() noexcept {
  return test_empty_release_validation_boundaries_variant<false>() &&
         test_empty_release_validation_boundaries_variant<true>();
}

template <bool WithFrontier, bool ExplicitAbandon>
static bool test_corrupt_empty_release_is_transactional_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 7>;
  using builder = x::cdra_planned_builder<int, allocator>;
  static_assert(allocator::leaf_count == 16);

  builder_plan_fixture<allocator, WithFrontier> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region blockers[8]{};
  for (m::size_t index = 0; index < 8; ++index) {
    auto blocker = fixture.allocator.try_claim_exact({0, index * 2});
    REQUIRE(blocker);
    blockers[index] = *blocker;
    blocker->data[0] = static_cast<m::byte>(0x60u + index);
  }

  constexpr m::size_t element_count = 5 * builder::elements_per_leaf - 7;
  x::cdra_region_id directory[8]{};
  x::cdra_region_id canonical_directory[8]{};
  builder value{};
  REQUIRE(value.initialize(fixture.allocator, element_count, directory, 8));
  REQUIRE(value.segment_count() == 5 && value.size() == 0 && value.active() &&
          !value.sealed());
  auto initial = value.try_construction_chunk();
  REQUIRE(initial && initial->logical_offset == 0 && initial->capacity != 0);
  auto* initial_pointer = initial->data;
  auto initial_capacity = initial->capacity;
  ::memcpy(canonical_directory, directory, sizeof(directory));

  unsigned char canonical_metadata[allocator::metadata_size]{};
  unsigned char
      canonical_frontier[WithFrontier ? allocator::frontier_size : 1]{};
  ::memcpy(canonical_metadata, fixture.metadata, sizeof(canonical_metadata));
  ::memcpy(canonical_frontier, fixture.frontier, sizeof(canonical_frontier));
  constexpr m::size_t corrupt_indices[] = {0, 2, 4};
  for (auto index : corrupt_indices) {
    directory[index] = {allocator::height + 1, index};
    x::cdra_region_id corrupt_directory[8]{};
    ::memcpy(corrupt_directory, directory, sizeof(directory));
    auto before = fixture.allocator.snapshot();
    auto validations = value.snapshot().full_token_validations;
    auto releases = value.snapshot().releases;
    auto rejected = [&]() noexcept {
      if constexpr (ExplicitAbandon)
        return value.try_abandon_unconstructed();
      else
        return value.try_release();
    }();
    REQUIRE(!rejected);
    REQUIRE(rejected.error().code == x::cdra_builder_errc::allocator_failure);
    REQUIRE(rejected.error().allocator_error == x::cdra_errc::invalid_release);
    auto after = fixture.allocator.snapshot();
    REQUIRE(value.active() && !value.sealed() && value.size() == 0 &&
            value.planned_size() == element_count);
    REQUIRE(value.snapshot().full_token_validations == validations + 1);
    REQUIRE(value.snapshot().releases == releases);
    REQUIRE(value.snapshot().constructed_elements == 0 &&
            value.snapshot().destroyed_elements == 0);
    REQUIRE(after.free_bytes == before.free_bytes &&
            after.unavailable_bytes == before.unavailable_bytes &&
            after.split_operations == before.split_operations &&
            after.coalesce_operations == before.coalesce_operations &&
            after.release_parent_nodes == before.release_parent_nodes);
    REQUIRE(::memcmp(canonical_metadata, fixture.metadata,
                     sizeof(canonical_metadata)) == 0);
    REQUIRE(::memcmp(canonical_frontier, fixture.frontier,
                     sizeof(canonical_frontier)) == 0);
    REQUIRE(::memcmp(corrupt_directory, directory, sizeof(directory)) == 0);
    auto retry_chunk = value.try_construction_chunk();
    REQUIRE(retry_chunk && retry_chunk->data == initial_pointer &&
            retry_chunk->capacity == initial_capacity &&
            retry_chunk->logical_offset == 0);
    directory[index] = canonical_directory[index];
    REQUIRE(::memcmp(canonical_directory, directory, sizeof(directory)) == 0);
  }

  if constexpr (ExplicitAbandon)
    REQUIRE(value.try_abandon_unconstructed());
  else
    REQUIRE(value.try_release());
  REQUIRE(value.snapshot().full_token_validations == 4);
  REQUIRE(value.snapshot().releases == 1);
  for (const auto& id : directory) REQUIRE(id == x::cdra_region_id{});
  for (m::size_t index = 8; index != 0; --index) {
    REQUIRE(blockers[index - 1].data[0] ==
            static_cast<m::byte>(0x60u + index - 1));
    REQUIRE(fixture.allocator.release(blockers[index - 1]));
  }
  auto final = fixture.allocator.snapshot();
  REQUIRE(final.free_bytes == allocator::arena_size);
  REQUIRE(final.largest_free_order == allocator::height);
  REQUIRE(final.frontier_consistent);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

static bool test_corrupt_empty_release_is_transactional() noexcept {
  return test_corrupt_empty_release_is_transactional_variant<false, false>() &&
         test_corrupt_empty_release_is_transactional_variant<true, false>() &&
         test_corrupt_empty_release_is_transactional_variant<false, true>() &&
         test_corrupt_empty_release_is_transactional_variant<true, true>();
}

static bool test_empty_release_after_move() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 7>;
  using builder = x::cdra_planned_builder<int, allocator>;
  builder_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region_id directory[4]{};
  builder source{};
  REQUIRE(source.initialize(fixture.allocator,
                            3 * builder::elements_per_leaf - 1, directory, 4));
  auto source_chunk = source.try_construction_chunk();
  REQUIRE(source_chunk);
  builder destination{static_cast<builder&&>(source)};
  REQUIRE(!source.active() && source.snapshot().plan_attempts == 0);
  REQUIRE(destination.active() && destination.size() == 0);
  auto destination_chunk = destination.try_construction_chunk();
  REQUIRE(destination_chunk && destination_chunk->data == source_chunk->data &&
          destination_chunk->capacity == source_chunk->capacity);
  REQUIRE(source.try_abandon_unconstructed().error().code ==
          x::cdra_builder_errc::invalid_state);
  REQUIRE(destination.try_abandon_unconstructed());
  REQUIRE(destination.snapshot().full_token_validations == 1);
  REQUIRE(destination.snapshot().releases == 1);
  REQUIRE(fixture.allocator.snapshot().free_bytes == allocator::arena_size);

  x::cdra_region_id assigned_directory[4]{};
  x::cdra_region_id replacement_directory[4]{};
  builder assigned{};
  builder replacement{};
  REQUIRE(assigned.initialize(fixture.allocator,
                              2 * builder::elements_per_leaf + 1,
                              assigned_directory, 4));
  REQUIRE(replacement.initialize(fixture.allocator,
                                 3 * builder::elements_per_leaf - 1,
                                 replacement_directory, 4));
  auto replacement_chunk = replacement.try_construction_chunk();
  REQUIRE(replacement_chunk);
  assigned = static_cast<builder&&>(replacement);
  REQUIRE(!replacement.active());
  for (const auto& id : assigned_directory) REQUIRE(id == x::cdra_region_id{});
  auto assigned_chunk = assigned.try_construction_chunk();
  REQUIRE(assigned_chunk && assigned_chunk->data == replacement_chunk->data &&
          assigned_chunk->capacity == replacement_chunk->capacity);
  REQUIRE(assigned.try_abandon_unconstructed());
  REQUIRE(assigned.snapshot().full_token_validations == 1);
  REQUIRE(assigned.snapshot().releases == 1);
  for (const auto& id : replacement_directory)
    REQUIRE(id == x::cdra_region_id{});
  REQUIRE(fixture.allocator.snapshot().free_bytes == allocator::arena_size);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

static bool test_move_assignment_partial_destruction() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<12, 8>;
  using builder = x::cdra_planned_builder<tracked_value, allocator>;

  builder_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  tracked_value::reset();
  x::cdra_region_id directory[4]{};
  builder source{};
  REQUIRE(source.initialize(fixture.allocator, 190, directory, 4));
  constexpr m::size_t constructed = 143;
  for (m::size_t index = 0; index < constructed; ++index)
    REQUIRE(source.try_emplace_back(static_cast<int>(index)));
  REQUIRE(source.snapshot().constructed_elements == constructed);

  builder destination{};
  destination = static_cast<builder&&>(source);
  REQUIRE(!source.active());
  REQUIRE(source.snapshot().plan_attempts == 0);
  REQUIRE(source.snapshot().constructed_elements == 0);
  REQUIRE(source.snapshot().destroyed_elements == 0);
  REQUIRE(destination.active() && destination.size() == constructed);
  REQUIRE(destination.snapshot().constructed_elements == constructed);
  REQUIRE(destination.snapshot().destroyed_elements == 0);
  REQUIRE(destination.try_release());
  REQUIRE(destination.snapshot().destroyed_elements == constructed);
  REQUIRE(tracked_value::destroyed == constructed);
  for (m::size_t index = 0; index < constructed; ++index)
    REQUIRE(tracked_value::destruction_order[index] ==
            static_cast<int>(constructed - index - 1));
  REQUIRE(fixture.allocator.snapshot().free_bytes == allocator::arena_size);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

static bool test_exhaustive_small_topologies() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<10, 7>;
  using builder = x::cdra_planned_builder<int, allocator>;
  static_assert(allocator::leaf_count == 8);
  static_assert(builder::elements_per_leaf == 32);

  for (unsigned mask = 0; mask < 256; ++mask) {
    builder_fixture<allocator> fixture{};
    REQUIRE(fixture.ready);
    x::cdra_region blockers[8]{};
    m::size_t blocker_count = 0;
    m::size_t free_count = 8;
    for (m::size_t leaf = 0; leaf < 8; ++leaf) {
      if ((mask & (1u << leaf)) == 0) continue;
      auto claimed = fixture.allocator.try_claim_exact({0, leaf});
      REQUIRE(claimed);
      blockers[blocker_count++] = *claimed;
      claimed->data[0] = static_cast<m::byte>(leaf + 1);
      --free_count;
    }
    unsigned char canonical[allocator::metadata_size]{};
    ::memcpy(canonical, fixture.metadata, sizeof(canonical));

    for (m::size_t element_count = 1;
         element_count <= free_count * builder::elements_per_leaf;
         ++element_count) {
      auto layout = builder::layout_for(element_count);
      REQUIRE(layout);
      auto leaves = layout->leaf_count;
      auto exact = builder::try_segment_count(fixture.allocator, element_count);
      REQUIRE(exact && *exact >= 1 && *exact <= leaves);

      x::cdra_region_id rejected_directory[8]{};
      for (auto& id : rejected_directory)
        id = {allocator::height + 1, static_cast<m::size_t>(-1)};
      if (*exact > 1) {
        builder rejected{};
        auto failure = rejected.initialize(fixture.allocator, element_count,
                                           rejected_directory, *exact - 1);
        REQUIRE(!failure);
        REQUIRE(failure.error().allocator_error ==
                x::cdra_errc::insufficient_directory);
        REQUIRE(::memcmp(canonical, fixture.metadata, sizeof(canonical)) == 0);
        for (m::size_t index = 0; index < 8; ++index)
          REQUIRE(rejected_directory[index].order == allocator::height + 1 &&
                  rejected_directory[index].index ==
                      static_cast<m::size_t>(-1));
      }

      x::cdra_region_id abandoned_directory[8]{};
      builder abandoned{};
      REQUIRE(abandoned.initialize(fixture.allocator, element_count,
                                   abandoned_directory, *exact));
      REQUIRE(abandoned.segment_count() == *exact);
      REQUIRE(abandoned.capacity() == leaves * builder::elements_per_leaf);
      auto abandoned_chunk = abandoned.try_construction_chunk();
      REQUIRE(abandoned_chunk && abandoned_chunk->logical_offset == 0 &&
              abandoned_chunk->capacity != 0 &&
              abandoned_chunk->data != nullptr);
      REQUIRE(abandoned.try_abandon_unconstructed());
      REQUIRE(abandoned.snapshot().full_token_validations == 1);
      REQUIRE(abandoned.snapshot().constructed_elements == 0);
      REQUIRE(abandoned.snapshot().destroyed_elements == 0);
      REQUIRE(abandoned.snapshot().releases == 1);
      for (const auto& id : abandoned_directory)
        REQUIRE(id == x::cdra_region_id{});
      REQUIRE(::memcmp(canonical, fixture.metadata, sizeof(canonical)) == 0);
      REQUIRE(fixture.allocator.debug_validate_state());

      x::cdra_region_id directory[8]{};
      builder value{};
      REQUIRE(value.initialize(fixture.allocator, element_count, directory,
                               *exact));
      REQUIRE(value.segment_count() == *exact);
      REQUIRE(value.capacity() == leaves * builder::elements_per_leaf);
      int* first = nullptr;
      for (m::size_t index = 0; index < element_count; ++index) {
        auto inserted = value.try_emplace_back(static_cast<int>(index));
        REQUIRE(inserted);
        if (index == 0) first = *inserted;
      }
      REQUIRE(value.try_seal());
      REQUIRE(first && *first == 0);

      auto cursor = value.try_cursor();
      REQUIRE(cursor);
      m::size_t logical = 0;
      while (*cursor) {
        REQUIRE(cursor->get() && *cursor->get() == static_cast<int>(logical));
        ++logical;
        REQUIRE(cursor->next());
      }
      REQUIRE(logical == element_count);
      auto last = value.try_at(element_count - 1);
      REQUIRE(last && **last == static_cast<int>(element_count - 1));
      REQUIRE(*first == 0);
      REQUIRE(value.snapshot().constructed_elements == element_count);
      REQUIRE(value.snapshot().destroyed_elements == 0);
      REQUIRE(value.try_release());
      REQUIRE(value.snapshot().destroyed_elements == element_count);
      REQUIRE(::memcmp(canonical, fixture.metadata, sizeof(canonical)) == 0);
      REQUIRE(fixture.allocator.debug_validate_state());
    }

    for (m::size_t index = blocker_count; index > 0; --index) {
      auto leaf = blockers[index - 1].id.index;
      REQUIRE(blockers[index - 1].data[0] == static_cast<m::byte>(leaf + 1));
      REQUIRE(fixture.allocator.release(blockers[index - 1]));
    }
    auto final = fixture.allocator.snapshot();
    REQUIRE(final.free_bytes == allocator::arena_size);
    REQUIRE(final.has_free_region &&
            final.largest_free_order == allocator::height);
    REQUIRE(fixture.allocator.debug_validate_state());
  }
  return true;
}

static bool test_adversarial_multi_envelope_fallback() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 7>;
  using builder = x::cdra_planned_builder<int, allocator>;
  static_assert(allocator::leaf_count == 16);
  static_assert(builder::elements_per_leaf == 32);

  builder_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region blockers[8]{};
  for (m::size_t index = 0; index < 8; ++index) {
    auto blocker = fixture.allocator.try_claim_exact({0, index * 2});
    REQUIRE(blocker);
    blockers[index] = *blocker;
    blocker->data[0] = static_cast<m::byte>(0x80u + index);
  }
  REQUIRE(fixture.allocator.snapshot().largest_free_order == 0);

  constexpr m::size_t requested_leaves = 5;
  constexpr m::size_t element_count =
      requested_leaves * builder::elements_per_leaf;
  auto exact = builder::try_segment_count(fixture.allocator, element_count);
  REQUIRE(exact && *exact == requested_leaves);
  unsigned char canonical[allocator::metadata_size]{};
  ::memcpy(canonical, fixture.metadata, sizeof(canonical));

  x::cdra_region_id too_small[4]{};
  for (auto& id : too_small) id = {allocator::height + 1, 99};
  builder rejected{};
  auto rejection =
      rejected.initialize(fixture.allocator, element_count, too_small, 4);
  REQUIRE(!rejection);
  REQUIRE(rejection.error().allocator_error ==
          x::cdra_errc::insufficient_directory);
  REQUIRE(::memcmp(canonical, fixture.metadata, sizeof(canonical)) == 0);
  for (const auto& id : too_small)
    REQUIRE(id.order == allocator::height + 1 && id.index == 99);

  x::cdra_region_id abandoned_directory[8]{};
  builder abandoned{};
  REQUIRE(abandoned.initialize(fixture.allocator, element_count,
                               abandoned_directory, 8));
  REQUIRE(abandoned.segment_count() == 5 && abandoned.size() == 0);
  int* abandoned_segments[5]{};
  for (m::size_t index = 0; index < abandoned.segment_count(); ++index) {
    auto segment = abandoned.try_segment(index);
    REQUIRE(segment && segment->constructed_size == 0 &&
            segment->planned_size == builder::elements_per_leaf);
    abandoned_segments[index] = segment->data;
  }
  REQUIRE(abandoned.try_abandon_unconstructed());
  REQUIRE(abandoned.snapshot().full_token_validations == 6);
  REQUIRE(abandoned.snapshot().releases == 1);
  for (m::size_t index = 0; index < 5; ++index)
    REQUIRE(abandoned_segments[index] != nullptr);
  for (const auto& id : abandoned_directory) REQUIRE(id == x::cdra_region_id{});
  REQUIRE(::memcmp(canonical, fixture.metadata, sizeof(canonical)) == 0);
  REQUIRE(fixture.allocator.debug_validate_state());

  x::cdra_region_id directory[8]{};
  builder value{};
  auto fallback_plans = fixture.allocator.snapshot().composite_plan_attempts;
  REQUIRE(value.initialize(fixture.allocator, element_count, directory, 8));
  REQUIRE(fixture.allocator.snapshot().composite_plan_attempts -
              fallback_plans ==
          2);
  REQUIRE(value.segment_count() == 5);
  int* saved[5]{};
  m::size_t constructed = 0;
  m::size_t construction_segments = 0;
  while (constructed < element_count) {
    auto chunk = value.try_construction_chunk();
    REQUIRE(chunk && chunk->capacity == builder::elements_per_leaf &&
            chunk->logical_offset == constructed);
    saved[construction_segments++] = chunk->data;
    for (m::size_t index = 0; index < chunk->capacity; ++index)
      ::new (static_cast<void*>(chunk->data + index)) int(
          static_cast<int>((constructed + index) * 3));
    REQUIRE(value.commit_constructed(chunk->capacity));
    constructed += chunk->capacity;
  }
  REQUIRE(construction_segments == 5);
  REQUIRE(value.try_seal());
  auto cursor = value.try_cursor();
  REQUIRE(cursor);
  m::size_t visited = 0;
  uint64_t checksum = 0;
  while (*cursor) {
    REQUIRE(cursor->get() == saved[visited / builder::elements_per_leaf] +
                                 (visited % builder::elements_per_leaf));
    checksum += static_cast<uint64_t>(*cursor->get());
    ++visited;
    REQUIRE(cursor->next());
  }
  REQUIRE(visited == element_count);
  REQUIRE(checksum == 3u * ((element_count - 1u) * element_count) / 2u);
  REQUIRE(value.snapshot().cursor_segment_transitions == 4);
  for (m::size_t index = 0; index < 5; ++index)
    REQUIRE(saved[index] &&
            *saved[index] ==
                static_cast<int>(index * builder::elements_per_leaf * 3));
  REQUIRE(value.snapshot().constructed_elements == element_count);
  REQUIRE(value.snapshot().destroyed_elements == 0);
  REQUIRE(value.try_release());
  REQUIRE(value.snapshot().destroyed_elements == element_count);
  REQUIRE(::memcmp(canonical, fixture.metadata, sizeof(canonical)) == 0);

  for (m::size_t index = 8; index > 0; --index) {
    REQUIRE(blockers[index - 1].data[0] ==
            static_cast<m::byte>(0x80u + index - 1));
    REQUIRE(fixture.allocator.release(blockers[index - 1]));
  }
  auto final = fixture.allocator.snapshot();
  REQUIRE(final.free_bytes == allocator::arena_size);
  REQUIRE(final.largest_free_order == allocator::height);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

static uint64_t random_state = 0x12a4c6e8f13579bdu;

static uint64_t next_random() noexcept {
  random_state ^= random_state << 7;
  random_state ^= random_state >> 9;
  random_state ^= random_state << 8;
  return random_state;
}

static bool test_randomized_interleaving() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<12, 6>;
  using builder = x::cdra_planned_builder<int, allocator>;
  static_assert(allocator::leaf_count == 64);
  static_assert(builder::elements_per_leaf == 16);

  builder_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region blockers[64]{};
  bool occupied[64]{};
  m::size_t occupied_count = 0;
  random_state = 0x12a4c6e8f13579bdu;

  for (m::size_t round = 0; round < 4000; ++round) {
    auto leaf = static_cast<m::size_t>(next_random() % 64);
    if (occupied[leaf]) {
      REQUIRE(fixture.allocator.release(blockers[leaf]));
      occupied[leaf] = false;
      --occupied_count;
    } else if (occupied_count < 56) {
      auto claimed = fixture.allocator.try_claim_exact({0, leaf});
      REQUIRE(claimed);
      blockers[leaf] = *claimed;
      blockers[leaf].data[0] = static_cast<m::byte>(leaf ^ 0x5au);
      occupied[leaf] = true;
      ++occupied_count;
    }

    auto free_count = 64 - occupied_count;
    REQUIRE(free_count != 0);
    auto requested_leaves =
        static_cast<m::size_t>(next_random() % free_count) + 1;
    auto tail =
        static_cast<m::size_t>(next_random() % builder::elements_per_leaf) + 1;
    auto element_count =
        (requested_leaves - 1) * builder::elements_per_leaf + tail;
    auto exact = builder::try_segment_count(fixture.allocator, element_count);
    REQUIRE(exact && *exact <= requested_leaves);

    x::cdra_region_id abandoned_directory[64]{};
    builder abandoned{};
    REQUIRE(abandoned.initialize(fixture.allocator, element_count,
                                 abandoned_directory, *exact));
    REQUIRE(abandoned.segment_count() == *exact && abandoned.size() == 0);
    auto abandoned_chunk = abandoned.try_construction_chunk();
    REQUIRE(abandoned_chunk && abandoned_chunk->logical_offset == 0 &&
            abandoned_chunk->capacity != 0 && abandoned_chunk->data != nullptr);
    REQUIRE(abandoned.try_abandon_unconstructed());
    REQUIRE(abandoned.snapshot().full_token_validations == 1);
    REQUIRE(abandoned.snapshot().releases == 1);
    for (const auto& id : abandoned_directory)
      REQUIRE(id == x::cdra_region_id{});
    REQUIRE(fixture.allocator.debug_validate_state());

    x::cdra_region_id directory[64]{};
    builder value{};
    REQUIRE(
        value.initialize(fixture.allocator, element_count, directory, *exact));
    int* saved = nullptr;
    for (m::size_t index = 0; index < element_count; ++index) {
      auto inserted = value.try_emplace_back(
          static_cast<int>((round * 131 + index) & 0x7fffffff));
      REQUIRE(inserted);
      if (index == 0) saved = *inserted;
    }
    REQUIRE(value.try_seal());
    for (m::size_t probe = 0; probe < 8; ++probe) {
      auto index = static_cast<m::size_t>(next_random() % element_count);
      auto element = value.try_at(index);
      REQUIRE(element && **element == static_cast<int>((round * 131 + index) &
                                                       0x7fffffff));
    }
    auto cursor = value.try_cursor();
    REQUIRE(cursor);
    m::size_t logical = 0;
    while (*cursor) {
      REQUIRE(*cursor->get() ==
              static_cast<int>((round * 131 + logical) & 0x7fffffff));
      ++logical;
      REQUIRE(cursor->next());
    }
    REQUIRE(logical == element_count);
    REQUIRE(saved && *saved == static_cast<int>((round * 131) & 0x7fffffff));
    REQUIRE(value.snapshot().constructed_elements == element_count);
    REQUIRE(value.snapshot().destroyed_elements == 0);
    REQUIRE(value.try_release());
    REQUIRE(value.snapshot().destroyed_elements == element_count);

    for (m::size_t check = 0; check < 64; ++check)
      if (occupied[check])
        REQUIRE(blockers[check].data[0] == static_cast<m::byte>(check ^ 0x5au));
    REQUIRE(fixture.allocator.debug_validate_state());
  }

  for (m::size_t leaf = 0; leaf < 64; ++leaf)
    if (occupied[leaf]) REQUIRE(fixture.allocator.release(blockers[leaf]));
  auto final = fixture.allocator.snapshot();
  REQUIRE(final.free_bytes == allocator::arena_size);
  REQUIRE(final.largest_free_order == allocator::height);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

int main() {
  if (!test_single_composite_preflight()) return 1;
  if (!test_layout_and_state_boundaries()) return 1;
  if (!test_explicit_abandon_rejects_live()) return 1;
  if (!test_lifecycle_cursor_and_move()) return 1;
  if (!test_nontrivial_publication_observability()) return 1;
  if (!test_segment_local_publication_boundaries()) return 1;
  if (!test_corrupt_release_preserves_destruction()) return 1;
  if (!test_empty_release_validation_boundaries()) return 1;
  if (!test_corrupt_empty_release_is_transactional()) return 1;
  if (!test_empty_release_after_move()) return 1;
  if (!test_move_assignment_partial_destruction()) return 1;
  if (!test_exhaustive_small_topologies()) return 1;
  if (!test_adversarial_multi_envelope_fallback()) return 1;
  if (!test_randomized_interleaving()) return 1;
  puts("PASS: CDRA planned builder exact lifecycle, cursor, and fallback");
  return 0;
}
