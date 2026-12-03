#ifndef OGI_CDRA_HETEROGENEOUS_PHASE
#define OGI_CDRA_HETEROGENEOUS_PHASE 0
#endif

#if OGI_CDRA_HETEROGENEOUS_PHASE
#include <ogi/experimental/cdra_heterogeneous_phase.hpp>

#include <stdio.h>
#include <string.h>

#include <ogi/test.hpp>

namespace m = ogi;
namespace x = ogi::experimental;

namespace {

using allocator_type = x::cooperative_dyadic_region_allocator<15, 12>;

static m::size_t constructors{};
static m::size_t copies{};
static m::size_t destructors{};
static int destruction_order[128]{};
static m::size_t destruction_count{};

static void reset_lifetimes() noexcept {
  constructors = 0;
  copies = 0;
  destructors = 0;
  destruction_count = 0;
}

template <m::size_t Bytes, m::size_t Alignment>
struct alignas(Alignment) tracked {
  int value{};
  m::byte padding[Bytes - sizeof(int)]{};

  explicit tracked(int input) noexcept : value{input} { ++constructors; }
  tracked(const tracked& other) noexcept : value{other.value} { ++copies; }
  tracked(tracked&& other) noexcept : value{other.value} { ++copies; }
  tracked& operator=(const tracked&) = delete;
  tracked& operator=(tracked&&) = delete;
  ~tracked() noexcept {
    if (destruction_count < sizeof(destruction_order) /
                                sizeof(destruction_order[0]))
      destruction_order[destruction_count++] = value;
    ++destructors;
  }
};

using small_value = tracked<8, 8>;
using wide_value = tracked<64, 64>;
using layout_phase = x::cdra_compiled_phase<
    allocator_type, x::cdra_phase_group<small_value, 2>,
    x::cdra_phase_group<wide_value, 1>,
    x::cdra_phase_group<small_value, 3>>;
using duplicate_zero_phase = x::cdra_compiled_phase<
    allocator_type, x::cdra_phase_group<small_value, 0>,
    x::cdra_phase_group<small_value, 2>,
    x::cdra_phase_group<wide_value, 0>,
    x::cdra_phase_group<small_value, 1>>;
using empty_phase = x::cdra_compiled_phase<allocator_type>;

struct alignas(8192) too_aligned {
  m::byte value{};
};

template <m::size_t Count>
struct byte_block {
  m::byte bytes[Count];
};

using unsupported_phase = x::cdra_compiled_phase<
    allocator_type, x::cdra_phase_group<too_aligned, 1>>;
using multiply_overflow_phase = x::cdra_compiled_phase<
    allocator_type,
    x::cdra_phase_group<small_value, static_cast<m::size_t>(-1)>>;
using align_overflow_phase = x::cdra_compiled_phase<
    allocator_type,
    x::cdra_phase_group<small_value,
                        static_cast<m::size_t>(-1) / sizeof(small_value)>,
    x::cdra_phase_group<wide_value, 1>>;
using arena_overflow_phase = x::cdra_compiled_phase<
    allocator_type,
    x::cdra_phase_group<m::byte, allocator_type::arena_size + 1>>;
using root_phase = x::cdra_compiled_phase<
    allocator_type,
    x::cdra_phase_group<m::byte, allocator_type::arena_size>>;

static_assert(sizeof(layout_phase) <= 96);
static_assert(sizeof(layout_phase::group_view<0>) == 2 * sizeof(void*));
static_assert(sizeof(duplicate_zero_phase) == sizeof(layout_phase));
static_assert(!m::is_constructible_v<layout_phase, const layout_phase&>);
static_assert(!m::is_nothrow_assignable_v<layout_phase&, const layout_phase&>);
static_assert(m::is_nothrow_constructible_v<layout_phase, layout_phase&&>);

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
    auto result = [&]() noexcept {
      if constexpr (WithFrontier)
        return allocator.initialize_with_frontier(
            arena, sizeof(arena), metadata, sizeof(metadata), frontier,
            sizeof(frontier));
      return allocator.initialize(arena, sizeof(arena), metadata,
                                  sizeof(metadata));
    }();
    CHECK(result.has_value());
  }
};

