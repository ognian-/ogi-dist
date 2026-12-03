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

template <class Allocator>
struct cdra_fixture {
  alignas(Allocator::leaf_size) m::byte arena[Allocator::arena_size]{};
  alignas(Allocator::metadata_alignment) unsigned char metadata
      [Allocator::metadata_size]{};
  Allocator allocator{};
  bool ready{};

  cdra_fixture() noexcept {
    ready = static_cast<bool>(
        allocator.initialize(arena, sizeof(arena), metadata, sizeof(metadata)));
  }
};

template <class Allocator>
static bool exact_region_geometry(const cdra_fixture<Allocator>& fixture,
                                  x::cdra_region region) noexcept {
  if (!Allocator::valid_node(region.id) ||
      !Allocator::valid_node(region.reservation) ||
      region.reservation.order < region.id.order)
    return false;
  auto expected_size = Allocator::capacity_for_order(region.id.order);
  auto expected_reserved =
      Allocator::capacity_for_order(region.reservation.order);
  auto offset = static_cast<m::size_t>(region.data - fixture.arena);
  auto expected_offset =
      (region.id.index << region.id.order) * Allocator::leaf_size;
  auto reserved_offset =
      (region.reservation.index << region.reservation.order) *
      Allocator::leaf_size;
  return region.size == expected_size && offset == expected_offset &&
         region.reserved_size == expected_reserved &&
         expected_offset == reserved_offset && offset % expected_size == 0 &&
         offset + region.size <= Allocator::arena_size;
}

template <class Allocator>
static bool metadata_equals(const cdra_fixture<Allocator>& fixture,
                            const unsigned char* expected) noexcept {
  return ::memcmp(fixture.metadata, expected, Allocator::metadata_size) == 0;
}

static bool test_requirements_construction_and_geometry() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  static_assert(allocator::height == 3);
  static_assert(allocator::arena_size == 2048);
  static_assert(allocator::leaf_size == 256);
  static_assert(allocator::leaf_count == 8);
  static_assert(allocator::node_count == 15);
  static_assert(allocator::metadata_size == 8);

  constexpr auto requirements = allocator::requirements();
  static_assert(requirements.backing_bytes == allocator::metadata_size);
  static_assert(requirements.metadata_bytes == allocator::metadata_size);
  static_assert(requirements.object_count == allocator::node_count);
  static_assert(requirements.slot_count == allocator::node_count);
  static_assert(requirements.alignment == allocator::metadata_alignment);
  static_assert(requirements.bound == m::resource_bound::exact);

  constexpr auto directory_requirements =
      allocator::composite_directory_requirements(4);
  static_assert(directory_requirements);
  static_assert(directory_requirements->backing_bytes ==
                sizeof(x::cdra_region_id) * 4);
  static_assert(directory_requirements->metadata_bytes ==
                sizeof(x::cdra_region_id) * 4);
  static_assert(directory_requirements->object_count == 4);
  static_assert(directory_requirements->slot_count == 4);
  static_assert(directory_requirements->alignment ==
                alignof(x::cdra_region_id));
  static_assert(directory_requirements->bound == m::resource_bound::exact);
  constexpr auto empty_directory =
      allocator::composite_directory_requirements(0);
  static_assert(empty_directory && empty_directory->backing_bytes == 0);
  constexpr auto overflow_directory =
      allocator::composite_directory_requirements(static_cast<m::size_t>(-1));
  static_assert(!overflow_directory);
  static_assert(overflow_directory.error() ==
                m::resource_errc::arithmetic_overflow);
  constexpr auto worst = allocator::composite_worst_case_segments(7);
  static_assert(worst && *worst == 7);
  static_assert(!allocator::composite_worst_case_segments(0));
  static_assert(!allocator::composite_worst_case_segments(9));

  alignas(allocator::leaf_size) m::byte arena[allocator::arena_size]{};
  alignas(allocator::metadata_alignment) unsigned char
      metadata[allocator::metadata_size]{};

  allocator uninitialized{};
  REQUIRE(!uninitialized.initialized());
  REQUIRE(uninitialized.address_of({0, 0}).error() ==
          x::cdra_errc::invalid_region);
  REQUIRE(uninitialized.try_claim_exact({0, 0}).error() ==
          x::cdra_errc::invalid_region);
  x::cdra_region_id uninitialized_directory[2]{};
  REQUIRE(uninitialized.try_composite_segment_count(1).error() ==
          x::cdra_errc::invalid_region);
  REQUIRE(uninitialized.try_acquire_composite(1, uninitialized_directory, 2)
              .error() == x::cdra_errc::invalid_region);
  x::cdra_composite_region uninitialized_composite{uninitialized_directory, 1,
                                                   2, 1, allocator::leaf_size};
  REQUIRE(uninitialized.composite_segment(uninitialized_composite, 0).error() ==
          x::cdra_errc::invalid_region);
  REQUIRE(uninitialized.release_composite(uninitialized_composite).error() ==
          x::cdra_errc::invalid_region);
  REQUIRE(!uninitialized.debug_validate_state());

  allocator null_arena{};
  REQUIRE(
      null_arena.initialize(nullptr, sizeof(arena), metadata, sizeof(metadata))
          .error() == x::cdra_errc::invalid_region);
  allocator null_metadata{};
  REQUIRE(
      null_metadata.initialize(arena, sizeof(arena), nullptr, sizeof(metadata))
          .error() == x::cdra_errc::invalid_region);
  allocator bad_arena_alignment{};
  REQUIRE(
      bad_arena_alignment
          .initialize(arena + 1, sizeof(arena) - 1, metadata, sizeof(metadata))
          .error() == x::cdra_errc::invalid_alignment);
  allocator bad_metadata_alignment{};
  REQUIRE(
      bad_metadata_alignment
          .initialize(arena, sizeof(arena), metadata + 1, sizeof(metadata) - 1)
          .error() == x::cdra_errc::invalid_alignment);
  allocator short_arena{};
  REQUIRE(
      short_arena.initialize(arena, 0, metadata, sizeof(metadata)).error() ==
      x::cdra_errc::invalid_region);
  allocator one_short_arena{};
  REQUIRE(one_short_arena
              .initialize(arena, sizeof(arena) - 1, metadata, sizeof(metadata))
              .error() == x::cdra_errc::invalid_region);
  allocator short_metadata{};
  REQUIRE(short_metadata
              .initialize(arena, sizeof(arena), metadata, sizeof(metadata) - 1)
              .error() == x::cdra_errc::insufficient_metadata);

  allocator overlap{};
  REQUIRE(
      overlap
          .initialize(arena, sizeof(arena), arena + 8, allocator::metadata_size)
          .error() == x::cdra_errc::region_overlap);

  auto maximum = static_cast<m::uintptr_t>(-1);
  auto high_arena_value =
      maximum & ~static_cast<m::uintptr_t>(allocator::leaf_size - 1);
  allocator arena_overflow{};
  REQUIRE(arena_overflow
              .initialize(reinterpret_cast<m::byte*>(high_arena_value),
                          allocator::arena_size, metadata, sizeof(metadata))
              .error() == x::cdra_errc::arithmetic_overflow);
  auto high_metadata_value =
      maximum & ~static_cast<m::uintptr_t>(allocator::metadata_alignment - 1);
  allocator metadata_overflow{};
  REQUIRE(metadata_overflow
              .initialize(arena, sizeof(arena),
                          reinterpret_cast<void*>(high_metadata_value),
                          sizeof(metadata))
              .error() == x::cdra_errc::arithmetic_overflow);

  cdra_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  REQUIRE(fixture.allocator.initialized());
  REQUIRE(fixture.allocator.debug_validate_state());
  REQUIRE(fixture.allocator
              .initialize(fixture.arena, sizeof(fixture.arena),
                          fixture.metadata, sizeof(fixture.metadata))
              .error() == x::cdra_errc::invalid_region);

  auto initial = fixture.allocator.snapshot();
  REQUIRE(initial.arena_bytes == allocator::arena_size);
  REQUIRE(initial.leaf_bytes == allocator::leaf_size);
  REQUIRE(initial.metadata_bytes == allocator::metadata_size);
  REQUIRE(initial.free_bytes == allocator::arena_size);
  REQUIRE(initial.unavailable_bytes == 0);
  REQUIRE(initial.free_nodes == 1);
  REQUIRE(initial.full_nodes == 0);
  REQUIRE(initial.split_nodes == 0);
  REQUIRE(initial.has_free_region);
  REQUIRE(initial.largest_free_order == allocator::height);

  for (unsigned order = 0; order <= allocator::height; ++order) {
    auto nodes = m::size_t{1} << (allocator::height - order);
    REQUIRE(allocator::capacity_for_order(order) ==
            (allocator::leaf_size << order));
    for (m::size_t index = 0; index < nodes; ++index) {
      x::cdra_region_id id{order, index};
      REQUIRE(allocator::valid_node(id));
      auto capacity = fixture.allocator.capacity_of(id);
      auto address = fixture.allocator.address_of(id);
      REQUIRE(capacity && address);
      REQUIRE(*capacity == allocator::capacity_for_order(order));
      REQUIRE(*address ==
              fixture.arena + index * allocator::capacity_for_order(order));
      if (order < allocator::height) {
        auto parent = allocator::parent_of(id);
        auto buddy = allocator::buddy_of(id);
        REQUIRE(parent && buddy);
        REQUIRE(parent->order == order + 1 && parent->index == index / 2);
        REQUIRE(buddy->order == order && buddy->index == (index ^ 1));
      } else {
        REQUIRE(!allocator::parent_of(id));
        REQUIRE(!allocator::buddy_of(id));
      }
      if (order > 0) {
        auto left = allocator::left_child_of(id);
        auto right = allocator::right_child_of(id);
        REQUIRE(left && right);
        REQUIRE(left->order == order - 1 && left->index == index * 2);
        REQUIRE(right->order == order - 1 && right->index == index * 2 + 1);
      } else {
        REQUIRE(!allocator::left_child_of(id));
        REQUIRE(!allocator::right_child_of(id));
      }
    }
  }
  REQUIRE(!allocator::valid_node({allocator::height + 1, 0}));
  REQUIRE(!allocator::valid_node({0, allocator::leaf_count}));
  REQUIRE(allocator::capacity_for_order(allocator::height + 1) == 0);
  REQUIRE(fixture.allocator.capacity_of({0, allocator::leaf_count}).error() ==
          x::cdra_errc::invalid_node);
  REQUIRE(fixture.allocator.address_of({0, allocator::leaf_count}).error() ==
          x::cdra_errc::invalid_node);
  return true;
}

