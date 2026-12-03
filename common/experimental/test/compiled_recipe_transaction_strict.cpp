#ifndef OGI_COMPILED_RECIPE_TRANSACTION
#define OGI_COMPILED_RECIPE_TRANSACTION 0
#endif

#if OGI_COMPILED_RECIPE_TRANSACTION
#include <ogi/experimental/compiled_recipe_transaction.hpp>
#endif

#include <ogi/new.hpp>
#include <ogi/resource.hpp>

namespace {

struct strict_recipe_tag {};

struct strict_recipe_first {
  ogi::uint64_t value{};
  explicit strict_recipe_first(ogi::uint64_t input) noexcept : value{input} {}
  ~strict_recipe_first() noexcept { value = 0; }
};

struct alignas(64) strict_recipe_second {
  ogi::uint64_t value{};
  explicit strict_recipe_second(ogi::uint64_t input) noexcept : value{input} {}
  ~strict_recipe_second() noexcept { value = 0; }
};

}  // namespace

extern "C" bool ogi_compiled_recipe_transaction_strict_probe(
    ogi::byte* storage, ogi::size_t storage_bytes) noexcept {
  auto region = ogi::borrowed_region<strict_recipe_tag>::try_make(
      storage, storage_bytes, 64, {23});
  if (!region) return false;
#if OGI_COMPILED_RECIPE_TRANSACTION
  using phase_type = ogi::experimental::compiled_recipe_transaction<
      ogi::experimental::storage_phase_group<strict_recipe_first, 3>,
      ogi::experimental::storage_phase_group<strict_recipe_second, 2>,
      ogi::experimental::storage_phase_group<strict_recipe_first, 1>>;
  phase_type phase{};
  if (!phase.try_bind(*region)) return false;
  auto made = phase.try_construct(
      [](phase_type::construction_access access) noexcept {
        auto* first = access.template data<0>();
        auto* second = access.template data<1>();
        auto* last = access.template data<2>();
        for (ogi::size_t index = 0; index < 3; ++index)
          ::new (static_cast<void*>(first + index)) strict_recipe_first(index);
        for (ogi::size_t index = 0; index < 2; ++index)
          ::new (static_cast<void*>(second + index))
              strict_recipe_second(index + 3);
        ::new (static_cast<void*>(last)) strict_recipe_first(5);
      });
  if (!made) return false;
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
