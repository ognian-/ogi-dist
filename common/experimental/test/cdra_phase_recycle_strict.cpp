#ifndef OGI_CDRA_PHASE_RECYCLE
#define OGI_CDRA_PHASE_RECYCLE 0
#endif

#include <ogi/experimental/cdra_planned_builder.hpp>

namespace {

using strict_allocator =
    ogi::experimental::cooperative_dyadic_region_allocator<15, 12>;
using strict_builder =
    ogi::experimental::cdra_planned_builder<unsigned, strict_allocator>;

}  // namespace

extern "C" bool ogi_cdra_phase_recycle_strict_probe(
    ogi::byte* arena, void* metadata, void* frontier,
    ogi::experimental::cdra_region_id* directory) noexcept {
  strict_allocator allocator{};
  auto initialized = allocator.initialize_with_frontier(
      arena, strict_allocator::arena_size, metadata,
      strict_allocator::metadata_size, frontier,
      strict_allocator::frontier_size);
  if (!initialized) return false;
  strict_builder builder{};
  if (!builder.initialize(allocator, 17, directory, 8)) return false;
  auto value = builder.try_emplace_back(42u);
  if (!value || **value != 42u) return false;
#if OGI_CDRA_PHASE_RECYCLE
  if (!builder.try_recycle() || builder.size() != 0 || !builder.active())
    return false;
  value = builder.try_emplace_back(43u);
  if (!value || **value != 43u || !builder.try_recycle()) return false;
#endif
  return builder.try_release().has_value();
}