static void require_root(allocator_type& allocator) {
  CHECK(allocator.debug_validate_state());
  auto root = allocator.try_claim_exact({allocator_type::height, 0});
  CHECK(root.has_value());
  CHECK(allocator.release(*root).has_value());
  CHECK(allocator.debug_validate_state());
}

static bool snapshots_equal(const x::cdra_snapshot& lhs,
                            const x::cdra_snapshot& rhs) noexcept {
  return lhs.arena_bytes == rhs.arena_bytes &&
         lhs.leaf_bytes == rhs.leaf_bytes &&
         lhs.metadata_bytes == rhs.metadata_bytes &&
         lhs.free_bytes == rhs.free_bytes &&
         lhs.unavailable_bytes == rhs.unavailable_bytes &&
         lhs.free_nodes == rhs.free_nodes && lhs.full_nodes == rhs.full_nodes &&
         lhs.split_nodes == rhs.split_nodes &&
         lhs.largest_free_order == rhs.largest_free_order &&
         lhs.has_free_region == rhs.has_free_region &&
         lhs.acquire_searches == rhs.acquire_searches &&
         lhs.visited_nodes == rhs.visited_nodes &&
         lhs.split_operations == rhs.split_operations &&
         lhs.coalesce_operations == rhs.coalesce_operations &&
         lhs.exact_claim_attempts == rhs.exact_claim_attempts &&
         lhs.exact_claim_successes == rhs.exact_claim_successes &&
         lhs.expansion_attempts == rhs.expansion_attempts &&
         lhs.expansion_successes == rhs.expansion_successes &&
         lhs.composite_attempts == rhs.composite_attempts &&
         lhs.composite_successes == rhs.composite_successes &&
         lhs.composite_visited_nodes == rhs.composite_visited_nodes &&
         lhs.composite_segments == rhs.composite_segments &&
         lhs.composite_rollbacks == rhs.composite_rollbacks &&
         lhs.composite_plan_attempts == rhs.composite_plan_attempts &&
         lhs.composite_envelope_visited_nodes ==
             rhs.composite_envelope_visited_nodes &&
         lhs.composite_fallback_visited_nodes ==
             rhs.composite_fallback_visited_nodes &&
         lhs.claim_preflight_nodes == rhs.claim_preflight_nodes &&
         lhs.claim_commit_nodes == rhs.claim_commit_nodes &&
         lhs.release_parent_nodes == rhs.release_parent_nodes &&
         lhs.ownership_validation_nodes == rhs.ownership_validation_nodes &&
         lhs.full_validation_state_reads == rhs.full_validation_state_reads &&
         lhs.frontier_bytes == rhs.frontier_bytes &&
         lhs.frontier_queries == rhs.frontier_queries &&
         lhs.frontier_order_reads == rhs.frontier_order_reads &&
         lhs.frontier_skipped_orders == rhs.frontier_skipped_orders &&
         lhs.frontier_capacity_rejections ==
             rhs.frontier_capacity_rejections &&
         lhs.frontier_consistent == rhs.frontier_consistent;
}

template <class Phase, bool WithFrontier>
static void require_local_recycle(Phase& phase,
                                  environment<WithFrontier>& env) {
  m::byte metadata[allocator_type::metadata_size]{};
  m::byte frontier[allocator_type::frontier_size]{};
  ::memcpy(metadata, env.metadata, sizeof(metadata));
  ::memcpy(frontier, env.frontier, sizeof(frontier));
  auto snapshot = env.allocator.snapshot();
  CHECK(phase.try_recycle().has_value());
  CHECK(::memcmp(metadata, env.metadata, sizeof(metadata)) == 0);
  CHECK(::memcmp(frontier, env.frontier, sizeof(frontier)) == 0);
  CHECK(snapshots_equal(snapshot, env.allocator.snapshot()));
}

