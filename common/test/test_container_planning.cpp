#include <ogi/chain.hpp>
#include <ogi/coro/runtime.hpp>
#include <ogi/fenwick.hpp>
#include <ogi/flat_map.hpp>
#include <ogi/hash_map.hpp>
#include <ogi/memory.hpp>
#include <ogi/semiring.hpp>
#include <ogi/small_vector.hpp>
#include <ogi/sort.hpp>
#include <ogi/sparse_matrix.hpp>
#include <ogi/u8text.hpp>

#include <stdio.h>

#include <ogi/test.hpp>

namespace {

using page_alloc_t = ogi::page_allocator<32, 14>;
using chain_alloc_t = ogi::chain_allocator<page_alloc_t>;
using chain_t = ogi::chain<int, chain_alloc_t>;
using vector_t = ogi::small_vector<int, 0, chain_alloc_t>;
using hash_t = ogi::hash_map<int, int, page_alloc_t>;
using flat_t = ogi::flat_map<int, int, chain_alloc_t>;
using fenwick_t = ogi::fenwick<int, chain_alloc_t>;
using text_t = ogi::u8text<page_alloc_t>;
using text_storage_t = ogi::storage<text_t>;
using text_locator_t = ogi::locate_ref<text_storage_t>;
using text_view_t = ogi::view<text_t, text_locator_t>;
using semiring_t = ogi::probabilistic_semiring;

struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<page_alloc_t> page_metadata;
  ogi::test::metadata_buffer<chain_alloc_t> chain_metadata;
  page_alloc_t page_alloc;
  chain_alloc_t chain_alloc;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        page_metadata{},
        chain_metadata{},
        page_alloc{page_metadata.data(), region.as_span().data},
        chain_alloc{page_alloc, chain_metadata.data()} {}
};

template <ogi::size_t Index>
struct phase14_resource_key {};

template <ogi::size_t Index>
using phase14_component =
    ogi::runtime_resource_component<phase14_resource_key<Index>>;

ogi::resource_requirements require(
    ogi::expected<ogi::resource_requirements, ogi::resource_errc>
        result) noexcept {
  CHECK(result.has_value());
  if (!result) ogi::trap();
  return *result;
}

void test_phase14_queries_compose_in_runtime_plan() {
  test_env env;
  ogi::triplet<semiring_t> entries[] = {
      {0, 0, semiring_t{1.0}},
      {1, 1, semiring_t{2.0}},
  };
  auto matrix = ogi::from_triplets_owned<semiring_t, chain_alloc_t>(
      env.chain_alloc, 2, 2, entries, 2);

  ogi::resource_requirements parts[] = {
      require(chain_t::requirements_for_append_capacity(32)),
      require(chain_t::requirements_for_insert_range(32)),
      require(vector_t::requirements_for_capacity(32)),
      require(hash_t::requirements_for_entries(32)),
      require(flat_t::requirements_for_capacity(32)),
      require(flat_t::unsorted_workspace_requirements(32)),
      require(fenwick_t::requirements_for_capacity(32)),
      require(text_view_t::requirements_for_capacity(32)),
      require(ogi::sort_in_place_requirements(32)),
      require(ogi::from_triplets_workspace_requirements<semiring_t>(32)),
      require(ogi::transpose_workspace_requirements(matrix)),
      require(ogi::spmm_workspace_requirements(matrix, matrix)),
      require(ogi::add_workspace_requirements(matrix, matrix)),
  };

  auto plan = ogi::runtime_plan{
      phase14_component<0>{parts[0]}, phase14_component<1>{parts[1]},
      phase14_component<2>{parts[2]}, phase14_component<3>{parts[3]},
      phase14_component<4>{parts[4]}, phase14_component<5>{parts[5]},
      phase14_component<6>{parts[6]}, phase14_component<7>{parts[7]},
      phase14_component<8>{parts[8]}, phase14_component<9>{parts[9]},
      phase14_component<10>{parts[10]}, phase14_component<11>{parts[11]},
      phase14_component<12>{parts[12]},
  };
  using plan_t = decltype(plan);
  using runtime_t = typename plan_t::runtime_type;

  auto valid = plan.validate();
  auto layout = plan.try_layout();
  auto total = plan.requirements();
  CHECK(valid.has_value());
  CHECK(layout.has_value());
  CHECK(total.has_value());
  if (!layout || !total) ogi::trap();
  CHECK(layout->size() == plan_t::component_count + 1);

  ogi::resource_requirements component_total{};
  for (ogi::size_t i = 0; i < plan_t::component_count; ++i) {
    CHECK((*layout)[i].bytes == parts[i].backing_bytes);
    CHECK((*layout)[i].alignment == parts[i].alignment);
    auto composed = component_total.try_compose(parts[i]);
    CHECK(composed.has_value());
    if (!composed) ogi::trap();
    component_total = *composed;
  }

  auto const& control = (*layout)[plan_t::component_count];
  CHECK(control.bytes == sizeof(runtime_t::core_type));
  CHECK(control.offset + control.bytes == total->backing_bytes);
  CHECK(total->virtual_bytes == component_total.virtual_bytes);
  CHECK(total->committed_bytes == component_total.committed_bytes);
  CHECK(total->stack_bytes == component_total.stack_bytes);
  CHECK(total->slot_count == component_total.slot_count);
  CHECK(total->internal_kernel_handles ==
        component_total.internal_kernel_handles);
  CHECK(total->external_kernel_admissions ==
        component_total.external_kernel_admissions);
  CHECK(total->metadata_bytes ==
        component_total.metadata_bytes + sizeof(runtime_t::core_type));
  CHECK(total->object_count == component_total.object_count +
                                   plan_t::component_count + 1);

  printf("  phase14_queries_compose_in_runtime_plan: ok\n");
}

}  // namespace

int main() {
  printf("container_planning:\n");
  test_phase14_queries_compose_in_runtime_plan();
  return ::ogi::test::report("test_container_planning");
}