static bool test_exact_release_expansion_and_payloads() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  cdra_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  unsigned char empty[allocator::metadata_size]{};
  REQUIRE(metadata_equals(fixture, empty));

  auto exact = fixture.allocator.try_claim_exact({1, 1});
  REQUIRE(exact && exact_region_geometry(fixture, *exact));
  REQUIRE(exact->data == fixture.arena + 2 * allocator::leaf_size);
  unsigned char before_failure[allocator::metadata_size]{};
  ::memcpy(before_failure, fixture.metadata, sizeof(before_failure));
  REQUIRE(fixture.allocator.try_claim_exact({1, 1}).error() ==
          x::cdra_errc::topology_unavailable);
  REQUIRE(metadata_equals(fixture, before_failure));
  REQUIRE(fixture.allocator.try_claim_exact({0, 2}).error() ==
          x::cdra_errc::topology_unavailable);
  REQUIRE(metadata_equals(fixture, before_failure));

  auto disjoint = fixture.allocator.try_claim_exact({0, 0});
  REQUIRE(disjoint && exact_region_geometry(fixture, *disjoint));
  auto forged = *disjoint;
  forged.data += 1;
  ::memcpy(before_failure, fixture.metadata, sizeof(before_failure));
  REQUIRE(fixture.allocator.release(forged).error() ==
          x::cdra_errc::invalid_release);
  REQUIRE(metadata_equals(fixture, before_failure));
  forged = *disjoint;
  --forged.size;
  REQUIRE(fixture.allocator.release(forged).error() ==
          x::cdra_errc::invalid_release);
  REQUIRE(metadata_equals(fixture, before_failure));

  REQUIRE(fixture.allocator.release(*disjoint));
  REQUIRE(fixture.allocator.release(*disjoint).error() ==
          x::cdra_errc::invalid_release);
  REQUIRE(fixture.allocator.release(*exact));
  REQUIRE(metadata_equals(fixture, empty));

  auto owner = fixture.allocator.try_claim_exact({0, 0});
  auto blocker = fixture.allocator.try_claim_exact({0, 1});
  REQUIRE(owner && blocker);
  auto* saved_pointer = owner->data + 37;
  owner->data[0] = m::byte{0x31};
  owner->data[37] = m::byte{0x7d};
  owner->data[allocator::leaf_size - 1] = m::byte{0x55};
  auto owner_before = *owner;
  ::memcpy(before_failure, fixture.metadata, sizeof(before_failure));
  REQUIRE(fixture.allocator.try_expand_right(*owner).error() ==
          x::cdra_errc::topology_unavailable);
  REQUIRE(owner->id == owner_before.id && owner->data == owner_before.data &&
          owner->size == owner_before.size);
  REQUIRE(metadata_equals(fixture, before_failure));
  REQUIRE(fixture.allocator.release(*blocker));
  REQUIRE(fixture.allocator.try_expand_right(*owner));
  REQUIRE((owner->id == x::cdra_region_id{1, 0}));
  REQUIRE(owner->data == owner_before.data && owner->size == 512);
  REQUIRE(saved_pointer == owner->data + 37);
  REQUIRE(owner->data[0] == m::byte{0x31});
  REQUIRE(*saved_pointer == m::byte{0x7d});
  REQUIRE(owner->data[allocator::leaf_size - 1] == m::byte{0x55});

  auto old_data = owner->data;
  REQUIRE(fixture.allocator.try_expand_right(*owner));
  REQUIRE((owner->id == x::cdra_region_id{2, 0}));
  REQUIRE(owner->data == old_data && owner->size == 1024);
  REQUIRE(*saved_pointer == m::byte{0x7d});
  REQUIRE(fixture.allocator.try_expand_right(*owner));
  REQUIRE((owner->id == x::cdra_region_id{3, 0}));
  REQUIRE(owner->data == old_data && owner->size == allocator::arena_size);
  ::memcpy(before_failure, fixture.metadata, sizeof(before_failure));
  REQUIRE(fixture.allocator.try_expand_right(*owner).error() ==
          x::cdra_errc::cannot_expand);
  REQUIRE(metadata_equals(fixture, before_failure));
  REQUIRE(fixture.allocator.release(*owner));
  REQUIRE(metadata_equals(fixture, empty));

  auto right_child = fixture.allocator.try_claim_exact({0, 1});
  REQUIRE(right_child);
  ::memcpy(before_failure, fixture.metadata, sizeof(before_failure));
  REQUIRE(fixture.allocator.try_expand_right(*right_child).error() ==
          x::cdra_errc::cannot_expand);
  REQUIRE(metadata_equals(fixture, before_failure));
  REQUIRE(fixture.allocator.release(*right_child));
  return true;
}

