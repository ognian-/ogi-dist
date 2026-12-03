#include <ogi/experimental/cdra.hpp>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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

template <class Allocator, bool WithFrontier>
struct fixture {
  alignas(Allocator::leaf_size) m::byte arena[Allocator::arena_size]{};
  alignas(Allocator::metadata_alignment) unsigned char metadata
      [Allocator::metadata_size]{};
  alignas(Allocator::frontier_alignment)
      m::size_t frontier[Allocator::frontier_count]{};
  Allocator allocator{};
  bool ready{};

  fixture() noexcept {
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

template <class Allocator>
static bool frontier_matches_full(fixture<Allocator, true>& value,
                                  m::size_t unavailable_bytes) noexcept {
  auto fast = value.allocator.try_frontier_snapshot();
  auto full = value.allocator.snapshot();
  return fast && full.frontier_consistent &&
         fast->free_bytes == full.free_bytes &&
         fast->free_nodes == full.free_nodes &&
         fast->largest_free_order == full.largest_free_order &&
         fast->has_free_region == full.has_free_region &&
         fast->order_reads == Allocator::frontier_count &&
         full.unavailable_bytes == unavailable_bytes &&
         full.free_bytes + full.unavailable_bytes == Allocator::arena_size &&
         full.frontier_bytes == Allocator::frontier_size &&
         value.allocator.debug_validate_state();
}

template <class Allocator>
static m::size_t region_base_leaf(x::cdra_region_id id) noexcept {
  return id.index << id.order;
}

template <class Allocator>
static uint64_t region_mask(x::cdra_region_id id) noexcept {
  auto leaves = m::size_t{1} << id.order;
  auto base = region_base_leaf<Allocator>(id);
  if (leaves == 64) return ~uint64_t{0};
  return ((uint64_t{1} << leaves) - 1) << base;
}

template <class Allocator>
static bool same_region(const fixture<Allocator, false>& legacy,
                        const fixture<Allocator, true>& indexed,
                        x::cdra_region lhs, x::cdra_region rhs) noexcept {
  return lhs.id == rhs.id && lhs.size == rhs.size &&
         lhs.reservation == rhs.reservation &&
         lhs.reserved_size == rhs.reserved_size &&
         lhs.has_growth_reservation == rhs.has_growth_reservation &&
         static_cast<m::size_t>(lhs.data - legacy.arena) ==
             static_cast<m::size_t>(rhs.data - indexed.arena);
}

static bool test_resource_contract_and_initial_state() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  static_assert(allocator::height == 3);
  static_assert(allocator::frontier_count == 4);
  static_assert(allocator::frontier_size == 4 * sizeof(m::size_t));
  static_assert(allocator::frontier_alignment == alignof(m::size_t));
  constexpr auto requirements = allocator::frontier_requirements();
  static_assert(requirements.backing_bytes == allocator::frontier_size);
  static_assert(requirements.metadata_bytes == allocator::frontier_size);
  static_assert(requirements.object_count == allocator::frontier_count);
  static_assert(requirements.slot_count == allocator::frontier_count);
  static_assert(requirements.alignment == allocator::frontier_alignment);
  static_assert(requirements.bound == m::resource_bound::exact);

  allocator uninitialized{};
  REQUIRE(uninitialized.try_frontier_snapshot().error() ==
          x::cdra_errc::invalid_region);

  fixture<allocator, false> legacy{};
  REQUIRE(legacy.ready && !legacy.allocator.has_frontier());
  REQUIRE(legacy.allocator.try_frontier_snapshot().error() ==
          x::cdra_errc::frontier_unavailable);
  REQUIRE(legacy.allocator.snapshot().frontier_bytes == 0);

  fixture<allocator, true> indexed{};
  REQUIRE(indexed.ready && indexed.allocator.has_frontier());
  REQUIRE(indexed.frontier[allocator::height] == 1);
  for (unsigned order = 0; order < allocator::height; ++order)
    REQUIRE(indexed.frontier[order] == 0);
  REQUIRE(frontier_matches_full(indexed, 0));

  alignas(allocator::leaf_size) m::byte arena[allocator::arena_size]{};
  alignas(allocator::metadata_alignment) unsigned char
      metadata[allocator::metadata_size]{};
  alignas(allocator::frontier_alignment) unsigned char
      frontier[allocator::frontier_size + 1]{};
  unsigned char metadata_sentinel[sizeof(metadata)]{};
  unsigned char frontier_sentinel[sizeof(frontier)]{};
  m::byte arena_sentinel[sizeof(arena)]{};
  ::memset(metadata, 0xa5, sizeof(metadata));
  ::memset(frontier, 0x5a, sizeof(frontier));
  ::memcpy(metadata_sentinel, metadata, sizeof(metadata));
  ::memcpy(frontier_sentinel, frontier, sizeof(frontier));
  ::memcpy(arena_sentinel, arena, sizeof(arena));

  auto unchanged = [&]() noexcept {
    return ::memcmp(metadata, metadata_sentinel, sizeof(metadata)) == 0 &&
           ::memcmp(frontier, frontier_sentinel, sizeof(frontier)) == 0 &&
           ::memcmp(arena, arena_sentinel, sizeof(arena)) == 0;
  };
  allocator null_frontier{};
  REQUIRE(null_frontier
              .initialize_with_frontier(arena, sizeof(arena), metadata,
                                        sizeof(metadata), nullptr,
                                        allocator::frontier_size)
              .error() == x::cdra_errc::insufficient_frontier);
  REQUIRE(unchanged());
  allocator short_frontier{};
  REQUIRE(short_frontier
              .initialize_with_frontier(arena, sizeof(arena), metadata,
                                        sizeof(metadata), frontier,
                                        allocator::frontier_size - 1)
              .error() == x::cdra_errc::insufficient_frontier);
  REQUIRE(unchanged());
  allocator misaligned_frontier{};
  REQUIRE(misaligned_frontier
              .initialize_with_frontier(arena, sizeof(arena), metadata,
                                        sizeof(metadata), frontier + 1,
                                        allocator::frontier_size)
              .error() == x::cdra_errc::invalid_alignment);
  REQUIRE(unchanged());
  allocator arena_overlap{};
  REQUIRE(arena_overlap
              .initialize_with_frontier(arena, sizeof(arena), metadata,
                                        sizeof(metadata), arena,
                                        allocator::frontier_size)
              .error() == x::cdra_errc::region_overlap);
  REQUIRE(unchanged());
  allocator metadata_overlap{};
  REQUIRE(metadata_overlap
              .initialize_with_frontier(arena, sizeof(arena), metadata,
                                        sizeof(metadata), metadata,
                                        allocator::frontier_size)
              .error() == x::cdra_errc::region_overlap);
  REQUIRE(unchanged());
  allocator initialized_once{};
  REQUIRE(initialized_once.initialize_with_frontier(
      arena, sizeof(arena), metadata, sizeof(metadata), frontier,
      allocator::frontier_size));
  unsigned char initialized_metadata[sizeof(metadata)]{};
  unsigned char initialized_frontier[sizeof(frontier)]{};
  ::memcpy(initialized_metadata, metadata, sizeof(metadata));
  ::memcpy(initialized_frontier, frontier, sizeof(frontier));
  REQUIRE(initialized_once
              .initialize_with_frontier(arena, sizeof(arena), metadata,
                                        sizeof(metadata), frontier,
                                        allocator::frontier_size)
              .error() == x::cdra_errc::invalid_region);
  REQUIRE(::memcmp(metadata, initialized_metadata, sizeof(metadata)) == 0);
  REQUIRE(::memcmp(frontier, initialized_frontier, sizeof(frontier)) == 0);
  ::memcpy(metadata, metadata_sentinel, sizeof(metadata));
  ::memcpy(frontier, frontier_sentinel, sizeof(frontier));
  auto high = static_cast<m::uintptr_t>(-1) &
              ~static_cast<m::uintptr_t>(allocator::frontier_alignment - 1);
  allocator overflow{};
  REQUIRE(overflow
              .initialize_with_frontier(
                  arena, sizeof(arena), metadata, sizeof(metadata),
                  reinterpret_cast<void*>(high), allocator::frontier_size)
              .error() == x::cdra_errc::arithmetic_overflow);
  REQUIRE(unchanged());

  x::cdra_region_id directory[2]{};
  auto before = indexed.allocator.snapshot();
  REQUIRE(indexed.allocator
              .try_acquire_composite(
                  1, reinterpret_cast<x::cdra_region_id*>(indexed.frontier), 1)
              .error() == x::cdra_errc::region_overlap);
  auto after = indexed.allocator.snapshot();
  REQUIRE(before.free_bytes == after.free_bytes &&
          before.unavailable_bytes == after.unavailable_bytes);
  auto complete = indexed.allocator.try_acquire_composite(1, directory, 2);
  REQUIRE(complete && indexed.allocator.release_composite(*complete));
  REQUIRE(frontier_matches_full(indexed, 0));
  return true;
}

static bool test_claim_release_promotion_and_corruption() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  fixture<allocator, true> value{};
  REQUIRE(value.ready);

