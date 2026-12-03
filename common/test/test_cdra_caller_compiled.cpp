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

#if !defined(OGI_CDRA_CALLER_COMPILED) || !OGI_CDRA_CALLER_COMPILED

int main() { return 0; }

#else

template <class Allocator, bool WithFrontier>
struct compiled_fixture {
  alignas(Allocator::leaf_size) m::byte arena[Allocator::arena_size]{};
  alignas(Allocator::metadata_alignment) unsigned char metadata
      [Allocator::metadata_size]{};
  alignas(Allocator::frontier_alignment) unsigned char frontier
      [WithFrontier ? Allocator::frontier_size : 1]{};
  Allocator allocator{};
  bool ready{};

  compiled_fixture() noexcept {
    if constexpr (WithFrontier) {
      ready = static_cast<bool>(allocator.initialize_with_frontier(
          arena, sizeof(arena), metadata, sizeof(metadata), frontier,
          sizeof(frontier)));
    } else {
      ready = static_cast<bool>(
          allocator.initialize(arena, sizeof(arena), metadata,
                               sizeof(metadata)));
    }
  }
};

static unsigned test_floor_log2(m::size_t value) noexcept {
  unsigned result = 0;
  while (value > 1) {
    value >>= 1;
    ++result;
  }
  return result;
}

static m::size_t expected_program(x::cdra_region_id envelope,
                                  m::size_t leaves,
                                  x::cdra_region_id* output) noexcept {
  auto cursor = envelope.index << envelope.order;
  m::size_t count = 0;
  while (leaves != 0) {
    auto order = test_floor_log2(leaves);
    output[count++] = {order, cursor >> order};
    auto piece = m::size_t{1} << order;
    cursor += piece;
    leaves -= piece;
  }
  return count;
}

template <class Allocator, bool WithFrontier>
static bool pristine(const compiled_fixture<Allocator, WithFrontier>& fixture)
    noexcept {
  auto snapshot = fixture.allocator.snapshot();
  return snapshot.frontier_consistent &&
         snapshot.free_bytes == Allocator::arena_size &&
         snapshot.unavailable_bytes == 0 &&
         fixture.allocator.debug_validate_state();
}

template <bool WithFrontier>
static bool test_exhaustive_geometry_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  static_assert(allocator::leaf_count == 8);
  for (unsigned order = 0; order <= allocator::height; ++order) {
    auto nodes = m::size_t{1} << (allocator::height - order);
    for (m::size_t index = 0; index < nodes; ++index) {
      for (m::size_t leaves = 1; leaves <= (m::size_t{1} << order);
           ++leaves) {
        compiled_fixture<allocator, WithFrontier> fixture{};
        REQUIRE(fixture.ready);
        x::cdra_region_id directory[8]{};
        x::cdra_region_id expected[8]{};
        auto expected_count = expected_program({order, index}, leaves,
                                               expected);
        auto program = fixture.allocator.try_compile_allocation_program(
            {order, index}, leaves, directory, 8);
        REQUIRE(program);
        REQUIRE(program->segments == directory);
        REQUIRE(program->segment_count == expected_count);
        REQUIRE(program->envelope == (x::cdra_region_id{order, index}));
        REQUIRE(program->leaf_count == leaves);
        REQUIRE(program->size == leaves * allocator::leaf_size);
        REQUIRE(program->arena_bytes == allocator::arena_size);
        REQUIRE(program->leaf_bytes == allocator::leaf_size);
        for (m::size_t segment = 0; segment < expected_count; ++segment)
          REQUIRE(directory[segment] == expected[segment]);

        m::byte* addresses[8]{};
        for (m::size_t cycle = 0; cycle < 2; ++cycle) {
          x::cdra_region_id lease[8]{};
          auto acquired = fixture.allocator.try_acquire_compiled(*program,
                                                                  lease, 8);
          REQUIRE(acquired);
          REQUIRE(acquired->segment_count == expected_count);
          for (m::size_t segment = 0; segment < expected_count; ++segment) {
            auto region = fixture.allocator.composite_segment(*acquired,
                                                               segment);
            REQUIRE(region);
            if (cycle == 0)
              addresses[segment] = region->data;
            else
              REQUIRE(addresses[segment] == region->data);
          }
          REQUIRE(fixture.allocator.release_composite(*acquired));
          for (const auto& id : lease)
            REQUIRE(id == x::cdra_region_id{});
          for (m::size_t segment = 0; segment < expected_count; ++segment)
            REQUIRE(directory[segment] == expected[segment]);
          REQUIRE(pristine(fixture));
        }
      }
    }
  }
  return true;
}

