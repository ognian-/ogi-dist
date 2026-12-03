#ifndef OGI_COMPILED_GROUP_PHASE
#define OGI_COMPILED_GROUP_PHASE 0
#endif

#include <ogi/resource.hpp>

#if OGI_COMPILED_GROUP_PHASE
#include <ogi/experimental/compiled_group_phase.hpp>
#endif

struct strict_group_tag {};

struct strict_group_first {
  ogi::uint64_t value{};
  explicit strict_group_first(ogi::uint64_t input) noexcept : value{input} {}
  ~strict_group_first() noexcept { value = 0; }
};

struct alignas(64) strict_group_second {
  ogi::uint64_t value{};
  explicit strict_group_second(ogi::uint64_t input) noexcept : value{input} {}
  ~strict_group_second() noexcept { value = 0; }
};

extern "C" bool ogi_compiled_group_phase_strict_probe(
    ogi::byte* storage, ogi::size_t storage_bytes) noexcept {
  auto region = ogi::borrowed_region<strict_group_tag>::try_make(
      storage, storage_bytes, 64, {23});
  if (!region) return false;
#if OGI_COMPILED_GROUP_PHASE
  using phase_type = ogi::experimental::compiled_group_phase<
      ogi::experimental::storage_phase_group<strict_group_first, 3>,
      ogi::experimental::storage_phase_group<strict_group_second, 2>,
      ogi::experimental::storage_phase_group<strict_group_first, 1>>;
  phase_type phase{};
  if (!phase.try_bind(*region)) return false;
  auto first = phase.template try_construct_group<0>(
      [](strict_group_first* destination, ogi::size_t count,
         ogi::size_t first_index) noexcept {
        for (ogi::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              strict_group_first(first_index + index);
      });
  if (!first) return false;
  auto second = phase.template try_construct_batch<1>(
      1, [](strict_group_second* destination, ogi::size_t count,
            ogi::size_t first_index) noexcept {
        for (ogi::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              strict_group_second(first_index + index + 3);
      });
  if (!second) return false;
  second = phase.template try_construct_batch<1>(
      1, [](strict_group_second* destination, ogi::size_t count,
            ogi::size_t first_index) noexcept {
        for (ogi::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              strict_group_second(first_index + index + 3);
      });
  if (!second) return false;
  if (!phase.template try_construct_group<2>(
          [](strict_group_first* destination, ogi::size_t count,
             ogi::size_t first_index) noexcept {
            for (ogi::size_t index = 0; index < count; ++index)
              ::new (static_cast<void*>(destination + index))
                  strict_group_first(first_index + index + 5);
          }))
    return false;
  auto view = phase.template try_view<1>();
  if (!view || view->size() != 2 || (*view)[1] == nullptr ||
      (*view)[1]->value != 4)
    return false;
  if (!phase.try_recycle() || static_cast<bool>(*view)) return false;
  return phase.try_unbind().has_value();
#else
  auto child = region->try_subregion(0, storage_bytes, 64);
  return child.has_value() && child->data() == storage &&
         child->provenance().value == 23;
#endif
}
