#ifndef OGI_CDRA_CALLER_COMPILED
#define OGI_CDRA_CALLER_COMPILED 0
#endif

#include <ogi/experimental/cdra_planned_builder.hpp>

using compiled_strict_cdra =
    ogi::experimental::cooperative_dyadic_region_allocator<20, 12>;
using compiled_strict_builder =
    ogi::experimental::cdra_planned_builder<int, compiled_strict_cdra>;

extern "C" bool ogi_cdra_caller_compiled_strict_probe(
    ogi::byte* arena, ogi::size_t arena_bytes, void* metadata,
    ogi::size_t metadata_bytes) noexcept {
  compiled_strict_cdra allocator{};
  if (!allocator.initialize(arena, arena_bytes, metadata, metadata_bytes))
    return false;
  ogi::experimental::cdra_region_id directory[4]{};
#if OGI_CDRA_CALLER_COMPILED
  auto program = allocator.try_compile_allocation_program(
      {2, 0}, 3, directory, 4);
  if (!program || program->segment_count != 2 ||
      program->size != 3 * compiled_strict_cdra::leaf_size)
    return false;
  ogi::experimental::cdra_region_id lease[4]{};
  auto acquired = allocator.try_acquire_compiled(*program, lease, 4);
  if (!acquired || !allocator.release_composite(*acquired)) return false;
  compiled_strict_builder builder{};
  if (!builder.initialize_compiled(allocator, *program, 2050, lease, 4) ||
      !builder.try_abandon_unconstructed())
    return false;
#else
  auto acquired = allocator.try_acquire_composite(3, directory, 4);
  if (!acquired || !allocator.release_composite(*acquired)) return false;
#endif
  return allocator.debug_validate_state();
}