static bool test_exhaustive_geometry() noexcept {
  REQUIRE(test_exhaustive_geometry_variant<false>());
  REQUIRE(test_exhaustive_geometry_variant<true>());
  return true;
}

template <bool WithFrontier>
static bool test_availability_masks_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  for (unsigned mask = 0; mask < 256; ++mask) {
    compiled_fixture<allocator, WithFrontier> fixture{};
    REQUIRE(fixture.ready);
    x::cdra_region blockers[8]{};
    m::size_t blocker_count = 0;
    for (m::size_t leaf = 0; leaf < 8; ++leaf) {
      if ((mask & (1u << leaf)) == 0) continue;
      auto claimed = fixture.allocator.try_claim_exact({0, leaf});
      REQUIRE(claimed);
      blockers[blocker_count++] = *claimed;
    }
    x::cdra_region_id program_directory[4]{};
    auto program = fixture.allocator.try_compile_allocation_program(
        {2, 0}, 3, program_directory, 4);
    REQUIRE(program);
    unsigned char metadata_before[allocator::metadata_size]{};
    ::memcpy(metadata_before, fixture.metadata, sizeof(metadata_before));
    unsigned char frontier_before[WithFrontier ? allocator::frontier_size : 1]{};
    if constexpr (WithFrontier)
      ::memcpy(frontier_before, fixture.frontier, sizeof(frontier_before));
    x::cdra_region_id lease[4]{};
    for (auto& id : lease) id = {allocator::height + 1, ~m::size_t{0}};
    auto acquired = fixture.allocator.try_acquire_compiled(*program, lease, 4);
    if ((mask & 0x0fu) == 0) {
      REQUIRE(acquired);
      REQUIRE(fixture.allocator.release_composite(*acquired));
    } else {
      REQUIRE(!acquired);
      REQUIRE(acquired.error() == x::cdra_errc::topology_unavailable);
      REQUIRE(::memcmp(metadata_before, fixture.metadata,
                       sizeof(metadata_before)) == 0);
      if constexpr (WithFrontier)
        REQUIRE(::memcmp(frontier_before, fixture.frontier,
                         sizeof(frontier_before)) == 0);
      for (const auto& id : lease)
        REQUIRE(id.order == allocator::height + 1 &&
                id.index == ~m::size_t{0});
    }
    while (blocker_count != 0)
      REQUIRE(fixture.allocator.release(blockers[--blocker_count]));
    REQUIRE(pristine(fixture));
  }
  return true;
}

static bool test_availability_masks() noexcept {
  REQUIRE(test_availability_masks_variant<false>());
  REQUIRE(test_availability_masks_variant<true>());
  return true;
}