static void test_layout_contract() {
  constexpr auto layout = layout_phase::describe();
  static_assert(layout.has_value());
  static_assert(layout->group_count == 3);
  static_assert(layout->object_count == 6);
  static_assert(layout->object_bytes == 104);
  static_assert(layout->payload_bytes == 152);
  static_assert(layout->alignment_padding_bytes == 48);
  static_assert(layout->alignment == 64);
  static_assert(layout->leaf_count == 1);
  static_assert(layout->region_order == 0);
  static_assert(layout->reserved_bytes == 4096);
  static_assert(layout->stranded_bytes == 3944);
  static_assert(layout_phase::group_offset<0>() == 0);
  static_assert(layout_phase::group_offset<1>() == 64);
  static_assert(layout_phase::group_offset<2>() == 128);
  static_assert(layout_phase::group_prefix<0>() == 0);
  static_assert(layout_phase::group_prefix<1>() == 2);
  static_assert(layout_phase::group_prefix<2>() == 3);
  static_assert(layout_phase::group_capacity<0>() == 2);
  static_assert(layout_phase::group_capacity<1>() == 1);
  static_assert(layout_phase::group_capacity<2>() == 3);

  constexpr auto duplicate = duplicate_zero_phase::describe();
  static_assert(duplicate.has_value());
  static_assert(duplicate->group_count == 4);
  static_assert(duplicate->object_count == 3);
  static_assert(duplicate_zero_phase::group_offset<0>() == 0);
  static_assert(duplicate_zero_phase::group_offset<1>() == 0);
  static_assert(duplicate_zero_phase::group_offset<2>() == 64);
  static_assert(duplicate_zero_phase::group_offset<3>() == 64);
  static_assert(duplicate->payload_bytes == 72);
  static_assert(duplicate->alignment_padding_bytes == 48);

  constexpr auto empty = empty_phase::describe();
  static_assert(empty.has_value());
  static_assert(empty->group_count == 0 && empty->object_count == 0);
  static_assert(empty->payload_bytes == 0 && empty->reserved_bytes == 0);

  constexpr auto unsupported = unsupported_phase::describe();
  static_assert(!unsupported.has_value());
  static_assert(unsupported.error().code ==
                x::cdra_phase_errc::unsupported_alignment);
  constexpr auto multiply = multiply_overflow_phase::describe();
  static_assert(!multiply.has_value());
  static_assert(multiply.error().code ==
                x::cdra_phase_errc::arithmetic_overflow);
  constexpr auto align = align_overflow_phase::describe();
  static_assert(!align.has_value());
  static_assert(align.error().code == x::cdra_phase_errc::arithmetic_overflow);
  constexpr auto arena = arena_overflow_phase::describe();
  static_assert(!arena.has_value());
  static_assert(arena.error().code == x::cdra_phase_errc::layout_too_large);
  constexpr auto root = root_phase::describe();
  static_assert(root.has_value());
  static_assert(root->leaf_count == allocator_type::leaf_count);
  static_assert(root->region_order == allocator_type::height);
}

template <m::size_t First, m::size_t Second, m::size_t Third>
static constexpr bool check_small_layout() noexcept {
  using phase = x::cdra_compiled_phase<
      allocator_type, x::cdra_phase_group<m::uint8_t, First>,
      x::cdra_phase_group<m::uint32_t, Second>,
      x::cdra_phase_group<m::uint64_t, Third>>;
  constexpr auto actual = phase::describe();
  if (!actual) return false;
  m::size_t offset = First;
  offset = (offset + 3) & ~m::size_t{3};
  auto second_offset = offset;
  offset += Second * 4;
  offset = (offset + 7) & ~m::size_t{7};
  auto third_offset = offset;
  offset += Third * 8;
  auto objects = First + Second + Third;
  auto bytes = First + Second * 4 + Third * 8;
  return phase::template group_offset<0>() == 0 &&
         phase::template group_offset<1>() == second_offset &&
         phase::template group_offset<2>() == third_offset &&
         actual->object_count == objects && actual->object_bytes == bytes &&
         actual->payload_bytes == offset &&
         actual->alignment_padding_bytes == offset - bytes &&
         actual->leaf_count == (offset == 0 ? 0 : 1);
}

template <m::size_t... Indices>
static constexpr bool check_small_layouts(m::index_sequence<Indices...>) {
  return (check_small_layout<Indices & 3, (Indices >> 2) & 3,
                             (Indices >> 4) & 3>() &&
          ...);
}

static_assert(check_small_layouts(m::make_index_sequence<64>{}));