  auto owner = value.allocator.try_claim_exact({0, 0});
  auto blocker = value.allocator.try_claim_exact({0, 1});
  REQUIRE(owner && blocker);
  REQUIRE(frontier_matches_full(value, 2 * allocator::leaf_size));
  REQUIRE(value.allocator.release(*blocker));
  REQUIRE(frontier_matches_full(value, allocator::leaf_size));
  auto* saved = owner->data;
  REQUIRE(value.allocator.try_expand_right(*owner));
  REQUIRE(owner->data == saved && (owner->id == x::cdra_region_id{1, 0}));
  REQUIRE(frontier_matches_full(value, 2 * allocator::leaf_size));
  REQUIRE(value.allocator.try_expand_right(*owner));
  REQUIRE(value.allocator.try_expand_right(*owner));
  REQUIRE(owner->data == saved && (owner->id == x::cdra_region_id{3, 0}));
  REQUIRE(frontier_matches_full(value, allocator::arena_size));
  REQUIRE(value.allocator.release(*owner));
  REQUIRE(frontier_matches_full(value, 0));

  auto reservation = value.allocator.try_acquire(
      {0, 0, 0, x::cdra_placement::reserve_declared_right_growth, 2});
  REQUIRE(reservation && reservation->has_growth_reservation);
  auto summary_before = value.allocator.try_frontier_snapshot();
  REQUIRE(summary_before);
  REQUIRE(value.allocator.try_expand_right(*reservation));
  REQUIRE(value.allocator.try_expand_right(*reservation));
  auto summary_after = value.allocator.try_frontier_snapshot();
  REQUIRE(summary_after &&
          summary_before->free_bytes == summary_after->free_bytes &&
          summary_before->free_nodes == summary_after->free_nodes);
  REQUIRE(value.allocator.release(*reservation));
  REQUIRE(frontier_matches_full(value, 0));