template <bool WithFrontier>
static bool test_transactional_rejections_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  compiled_fixture<allocator, WithFrontier> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region_id directory[4]{};
  auto program = fixture.allocator.try_compile_allocation_program(
      {2, 1}, 3, directory, 4);
  REQUIRE(program);
  x::cdra_region_id original[4]{};
  ::memcpy(original, directory, sizeof(original));
  unsigned char metadata_before[allocator::metadata_size]{};
  ::memcpy(metadata_before, fixture.metadata, sizeof(metadata_before));
  unsigned char frontier_before[WithFrontier ? allocator::frontier_size : 1]{};
  if constexpr (WithFrontier)
    ::memcpy(frontier_before, fixture.frontier, sizeof(frontier_before));

  auto expect_program_rejection = [&](x::cdra_allocation_program bad) noexcept {
    x::cdra_region_id lease[4]{};
    for (auto& id : lease) id = {allocator::height + 1, ~m::size_t{0}};
    auto rejected = fixture.allocator.try_acquire_compiled(bad, lease, 4);
    if (rejected || rejected.error() != x::cdra_errc::invalid_program)
      return false;
    if (::memcmp(metadata_before, fixture.metadata, sizeof(metadata_before)) !=
        0)
      return false;
    if constexpr (WithFrontier)
      if (::memcmp(frontier_before, fixture.frontier,
                   sizeof(frontier_before)) != 0)
        return false;
    for (const auto& id : lease)
      if (id.order != allocator::height + 1 ||
          id.index != ~m::size_t{0})
        return false;
    return true;
  };

  auto bad = *program;
  bad.leaf_count = 0;
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  ++bad.size;
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  bad.arena_bytes >>= 1;
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  bad.leaf_bytes >>= 1;
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  bad.envelope = {allocator::height + 1, 0};
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  bad.segment_count = 0;
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  bad.segments = nullptr;
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  bad.segments = reinterpret_cast<const x::cdra_region_id*>(
      reinterpret_cast<m::uintptr_t>(directory) + 1);
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  bad.segments = reinterpret_cast<const x::cdra_region_id*>(fixture.arena);
  REQUIRE(expect_program_rejection(bad));
  bad = *program;
  bad.segments = reinterpret_cast<const x::cdra_region_id*>(fixture.metadata);
  REQUIRE(expect_program_rejection(bad));
  if constexpr (WithFrontier) {
    bad = *program;
    bad.segments = reinterpret_cast<const x::cdra_region_id*>(fixture.frontier);
    REQUIRE(expect_program_rejection(bad));
  }

  x::cdra_region_id corrupt[4]{};
  ::memcpy(corrupt, directory, sizeof(corrupt));
  bad = *program;
  bad.segments = corrupt;
  auto first = corrupt[0];
  corrupt[0] = corrupt[1];
  corrupt[1] = first;
  REQUIRE(expect_program_rejection(bad));
  ::memcpy(corrupt, directory, sizeof(corrupt));
  corrupt[1] = corrupt[0];
  REQUIRE(expect_program_rejection(bad));
  ::memcpy(corrupt, directory, sizeof(corrupt));
  corrupt[1] = {allocator::height + 1, 0};
  REQUIRE(expect_program_rejection(bad));
  REQUIRE(::memcmp(original, directory, sizeof(original)) == 0);

  x::cdra_region_id lease[4]{};
  auto short_lease = fixture.allocator.try_acquire_compiled(*program, lease, 1);
  REQUIRE(!short_lease &&
          short_lease.error() == x::cdra_errc::insufficient_directory);
  auto null_lease = fixture.allocator.try_acquire_compiled(*program, nullptr, 4);
  REQUIRE(!null_lease &&
          null_lease.error() == x::cdra_errc::insufficient_directory);
  auto misaligned_lease = fixture.allocator.try_acquire_compiled(
      *program,
      reinterpret_cast<x::cdra_region_id*>(
          reinterpret_cast<m::uintptr_t>(lease) + 1),
      4);
  REQUIRE(!misaligned_lease &&
          misaligned_lease.error() == x::cdra_errc::invalid_alignment);
  auto alias = fixture.allocator.try_acquire_compiled(*program, directory, 4);
  REQUIRE(!alias && alias.error() == x::cdra_errc::region_overlap);
  auto arena_lease = fixture.allocator.try_acquire_compiled(
      *program, reinterpret_cast<x::cdra_region_id*>(fixture.arena), 4);
  REQUIRE(!arena_lease && arena_lease.error() == x::cdra_errc::region_overlap);
  REQUIRE(::memcmp(metadata_before, fixture.metadata, sizeof(metadata_before)) ==
          0);
  REQUIRE(::memcmp(original, directory, sizeof(original)) == 0);
  REQUIRE(pristine(fixture));
  return true;
}

static bool test_transactional_rejections() noexcept {
  REQUIRE(test_transactional_rejections_variant<false>());
  REQUIRE(test_transactional_rejections_variant<true>());
  return true;
}