static bool test_placement_and_request_boundaries() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  {
    cdra_fixture<allocator> fixture{};
    auto first = fixture.allocator.try_acquire(
        {0, 0, 0, x::cdra_placement::pack_for_coalescing});
    auto second = fixture.allocator.try_acquire(
        {0, 0, 0, x::cdra_placement::pack_for_coalescing});
    REQUIRE(first && second);
    REQUIRE((first->id == x::cdra_region_id{0, 0}));
    REQUIRE((second->id == x::cdra_region_id{0, 1}));
  }
  {
    cdra_fixture<allocator> fixture{};
    auto first = fixture.allocator.try_acquire(
        {0, 0, 0, x::cdra_placement::preserve_right_growth});
    auto second = fixture.allocator.try_acquire(
        {0, 0, 0, x::cdra_placement::preserve_right_growth});
    auto third = fixture.allocator.try_acquire(
        {0, 0, 0, x::cdra_placement::preserve_right_growth});
    REQUIRE(first && second && third);
    REQUIRE((first->id == x::cdra_region_id{0, 0}));
    REQUIRE((second->id == x::cdra_region_id{0, 4}));
    REQUIRE((third->id == x::cdra_region_id{0, 2}));
  }
  {
    cdra_fixture<allocator> packed{};
    cdra_fixture<allocator> growth{};
    REQUIRE(packed.allocator.try_claim_exact({0, 0}));
    REQUIRE(growth.allocator.try_claim_exact({0, 0}));
    auto packed_order_one = packed.allocator.try_acquire(
        {1, 1, 1, x::cdra_placement::pack_for_coalescing});
    auto growth_order_one = growth.allocator.try_acquire(
        {1, 1, 1, x::cdra_placement::preserve_right_growth});
    REQUIRE(packed_order_one && growth_order_one);
    REQUIRE((packed_order_one->id == x::cdra_region_id{1, 1}));
    REQUIRE((growth_order_one->id == x::cdra_region_id{1, 2}));
  }

  cdra_fixture<allocator> invalid{};
  unsigned char unchanged[allocator::metadata_size]{};
  ::memcpy(unchanged, invalid.metadata, sizeof(unchanged));
  REQUIRE(invalid.allocator
              .try_acquire({2, 1, 2, x::cdra_placement::pack_for_coalescing})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(invalid.allocator
              .try_acquire({0, 2, 1, x::cdra_placement::pack_for_coalescing})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(invalid.allocator
              .try_acquire({0, 0, allocator::height + 1,
                            x::cdra_placement::pack_for_coalescing})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(invalid.allocator
              .try_acquire({0, 0, 0, static_cast<x::cdra_placement>(255)})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(invalid.allocator
              .try_acquire({0, 0, 0, x::cdra_placement::pack_for_coalescing, 1})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(
      invalid.allocator
          .try_acquire({0, 0, 0, x::cdra_placement::preserve_right_growth, 1})
          .error() == x::cdra_errc::invalid_request);
  REQUIRE(invalid.allocator
              .try_acquire(
                  {0, 0, 0, x::cdra_placement::reserve_declared_right_growth})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(
      invalid.allocator
          .try_acquire(
              {0, 2, 2, x::cdra_placement::reserve_declared_right_growth, 1})
          .error() == x::cdra_errc::invalid_request);
  REQUIRE(invalid.allocator
              .try_acquire({0, 0, 0,
                            x::cdra_placement::reserve_declared_right_growth,
                            allocator::height + 1})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(invalid.allocator
              .try_acquire_in({allocator::height + 1, 0},
                              {0, 0, 0, x::cdra_placement::pack_for_coalescing})
              .error() == x::cdra_errc::invalid_node);
  REQUIRE(invalid.allocator
              .try_acquire_in({1, 0},
                              {0, 0, 2, x::cdra_placement::pack_for_coalescing})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(invalid.allocator
              .try_acquire_in(
                  {1, 0}, {0, 0, 0,
                           x::cdra_placement::reserve_declared_right_growth, 2})
              .error() == x::cdra_errc::invalid_request);
  REQUIRE(metadata_equals(invalid, unchanged));
  return true;
}

static bool test_all_expansion_coordinates() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  unsigned char empty[allocator::metadata_size]{};
  for (unsigned order = 0; order < allocator::height; ++order) {
    auto nodes = m::size_t{1} << (allocator::height - order);
    for (m::size_t index = 0; index < nodes; ++index) {
      cdra_fixture<allocator> fixture{};
      auto owner = fixture.allocator.try_claim_exact({order, index});
      REQUIRE(owner);
      auto before = *owner;
      unsigned char metadata_before[allocator::metadata_size]{};
      ::memcpy(metadata_before, fixture.metadata, sizeof(metadata_before));
      auto expanded = fixture.allocator.try_expand_right(*owner);
      bool expected = (index & 1) == 0;
      REQUIRE(static_cast<bool>(expanded) == expected);
      if (expected) {
        REQUIRE(owner->id.order == order + 1);
        REQUIRE(owner->id.index == index / 2);
        REQUIRE(owner->data == before.data);
        REQUIRE(owner->size == before.size * 2);
        REQUIRE(fixture.allocator.release(*owner));
        REQUIRE(metadata_equals(fixture, empty));
      } else {
        REQUIRE(owner->id == before.id && owner->data == before.data &&
                owner->size == before.size);
        REQUIRE(metadata_equals(fixture, metadata_before));
        REQUIRE(fixture.allocator.release(*owner));
      }

      if ((index & 1) == 0) {
        cdra_fixture<allocator> blocked{};
        auto blocked_owner = blocked.allocator.try_claim_exact({order, index});
        auto buddy = blocked.allocator.try_claim_exact({order, index + 1});
        REQUIRE(blocked_owner && buddy);
        auto blocked_before = *blocked_owner;
        ::memcpy(metadata_before, blocked.metadata, sizeof(metadata_before));
        auto rejected = blocked.allocator.try_expand_right(*blocked_owner);
        REQUIRE(!rejected &&
                rejected.error() == x::cdra_errc::topology_unavailable);
        REQUIRE(blocked_owner->id == blocked_before.id &&
                blocked_owner->data == blocked_before.data &&
                blocked_owner->size == blocked_before.size);
        REQUIRE(metadata_equals(blocked, metadata_before));
        REQUIRE(blocked.allocator.release(*blocked_owner));
        REQUIRE(blocked.allocator.release(*buddy));
        REQUIRE(metadata_equals(blocked, empty));
      }
    }
  }
  return true;
}

static bool test_declared_growth_reservations() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  unsigned char empty[allocator::metadata_size]{};

  {
    cdra_fixture<allocator> fixture{};
    auto owner = fixture.allocator.try_acquire(
        {0, 0, 0, x::cdra_placement::reserve_declared_right_growth, 2});
    REQUIRE(owner && exact_region_geometry(fixture, *owner));
    REQUIRE((owner->id == x::cdra_region_id{0, 0}));
    REQUIRE((owner->reservation == x::cdra_region_id{2, 0}));
    REQUIRE(owner->size == allocator::leaf_size);
    REQUIRE(owner->reserved_size == allocator::leaf_size * 4);
    REQUIRE(owner->has_growth_reservation);
    auto reserved = fixture.allocator.snapshot();
    REQUIRE(reserved.unavailable_bytes == owner->reserved_size);

    owner->data[0] = m::byte{0x4a};
    owner->data[91] = m::byte{0x73};
    auto* saved = owner->data + 91;
    x::cdra_region scratch[4]{};
    for (m::size_t index = 0; index < 4; ++index) {
      auto acquired = fixture.allocator.try_acquire(
          {0, 0, 0, x::cdra_placement::pack_for_coalescing});
      REQUIRE(acquired);
      REQUIRE(acquired->id.index >= 4);
      scratch[index] = *acquired;
    }

    unsigned char before_growth[allocator::metadata_size]{};
    ::memcpy(before_growth, fixture.metadata, sizeof(before_growth));
    auto* base = owner->data;
    REQUIRE(fixture.allocator.try_expand_right(*owner));
    REQUIRE((owner->id == x::cdra_region_id{1, 0}));
    REQUIRE(owner->data == base && *saved == m::byte{0x73});
    REQUIRE(metadata_equals(fixture, before_growth));
    REQUIRE(fixture.allocator.try_expand_right(*owner));
    REQUIRE((owner->id == owner->reservation));
    REQUIRE(owner->size == owner->reserved_size);
    REQUIRE(owner->data[0] == m::byte{0x4a} && *saved == m::byte{0x73});
    REQUIRE(metadata_equals(fixture, before_growth));
    auto at_ceiling = *owner;
    REQUIRE(fixture.allocator.try_expand_right(*owner).error() ==
            x::cdra_errc::cannot_expand);
    REQUIRE(owner->id == at_ceiling.id && owner->data == at_ceiling.data &&
            owner->size == at_ceiling.size);
    REQUIRE(metadata_equals(fixture, before_growth));

    for (auto& region : scratch) REQUIRE(fixture.allocator.release(region));
    REQUIRE(fixture.allocator.release(*owner));
    REQUIRE(metadata_equals(fixture, empty));
  }

  // Every current/reservation pair and coordinate uses an exact caller-named
  // envelope. Promotions inside it do not mutate allocator metadata.
  for (unsigned growth = 0; growth <= allocator::height; ++growth) {
    auto reservations = m::size_t{1} << (allocator::height - growth);
    for (m::size_t index = 0; index < reservations; ++index) {
      for (unsigned current = 0; current <= growth; ++current) {
        cdra_fixture<allocator> fixture{};
        x::cdra_region_id envelope{growth, index};
        auto owner = fixture.allocator.try_acquire_in(
            envelope,
            {current, current, current,
             x::cdra_placement::reserve_declared_right_growth, growth});
        REQUIRE(owner && exact_region_geometry(fixture, *owner));
        REQUIRE(owner->reservation == envelope);
        REQUIRE(owner->id.order == current);
        REQUIRE(owner->id.index == index << (growth - current));
        unsigned char reserved_state[allocator::metadata_size]{};
        ::memcpy(reserved_state, fixture.metadata, sizeof(reserved_state));
        auto* base = owner->data;
        while (owner->id.order < growth) {
          REQUIRE(fixture.allocator.try_expand_right(*owner));
          REQUIRE(owner->data == base);
          REQUIRE(metadata_equals(fixture, reserved_state));
        }
        REQUIRE(fixture.allocator.release(*owner));
        REQUIRE(metadata_equals(fixture, empty));
      }
    }
  }

  // Releasing before consuming the budget still returns the whole corridor.
  {
    cdra_fixture<allocator> fixture{};
    auto owner = fixture.allocator.try_acquire_in(
        {2, 1}, {0, 0, 0, x::cdra_placement::reserve_declared_right_growth, 2});
    REQUIRE(owner && owner->id.index == 4);
    REQUIRE(fixture.allocator.release(*owner));
    REQUIRE(metadata_equals(fixture, empty));
  }

  // Stored descendants below a FULL ancestor are normalized FREE, but a
  // scoped search must not mistake them for authoritative availability.
  {
    cdra_fixture<allocator> fixture{};
    auto parent = fixture.allocator.try_claim_exact({2, 0});
    REQUIRE(parent);
    unsigned char before[allocator::metadata_size]{};
    ::memcpy(before, fixture.metadata, sizeof(before));
    auto nested = fixture.allocator.try_acquire_in(
        {1, 0}, {0, 0, 0, x::cdra_placement::pack_for_coalescing});
    REQUIRE(!nested && nested.error() == x::cdra_errc::topology_unavailable);
    REQUIRE(metadata_equals(fixture, before));
    REQUIRE(fixture.allocator.release(*parent));
    REQUIRE(metadata_equals(fixture, empty));
  }

  // Every caller-visible reservation field participates in token validation.
  {
    cdra_fixture<allocator> fixture{};
    auto owner = fixture.allocator.try_acquire(
        {0, 0, 0, x::cdra_placement::reserve_declared_right_growth, 2});
    REQUIRE(owner);
    unsigned char before[allocator::metadata_size]{};
    ::memcpy(before, fixture.metadata, sizeof(before));
    auto forged = *owner;
    forged.reservation.index = 1;
    REQUIRE(fixture.allocator.release(forged).error() ==
            x::cdra_errc::invalid_release);
    REQUIRE(metadata_equals(fixture, before));
    forged = *owner;
    --forged.reserved_size;
    REQUIRE(fixture.allocator.release(forged).error() ==
            x::cdra_errc::invalid_release);
    REQUIRE(metadata_equals(fixture, before));
    forged = *owner;
    forged.has_growth_reservation = false;
    REQUIRE(fixture.allocator.release(forged).error() ==
            x::cdra_errc::invalid_release);
    REQUIRE(metadata_equals(fixture, before));
    forged = *owner;
    ++forged.id.index;
    REQUIRE(fixture.allocator.release(forged).error() ==
            x::cdra_errc::invalid_release);
    REQUIRE(metadata_equals(fixture, before));
    REQUIRE(fixture.allocator.release(*owner));
    REQUIRE(metadata_equals(fixture, empty));
  }
  return true;
}

static bool leaves_are_free(uint64_t occupied, m::size_t base,
                            m::size_t count) noexcept {
  for (m::size_t leaf = base; leaf < base + count; ++leaf)
    if ((occupied & (uint64_t{1} << leaf)) != 0) return false;
  return true;
}

template <class Allocator>
static bool reference_acquire(uint64_t occupied, unsigned target_order,
                              x::cdra_placement placement,
                              x::cdra_region_id& result) noexcept {
  bool found = false;
  unsigned best_envelope_order = 0;
  m::size_t best_base = 0;
  for (unsigned envelope_order = target_order;
       envelope_order <= Allocator::height; ++envelope_order) {
    auto envelope_leaves = m::size_t{1} << envelope_order;
    for (m::size_t base = 0; base < Allocator::leaf_count;
         base += envelope_leaves) {
      if (!leaves_are_free(occupied, base, envelope_leaves)) continue;
      bool maximal = envelope_order == Allocator::height;
      if (!maximal) {
        auto parent_leaves = envelope_leaves * 2;
        auto parent_base = base & ~(parent_leaves - 1);
        maximal = !leaves_are_free(occupied, parent_base, parent_leaves);
      }
      if (!maximal) continue;
      if (!found) {
        found = true;
        best_envelope_order = envelope_order;
        best_base = base;
        continue;
      }
      bool better_order = placement == x::cdra_placement::pack_for_coalescing
                              ? envelope_order < best_envelope_order
                              : envelope_order > best_envelope_order;
      if (better_order ||
          (envelope_order == best_envelope_order && base < best_base)) {
        best_envelope_order = envelope_order;
        best_base = base;
      }
    }
  }
  if (!found) return false;
  result = {target_order, best_base >> target_order};
  return true;
}

template <class Allocator>
static bool reference_acquire_in(uint64_t occupied, unsigned target_order,
                                 x::cdra_placement placement,
                                 x::cdra_region_id scope,
                                 x::cdra_region_id& result) noexcept {
  auto scope_base = scope.index << scope.order;
  auto scope_end = scope_base + (m::size_t{1} << scope.order);
  bool found = false;
  unsigned best_envelope_order = 0;
  m::size_t best_base = 0;
  for (unsigned envelope_order = target_order; envelope_order <= scope.order;
       ++envelope_order) {
    auto envelope_leaves = m::size_t{1} << envelope_order;
    for (m::size_t base = scope_base; base < scope_end;
         base += envelope_leaves) {
      if (!leaves_are_free(occupied, base, envelope_leaves)) continue;
      bool maximal = envelope_order == scope.order;
      if (!maximal) {
        auto parent_leaves = envelope_leaves * 2;
        auto parent_base = base & ~(parent_leaves - 1);
        maximal = !leaves_are_free(occupied, parent_base, parent_leaves);
      }
      if (!maximal) continue;
      if (!found) {
        found = true;
        best_envelope_order = envelope_order;
        best_base = base;
        continue;
      }
      bool better_order = placement == x::cdra_placement::pack_for_coalescing
                              ? envelope_order < best_envelope_order
                              : envelope_order > best_envelope_order;
      if (better_order ||
          (envelope_order == best_envelope_order && base < best_base)) {
        best_envelope_order = envelope_order;
        best_base = base;
      }
    }
  }
  if (!found) return false;
  result = {target_order, best_base >> target_order};
  return true;
}

template <class Allocator>
static bool reference_request(uint64_t occupied, x::cdra_request request,
                              x::cdra_region_id& result) noexcept {
  for (unsigned order = request.preferred_order;; --order) {
    if (reference_acquire<Allocator>(occupied, order, request.placement,
                                     result))
      return true;
    if (order == request.min_order) break;
  }
  return false;
}

static m::size_t occupied_count(uint64_t occupied, m::size_t leaves) noexcept {
  m::size_t count = 0;
  for (m::size_t leaf = 0; leaf < leaves; ++leaf)
    if ((occupied & (uint64_t{1} << leaf)) != 0) ++count;
  return count;
}

static unsigned reference_floor_log2(m::size_t value) noexcept {
  unsigned order = 0;
  while (value > 1) {
    value >>= 1;
    ++order;
  }
  return order;
}

template <class Allocator>
static bool reference_composite(uint64_t occupied, m::size_t requested,
                                x::cdra_region_id* output,
                                m::size_t& output_count) noexcept {
  output_count = 0;
  if (requested == 0 || requested > Allocator::leaf_count ||
      occupied_count(occupied, Allocator::leaf_count) >
          Allocator::leaf_count - requested)
    return false;

  auto remaining = requested;
  auto target_order = reference_floor_log2(requested);
  if ((m::size_t{1} << target_order) != requested) ++target_order;
  for (unsigned order = target_order; order <= Allocator::height; ++order) {
    auto envelope_leaves = m::size_t{1} << order;
    for (m::size_t base = 0; base < Allocator::leaf_count;
         base += envelope_leaves) {
      if (!leaves_are_free(occupied, base, envelope_leaves)) continue;
      bool maximal = order == Allocator::height;
      if (!maximal) {
        auto parent_leaves = envelope_leaves * 2;
        auto parent_base = base & ~(parent_leaves - 1);
        maximal = !leaves_are_free(occupied, parent_base, parent_leaves);
      }
      if (!maximal) continue;
      auto cursor = base;
      while (remaining != 0) {
        auto piece_order = reference_floor_log2(remaining);
        output[output_count++] = {piece_order, cursor >> piece_order};
        auto piece_leaves = m::size_t{1} << piece_order;
        cursor += piece_leaves;
        remaining -= piece_leaves;
      }
      return true;
    }
  }

  for (unsigned order = 0; order <= Allocator::height && remaining != 0;
       ++order) {
    auto envelope_leaves = m::size_t{1} << order;
    for (m::size_t base = 0; base < Allocator::leaf_count && remaining != 0;
         base += envelope_leaves) {
      if (!leaves_are_free(occupied, base, envelope_leaves)) continue;
      bool maximal = order == Allocator::height;
      if (!maximal) {
        auto parent_leaves = envelope_leaves * 2;
        auto parent_base = base & ~(parent_leaves - 1);
        maximal = !leaves_are_free(occupied, parent_base, parent_leaves);
      }
      if (!maximal) continue;

      if (remaining >= envelope_leaves) {
        output[output_count++] = {order, base >> order};
        remaining -= envelope_leaves;
        continue;
      }
      auto cursor = base;
      while (remaining != 0) {
        auto piece_order = reference_floor_log2(remaining);
        output[output_count++] = {piece_order, cursor >> piece_order};
        auto piece_leaves = m::size_t{1} << piece_order;
        cursor += piece_leaves;
        remaining -= piece_leaves;
      }
    }
  }
  return remaining == 0;
}

static bool test_composite_boundaries_and_release() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  cdra_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region_id directory[allocator::leaf_count]{};
  unsigned char empty[allocator::metadata_size]{};

  REQUIRE(fixture.allocator.try_composite_segment_count(0).error() ==
          x::cdra_errc::invalid_request);
  REQUIRE(
      fixture.allocator.try_composite_segment_count(allocator::leaf_count + 1)
          .error() == x::cdra_errc::invalid_request);
  REQUIRE(fixture.allocator
              .try_acquire_composite(0, directory, allocator::leaf_count)
              .error() == x::cdra_errc::invalid_request);

  constexpr m::size_t root_counts[allocator::leaf_count] = {1, 1, 2, 1,
                                                            2, 2, 3, 1};
  for (m::size_t leaves = 1; leaves <= allocator::leaf_count; ++leaves) {
    auto count = fixture.allocator.try_composite_segment_count(leaves);
    REQUIRE(count && *count == root_counts[leaves - 1]);
  }

  unsigned char metadata_before[allocator::metadata_size]{};
  ::memcpy(metadata_before, fixture.metadata, sizeof(metadata_before));
  for (m::size_t i = 0; i < allocator::leaf_count; ++i)
    directory[i] = {99u, 100u + i};
  x::cdra_region_id directory_before[allocator::leaf_count]{};
  ::memcpy(directory_before, directory, sizeof(directory_before));

  REQUIRE(fixture.allocator.try_acquire_composite(3, directory, 1).error() ==
          x::cdra_errc::insufficient_directory);
  REQUIRE(metadata_equals(fixture, metadata_before));
  REQUIRE(::memcmp(directory, directory_before, sizeof(directory)) == 0);
  REQUIRE(fixture.allocator.try_acquire_composite(3, nullptr, 2).error() ==
          x::cdra_errc::insufficient_directory);
  REQUIRE(metadata_equals(fixture, metadata_before));

  alignas(x::cdra_region_id) unsigned char
      misaligned_storage[sizeof(x::cdra_region_id) * 3 + 1]{};
  auto* misaligned =
      reinterpret_cast<x::cdra_region_id*>(misaligned_storage + 1);
  REQUIRE(fixture.allocator.try_acquire_composite(3, misaligned, 2).error() ==
          x::cdra_errc::invalid_alignment);
  REQUIRE(fixture.allocator
              .try_acquire_composite(
                  3, reinterpret_cast<x::cdra_region_id*>(fixture.arena), 2)
              .error() == x::cdra_errc::region_overlap);
  REQUIRE(fixture.allocator
              .try_acquire_composite(
                  3, reinterpret_cast<x::cdra_region_id*>(fixture.metadata), 2)
              .error() == x::cdra_errc::region_overlap);
  REQUIRE(fixture.allocator
              .try_acquire_composite(
                  3, directory,
                  static_cast<m::size_t>(-1) / sizeof(x::cdra_region_id) + 1)
              .error() == x::cdra_errc::arithmetic_overflow);
  auto high = static_cast<m::uintptr_t>(-1) &
              ~static_cast<m::uintptr_t>(alignof(x::cdra_region_id) - 1);
  REQUIRE(fixture.allocator
              .try_acquire_composite(
                  3, reinterpret_cast<x::cdra_region_id*>(high), 2)
              .error() == x::cdra_errc::arithmetic_overflow);
  REQUIRE(metadata_equals(fixture, metadata_before));
  REQUIRE(::memcmp(directory, directory_before, sizeof(directory)) == 0);

  auto composite = fixture.allocator.try_acquire_composite(5, directory, 2);
  REQUIRE(composite);
  REQUIRE(composite->segments == directory);
  REQUIRE(composite->segment_count == 2 && composite->segment_capacity == 2);
  REQUIRE(composite->leaf_count == 5);
  REQUIRE(composite->size == 5 * allocator::leaf_size);
  REQUIRE((directory[0] == x::cdra_region_id{2, 0}));
  REQUIRE((directory[1] == x::cdra_region_id{0, 4}));
  REQUIRE(!fixture.allocator.composite_segment(*composite, 2));

  for (m::size_t i = 0; i < composite->segment_count; ++i) {
    auto segment = fixture.allocator.composite_segment(*composite, i);
    REQUIRE(segment && exact_region_geometry(fixture, *segment));
    auto marker = static_cast<unsigned char>(0x51u + i);
    segment->data[0] = static_cast<m::byte>(marker);
    segment->data[segment->size - 1] = static_cast<m::byte>(marker ^ 0xffu);
  }
  auto acquired_metadata = fixture.allocator.snapshot();
  REQUIRE(acquired_metadata.unavailable_bytes == 5 * allocator::leaf_size);
  REQUIRE(acquired_metadata.composite_successes == 1);
  REQUIRE(acquired_metadata.composite_segments == 2);
  REQUIRE(acquired_metadata.composite_visited_nodes != 0);
  REQUIRE(acquired_metadata.composite_rollbacks == 0);

  x::cdra_region_id owned_ids[2] = {directory[0], directory[1]};
  auto expect_rejected = [&](x::cdra_composite_region forged) noexcept {
    unsigned char before[allocator::metadata_size]{};
    ::memcpy(before, fixture.metadata, sizeof(before));
    auto result = fixture.allocator.release_composite(forged);
    return !result && result.error() == x::cdra_errc::invalid_release &&
           metadata_equals(fixture, before);
  };

  auto forged = *composite;
  forged.segment_count = 0;
  REQUIRE(expect_rejected(forged));
  forged = *composite;
  forged.segment_capacity = 1;
  REQUIRE(expect_rejected(forged));
  forged = *composite;
  forged.leaf_count = 4;
  REQUIRE(expect_rejected(forged));
  forged = *composite;
  --forged.size;
  REQUIRE(expect_rejected(forged));

  x::cdra_region_id forged_ids[2] = {owned_ids[0], owned_ids[1]};
  forged = *composite;
  forged.segments = forged_ids;
  forged_ids[0] = {allocator::height + 1, 0};
  REQUIRE(expect_rejected(forged));
  forged_ids[0] = owned_ids[0];
  forged_ids[1] = owned_ids[0];
  REQUIRE(expect_rejected(forged));
  forged_ids[1] = {0, 0};
  REQUIRE(expect_rejected(forged));
  forged_ids[0] = owned_ids[0];
  forged_ids[1] = owned_ids[1];
  forged.segment_count = 1;
  REQUIRE(expect_rejected(forged));

  auto stale = *composite;
  x::cdra_region_id stale_ids[2] = {owned_ids[0], owned_ids[1]};
  stale.segments = stale_ids;
  for (m::size_t i = 0; i < composite->segment_count; ++i) {
    auto segment = fixture.allocator.composite_segment(*composite, i);
    REQUIRE(segment);
    auto marker = static_cast<unsigned char>(0x51u + i);
    REQUIRE(static_cast<unsigned char>(segment->data[0]) == marker);
    REQUIRE(static_cast<unsigned char>(segment->data[segment->size - 1]) ==
            static_cast<unsigned char>(marker ^ 0xffu));
  }
  REQUIRE(fixture.allocator.release_composite(*composite));
  REQUIRE(!*composite);
  REQUIRE(directory[0] == x::cdra_region_id{});
  REQUIRE(directory[1] == x::cdra_region_id{});
  REQUIRE(metadata_equals(fixture, empty));
  REQUIRE(expect_rejected(stale));
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

static bool test_exhaustive_composite_states() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  constexpr m::size_t state_count = m::size_t{1} << allocator::leaf_count;

  for (m::size_t state = 0; state < state_count; ++state) {
    cdra_fixture<allocator> fixture{};
    x::cdra_region occupied_regions[allocator::leaf_count]{};
    for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf) {
      if ((state & (m::size_t{1} << leaf)) == 0) continue;
      auto claimed = fixture.allocator.try_claim_exact({0, leaf});
      REQUIRE(claimed);
      occupied_regions[leaf] = *claimed;
    }
    unsigned char original[allocator::metadata_size]{};
    ::memcpy(original, fixture.metadata, sizeof(original));

    for (m::size_t requested = 1; requested <= allocator::leaf_count;
         ++requested) {
      x::cdra_region_id expected_ids[allocator::leaf_count]{};
      m::size_t expected_count = 0;
      bool expected = reference_composite<allocator>(
          state, requested, expected_ids, expected_count);
      auto count = fixture.allocator.try_composite_segment_count(requested);
      REQUIRE(static_cast<bool>(count) == expected);
      if (!expected) {
        REQUIRE(count.error() == x::cdra_errc::capacity_exhausted);
        x::cdra_region_id rejected[allocator::leaf_count]{};
        auto acquired = fixture.allocator.try_acquire_composite(
            requested, rejected, allocator::leaf_count);
        REQUIRE(!acquired &&
                acquired.error() == x::cdra_errc::capacity_exhausted);
        REQUIRE(metadata_equals(fixture, original));
        continue;
      }
      REQUIRE(*count == expected_count && expected_count != 0);

      x::cdra_region_id directory[allocator::leaf_count]{};
      for (m::size_t i = 0; i < allocator::leaf_count; ++i)
        directory[i] = {91u, i + 17};
      x::cdra_region_id before[allocator::leaf_count]{};
      ::memcpy(before, directory, sizeof(before));
      auto too_tight = fixture.allocator.try_acquire_composite(
          requested, directory, expected_count - 1);
      REQUIRE(!too_tight &&
              too_tight.error() == x::cdra_errc::insufficient_directory);
      REQUIRE(metadata_equals(fixture, original));
      REQUIRE(::memcmp(directory, before, sizeof(directory)) == 0);

      auto acquired = fixture.allocator.try_acquire_composite(
          requested, directory, expected_count);
      REQUIRE(acquired);
      REQUIRE(acquired->segment_count == expected_count);
      REQUIRE(acquired->segment_capacity == expected_count);
      REQUIRE(acquired->leaf_count == requested);
      REQUIRE(acquired->size == requested * allocator::leaf_size);
      for (m::size_t i = 0; i < expected_count; ++i)
        REQUIRE(directory[i] == expected_ids[i]);

      m::size_t summed_leaves = 0;
      for (m::size_t i = 0; i < expected_count; ++i) {
        auto segment = fixture.allocator.composite_segment(*acquired, i);
        REQUIRE(segment && exact_region_geometry(fixture, *segment));
        summed_leaves += m::size_t{1} << segment->id.order;
        auto marker = static_cast<unsigned char>(state + requested + i);
        segment->data[0] = static_cast<m::byte>(marker);
        segment->data[segment->size - 1] = static_cast<m::byte>(marker ^ 0xa5u);
        auto begin = segment->id.index << segment->id.order;
        auto end = begin + (m::size_t{1} << segment->id.order);
        for (m::size_t j = 0; j < i; ++j) {
          auto prior = directory[j];
          auto prior_begin = prior.index << prior.order;
          auto prior_end = prior_begin + (m::size_t{1} << prior.order);
          REQUIRE(!(begin < prior_end && prior_begin < end));
        }
      }
      REQUIRE(summed_leaves == requested);
      for (m::size_t i = 0; i < expected_count; ++i) {
        auto segment = fixture.allocator.composite_segment(*acquired, i);
        REQUIRE(segment);
        auto marker = static_cast<unsigned char>(state + requested + i);
        REQUIRE(static_cast<unsigned char>(segment->data[0]) == marker);
        REQUIRE(static_cast<unsigned char>(segment->data[segment->size - 1]) ==
                static_cast<unsigned char>(marker ^ 0xa5u));
      }
      REQUIRE(fixture.allocator.release_composite(*acquired));
      REQUIRE(!*acquired);
      for (m::size_t i = 0; i < expected_count; ++i)
        REQUIRE(directory[i] == x::cdra_region_id{});
      REQUIRE(metadata_equals(fixture, original));
      REQUIRE(fixture.allocator.debug_validate_state());
    }

    for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf)
      if ((state & (m::size_t{1} << leaf)) != 0)
        REQUIRE(fixture.allocator.release(occupied_regions[leaf]));
    unsigned char empty[allocator::metadata_size]{};
    REQUIRE(metadata_equals(fixture, empty));
  }
  return true;
}

static bool test_exhaustive_small_states() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  constexpr m::size_t state_count = m::size_t{1} << allocator::leaf_count;

  for (m::size_t state = 0; state < state_count; ++state) {
    cdra_fixture<allocator> fixture{};
    REQUIRE(fixture.ready);
    x::cdra_region leaves[allocator::leaf_count]{};
    for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf) {
      if ((state & (m::size_t{1} << leaf)) == 0) continue;
      auto claimed = fixture.allocator.try_claim_exact({0, leaf});
      REQUIRE(claimed);
      leaves[leaf] = *claimed;
    }
    REQUIRE(fixture.allocator.debug_validate_state());
    auto snapshot = fixture.allocator.snapshot();
    REQUIRE(snapshot.unavailable_bytes ==
            occupied_count(state, allocator::leaf_count) *
                allocator::leaf_size);
    REQUIRE(snapshot.free_bytes + snapshot.unavailable_bytes ==
            allocator::arena_size);

    unsigned char original[allocator::metadata_size]{};
    ::memcpy(original, fixture.metadata, sizeof(original));

    // Every exact node is available precisely when all leaves below it are
    // free. A successful claim/release must reconstruct the same canonical
    // state; a rejection must never touch a metadata byte.
    for (unsigned order = 0; order <= allocator::height; ++order) {
      auto node_leaves = m::size_t{1} << order;
      auto nodes = allocator::leaf_count / node_leaves;
      for (m::size_t index = 0; index < nodes; ++index) {
        bool expected =
            leaves_are_free(state, index * node_leaves, node_leaves);
        auto claimed = fixture.allocator.try_claim_exact({order, index});
        REQUIRE(static_cast<bool>(claimed) == expected);
        if (claimed) {
          REQUIRE(exact_region_geometry(fixture, *claimed));
          REQUIRE(fixture.allocator.release(*claimed));
        } else {
          REQUIRE(claimed.error() == x::cdra_errc::topology_unavailable);
        }
        REQUIRE(metadata_equals(fixture, original));
      }
    }

    // Enumerate every valid request range and both deterministic policies.
    for (unsigned minimum = 0; minimum <= allocator::height; ++minimum) {
      for (unsigned preferred = minimum; preferred <= allocator::height;
           ++preferred) {
        for (unsigned maximum = preferred; maximum <= allocator::height;
             ++maximum) {
          for (unsigned policy = 0; policy < 2; ++policy) {
            auto placement = policy == 0
                                 ? x::cdra_placement::pack_for_coalescing
                                 : x::cdra_placement::preserve_right_growth;
            x::cdra_request request{minimum, preferred, maximum, placement};
            x::cdra_region_id expected_id{};
            bool expected =
                reference_request<allocator>(state, request, expected_id);
            auto acquired = fixture.allocator.try_acquire(request);
            REQUIRE(static_cast<bool>(acquired) == expected);
            if (acquired) {
              REQUIRE(acquired->id == expected_id);
              REQUIRE(acquired->id.order >= minimum &&
                      acquired->id.order <= maximum);
              REQUIRE(exact_region_geometry(fixture, *acquired));
              REQUIRE(fixture.allocator.release(*acquired));
            } else {
              REQUIRE(acquired.error() == x::cdra_errc::capacity_exhausted);
            }
            REQUIRE(metadata_equals(fixture, original));
          }
          for (unsigned growth = preferred; growth <= allocator::height;
               ++growth) {
            x::cdra_request request{
                minimum, preferred, maximum,
                x::cdra_placement::reserve_declared_right_growth, growth};
            x::cdra_region_id expected_reservation{};
            bool expected = reference_acquire<allocator>(
                state, growth, x::cdra_placement::pack_for_coalescing,
                expected_reservation);
            auto acquired = fixture.allocator.try_acquire(request);
            REQUIRE(static_cast<bool>(acquired) == expected);
            if (acquired) {
              REQUIRE(acquired->reservation == expected_reservation);
              REQUIRE(acquired->id.order == preferred);
              REQUIRE(acquired->id.index == expected_reservation.index
                                                << (growth - preferred));
              REQUIRE(acquired->id.order >= minimum &&
                      acquired->id.order <= maximum);
              REQUIRE(fixture.allocator.release(*acquired));
            } else {
              REQUIRE(acquired.error() == x::cdra_errc::capacity_exhausted);
            }
            REQUIRE(metadata_equals(fixture, original));
          }
        }
      }
    }

    // Every live leaf exercises release/reclaim, and every leaf exercises the
    // complete expansion predicate: it must be an owned left child with a free
    // right buddy.
    for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf) {
      if ((state & (m::size_t{1} << leaf)) == 0) continue;
      auto before = leaves[leaf];
      bool can_expand =
          (leaf & 1) == 0 && (state & (m::size_t{1} << (leaf + 1))) == 0;
      auto expanded = fixture.allocator.try_expand_right(leaves[leaf]);
      REQUIRE(static_cast<bool>(expanded) == can_expand);
      if (can_expand) {
        REQUIRE((leaves[leaf].id == x::cdra_region_id{1, leaf / 2}));
        REQUIRE(leaves[leaf].data == before.data);
        REQUIRE(fixture.allocator.release(leaves[leaf]));
        auto restored = fixture.allocator.try_claim_exact({0, leaf});
        REQUIRE(restored);
        leaves[leaf] = *restored;
      } else {
        REQUIRE(leaves[leaf].id == before.id &&
                leaves[leaf].data == before.data &&
                leaves[leaf].size == before.size);
      }
      REQUIRE(metadata_equals(fixture, original));

      REQUIRE(fixture.allocator.release(leaves[leaf]));
      auto restored = fixture.allocator.try_claim_exact({0, leaf});
      REQUIRE(restored);
      leaves[leaf] = *restored;
      REQUIRE(metadata_equals(fixture, original));
    }

    for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf)
      if ((state & (m::size_t{1} << leaf)) != 0)
        REQUIRE(fixture.allocator.release(leaves[leaf]));
    unsigned char empty[allocator::metadata_size]{};
    REQUIRE(metadata_equals(fixture, empty));
    REQUIRE(fixture.allocator.debug_validate_state());
    auto final = fixture.allocator.snapshot();
    REQUIRE(final.free_bytes == allocator::arena_size);
    REQUIRE(final.free_nodes == 1 && final.split_nodes == 0 &&
            final.full_nodes == 0);
  }
  return true;
}