  auto work = value.allocator.snapshot();
  REQUIRE(work.exact_claim_attempts == 2 && work.exact_claim_successes == 2);
  REQUIRE(work.claim_preflight_nodes != 0 && work.claim_commit_nodes != 0);
  REQUIRE(work.release_parent_nodes != 0 &&
          work.ownership_validation_nodes != 0);
  REQUIRE(work.split_operations != 0 && work.coalesce_operations != 0);
  REQUIRE(work.frontier_queries != 0 && work.frontier_order_reads != 0);
  REQUIRE(work.full_validation_state_reads != 0 &&
          work.frontier_bytes == allocator::frontier_size);

  value.frontier[allocator::height] = 0;
  REQUIRE(!value.allocator.debug_validate_state());
  auto corrupt_full = value.allocator.snapshot();
  REQUIRE(!corrupt_full.frontier_consistent);
  value.frontier[allocator::height] = 2;
  REQUIRE(value.allocator.try_frontier_snapshot().error() ==
          x::cdra_errc::corrupt_state);
  value.frontier[allocator::height] = 1;
  REQUIRE(frontier_matches_full(value, 0));
  return true;
}

static bool test_exhaustive_composite_differential() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  for (unsigned mask = 0; mask < 256; ++mask) {
    fixture<allocator, false> legacy{};
    fixture<allocator, true> indexed{};
    REQUIRE(legacy.ready && indexed.ready);
    x::cdra_region legacy_claims[allocator::leaf_count]{};
    x::cdra_region indexed_claims[allocator::leaf_count]{};
    m::size_t claim_count = 0;
    for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf) {
      if ((mask & (1u << leaf)) == 0) continue;
      auto lhs = legacy.allocator.try_claim_exact({0, leaf});
      auto rhs = indexed.allocator.try_claim_exact({0, leaf});
      REQUIRE(lhs && rhs && same_region(legacy, indexed, *lhs, *rhs));
      legacy_claims[claim_count] = *lhs;
      indexed_claims[claim_count] = *rhs;
      ++claim_count;
    }
    REQUIRE(::memcmp(legacy.metadata, indexed.metadata,
                     allocator::metadata_size) == 0);
    REQUIRE(frontier_matches_full(
        indexed, static_cast<m::size_t>(__builtin_popcount(mask)) *
                     allocator::leaf_size));

    for (m::size_t leaves = 1; leaves <= allocator::leaf_count; ++leaves) {
      auto lhs_count = legacy.allocator.try_composite_segment_count(leaves);
      auto rhs_count = indexed.allocator.try_composite_segment_count(leaves);
      REQUIRE(static_cast<bool>(lhs_count) == static_cast<bool>(rhs_count));
      if (lhs_count)
        REQUIRE(*lhs_count == *rhs_count);
      else
        REQUIRE(lhs_count.error() == rhs_count.error());

      unsigned char legacy_before[allocator::metadata_size]{};
      unsigned char indexed_before[allocator::metadata_size]{};
      m::size_t frontier_before[allocator::frontier_count]{};
      ::memcpy(legacy_before, legacy.metadata, sizeof(legacy_before));
      ::memcpy(indexed_before, indexed.metadata, sizeof(indexed_before));
      ::memcpy(frontier_before, indexed.frontier, sizeof(frontier_before));
      x::cdra_region_id lhs_directory[allocator::leaf_count]{};
      x::cdra_region_id rhs_directory[allocator::leaf_count]{};
      auto lhs = legacy.allocator.try_acquire_composite(leaves, lhs_directory,
                                                        allocator::leaf_count);
      auto rhs = indexed.allocator.try_acquire_composite(leaves, rhs_directory,
                                                         allocator::leaf_count);
      REQUIRE(static_cast<bool>(lhs) == static_cast<bool>(rhs));
      if (!lhs) {
        REQUIRE(lhs.error() == rhs.error());
      } else {
        REQUIRE(lhs->segment_count == rhs->segment_count &&
                lhs->leaf_count == rhs->leaf_count);
        REQUIRE(::memcmp(lhs_directory, rhs_directory,
                         lhs->segment_count * sizeof(x::cdra_region_id)) == 0);
        for (m::size_t segment = 0; segment < lhs->segment_count; ++segment) {
          auto lhs_region = legacy.allocator.composite_segment(*lhs, segment);
          auto rhs_region = indexed.allocator.composite_segment(*rhs, segment);
          REQUIRE(lhs_region && rhs_region &&
                  same_region(legacy, indexed, *lhs_region, *rhs_region));
        }
        REQUIRE(legacy.allocator.release_composite(*lhs));
        REQUIRE(indexed.allocator.release_composite(*rhs));
      }
      REQUIRE(::memcmp(legacy.metadata, legacy_before, sizeof(legacy_before)) ==
              0);
      REQUIRE(::memcmp(indexed.metadata, indexed_before,
                       sizeof(indexed_before)) == 0);
      REQUIRE(::memcmp(indexed.frontier, frontier_before,
                       sizeof(frontier_before)) == 0);
    }

    while (claim_count != 0) {
      --claim_count;
      REQUIRE(legacy.allocator.release(legacy_claims[claim_count]));
      REQUIRE(indexed.allocator.release(indexed_claims[claim_count]));
    }
    REQUIRE(::memcmp(legacy.metadata, indexed.metadata,
                     allocator::metadata_size) == 0);
    REQUIRE(frontier_matches_full(indexed, 0));
  }
  return true;
}

