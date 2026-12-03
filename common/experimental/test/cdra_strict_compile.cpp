#include <ogi/experimental/cdra_planned_builder.hpp>

using strict_cdra =
    ogi::experimental::cooperative_dyadic_region_allocator<20, 12>;
using strict_builder =
    ogi::experimental::cdra_planned_builder<int, strict_cdra>;

struct strict_nontrivial_value {
  int value{};

  explicit strict_nontrivial_value(int input) noexcept : value{input} {}
  ~strict_nontrivial_value() noexcept { value = 0; }
};

using strict_nontrivial_builder =
    ogi::experimental::cdra_planned_builder<strict_nontrivial_value,
                                            strict_cdra>;

static_assert(strict_cdra::arena_size == (ogi::size_t{1} << 20));
static_assert(strict_cdra::leaf_size == (ogi::size_t{1} << 12));
static_assert(strict_cdra::requirements().bound == ogi::resource_bound::exact);
static_assert(strict_cdra::frontier_requirements().backing_bytes ==
              strict_cdra::frontier_size);
static_assert(strict_cdra::frontier_requirements().object_count ==
              strict_cdra::height + 1);
static_assert(strict_cdra::frontier_requirements().bound ==
              ogi::resource_bound::exact);
constexpr auto strict_composite_directory =
    strict_cdra::composite_directory_requirements(4);
static_assert(strict_composite_directory);
static_assert(strict_composite_directory->backing_bytes ==
              sizeof(ogi::experimental::cdra_region_id) * 4);
static_assert(strict_composite_directory->metadata_bytes ==
              sizeof(ogi::experimental::cdra_region_id) * 4);
static_assert(strict_composite_directory->bound == ogi::resource_bound::exact);
constexpr auto strict_builder_layout = strict_builder::layout_for(1025);
static_assert(strict_builder_layout && strict_builder_layout->leaf_count == 2);
static_assert(strict_builder_layout->allocated_element_capacity == 2048);

extern "C" bool ogi_cdra_strict_compile_probe(
    ogi::byte* arena, ogi::size_t arena_bytes, void* metadata,
    ogi::size_t metadata_bytes) noexcept {
  strict_cdra allocator{};
  auto initialized =
      allocator.initialize(arena, arena_bytes, metadata, metadata_bytes);
  if (!initialized) return false;
  auto region = allocator.try_acquire_in(
      {2, 0},
      {0, 0, 0,
       ogi::experimental::cdra_placement::reserve_declared_right_growth, 2});
  if (!region || !allocator.try_expand_right(*region) ||
      !allocator.release(*region))
    return false;

  ogi::experimental::cdra_region_id directory[4]{};
  auto composite = allocator.try_acquire_composite(3, directory, 4);
  if (!composite || composite->size != 3 * strict_cdra::leaf_size ||
      composite->segment_count != 2)
    return false;
  auto first = allocator.composite_segment(*composite, 0);
  if (!first || !allocator.release_composite(*composite)) return false;

  strict_builder builder{};
  if (!builder.initialize(allocator, 3, directory, 4)) return false;
  auto construction = builder.try_construction_chunk();
  if (!construction || construction->capacity != 3) return false;
  for (ogi::size_t index = 0; index < 3; ++index)
    ::new (static_cast<void*>(construction->data + index)) int(
        static_cast<int>(index + 1));
  if (!builder.commit_constructed(3) || !builder.try_seal()) return false;
  auto cursor = builder.try_cursor();
  if (!cursor) return false;
  auto chunk = cursor->chunk();
  if (!chunk || chunk->size != 3 || chunk->data[0] != 1 || !cursor->advance(3))
    return false;
  if (!builder.try_release() || !allocator.debug_validate_state()) return false;
  if (builder.snapshot().constructed_elements != 3 ||
      builder.snapshot().destroyed_elements != 3)
    return false;

  strict_builder empty_builder{};
  if (!empty_builder.initialize(allocator, 1025, directory, 4) ||
      empty_builder.size() != 0 || !empty_builder.try_abandon_unconstructed() ||
      empty_builder.snapshot().full_token_validations != 1 ||
      empty_builder.snapshot().constructed_elements != 0 ||
      empty_builder.snapshot().destroyed_elements != 0 ||
      !allocator.debug_validate_state())
    return false;

  strict_nontrivial_builder nontrivial{};
  if (!nontrivial.initialize(allocator, 3, directory, 4)) return false;
  for (int value = 1; value <= 3; ++value)
    if (!nontrivial.try_emplace_back(value)) return false;
  auto rejected_abandon = nontrivial.try_abandon_unconstructed();
  if (rejected_abandon ||
      rejected_abandon.error().code !=
          ogi::experimental::cdra_builder_errc::invalid_state ||
      !nontrivial.try_release() ||
      nontrivial.snapshot().constructed_elements != 3 ||
      nontrivial.snapshot().destroyed_elements != 3 ||
      !allocator.debug_validate_state())
    return false;

  alignas(strict_cdra::metadata_alignment) unsigned char
      indexed_metadata[strict_cdra::metadata_size]{};
  alignas(strict_cdra::frontier_alignment) unsigned char
      frontier[strict_cdra::frontier_size]{};
  strict_cdra indexed{};
  if (!indexed.initialize_with_frontier(arena, arena_bytes, indexed_metadata,
                                        sizeof(indexed_metadata), frontier,
                                        sizeof(frontier)))
    return false;
  auto indexed_region = indexed.try_claim_exact({0, 0});
  auto fast = indexed.try_frontier_snapshot();
  if (!indexed_region || !fast ||
      fast->free_bytes != strict_cdra::arena_size - strict_cdra::leaf_size ||
      !indexed.release(*indexed_region))
    return false;

  strict_builder indexed_builder{};
  if (!indexed_builder.initialize(indexed, 3, directory, 4)) return false;
  for (int value = 1; value <= 3; ++value)
    if (!indexed_builder.try_emplace_back(value)) return false;
  if (!indexed_builder.try_seal() || !indexed_builder.try_release())
    return false;
  return indexed.debug_validate_state();
}