template <bool WithFrontier>
static bool test_unavailable_retry_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  compiled_fixture<allocator, WithFrontier> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region_id directory[4]{};
  auto program = fixture.allocator.try_compile_allocation_program(
      {2, 1}, 3, directory, 4);
  REQUIRE(program);
  auto blocker = fixture.allocator.try_claim_exact({0, 4});
  REQUIRE(blocker);
  blocker->data[0] = static_cast<m::byte>(0xa5);
  x::cdra_region_id lease[4]{};
  for (auto& id : lease) id = {allocator::height + 1, ~m::size_t{0}};
  auto rejected = fixture.allocator.try_acquire_compiled(*program, lease, 4);
  REQUIRE(!rejected &&
          rejected.error() == x::cdra_errc::topology_unavailable);
  REQUIRE(blocker->data[0] == static_cast<m::byte>(0xa5));
  REQUIRE(fixture.allocator.release(*blocker));
  auto acquired = fixture.allocator.try_acquire_compiled(*program, lease, 4);
  REQUIRE(acquired);
  auto first = fixture.allocator.composite_segment(*acquired, 0);
  REQUIRE(first && first->data == fixture.arena + 4 * allocator::leaf_size);
  auto copied = *acquired;
  REQUIRE(fixture.allocator.release_composite(*acquired));
  auto stale = fixture.allocator.release_composite(copied);
  REQUIRE(!stale && stale.error() == x::cdra_errc::invalid_release);
  REQUIRE(pristine(fixture));
  return true;
}

static bool test_unavailable_retry() noexcept {
  REQUIRE(test_unavailable_retry_variant<false>());
  REQUIRE(test_unavailable_retry_variant<true>());
  return true;
}

struct tracked_value {
  int value{};
  static inline m::size_t constructed{};
  static inline m::size_t moved{};
  static inline m::size_t destroyed{};
  explicit tracked_value(int input) noexcept : value{input} { ++constructed; }
  tracked_value(const tracked_value&) = delete;
  tracked_value(tracked_value&& other) noexcept : value{other.value} { ++moved; }
  ~tracked_value() noexcept { ++destroyed; }
};

template <bool WithFrontier>
static bool test_builder_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<14, 8>;
  using builder = x::cdra_planned_builder<tracked_value, allocator>;
  compiled_fixture<allocator, WithFrontier> fixture{};
  REQUIRE(fixture.ready);
  tracked_value::constructed = tracked_value::moved = tracked_value::destroyed =
      0;
  constexpr m::size_t leaves = 3;
  auto element_count = (leaves - 1) * builder::elements_per_leaf + 17;
  x::cdra_region_id program_directory[4]{};
  auto program = fixture.allocator.try_compile_allocation_program(
      {2, 1}, leaves, program_directory, 4);
  REQUIRE(program);

  // Plain-data serialization is represented by copying the directory and
  // rebinding the copied descriptor to the new storage.
  x::cdra_region_id serialized[4]{};
  ::memcpy(serialized, program_directory, sizeof(serialized));
  auto rebound = *program;
  rebound.segments = serialized;
  x::cdra_region_id lease[4]{};
  builder first{};
  REQUIRE(first.initialize_compiled(fixture.allocator, rebound, element_count,
                                    lease, 4));
  tracked_value* saved[17]{};
  for (m::size_t i = 0; i < 17; ++i) {
    auto value = first.try_emplace_back(static_cast<int>(i + 31));
    REQUIRE(value);
    saved[i] = *value;
  }
  builder moved{static_cast<builder&&>(first)};
  REQUIRE(!first.active() && moved.active());
  for (m::size_t i = 0; i < 17; ++i)
    REQUIRE(saved[i]->value == static_cast<int>(i + 31));
  REQUIRE(moved.try_release());
  REQUIRE(tracked_value::constructed == 17);
  REQUIRE(tracked_value::moved == 0);
  REQUIRE(tracked_value::destroyed == 17);
  for (m::size_t i = 0; i < program->segment_count; ++i)
    REQUIRE(program_directory[i] == serialized[i]);
  REQUIRE(pristine(fixture));
  return true;
}

static bool test_builder() noexcept {
  REQUIRE(test_builder_variant<false>());
  REQUIRE(test_builder_variant<true>());
  return true;
}