static bool test_fragmented_pruning_and_transactionality() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<16, 8>;
  fixture<allocator, false> legacy{};
  fixture<allocator, true> indexed{};
  REQUIRE(legacy.ready && indexed.ready);
  x::cdra_region lhs_blockers[allocator::leaf_count]{};
  x::cdra_region rhs_blockers[allocator::leaf_count]{};
  m::size_t blocker_count = 0;

  // Preserve two separated four-leaf envelopes; occupy every other leaf.
  for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf) {
    if (leaf < 4 || (leaf >= 8 && leaf < 12)) continue;
    auto lhs = legacy.allocator.try_claim_exact({0, leaf});
    auto rhs = indexed.allocator.try_claim_exact({0, leaf});
    REQUIRE(lhs && rhs);
    lhs_blockers[blocker_count] = *lhs;
    rhs_blockers[blocker_count] = *rhs;
    ++blocker_count;
  }
  auto before = indexed.allocator.snapshot();
  auto lhs_count = legacy.allocator.try_composite_segment_count(6);
  auto rhs_count = indexed.allocator.try_composite_segment_count(6);
  REQUIRE(lhs_count && rhs_count && *lhs_count == 2 && *rhs_count == 2);
  auto planned = indexed.allocator.snapshot();
  REQUIRE(planned.frontier_skipped_orders > before.frontier_skipped_orders);

  x::cdra_region_id lhs_directory[2]{};
  x::cdra_region_id rhs_directory[2]{};
  auto lhs = legacy.allocator.try_acquire_composite(6, lhs_directory, 2);
  auto rhs = indexed.allocator.try_acquire_composite(6, rhs_directory, 2);
  REQUIRE(lhs && rhs && lhs->segment_count == 2 && rhs->segment_count == 2);
  REQUIRE(::memcmp(lhs_directory, rhs_directory, sizeof(lhs_directory)) == 0);
  REQUIRE(legacy.allocator.release_composite(*lhs));
  REQUIRE(indexed.allocator.release_composite(*rhs));

  unsigned char metadata_before[allocator::metadata_size]{};
  m::size_t frontier_before[allocator::frontier_count]{};
  ::memcpy(metadata_before, indexed.metadata, sizeof(metadata_before));
  ::memcpy(frontier_before, indexed.frontier, sizeof(frontier_before));
  x::cdra_region_id tight[1]{{77, 99}};
  REQUIRE(indexed.allocator.try_acquire_composite(6, tight, 1).error() ==
          x::cdra_errc::insufficient_directory);
  REQUIRE((tight[0] == x::cdra_region_id{77, 99}));
  REQUIRE(::memcmp(metadata_before, indexed.metadata,
                   sizeof(metadata_before)) == 0);
  REQUIRE(::memcmp(frontier_before, indexed.frontier,
                   sizeof(frontier_before)) == 0);

  auto rejected_before = indexed.allocator.snapshot();
  REQUIRE(indexed.allocator.try_composite_segment_count(9).error() ==
          x::cdra_errc::capacity_exhausted);
  auto rejected_after = indexed.allocator.snapshot();
  REQUIRE(rejected_after.frontier_capacity_rejections >
          rejected_before.frontier_capacity_rejections);
  REQUIRE(rejected_after.composite_envelope_visited_nodes ==
          rejected_before.composite_envelope_visited_nodes);
  REQUIRE(rejected_after.composite_fallback_visited_nodes ==
          rejected_before.composite_fallback_visited_nodes);

  while (blocker_count != 0) {
    --blocker_count;
    REQUIRE(legacy.allocator.release(lhs_blockers[blocker_count]));
    REQUIRE(indexed.allocator.release(rhs_blockers[blocker_count]));
  }
  REQUIRE(frontier_matches_full(indexed, 0));
  return true;
}