template <bool WithFrontier>
static void test_lifetime_and_replay() {
  environment<WithFrontier> env{};
  reset_lifetimes();
  layout_phase phase{};
  CHECK(!phase.try_emplace<0>(0).has_value());
  CHECK(phase.try_enter(env.allocator).has_value());
  auto duplicate_enter = phase.try_enter(env.allocator);
  CHECK(!duplicate_enter.has_value());
  CHECK(duplicate_enter.error().code == x::cdra_phase_errc::invalid_state);

  auto wrong = phase.try_emplace<1>(10);
  CHECK(!wrong.has_value());
  CHECK(wrong.error().code ==
        x::cdra_phase_errc::construction_out_of_order);
  auto first = phase.try_emplace<0>(0);
  auto second = phase.try_emplace<0>(1);
  CHECK(first.has_value() && second.has_value());
  CHECK(!phase.try_emplace<0>(2).has_value());
  auto middle = phase.try_emplace<1>(2);
  auto last0 = phase.try_emplace<2>(3);
  auto last1 = phase.try_emplace<2>(4);
  CHECK(middle.has_value() && last0.has_value() && last1.has_value());
  auto partial_view = phase.try_view<2>();
  CHECK(partial_view.has_value());
  CHECK(partial_view->size() == 2);
  CHECK((*partial_view)[0] == *last0 && (*partial_view)[1] == *last1);
  CHECK((*partial_view)[2] == nullptr);

  m::byte metadata[allocator_type::metadata_size]{};
  m::byte frontier[allocator_type::frontier_size]{};
  ::memcpy(metadata, env.metadata, sizeof(metadata));
  ::memcpy(frontier, env.frontier, sizeof(frontier));
  auto snapshot = env.allocator.snapshot();
  CHECK(phase.try_recycle().has_value());
  auto after = env.allocator.snapshot();
  CHECK(::memcmp(metadata, env.metadata, sizeof(metadata)) == 0);
  CHECK(::memcmp(frontier, env.frontier, sizeof(frontier)) == 0);
  CHECK(snapshots_equal(snapshot, after));
  CHECK(!static_cast<bool>(*partial_view));
  CHECK(partial_view->size() == 0);
  CHECK(destructors == 5);
  CHECK(destruction_count == 5);
  for (m::size_t index = 0; index < 5; ++index)
    CHECK(destruction_order[index] == static_cast<int>(4 - index));

  auto replay0 = phase.try_emplace<0>(20);
  auto replay1 = phase.try_emplace<0>(21);
  CHECK(replay0.has_value() && replay1.has_value());
  CHECK(*replay0 == *first && *replay1 == *second);
  CHECK(phase.try_emplace<1>(22).has_value());
  CHECK(phase.try_emplace<2>(23).has_value());
  CHECK(phase.try_emplace<2>(24).has_value());
  CHECK(phase.try_emplace<2>(25).has_value());
  auto full = phase.try_emplace<2>(26);
  CHECK(!full.has_value());
  CHECK(full.error().code == x::cdra_phase_errc::group_capacity_exhausted);
  auto fresh_view = phase.try_view<0>();
  CHECK(fresh_view.has_value() && fresh_view->size() == 2);
  CHECK(phase.try_exit().has_value());
  CHECK(!static_cast<bool>(*fresh_view));
  CHECK(constructors == destructors);
  CHECK(copies == 0);
  require_root(env.allocator);
}