static bool test_exhaustive_scoped_acquire() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  constexpr m::size_t state_count = m::size_t{1} << allocator::leaf_count;

  for (m::size_t state = 0; state < state_count; ++state) {
    cdra_fixture<allocator> fixture{};
    x::cdra_region leaves[allocator::leaf_count]{};
    for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf) {
      if ((state & (m::size_t{1} << leaf)) == 0) continue;
      auto claimed = fixture.allocator.try_claim_exact({0, leaf});
      REQUIRE(claimed);
      leaves[leaf] = *claimed;
    }
    unsigned char original[allocator::metadata_size]{};
    ::memcpy(original, fixture.metadata, sizeof(original));

    for (unsigned scope_order = 0; scope_order <= allocator::height;
         ++scope_order) {
      auto scopes = m::size_t{1} << (allocator::height - scope_order);
      for (m::size_t scope_index = 0; scope_index < scopes; ++scope_index) {
        x::cdra_region_id scope{scope_order, scope_index};
        for (unsigned target = 0; target <= scope_order; ++target) {
          for (unsigned policy = 0; policy < 2; ++policy) {
            auto placement = policy == 0
                                 ? x::cdra_placement::pack_for_coalescing
                                 : x::cdra_placement::preserve_right_growth;
            x::cdra_region_id expected_id{};
            bool expected = reference_acquire_in<allocator>(
                state, target, placement, scope, expected_id);
            auto acquired = fixture.allocator.try_acquire_in(
                scope, {target, target, target, placement});
            REQUIRE(static_cast<bool>(acquired) == expected);
            if (acquired) {
              REQUIRE(acquired->id == expected_id);
              REQUIRE(!acquired->has_growth_reservation);
              REQUIRE(fixture.allocator.release(*acquired));
            } else {
              REQUIRE(acquired.error() == x::cdra_errc::capacity_exhausted);
            }
            REQUIRE(metadata_equals(fixture, original));
          }

          for (unsigned growth = target; growth <= scope_order; ++growth) {
            x::cdra_region_id expected_reservation{};
            bool expected = reference_acquire_in<allocator>(
                state, growth, x::cdra_placement::pack_for_coalescing, scope,
                expected_reservation);
            auto acquired = fixture.allocator.try_acquire_in(
                scope,
                {target, target, target,
                 x::cdra_placement::reserve_declared_right_growth, growth});
            REQUIRE(static_cast<bool>(acquired) == expected);
            if (acquired) {
              REQUIRE(acquired->has_growth_reservation);
              REQUIRE(acquired->reservation == expected_reservation);
              REQUIRE(acquired->id.order == target);
              REQUIRE(acquired->id.index == expected_reservation.index
                                                << (growth - target));
              REQUIRE(fixture.allocator.release(*acquired));
            } else {
              REQUIRE(acquired.error() == x::cdra_errc::capacity_exhausted);
            }
            REQUIRE(metadata_equals(fixture, original));
          }
        }
      }
    }

    for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf)
      if ((state & (m::size_t{1} << leaf)) != 0)
        REQUIRE(fixture.allocator.release(leaves[leaf]));
    unsigned char empty[allocator::metadata_size]{};
    REQUIRE(metadata_equals(fixture, empty));
  }

  // A free exact scope is one-node placement work; the coordinate supplies
  // the cursor rather than adding allocator-owned summary state.
  cdra_fixture<allocator> scoped{};
  auto acquired = scoped.allocator.try_acquire_in(
      {2, 1}, {0, 0, 0, x::cdra_placement::reserve_declared_right_growth, 2});
  REQUIRE(acquired);
  auto snapshot = scoped.allocator.snapshot();
  REQUIRE(snapshot.acquire_searches == 1);
  REQUIRE(snapshot.visited_nodes == 1);
  REQUIRE(scoped.allocator.release(*acquired));
  return true;
}

