#ifndef OGI_COMPILED_MOTIF_TRANSACTION
#define OGI_COMPILED_MOTIF_TRANSACTION 0
#endif

#if OGI_COMPILED_MOTIF_TRANSACTION
#include <ogi/experimental/compiled_motif_transaction.hpp>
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

extern "C" bool ogi_compiled_motif_transaction_strict_probe(
    ogi::byte* storage, ogi::size_t storage_bytes) noexcept {
  auto region = ogi::borrowed_region<strict_recipe_tag>::try_make(
      storage, storage_bytes, 64, {23});
  if (!region) return false;
#if OGI_COMPILED_MOTIF_TRANSACTION
  using phase_type = ogi::experimental::compiled_motif_transaction<
      ogi::experimental::storage_group<strict_recipe_first, 1>,
      ogi::experimental::storage_repeat<
          2, ogi::experimental::storage_group<strict_recipe_first, 1>,
          ogi::experimental::storage_group<strict_recipe_second, 1>>,
      ogi::experimental::storage_group<strict_recipe_first, 1>>;
  phase_type phase{};
  if (!phase.try_bind(*region)) return false;
  auto made = phase.try_construct(
      [](phase_type::construction_access access) noexcept {
        ::new (static_cast<void*>(access.template group_data<0>()))
            strict_recipe_first(0);
        for (ogi::size_t block = 0; block < 2; ++block) {
          ::new (static_cast<void*>(access.template motif_data<1, 0>(block)))
              strict_recipe_first(block + 1);
          ::new (static_cast<void*>(access.template motif_data<1, 1>(block)))
              strict_recipe_second(block + 3);
        }
        ::new (static_cast<void*>(access.template group_data<2>()))
            strict_recipe_first(5);
      });
  if (!made) return false;
  auto view = phase.template try_motif_view<1, 1>(1);
  if (!view || view->block_count() != 2 || view->size() != 1 ||
      (*view)[0] == nullptr || (*view)[0]->value != 4)
    return false;
  if (!phase.try_recycle() || static_cast<bool>(*view)) return false;
  return phase.try_unbind().has_value();
#else
  auto child = region->try_subregion(0, storage_bytes, 64);
  return child.has_value() && child->data() == storage &&
         child->provenance().value == 23;
#endif
}
