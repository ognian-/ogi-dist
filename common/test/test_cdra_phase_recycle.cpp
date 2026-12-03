#ifndef OGI_CDRA_PHASE_RECYCLE
#define OGI_CDRA_PHASE_RECYCLE 0
#endif

#include <ogi/experimental/cdra_planned_builder.hpp>

#include <stdio.h>
#include <string.h>

#include <ogi/test.hpp>

namespace m = ogi;
namespace x = ogi::experimental;

#if OGI_CDRA_PHASE_RECYCLE
namespace {

using allocator_type = x::cooperative_dyadic_region_allocator<15, 12>;

struct alignas(64) tracked_value {
  int value{};
  m::byte padding[252]{};

  static inline m::size_t constructors{};
  static inline m::size_t copies{};
  static inline m::size_t destructors{};
  static inline int destruction_order[1024]{};
  static inline m::size_t destruction_count{};

  explicit tracked_value(int input) noexcept : value{input} { ++constructors; }
  tracked_value(const tracked_value& other) noexcept : value{other.value} {
    ++copies;
  }
  tracked_value(tracked_value&& other) noexcept : value{other.value} {
    ++copies;
  }
  tracked_value& operator=(const tracked_value&) = delete;
  tracked_value& operator=(tracked_value&&) = delete;
  ~tracked_value() noexcept {
    destruction_order[destruction_count++] = value;
    ++destructors;
  }

  static void reset() noexcept {
    constructors = 0;
    copies = 0;
    destructors = 0;
    destruction_count = 0;
  }
};

static_assert(sizeof(tracked_value) == 256);
using builder_type =
    x::cdra_planned_builder<tracked_value, allocator_type>;
constexpr m::size_t elements_per_leaf =
    allocator_type::leaf_size / sizeof(tracked_value);
static_assert(elements_per_leaf == 16);

template <bool WithFrontier>
struct environment {
  alignas(allocator_type::leaf_size)
      m::byte arena[allocator_type::arena_size]{};
  alignas(allocator_type::metadata_alignment)
      m::byte metadata[allocator_type::metadata_size]{};
  alignas(allocator_type::frontier_alignment)
      m::byte frontier[allocator_type::frontier_size]{};
  allocator_type allocator{};