static uint64_t next_random(uint64_t& state) noexcept {
  state ^= state << 13;
  state ^= state >> 7;
  state ^= state << 17;
  return state;
}

static void mark_region(uint64_t& occupied, x::cdra_region_id id,
                        bool value) noexcept {
  auto base = id.index << id.order;
  auto count = m::size_t{1} << id.order;
  for (m::size_t leaf = base; leaf < base + count; ++leaf) {
    auto mask = uint64_t{1} << leaf;
    if (value)
      occupied |= mask;
    else
      occupied &= ~mask;
  }
}

static bool test_randomized_trace() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<14, 8>;
  static_assert(allocator::leaf_count == 64);
  cdra_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region live[allocator::leaf_count]{};
  m::size_t live_count = 0;
  uint64_t occupied = 0;
  uint64_t random = UINT64_C(0x6f67692d63647261);

  for (m::size_t step = 0; step < 30000; ++step) {
    auto draw = next_random(random);
    auto action = static_cast<unsigned>(draw % 4);
    if (live_count == 0) action = static_cast<unsigned>(draw % 2);

    if (action == 0) {
      auto minimum = static_cast<unsigned>((draw >> 8) % 3);
      auto preferred = static_cast<unsigned>(
          minimum + ((draw >> 12) % (allocator::height - minimum + 1)));
      auto maximum = static_cast<unsigned>(
          preferred + ((draw >> 18) % (allocator::height - preferred + 1)));
      auto placement = (draw & 1) ? x::cdra_placement::pack_for_coalescing
                                  : x::cdra_placement::preserve_right_growth;
      x::cdra_request request{minimum, preferred, maximum, placement};
      x::cdra_region_id expected_id{};
      bool expected =
          reference_request<allocator>(occupied, request, expected_id);
      auto result = fixture.allocator.try_acquire(request);
      REQUIRE(static_cast<bool>(result) == expected);
      if (result) {
        REQUIRE(live_count < allocator::leaf_count);
        REQUIRE(result->id == expected_id);
        REQUIRE(exact_region_geometry(fixture, *result));
        REQUIRE(leaves_are_free(occupied, result->id.index << result->id.order,
                                m::size_t{1} << result->id.order));
        mark_region(occupied, result->id, true);
        live[live_count++] = *result;
      }
    } else if (action == 1) {
      auto order = static_cast<unsigned>((draw >> 8) % (allocator::height + 1));
      auto nodes = m::size_t{1} << (allocator::height - order);
      auto index = static_cast<m::size_t>((draw >> 16) % nodes);
      x::cdra_region_id id{order, index};
      bool expected =
          leaves_are_free(occupied, index << order, m::size_t{1} << order);
      unsigned char before[allocator::metadata_size]{};
      ::memcpy(before, fixture.metadata, sizeof(before));
      auto result = fixture.allocator.try_claim_exact(id);
      REQUIRE(static_cast<bool>(result) == expected);
      if (result) {
        REQUIRE(live_count < allocator::leaf_count);
        mark_region(occupied, id, true);
        live[live_count++] = *result;
      } else {
        REQUIRE(metadata_equals(fixture, before));
      }
    } else if (action == 2) {
      auto selected = static_cast<m::size_t>((draw >> 8) % live_count);
      auto region = live[selected];
      REQUIRE(fixture.allocator.release(region));
      mark_region(occupied, region.id, false);
      live[selected] = live[--live_count];
    } else {
      auto selected = static_cast<m::size_t>((draw >> 8) % live_count);
      auto before_region = live[selected];
      auto id = before_region.id;
      bool expected = id.order < allocator::height && (id.index & 1) == 0;
      if (expected) {
        auto buddy_base = (id.index + 1) << id.order;
        expected =
            leaves_are_free(occupied, buddy_base, m::size_t{1} << id.order);
      }
      unsigned char before[allocator::metadata_size]{};
      ::memcpy(before, fixture.metadata, sizeof(before));
      auto result = fixture.allocator.try_expand_right(live[selected]);
      REQUIRE(static_cast<bool>(result) == expected);
      if (result) {
        auto buddy_id = x::cdra_region_id{id.order, id.index + 1};
        mark_region(occupied, buddy_id, true);
        REQUIRE(live[selected].data == before_region.data);
        REQUIRE(live[selected].size == before_region.size * 2);
      } else {
        REQUIRE(live[selected].id == before_region.id &&
                live[selected].data == before_region.data &&
                live[selected].size == before_region.size);
        REQUIRE(metadata_equals(fixture, before));
      }
    }

    REQUIRE(fixture.allocator.debug_validate_state());
    auto snapshot = fixture.allocator.snapshot();
    REQUIRE(snapshot.unavailable_bytes ==
            occupied_count(occupied, allocator::leaf_count) *
                allocator::leaf_size);
    REQUIRE(snapshot.free_bytes + snapshot.unavailable_bytes ==
            allocator::arena_size);
  }

  while (live_count != 0) {
    auto region = live[--live_count];
    REQUIRE(fixture.allocator.release(region));
    mark_region(occupied, region.id, false);
  }
  REQUIRE(occupied == 0);
  unsigned char empty[allocator::metadata_size]{};
  REQUIRE(metadata_equals(fixture, empty));
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

