#ifndef OGI_COMPILED_STORAGE_PHASE
#define OGI_COMPILED_STORAGE_PHASE 0
#endif

#include <ogi/resource.hpp>

#if OGI_COMPILED_STORAGE_PHASE
#include <ogi/experimental/compiled_storage_phase.hpp>
#endif

struct strict_storage_tag {};

struct strict_storage_first {
  ogi::uint64_t value{};
  explicit strict_storage_first(ogi::uint64_t input) noexcept : value{input} {}
  ~strict_storage_first() noexcept { value = 0; }
};

struct alignas(64) strict_storage_second {
  ogi::uint64_t value{};
  explicit strict_storage_second(ogi::uint64_t input) noexcept : value{input} {}
  ~strict_storage_second() noexcept { value = 0; }
};

extern "C" bool ogi_compiled_storage_phase_strict_probe(
    ogi::byte* storage, ogi::size_t storage_bytes) noexcept {
  auto region = ogi::borrowed_region<strict_storage_tag>::try_make(
      storage, storage_bytes, 64, {17});
  if (!region) return false;
#if OGI_COMPILED_STORAGE_PHASE
  using phase_type = ogi::experimental::compiled_storage_phase<
      ogi::experimental::storage_phase_group<strict_storage_first, 3>,
      ogi::experimental::storage_phase_group<strict_storage_second, 2>,
      ogi::experimental::storage_phase_group<strict_storage_first, 1>>;
  phase_type phase{};
  if (!phase.try_bind(*region)) return false;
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
  return phase.try_unbind().has_value();
#else
  auto child = region->try_subregion(0, storage_bytes, 64);
  return child.has_value() && child->data() == storage &&
         child->provenance().value == 17;
#endif
}