template <bool WithFrontier>
static void test_empty_duplicate_partial_and_move() {
  environment<WithFrontier> env{};
  reset_lifetimes();
  empty_phase empty{};
  auto before = env.allocator.snapshot();
  CHECK(empty.try_enter(env.allocator).has_value());
  CHECK(empty.active());
  CHECK(empty.try_recycle().has_value());
  CHECK(empty.try_exit().has_value());
  auto after = env.allocator.snapshot();
  CHECK(after.acquire_searches == before.acquire_searches);
  CHECK(after.release_parent_nodes == before.release_parent_nodes);

  duplicate_zero_phase phase{};
  CHECK(phase.try_enter(env.allocator).has_value());
  CHECK(!phase.try_emplace<0>(0).has_value());
  auto one = phase.try_emplace<1>(1);
  auto two = phase.try_emplace<1>(2);
  CHECK(one.has_value() && two.has_value());
  CHECK(!phase.try_emplace<2>(3).has_value());
  auto three = phase.try_emplace<3>(3);
  CHECK(three.has_value());
  auto duplicate_view = phase.try_view<1>();
  auto last_view = phase.try_view<3>();
  CHECK(duplicate_view.has_value() && duplicate_view->size() == 2);
  CHECK(last_view.has_value() && last_view->size() == 1);

  duplicate_zero_phase moved{static_cast<duplicate_zero_phase&&>(phase)};
  CHECK(!phase.active() && moved.active());
  CHECK(!static_cast<bool>(*duplicate_view));
  auto moved_view = moved.try_view<3>();
  CHECK(moved_view.has_value() && moved_view->size() == 1);

  duplicate_zero_phase destination{};
  CHECK(destination.try_enter(env.allocator).has_value());
  CHECK(destination.try_emplace<1>(44).has_value());
  auto destination_view = destination.try_view<1>();
  CHECK(destination_view.has_value());
  destination = static_cast<duplicate_zero_phase&&>(moved);
  CHECK(!moved.active() && destination.active());
  CHECK(!static_cast<bool>(*moved_view));
  CHECK(!static_cast<bool>(*destination_view));
  CHECK(destination.try_exit().has_value());
  CHECK(constructors == destructors);
  CHECK(copies == 0);
  require_root(env.allocator);
}

template <bool WithFrontier>
static void test_transactional_failures_and_repair() {
  environment<WithFrontier> env{};
  reset_lifetimes();
  auto pristine = env.allocator.snapshot();
  unsupported_phase unsupported{};
  multiply_overflow_phase multiply{};
  align_overflow_phase align{};
  arena_overflow_phase oversized{};
  CHECK(!unsupported.try_enter(env.allocator).has_value());
  CHECK(!multiply.try_enter(env.allocator).has_value());
  CHECK(!align.try_enter(env.allocator).has_value());
  CHECK(!oversized.try_enter(env.allocator).has_value());
  CHECK(snapshots_equal(pristine, env.allocator.snapshot()));

  auto root = env.allocator.try_claim_exact({allocator_type::height, 0});
  CHECK(root.has_value());
  auto held_snapshot = env.allocator.snapshot();
  layout_phase unavailable{};
  auto failed = unavailable.try_enter(env.allocator);
  CHECK(!failed.has_value());
  CHECK(failed.error().code == x::cdra_phase_errc::allocator_failure);
  auto failed_snapshot = env.allocator.snapshot();
  CHECK(failed_snapshot.free_bytes == held_snapshot.free_bytes);
  CHECK(!unavailable.active());
  CHECK(env.allocator.release(*root).has_value());

  layout_phase phase{};
  CHECK(phase.try_enter(env.allocator).has_value());
  auto value = phase.try_emplace<0>(7);
  CHECK(value.has_value());
  auto id = phase.reservation_id();
  x::cdra_region stolen{id, phase.data(), phase.reserved_bytes()};
  CHECK(env.allocator.release(stolen).has_value());
  auto destructor_before = destructors;
  auto rejected = phase.try_exit();
  CHECK(!rejected.has_value());
  CHECK(rejected.error().code == x::cdra_phase_errc::allocator_failure);
  CHECK(destructors == destructor_before);
  CHECK(phase.active() && phase.constructed_size() == 1);
  auto repair = env.allocator.try_claim_exact(id);
  CHECK(repair.has_value());
  CHECK(phase.try_exit().has_value());
  CHECK(destructors == destructor_before + 1);
  require_root(env.allocator);
}

template <bool WithFrontier>
static void test_destructor_cleanup() {
  environment<WithFrontier> env{};
  reset_lifetimes();
  {
    layout_phase phase{};
    CHECK(phase.try_enter(env.allocator).has_value());
    CHECK(phase.try_emplace<0>(1).has_value());
    CHECK(phase.try_emplace<0>(2).has_value());
    CHECK(constructors == 2 && destructors == 0);
  }
  CHECK(constructors == 2 && destructors == 2 && copies == 0);
  require_root(env.allocator);
}