static bool test_randomized_composite_interleaving() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<14, 8>;
  static_assert(allocator::leaf_count == 64);
  struct composite_slot {
    bool live{};
    x::cdra_composite_region composite{};
    x::cdra_region_id directory[8]{};
    unsigned char marker{};
  };

  cdra_fixture<allocator> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region ordinary[allocator::leaf_count]{};
  m::size_t ordinary_count = 0;
  composite_slot composites[8]{};
  m::size_t composite_count = 0;
  uint64_t occupied = 0;
  uint64_t random = UINT64_C(0x636f6d706f736974);

  for (m::size_t step = 0; step < 20000; ++step) {
    auto draw = next_random(random);
    auto action = static_cast<unsigned>(draw % 4);
    if (action == 2 && ordinary_count == 0) action = 0;
    if (action == 3 && composite_count == 0) action = 1;

    if (action == 0) {
      auto order = static_cast<unsigned>((draw >> 8) % 4);
      x::cdra_request request{order, order, order,
                              x::cdra_placement::pack_for_coalescing};
      x::cdra_region_id expected_id{};
      bool expected =
          reference_request<allocator>(occupied, request, expected_id);
      auto acquired = fixture.allocator.try_acquire(request);
      REQUIRE(static_cast<bool>(acquired) == expected);
      if (acquired) {
        REQUIRE(ordinary_count < allocator::leaf_count);
        REQUIRE(acquired->id == expected_id);
        mark_region(occupied, acquired->id, true);
        ordinary[ordinary_count++] = *acquired;
      }
    } else if (action == 1) {
      m::size_t slot_index = 8;
      auto start = static_cast<m::size_t>((draw >> 16) % 8);
      for (m::size_t offset = 0; offset < 8; ++offset) {
        auto candidate = (start + offset) % 8;
        if (!composites[candidate].live) {
          slot_index = candidate;
          break;
        }
      }
      if (slot_index != 8) {
        auto requested = m::size_t{1} + ((draw >> 24) % 8);
        x::cdra_region_id expected_ids[allocator::leaf_count]{};
        m::size_t expected_count = 0;
        bool expected = reference_composite<allocator>(
            occupied, requested, expected_ids, expected_count);
        auto count = fixture.allocator.try_composite_segment_count(requested);
        REQUIRE(static_cast<bool>(count) == expected);
        if (count) REQUIRE(*count == expected_count && expected_count <= 8);

        auto& slot = composites[slot_index];
        auto acquired = fixture.allocator.try_acquire_composite(
            requested, slot.directory, 8);
        REQUIRE(static_cast<bool>(acquired) == expected);
        if (acquired) {
          REQUIRE(acquired->segment_count == expected_count);
          for (m::size_t i = 0; i < expected_count; ++i)
            REQUIRE(slot.directory[i] == expected_ids[i]);
          slot.live = true;
          slot.composite = *acquired;
          slot.marker = static_cast<unsigned char>((step % 251) + 1);
          ++composite_count;
          for (m::size_t i = 0; i < acquired->segment_count; ++i) {
            mark_region(occupied, acquired->segments[i], true);
            auto segment = fixture.allocator.composite_segment(*acquired, i);
            REQUIRE(segment);
            segment->data[0] = static_cast<m::byte>(slot.marker);
            segment->data[segment->size - 1] =
                static_cast<m::byte>(slot.marker ^ 0xffu);
          }
        }
      }
    } else if (action == 2) {
      auto selected = static_cast<m::size_t>((draw >> 8) % ordinary_count);
      auto region = ordinary[selected];
      REQUIRE(fixture.allocator.release(region));
      mark_region(occupied, region.id, false);
      ordinary[selected] = ordinary[--ordinary_count];
    } else {
      auto ordinal = static_cast<m::size_t>((draw >> 8) % composite_count);
      m::size_t selected = 0;
      for (; selected < 8; ++selected) {
        if (!composites[selected].live) continue;
        if (ordinal == 0) break;
        --ordinal;
      }
      REQUIRE(selected < 8);
      auto& slot = composites[selected];
      x::cdra_region_id released[8]{};
      auto released_count = slot.composite.segment_count;
      ::memcpy(released, slot.directory,
               released_count * sizeof(x::cdra_region_id));
      for (m::size_t i = 0; i < released_count; ++i) {
        auto segment = fixture.allocator.composite_segment(slot.composite, i);
        REQUIRE(segment);
        REQUIRE(static_cast<unsigned char>(segment->data[0]) == slot.marker);
        REQUIRE(static_cast<unsigned char>(segment->data[segment->size - 1]) ==
                static_cast<unsigned char>(slot.marker ^ 0xffu));
      }
      REQUIRE(fixture.allocator.release_composite(slot.composite));
      for (m::size_t i = 0; i < released_count; ++i) {
        mark_region(occupied, released[i], false);
        REQUIRE(slot.directory[i] == x::cdra_region_id{});
      }
      slot.live = false;
      --composite_count;
    }

    REQUIRE(fixture.allocator.debug_validate_state());
    auto snapshot = fixture.allocator.snapshot();
    REQUIRE(snapshot.unavailable_bytes ==
            occupied_count(occupied, allocator::leaf_count) *
                allocator::leaf_size);
    REQUIRE(snapshot.free_bytes + snapshot.unavailable_bytes ==
            allocator::arena_size);
  }

  while (ordinary_count != 0) {
    auto region = ordinary[--ordinary_count];
    REQUIRE(fixture.allocator.release(region));
    mark_region(occupied, region.id, false);
  }
  for (m::size_t slot_index = 0; slot_index < 8; ++slot_index) {
    auto& slot = composites[slot_index];
    if (!slot.live) continue;
    x::cdra_region_id released[8]{};
    auto released_count = slot.composite.segment_count;
    ::memcpy(released, slot.directory,
             released_count * sizeof(x::cdra_region_id));
    REQUIRE(fixture.allocator.release_composite(slot.composite));
    for (m::size_t i = 0; i < released_count; ++i)
      mark_region(occupied, released[i], false);
  }
  REQUIRE(occupied == 0);
  unsigned char empty[allocator::metadata_size]{};
  REQUIRE(metadata_equals(fixture, empty));
  auto final = fixture.allocator.snapshot();
  REQUIRE(final.composite_attempts != 0);
  REQUIRE(final.composite_successes != 0);
  REQUIRE(final.composite_segments >= final.composite_successes);
  REQUIRE(final.composite_rollbacks == 0);
  REQUIRE(fixture.allocator.debug_validate_state());
  return true;
}

int main() {
  if (!test_requirements_construction_and_geometry() ||
      !test_exact_release_expansion_and_payloads() ||
      !test_placement_and_request_boundaries() ||
      !test_all_expansion_coordinates() ||
      !test_declared_growth_reservations() ||
      !test_composite_boundaries_and_release() ||
      !test_exhaustive_composite_states() || !test_exhaustive_small_states() ||
      !test_exhaustive_scoped_acquire() || !test_randomized_trace() ||
      !test_randomized_composite_interleaving())
    return EXIT_FAILURE;
  puts(
      "PASS: CDRA construction, model, reservations, composites, scoped "
      "placement, transactions, and trace tests");
  return EXIT_SUCCESS;
}