template <bool WithFrontier>
static bool test_randomized_variant() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<12, 8>;
  compiled_fixture<allocator, WithFrontier> fixture{};
  REQUIRE(fixture.ready);
  x::cdra_region blockers[allocator::leaf_count]{};
  bool occupied[allocator::leaf_count]{};
  uint32_t state = 0x9e3779b9u;
  auto next = [&]() noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
  };
  for (m::size_t round = 0; round < 4000; ++round) {
    auto action = next();
    auto leaf = static_cast<m::size_t>(action % allocator::leaf_count);
    if ((action & 3u) == 0) {
      if (!occupied[leaf]) {
        auto claimed = fixture.allocator.try_claim_exact({0, leaf});
        if (claimed) {
          blockers[leaf] = *claimed;
          occupied[leaf] = true;
        }
      } else {
        REQUIRE(fixture.allocator.release(blockers[leaf]));
        occupied[leaf] = false;
      }
    } else {
      auto order = static_cast<unsigned>((action >> 8) %
                                         (allocator::height + 1));
      auto nodes = m::size_t{1} << (allocator::height - order);
      auto index = static_cast<m::size_t>((action >> 16) % nodes);
      auto capacity = m::size_t{1} << order;
      auto leaves = static_cast<m::size_t>((action % capacity) + 1);
      x::cdra_region_id directory[8]{};
      auto program = fixture.allocator.try_compile_allocation_program(
          {order, index}, leaves, directory, 8);
      REQUIRE(program);
      auto begin = index << order;
      bool available = true;
      for (m::size_t i = 0; i < capacity; ++i)
        if (occupied[begin + i]) available = false;
      x::cdra_region_id lease[8]{};
      auto acquired = fixture.allocator.try_acquire_compiled(*program, lease, 8);
      REQUIRE(static_cast<bool>(acquired) == available);
      if (acquired)
        REQUIRE(fixture.allocator.release_composite(*acquired));
      else
        REQUIRE(acquired.error() == x::cdra_errc::topology_unavailable);
    }
    REQUIRE(fixture.allocator.debug_validate_state());
  }
  for (m::size_t leaf = 0; leaf < allocator::leaf_count; ++leaf)
    if (occupied[leaf]) REQUIRE(fixture.allocator.release(blockers[leaf]));
  REQUIRE(pristine(fixture));
  return true;
}

static bool test_randomized() noexcept {
  REQUIRE(test_randomized_variant<false>());
  REQUIRE(test_randomized_variant<true>());
  return true;
}

static bool test_compile_boundaries() noexcept {
  using allocator = x::cooperative_dyadic_region_allocator<11, 8>;
  allocator uninitialized{};
  x::cdra_region_id directory[8]{};
  REQUIRE(uninitialized.try_compile_allocation_program({3, 0}, 1, directory, 8)
              .error() == x::cdra_errc::invalid_region);
  compiled_fixture<allocator, true> fixture{};
  REQUIRE(fixture.ready);
  for (auto& id : directory) id = {allocator::height + 1, ~m::size_t{0}};
  auto zero = fixture.allocator.try_compile_allocation_program(
      {3, 0}, 0, directory, 8);
  REQUIRE(!zero && zero.error() == x::cdra_errc::invalid_request);
  auto too_large = fixture.allocator.try_compile_allocation_program(
      {2, 0}, 5, directory, 8);
  REQUIRE(!too_large && too_large.error() == x::cdra_errc::invalid_request);
  auto invalid = fixture.allocator.try_compile_allocation_program(
      {allocator::height + 1, 0}, 1, directory, 8);
  REQUIRE(!invalid && invalid.error() == x::cdra_errc::invalid_node);
  auto short_directory = fixture.allocator.try_compile_allocation_program(
      {3, 0}, 7, directory, 2);
  REQUIRE(!short_directory &&
          short_directory.error() == x::cdra_errc::insufficient_directory);
  auto null_directory = fixture.allocator.try_compile_allocation_program(
      {3, 0}, 1, nullptr, 1);
  REQUIRE(!null_directory &&
          null_directory.error() == x::cdra_errc::insufficient_directory);
  for (const auto& id : directory)
    REQUIRE(id.order == allocator::height + 1 &&
            id.index == ~m::size_t{0});

  auto root = fixture.allocator.try_claim_exact({allocator::height, 0});
  REQUIRE(root);
  auto program = fixture.allocator.try_compile_allocation_program(
      {3, 0}, 1, directory, 8);
  REQUIRE(program);
  x::cdra_region_id lease[8]{};
  auto full = fixture.allocator.try_acquire_compiled(*program, lease, 8);
  REQUIRE(!full && full.error() == x::cdra_errc::topology_unavailable);
  REQUIRE(fixture.allocator.release(*root));
  REQUIRE(pristine(fixture));
  return true;
}

int main() {
  if (!test_compile_boundaries() || !test_exhaustive_geometry() ||
      !test_availability_masks() || !test_transactional_rejections() ||
      !test_unavailable_retry() || !test_builder() || !test_randomized())
    return 1;
  puts("CDRA caller-compiled tests passed");
  return 0;
}

#endif