  environment() noexcept {
    auto initialized = [&]() noexcept {
      if constexpr (WithFrontier)
        return allocator.initialize_with_frontier(
            arena, sizeof(arena), metadata, sizeof(metadata), frontier,
            sizeof(frontier));
      return allocator.initialize(arena, sizeof(arena), metadata,
                                  sizeof(metadata));
    }();
    CHECK(initialized.has_value());
  }
};

static void require_root_recovery(allocator_type& allocator) {
  CHECK(allocator.debug_validate_state());
  auto root = allocator.try_claim_exact({allocator_type::height, 0});
  CHECK(root.has_value());
  CHECK(allocator.release(*root).has_value());
  CHECK(allocator.debug_validate_state());
}

static tracked_value* construct(builder_type& builder, m::size_t count,
                                int base = 0) {
  tracked_value* first = nullptr;
  for (m::size_t index = 0; index < count; ++index) {
    auto value = builder.try_emplace_back(base + static_cast<int>(index));
    CHECK(value.has_value());
    if (index == 0) first = *value;
  }
  return first;
}

template <bool WithFrontier>
static void test_complete_reuse() {
  environment<WithFrontier> env{};
  tracked_value::reset();
  x::cdra_region_id directory[8]{};
  builder_type builder{};
  constexpr m::size_t planned = elements_per_leaf * 2 + 1;
  CHECK(builder.initialize(env.allocator, planned, directory, 8).has_value());
  CHECK(builder.segment_count() == 2);

  tracked_value* first_addresses[planned]{};
  for (m::size_t index = 0; index < planned; ++index) {
    auto value = builder.try_emplace_back(static_cast<int>(index));
    CHECK(value.has_value());
    first_addresses[index] = *value;
  }
  CHECK(builder.try_seal().has_value());
  auto stale_cursor = builder.try_cursor();
  CHECK(stale_cursor.has_value());
  auto directory_before_0 = directory[0];
  auto directory_before_1 = directory[1];
  m::byte metadata_before[allocator_type::metadata_size]{};
  m::byte frontier_before[allocator_type::frontier_size]{};
  ::memcpy(metadata_before, env.metadata, sizeof(metadata_before));
  ::memcpy(frontier_before, env.frontier, sizeof(frontier_before));
  auto snapshot_before = env.allocator.snapshot();

  CHECK(builder.try_recycle().has_value());
  auto snapshot_after = env.allocator.snapshot();
  CHECK(builder.active());
  CHECK(!builder.sealed());
  CHECK(builder.size() == 0);
  CHECK(builder.planned_size() == planned);
  CHECK(builder.segment_count() == 2);
  CHECK(directory[0] == directory_before_0);
  CHECK(directory[1] == directory_before_1);
  CHECK(::memcmp(metadata_before, env.metadata, sizeof(metadata_before)) == 0);
  CHECK(::memcmp(frontier_before, env.frontier, sizeof(frontier_before)) == 0);
  CHECK(snapshot_after.composite_plan_attempts ==
        snapshot_before.composite_plan_attempts);
  CHECK(snapshot_after.split_operations == snapshot_before.split_operations);
  CHECK(snapshot_after.coalesce_operations ==
        snapshot_before.coalesce_operations);
  CHECK(snapshot_after.release_parent_nodes ==
        snapshot_before.release_parent_nodes);
  CHECK(snapshot_after.ownership_validation_nodes >
        snapshot_before.ownership_validation_nodes);
  CHECK(!static_cast<bool>(*stale_cursor));
  CHECK(stale_cursor->remaining() == 0);
  CHECK(tracked_value::destructors == planned);
  CHECK(tracked_value::destruction_count == planned);
  for (m::size_t index = 0; index < planned; ++index)
    CHECK(tracked_value::destruction_order[index] ==
          static_cast<int>(planned - index - 1));

  for (m::size_t index = 0; index < planned; ++index) {
    auto value = builder.try_emplace_back(1000 + static_cast<int>(index));
    CHECK(value.has_value());
    CHECK(*value == first_addresses[index]);
    CHECK((*value)->value == 1000 + static_cast<int>(index));
  }
  CHECK(builder.try_seal().has_value());
  auto fresh_cursor = builder.try_cursor();
  CHECK(fresh_cursor.has_value());
  CHECK(fresh_cursor->remaining() == planned);
  CHECK(builder.try_recycle().has_value());
  CHECK(tracked_value::constructors == planned * 2);
  CHECK(tracked_value::destructors == planned * 2);
  CHECK(tracked_value::copies == 0);
  CHECK(builder.try_release().has_value());
  require_root_recovery(env.allocator);
}

template <bool WithFrontier>
static void test_partial_empty_zero_and_move() {
  environment<WithFrontier> env{};
  tracked_value::reset();

  x::cdra_region_id zero_directory[1]{};
  builder_type zero{};
  CHECK(zero.initialize(env.allocator, 0, zero_directory, 1).has_value());
  CHECK(zero.try_recycle().has_value());
  CHECK(zero.active());
  CHECK(zero.planned_size() == 0);
  CHECK(zero.try_release().has_value());

  x::cdra_region_id directory[8]{};
  builder_type original{};
  constexpr m::size_t planned = elements_per_leaf * 3;
  CHECK(original.initialize(env.allocator, planned, directory, 8).has_value());
  auto* first = construct(original, 7, 10);
  CHECK(first != nullptr);
  builder_type moved{static_cast<builder_type&&>(original)};
  CHECK(!original.active());
  CHECK(moved.active());
  CHECK(moved.try_recycle().has_value());
  CHECK(tracked_value::destructors == 7);
  auto* again = construct(moved, 7, 20);
  CHECK(again == first);
  builder_type assigned{};
  assigned = static_cast<builder_type&&>(moved);
  CHECK(!moved.active());
  CHECK(assigned.try_recycle().has_value());
  CHECK(tracked_value::destructors == 14);
  CHECK(assigned.try_recycle().has_value());
  CHECK(tracked_value::destructors == 14);
  CHECK(assigned.try_abandon_unconstructed().has_value());
  require_root_recovery(env.allocator);
}

template <bool WithFrontier>
static void test_validation_failure_and_retry() {
  environment<WithFrontier> env{};
  tracked_value::reset();
  x::cdra_region_id directory[8]{};
  builder_type builder{};
  constexpr m::size_t planned = elements_per_leaf * 2 + 1;
  CHECK(builder.initialize(env.allocator, planned, directory, 8).has_value());
  construct(builder, 5, 30);
  auto original_0 = directory[0];
  auto original_1 = directory[1];
  auto destructors = tracked_value::destructors;
  auto metadata_before = env.allocator.snapshot();

  directory[1] = directory[0];
  auto duplicate = builder.try_recycle();
  CHECK(!duplicate.has_value());
  CHECK(duplicate.error().code == x::cdra_builder_errc::allocator_failure);
  CHECK(tracked_value::destructors == destructors);
  CHECK(builder.size() == 5);
  auto metadata_after = env.allocator.snapshot();
  CHECK(metadata_after.free_bytes == metadata_before.free_bytes);
  directory[0] = original_0;
  directory[1] = original_1;

  directory[0] = {allocator_type::height + 1, 0};
  auto out_of_range = builder.try_recycle();
  CHECK(!out_of_range.has_value());
  CHECK(tracked_value::destructors == destructors);
  CHECK(builder.size() == 5);
  directory[0] = original_0;

  x::cdra_region_id copied_directory[8]{};
  copied_directory[0] = original_0;
  copied_directory[1] = original_1;
  x::cdra_composite_region copied{copied_directory, 2, 8, 3,
                                  3 * allocator_type::leaf_size};
  CHECK(env.allocator.release_composite(copied).has_value());
  auto stale = builder.try_recycle();
  CHECK(!stale.has_value());
  CHECK(tracked_value::destructors == destructors);
  CHECK(builder.size() == 5);
  CHECK(env.allocator.try_claim_exact(original_0).has_value());
  CHECK(env.allocator.try_claim_exact(original_1).has_value());
  CHECK(builder.try_recycle().has_value());
  CHECK(tracked_value::destructors == destructors + 5);
  CHECK(builder.try_release().has_value());
  require_root_recovery(env.allocator);
}

template <bool WithFrontier>
static void test_root_reservation_and_exhaustion() {
  environment<WithFrontier> env{};
  tracked_value::reset();
  x::cdra_region_id directory[8]{};
  builder_type builder{};
  constexpr m::size_t root_elements =
      allocator_type::leaf_count * elements_per_leaf;
  CHECK(builder.initialize(env.allocator, root_elements, directory, 8)
            .has_value());
  CHECK(builder.segment_count() == 1);
  auto unavailable = env.allocator.try_claim_exact({0, 0});
  CHECK(!unavailable.has_value());
  auto* first = construct(builder, 1, 50);
  CHECK(first == reinterpret_cast<tracked_value*>(env.arena));
  CHECK(builder.try_recycle().has_value());
  unavailable = env.allocator.try_claim_exact({0, 0});
  CHECK(!unavailable.has_value());
  auto* second = construct(builder, 1, 60);
  CHECK(second == first);
  CHECK(builder.try_recycle().has_value());
  CHECK(builder.try_release().has_value());
  require_root_recovery(env.allocator);
}

template <bool WithFrontier>
static void test_all_blocker_masks() {
  for (unsigned mask = 0; mask < 256; ++mask) {
    environment<WithFrontier> env{};
    x::cdra_region blockers[allocator_type::leaf_count]{};
    m::size_t blocker_count = 0;
    for (m::size_t leaf = 0; leaf < allocator_type::leaf_count; ++leaf) {
      if ((mask & (1u << leaf)) == 0) continue;
      auto blocker = env.allocator.try_claim_exact({0, leaf});
      CHECK(blocker.has_value());
      blockers[blocker_count++] = *blocker;
    }

    x::cdra_region_id directory[8]{};
    builder_type builder{};
    auto initialized =
        builder.initialize(env.allocator, 1, directory, 8);
    if (mask == 255) {
      CHECK(!initialized.has_value());
    } else {
      CHECK(initialized.has_value());
      tracked_value::reset();
      auto* first = construct(builder, 1, static_cast<int>(mask));
      m::byte metadata_before[allocator_type::metadata_size]{};
      m::byte frontier_before[allocator_type::frontier_size]{};
      ::memcpy(metadata_before, env.metadata, sizeof(metadata_before));
      ::memcpy(frontier_before, env.frontier, sizeof(frontier_before));
      CHECK(builder.try_recycle().has_value());
      CHECK(::memcmp(metadata_before, env.metadata, sizeof(metadata_before)) ==
            0);
      CHECK(::memcmp(frontier_before, env.frontier, sizeof(frontier_before)) ==
            0);
      auto* second = construct(builder, 1, static_cast<int>(mask + 1));
      CHECK(second == first);
      CHECK(builder.try_recycle().has_value());
      CHECK(builder.try_release().has_value());
    }
    while (blocker_count != 0)
      CHECK(env.allocator.release(blockers[--blocker_count]).has_value());
    require_root_recovery(env.allocator);
  }
}

static uint64_t random_state = 0x83f18a237bc924d1ULL;

static uint64_t next_random() noexcept {
  auto value = random_state;
  value ^= value << 13;
  value ^= value >> 7;
  value ^= value << 17;
  random_state = value;
  return value;
}

template <bool WithFrontier>
static void test_randomized_reuse() {
  environment<WithFrontier> env{};
  for (m::size_t round = 0; round < 4000; ++round) {
    tracked_value::reset();
    auto planned = static_cast<m::size_t>(next_random() % 48) + 1;
    auto first_count = static_cast<m::size_t>(next_random() % planned) + 1;
    auto second_count = static_cast<m::size_t>(next_random() % planned) + 1;
    x::cdra_region_id directory[8]{};
    builder_type builder{};
    CHECK(builder.initialize(env.allocator, planned, directory, 8).has_value());
    auto* first = construct(builder, first_count, static_cast<int>(round));
    if (first_count == planned) CHECK(builder.try_seal().has_value());
    if ((round & 7u) == 0) {
      builder_type moved{static_cast<builder_type&&>(builder)};
      builder = static_cast<builder_type&&>(moved);
    }
    CHECK(builder.try_recycle().has_value());
    CHECK(tracked_value::destructors == first_count);
    auto* second =
        construct(builder, second_count, static_cast<int>(round + 10000));
    CHECK(second == first);
    if (second_count == planned) CHECK(builder.try_seal().has_value());
    CHECK(builder.try_recycle().has_value());
    CHECK(tracked_value::constructors == first_count + second_count);
    CHECK(tracked_value::destructors == first_count + second_count);
    CHECK(tracked_value::copies == 0);
    CHECK(builder.try_release().has_value());
    CHECK(env.allocator.debug_validate_state());
  }
  require_root_recovery(env.allocator);
}

}  // namespace
#endif

int main() {
#if OGI_CDRA_PHASE_RECYCLE
  test_complete_reuse<false>();
  test_complete_reuse<true>();
  test_partial_empty_zero_and_move<false>();
  test_partial_empty_zero_and_move<true>();
  test_validation_failure_and_retry<false>();
  test_validation_failure_and_retry<true>();
  test_root_reservation_and_exhaustion<false>();
  test_root_reservation_and_exhaustion<true>();
  test_all_blocker_masks<false>();
  test_all_blocker_masks<true>();
  test_randomized_reuse<false>();
  test_randomized_reuse<true>();
#endif
  return ::ogi::test::report("test_cdra_phase_recycle");
}