static uint64_t random_next(uint64_t& state) noexcept {
  state ^= state << 7;
  state ^= state >> 9;
  state ^= state << 8;
  return state;
}

static bool test_randomized_differential_trace() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<14, 8>;
  fixture<allocator, false> legacy{};
  fixture<allocator, true> indexed{};
  REQUIRE(legacy.ready && indexed.ready && allocator::leaf_count == 64);
  x::cdra_region lhs_live[64]{};
  x::cdra_region rhs_live[64]{};
  m::size_t live_count = 0;
  uint64_t occupied = 0;
  uint64_t random = 0x8d26f3a94b175ce1ULL;

  for (m::size_t step = 0; step < 5000; ++step) {
    auto choice = random_next(random) % 100;
    if (choice < 35 && live_count < 64) {
      unsigned order = static_cast<unsigned>(random_next(random) % 4);
      auto nodes = m::size_t{1} << (allocator::height - order);
      x::cdra_region_id id{order,
                           static_cast<m::size_t>(random_next(random) % nodes)};
      auto mask = region_mask<allocator>(id);
      bool expected = (occupied & mask) == 0;
      auto lhs = legacy.allocator.try_claim_exact(id);
      auto rhs = indexed.allocator.try_claim_exact(id);
      REQUIRE(static_cast<bool>(lhs) == expected &&
              static_cast<bool>(rhs) == expected);
      if (expected) {
        REQUIRE(same_region(legacy, indexed, *lhs, *rhs));
        lhs_live[live_count] = *lhs;
        rhs_live[live_count] = *rhs;
        ++live_count;
        occupied |= mask;
      } else {
        REQUIRE(lhs.error() == rhs.error());
      }
    } else if (choice < 58 && live_count != 0) {
      auto selected = static_cast<m::size_t>(random_next(random) % live_count);
      occupied &= ~region_mask<allocator>(lhs_live[selected].reservation);
      REQUIRE(legacy.allocator.release(lhs_live[selected]));
      REQUIRE(indexed.allocator.release(rhs_live[selected]));
      --live_count;
      lhs_live[selected] = lhs_live[live_count];
      rhs_live[selected] = rhs_live[live_count];
    } else if (choice < 75 && live_count < 64) {
      auto min_order = static_cast<unsigned>(random_next(random) % 4);
      auto preferred_order =
          min_order +
          static_cast<unsigned>(random_next(random) %
                                (allocator::height + 1 - min_order));
      auto max_order =
          preferred_order +
          static_cast<unsigned>(random_next(random) %
                                (allocator::height + 1 - preferred_order));
      auto placement_choice = random_next(random) % 3;
      auto placement = placement_choice == 0
                           ? x::cdra_placement::pack_for_coalescing
                       : placement_choice == 1
                           ? x::cdra_placement::preserve_right_growth
                           : x::cdra_placement::reserve_declared_right_growth;
      auto growth_order = x::cdra_no_growth_order;
      if (placement == x::cdra_placement::reserve_declared_right_growth)
        growth_order =
            preferred_order +
            static_cast<unsigned>(random_next(random) %
                                  (allocator::height + 1 - preferred_order));
      x::cdra_request request{min_order, preferred_order, max_order, placement,
                              growth_order};
      auto lhs = legacy.allocator.try_acquire(request);
      auto rhs = indexed.allocator.try_acquire(request);
      REQUIRE(static_cast<bool>(lhs) == static_cast<bool>(rhs));
      if (lhs) {
        REQUIRE(same_region(legacy, indexed, *lhs, *rhs));
        auto mask = region_mask<allocator>(lhs->reservation);
        REQUIRE((occupied & mask) == 0);
        occupied |= mask;
        lhs_live[live_count] = *lhs;
        rhs_live[live_count] = *rhs;
        ++live_count;
      } else {
        REQUIRE(lhs.error() == rhs.error());
      }
    } else if (choice < 87 && live_count != 0) {
      auto selected = static_cast<m::size_t>(random_next(random) % live_count);
      auto before = lhs_live[selected];
      auto lhs = legacy.allocator.try_expand_right(lhs_live[selected]);
      auto rhs = indexed.allocator.try_expand_right(rhs_live[selected]);
      REQUIRE(static_cast<bool>(lhs) == static_cast<bool>(rhs));
      if (lhs) {
        REQUIRE(same_region(legacy, indexed, lhs_live[selected],
                            rhs_live[selected]));
        occupied &= ~region_mask<allocator>(before.reservation);
        auto expanded = region_mask<allocator>(lhs_live[selected].reservation);
        REQUIRE((occupied & expanded) == 0);
        occupied |= expanded;
      } else {
        REQUIRE(lhs.error() == rhs.error());
      }
    } else {
      auto leaves = static_cast<m::size_t>(random_next(random) % 8) + 1;
      x::cdra_region_id lhs_directory[8]{};
      x::cdra_region_id rhs_directory[8]{};
      auto lhs_count = legacy.allocator.try_composite_segment_count(leaves);
      auto rhs_count = indexed.allocator.try_composite_segment_count(leaves);
      REQUIRE(static_cast<bool>(lhs_count) == static_cast<bool>(rhs_count));
      if (lhs_count)
        REQUIRE(*lhs_count == *rhs_count);
      else
        REQUIRE(lhs_count.error() == rhs_count.error());
      auto lhs =
          legacy.allocator.try_acquire_composite(leaves, lhs_directory, 8);
      auto rhs =
          indexed.allocator.try_acquire_composite(leaves, rhs_directory, 8);
      REQUIRE(static_cast<bool>(lhs) == static_cast<bool>(rhs));
      if (lhs) {
        REQUIRE(lhs->segment_count == rhs->segment_count);
        REQUIRE(::memcmp(lhs_directory, rhs_directory,
                         lhs->segment_count * sizeof(x::cdra_region_id)) == 0);
        uint64_t temporary = 0;
        for (m::size_t i = 0; i < lhs->segment_count; ++i) {
          auto mask = region_mask<allocator>(lhs_directory[i]);
          REQUIRE((occupied & mask) == 0 && (temporary & mask) == 0);
          temporary |= mask;
        }
        REQUIRE(legacy.allocator.release_composite(*lhs));
        REQUIRE(indexed.allocator.release_composite(*rhs));
      } else {
        REQUIRE(lhs.error() == rhs.error());
      }
    }

    REQUIRE(::memcmp(legacy.metadata, indexed.metadata,
                     allocator::metadata_size) == 0);
    REQUIRE(frontier_matches_full(
        indexed, static_cast<m::size_t>(__builtin_popcountll(occupied)) *
                     allocator::leaf_size));
  }

  while (live_count != 0) {
    --live_count;
    REQUIRE(legacy.allocator.release(lhs_live[live_count]));
    REQUIRE(indexed.allocator.release(rhs_live[live_count]));
  }
  REQUIRE(frontier_matches_full(indexed, 0));
  REQUIRE(::memcmp(legacy.metadata, indexed.metadata,
                   allocator::metadata_size) == 0);
  return true;
}

int main() {
  if (!test_resource_contract_and_initial_state() ||
      !test_claim_release_promotion_and_corruption() ||
      !test_exhaustive_composite_differential() ||
      !test_fragmented_pruning_and_transactionality() ||
      !test_randomized_differential_trace())
    return EXIT_FAILURE;
  puts(
      "PASS: CDRA frontier resources, differential topology, pruning, and "
      "randomized recovery");
  return EXIT_SUCCESS;
}
