#ifndef OGI_CDRA_HETEROGENEOUS_PHASE
#define OGI_CDRA_HETEROGENEOUS_PHASE 0
#endif

#include <ogi/experimental/cdra.hpp>

#if OGI_CDRA_HETEROGENEOUS_PHASE
#include <ogi/experimental/cdra_heterogeneous_phase.hpp>
#endif

using strict_phase_allocator =
    ogi::experimental::cooperative_dyadic_region_allocator<20, 12>;

struct strict_phase_first {
  ogi::uint64_t value{};
  explicit strict_phase_first(ogi::uint64_t input) noexcept : value{input} {}
  ~strict_phase_first() noexcept { value = 0; }
};

struct alignas(64) strict_phase_second {
  ogi::uint64_t value{};
  explicit strict_phase_second(ogi::uint64_t input) noexcept : value{input} {}
  ~strict_phase_second() noexcept { value = 0; }
};

extern "C" bool ogi_cdra_heterogeneous_phase_strict_probe(
    ogi::byte* arena, ogi::size_t arena_bytes, void* metadata,
    ogi::size_t metadata_bytes) noexcept {
  strict_phase_allocator allocator{};
  if (!allocator.initialize(arena, arena_bytes, metadata, metadata_bytes))
    return false;
#if OGI_CDRA_HETEROGENEOUS_PHASE
  using phase_type = ogi::experimental::cdra_compiled_phase<
      strict_phase_allocator,
      ogi::experimental::cdra_phase_group<strict_phase_first, 3>,
      ogi::experimental::cdra_phase_group<strict_phase_second, 2>,
      ogi::experimental::cdra_phase_group<strict_phase_first, 1>>;
  phase_type phase{};
  if (!phase.try_enter(allocator)) return false;
  for (ogi::size_t index = 0; index < 3; ++index)
    if (!phase.template try_emplace<0>(index)) return false;
  for (ogi::size_t index = 0; index < 2; ++index)
    if (!phase.template try_emplace<1>(index + 3)) return false;
  if (!phase.template try_emplace<2>(5)) return false;
  auto view = phase.template try_view<1>();
  if (!view || view->size() != 2 || (*view)[1] == nullptr ||
      (*view)[1]->value != 4)
    return false;
  if (!phase.try_recycle()) return false;
  if (static_cast<bool>(*view)) return false;
  if (!phase.try_exit()) return false;
#else
  auto region = allocator.try_acquire(
      {0, 0, 0, ogi::experimental::cdra_placement::pack_for_coalescing,
       ogi::experimental::cdra_no_growth_order});
  if (!region || !allocator.release(*region)) return false;
#endif
  return allocator.debug_validate_state();
}