template <bool WithFrontier>
static void test_root_and_nested_reservations() {
  environment<WithFrontier> env{};
  auto nested = env.allocator.try_claim_exact({1, 1});
  CHECK(nested.has_value());
  layout_phase phase{};
  CHECK(phase.try_enter(env.allocator).has_value());
  CHECK(phase.reservation_id().index < 2);
  CHECK(phase.try_exit().has_value());
  CHECK(env.allocator.release(*nested).has_value());
  root_phase whole{};
  CHECK(whole.try_enter(env.allocator).has_value());
  CHECK(whole.reservation_id() ==
        (x::cdra_region_id{allocator_type::height, 0}));
  CHECK(whole.try_exit().has_value());
  require_root(env.allocator);
}

template <bool WithFrontier>
static void test_all_blocker_masks() {
  for (unsigned mask = 0; mask < 256; ++mask) {
    environment<WithFrontier> env{};
    x::cdra_region blockers[8]{};
    m::size_t blocker_count = 0;
    for (m::size_t leaf = 0; leaf < 8; ++leaf) {
      if ((mask & (1u << leaf)) == 0) continue;
      auto blocker = env.allocator.try_claim_exact({0, leaf});
      CHECK(blocker.has_value());
      blockers[blocker_count++] = *blocker;
    }
    layout_phase phase{};
    auto entered = phase.try_enter(env.allocator);
    CHECK(entered.has_value() == (mask != 255));
    if (entered) CHECK(phase.try_exit().has_value());
    while (blocker_count != 0)
      CHECK(env.allocator.release(blockers[--blocker_count]).has_value());
    require_root(env.allocator);
  }
}

static uint64_t random_state = 0x9e3779b97f4a7c15ULL;

static uint64_t random_next() noexcept {
  random_state ^= random_state << 7;
  random_state ^= random_state >> 9;
  random_state ^= random_state << 8;
  return random_state;
}

static bool emplace_prefix(layout_phase& phase, m::size_t index, int value) {
  if (index < 2) return phase.try_emplace<0>(value).has_value();
  if (index == 2) return phase.try_emplace<1>(value).has_value();
  return phase.try_emplace<2>(value).has_value();
}

template <bool WithFrontier>
static void test_randomized_transitions() {
  environment<WithFrontier> env{};
  reset_lifetimes();
  random_state = WithFrontier ? 0x123456789abcdef0ULL
                              : 0x0fedcba987654321ULL;
  for (m::size_t iteration = 0; iteration < 4000; ++iteration) {
    layout_phase phase{};
    CHECK(phase.try_enter(env.allocator).has_value());
    auto prefix = static_cast<m::size_t>(random_next() % 7);
    for (m::size_t index = 0; index < prefix; ++index)
      CHECK(emplace_prefix(phase, index,
                           static_cast<int>(iteration * 8 + index)));
    if ((random_next() & 1) != 0) {
      auto stale = phase.try_view<0>();
      CHECK(stale.has_value());
      layout_phase moved{static_cast<layout_phase&&>(phase)};
      CHECK(!static_cast<bool>(*stale));
      require_local_recycle(moved, env);
      CHECK(moved.try_exit().has_value());
    } else if ((random_next() & 1) != 0) {
      require_local_recycle(phase, env);
      auto second_prefix = static_cast<m::size_t>(random_next() % 7);
      for (m::size_t index = 0; index < second_prefix; ++index)
        CHECK(emplace_prefix(phase, index,
                             static_cast<int>(iteration * 16 + index)));
      CHECK(phase.try_exit().has_value());
    } else {
      CHECK(phase.try_exit().has_value());
    }
  }
  CHECK(constructors == destructors);
  CHECK(copies == 0);
  require_root(env.allocator);
}

}  // namespace

int main() {
  test_layout_contract();
  test_lifetime_and_replay<false>();
  test_lifetime_and_replay<true>();
  test_empty_duplicate_partial_and_move<false>();
  test_empty_duplicate_partial_and_move<true>();
  test_transactional_failures_and_repair<false>();
  test_transactional_failures_and_repair<true>();
  test_destructor_cleanup<false>();
  test_destructor_cleanup<true>();
  test_root_and_nested_reservations<false>();
  test_root_and_nested_reservations<true>();
  test_all_blocker_masks<false>();
  test_all_blocker_masks<true>();
  test_randomized_transitions<false>();
  test_randomized_transitions<true>();
  puts("cdra heterogeneous phase tests passed");
}

#else

int main() { return 0; }

#endif
