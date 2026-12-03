#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/resource_domain.hpp>

#include <pthread.h>
#include <stdio.h>

#include <ogi/test.hpp>

namespace {

struct plan_region_tag {};
struct arena_region_tag {};

consteval bool constexpr_requirements_work() {
  ogi::resource_requirements first{
      .backing_bytes = 13,
      .metadata_bytes = 13,
      .slot_count = 2,
      .alignment = 8,
  };
  ogi::resource_requirements second{
      .backing_bytes = 9,
      .stack_bytes = 9,
      .object_count = 1,
      .alignment = 16,
      .bound = ogi::resource_bound::conservative_upper_bound,
  };
  auto composed = first.try_compose(second);
  if (!composed || composed->backing_bytes != 25 || composed->alignment != 16 ||
      composed->metadata_bytes != 13 || composed->stack_bytes != 9 ||
      composed->slot_count != 2 || composed->object_count != 1 ||
      composed->bound != ogi::resource_bound::conservative_upper_bound)
    return false;
  auto scaled = composed->try_scale(2);
  return scaled && scaled->backing_bytes == 57 &&
         scaled->metadata_bytes == 26 && scaled->stack_bytes == 18 &&
         scaled->slot_count == 4 && scaled->object_count == 2;
}

static_assert(constexpr_requirements_work());

consteval bool constexpr_nested_layout_works() {
  ogi::resource_requirements first{
      .backing_bytes = 13,
      .virtual_bytes = 5,
      .metadata_bytes = 8,
      .object_count = 2,
      .slot_count = 3,
      .internal_kernel_handles = 1,
      .alignment = 8,
  };
  ogi::resource_requirements second{
      .backing_bytes = 9,
      .committed_bytes = 4,
      .stack_bytes = 5,
      .object_count = 4,
      .slot_count = 7,
      .external_kernel_admissions = 6,
      .alignment = 16,
      .bound = ogi::resource_bound::conservative_upper_bound,
  };
  ogi::resource_layout<2> layout{};
  auto a = layout.try_append_subplan(11, first, {91});
  auto b = layout.try_append_subplan(12, second, {91});
  auto const& total = layout.requirements();
  return a && *a == 0 && b && *b == 1 && layout.size() == 2 &&
         layout[0].kind == ogi::resource_memory_kind::aggregate &&
         layout[0].offset == 0 && layout[1].offset == 16 &&
         total.backing_bytes == 25 && total.virtual_bytes == 5 &&
         total.committed_bytes == 4 && total.metadata_bytes == 8 &&
         total.stack_bytes == 5 && total.object_count == 6 &&
         total.slot_count == 10 && total.internal_kernel_handles == 1 &&
         total.external_kernel_admissions == 6 && total.alignment == 16 &&
         total.bound == ogi::resource_bound::conservative_upper_bound;
}

static_assert(constexpr_nested_layout_works());
static_assert(sizeof(ogi::optional_resource_counters<false>) == 1);
static_assert(
    ogi::sealed_safe(ogi::allocation_domain_policy::borrowed_monotonic));
static_assert(!ogi::sealed_safe(ogi::allocation_domain_policy::owned_growable));

void test_checked_requirements() {
  ogi::resource_requirements exact{
      .backing_bytes = 64,
      .committed_bytes = 64,
      .slot_count = 8,
      .alignment = 32,
  };
  CHECK(exact.validate());

  auto zero = exact.try_scale(0);
  CHECK(zero);
  CHECK(zero->backing_bytes == 0);
  CHECK(zero->alignment == 1);

  auto short_slots = ogi::one_slot_short(exact);
  CHECK(short_slots);
  CHECK(short_slots->slot_count == 7);
  ogi::resource_requirements no_slots{};
  auto cannot_shorten = ogi::one_slot_short(no_slots);
  CHECK(!cannot_shorten);
  CHECK(cannot_shorten.error() == ogi::resource_errc::insufficient_slots);

  ogi::resource_requirements invalid_alignment{.alignment = 3};
  CHECK(!invalid_alignment.validate());
  CHECK(invalid_alignment.validate().error() ==
        ogi::resource_errc::invalid_alignment);
  ogi::resource_requirements invalid_bound{
      .bound = static_cast<ogi::resource_bound>(255)};
  CHECK(!invalid_bound.validate());
  CHECK(invalid_bound.validate().error() ==
        ogi::resource_errc::unsupported_resource);

  auto expect_composition_overflow = [](auto member) {
    ogi::resource_requirements lhs{};
    ogi::resource_requirements rhs{};
    lhs.*member = static_cast<ogi::size_t>(-1);
    rhs.*member = 1;
    auto result = lhs.try_compose(rhs);
    CHECK(!result);
    CHECK(result.error() == ogi::resource_errc::arithmetic_overflow);
  };
  expect_composition_overflow(&ogi::resource_requirements::backing_bytes);
  expect_composition_overflow(&ogi::resource_requirements::virtual_bytes);
  expect_composition_overflow(&ogi::resource_requirements::committed_bytes);
  expect_composition_overflow(&ogi::resource_requirements::metadata_bytes);
  expect_composition_overflow(&ogi::resource_requirements::stack_bytes);
  expect_composition_overflow(&ogi::resource_requirements::object_count);
  expect_composition_overflow(&ogi::resource_requirements::slot_count);
  expect_composition_overflow(
      &ogi::resource_requirements::internal_kernel_handles);
  expect_composition_overflow(
      &ogi::resource_requirements::external_kernel_admissions);

  auto expect_scale_overflow = [](auto member) {
    ogi::resource_requirements value{};
    value.*member = static_cast<ogi::size_t>(-1);
    auto result = value.try_scale(2);
    CHECK(!result);
    CHECK(result.error() == ogi::resource_errc::arithmetic_overflow);
  };
  expect_scale_overflow(&ogi::resource_requirements::backing_bytes);
  expect_scale_overflow(&ogi::resource_requirements::virtual_bytes);
  expect_scale_overflow(&ogi::resource_requirements::committed_bytes);
  expect_scale_overflow(&ogi::resource_requirements::metadata_bytes);
  expect_scale_overflow(&ogi::resource_requirements::stack_bytes);
  expect_scale_overflow(&ogi::resource_requirements::object_count);
  expect_scale_overflow(&ogi::resource_requirements::slot_count);
  expect_scale_overflow(&ogi::resource_requirements::internal_kernel_handles);
  expect_scale_overflow(
      &ogi::resource_requirements::external_kernel_admissions);

  ogi::resource_requirements align_overflow{
      .backing_bytes = static_cast<ogi::size_t>(-1),
      .alignment = 1,
  };
  ogi::resource_requirements aligned_rhs{.alignment = 2};
  auto failed_alignment = align_overflow.try_compose(aligned_rhs);
  CHECK(!failed_alignment);
  CHECK(failed_alignment.error() == ogi::resource_errc::arithmetic_overflow);

  ogi::resource_capabilities committed_only{
      .mask = static_cast<ogi::uint32_t>(
          ogi::resource_capability::committed_memory),
      .maximum_alignment = 64,
  };
  CHECK(committed_only.validate(exact));
  auto unsupported = exact;
  unsupported.internal_kernel_handles = 1;
  CHECK(!committed_only.validate(unsupported));
  CHECK(committed_only.validate(unsupported).error() ==
        ogi::resource_errc::unsupported_resource);
  committed_only.maximum_alignment = 3;
  CHECK(!committed_only.validate(exact));

  printf("  checked_requirements: ok\n");
}

void test_layout_and_regions() {
  ogi::resource_layout<3> layout;
  auto metadata =
      layout.try_append(1, ogi::resource_memory_kind::metadata, 31, 16);
  auto stack = layout.try_append(2, ogi::resource_memory_kind::stack, 33, 64,
                                 ogi::resource_bound::conservative_upper_bound,
                                 ogi::resource_provenance{77});
  CHECK(metadata && *metadata == 0);
  CHECK(stack && *stack == 1);
  CHECK(layout[0].offset == 0);
  CHECK(layout[1].offset == 64);
  CHECK(layout.requirements().backing_bytes == 97);
  CHECK(layout.requirements().metadata_bytes == 31);
  CHECK(layout.requirements().stack_bytes == 33);
  CHECK(layout.requirements().alignment == 64);
  CHECK(layout.requirements().bound ==
        ogi::resource_bound::conservative_upper_bound);
  CHECK(layout.try_add_counts(2, 8, 1, 3));
  CHECK(layout.requirements().object_count == 2);
  CHECK(layout.requirements().slot_count == 8);
  CHECK(layout.requirements().internal_kernel_handles == 1);
  CHECK(layout.requirements().external_kernel_admissions == 3);

  alignas(64) ogi::byte storage[128]{};
  auto exact_root = ogi::borrowed_region<plan_region_tag>::try_make(
      storage, 97, 64, ogi::resource_provenance{77});
  CHECK(exact_root);
  auto prepared = layout.try_bind(*exact_root);
  CHECK(prepared);
  CHECK(prepared->size() == 2);
  CHECK(prepared->unused_bytes() == 0);
  CHECK((*prepared)[0].data() == storage);
  CHECK((*prepared)[0].size() == 31);
  CHECK((*prepared)[1].data() == storage + 64);
  CHECK((*prepared)[1].size() == 33);
  CHECK(prepared->bound() == ogi::resource_bound::conservative_upper_bound);

  auto short_root = ogi::one_byte_short(*exact_root);
  CHECK(short_root);
  auto short_bind = layout.try_bind(*short_root);
  CHECK(!short_bind);
  CHECK(short_bind.error() == ogi::resource_errc::insufficient_bytes);
  CHECK(short_root->data() == storage);
  CHECK(short_root->size() == 96);

  auto spare_root = ogi::borrowed_region<plan_region_tag>::try_make(
      storage, sizeof(storage), 64, ogi::resource_provenance{77});
  auto spare_bind = layout.try_bind(*spare_root);
  CHECK(spare_bind);
  CHECK(spare_bind->unused_bytes() == sizeof(storage) - 97);
  auto understated_alignment = ogi::borrowed_region<plan_region_tag>::try_make(
      storage, 97, 1, ogi::resource_provenance{77});
  auto understated_bind = layout.try_bind(*understated_alignment);
  CHECK(!understated_bind);
  CHECK(understated_bind.error() == ogi::resource_errc::invalid_alignment);

  auto wrong_provenance = ogi::borrowed_region<plan_region_tag>::try_make(
      storage, 97, 64, ogi::resource_provenance{78});
  auto provenance_bind = layout.try_bind(*wrong_provenance);
  CHECK(!provenance_bind);
  CHECK(provenance_bind.error() == ogi::resource_errc::provenance_mismatch);

  auto invalid_region = ogi::borrowed_region<plan_region_tag>::try_make(
      nullptr, 1, 1, ogi::resource_provenance{77});
  CHECK(!invalid_region);
  auto invalid_region_alignment =
      ogi::borrowed_region<plan_region_tag>::try_make(storage, 1, 3);
  CHECK(!invalid_region_alignment);
  auto misaligned_region =
      ogi::borrowed_region<plan_region_tag>::try_make(storage + 1, 1, 2);
  CHECK(!misaligned_region);

  auto first = ogi::borrowed_region<plan_region_tag>::try_make(
      storage, 64, 1, ogi::resource_provenance{77});
  auto overlap = ogi::borrowed_region<plan_region_tag>::try_make(
      storage + 32, 64, 1, ogi::resource_provenance{77});
  auto adjacent = ogi::borrowed_region<plan_region_tag>::try_make(
      storage + 64, 64, 1, ogi::resource_provenance{77});
  ogi::borrowed_region<plan_region_tag> overlapping[]{*first, *overlap};
  ogi::borrowed_region<plan_region_tag> disjoint[]{*first, *adjacent};
  CHECK(!ogi::validate_non_overlapping_regions(overlapping, 2));
  CHECK(ogi::validate_non_overlapping_regions(overlapping, 2).error() ==
        ogi::resource_errc::region_overlap);
  CHECK(ogi::validate_non_overlapping_regions(disjoint, 2));
  CHECK(!ogi::validate_non_overlapping_regions<plan_region_tag>(nullptr, 1));
  auto subregion_overflow =
      first->try_subregion(static_cast<ogi::size_t>(-1), 2, first->alignment());
  CHECK(!subregion_overflow);
  CHECK(subregion_overflow.error() == ogi::resource_errc::arithmetic_overflow);

  auto prior = layout.requirements();
  auto duplicate =
      layout.try_append(2, ogi::resource_memory_kind::committed, 1, 1);
  CHECK(!duplicate);
  CHECK(duplicate.error() == ogi::resource_errc::duplicate_resource_id);
  CHECK(layout.requirements() == prior);
  auto invalid_append =
      layout.try_append(3, ogi::resource_memory_kind::committed, 1, 3);
  CHECK(!invalid_append);
  CHECK(layout.size() == 2);
  CHECK(layout.requirements() == prior);
  auto overflow_append = layout.try_append(
      3, ogi::resource_memory_kind::committed, static_cast<ogi::size_t>(-1), 1);
  CHECK(!overflow_append);
  CHECK(layout.size() == 2);
  CHECK(layout.requirements() == prior);
  auto invalid_kind =
      layout.try_append(3, static_cast<ogi::resource_memory_kind>(255), 1, 1);
  CHECK(!invalid_kind);
  CHECK(invalid_kind.error() == ogi::resource_errc::unsupported_resource);
  CHECK(layout.size() == 2);
  CHECK(layout.try_append(3, ogi::resource_memory_kind::committed, 1, 1));
  auto over_capacity =
      layout.try_append(4, ogi::resource_memory_kind::committed, 1, 1);
  CHECK(!over_capacity);
  CHECK(over_capacity.error() == ogi::resource_errc::layout_capacity_exhausted);

  ogi::resource_layout<1> count_layout;
  CHECK(count_layout.try_add_counts(0, static_cast<ogi::size_t>(-1), 0, 0));
  auto count_before = count_layout.requirements();
  auto count_overflow = count_layout.try_add_counts(0, 1, 0, 0);
  CHECK(!count_overflow);
  CHECK(count_overflow.error() == ogi::resource_errc::arithmetic_overflow);
  CHECK(count_layout.requirements() == count_before);

  printf("  layout_and_regions: ok\n");
}

void test_nested_layout() {
  ogi::resource_requirements first{
      .backing_bytes = 13,
      .virtual_bytes = 5,
      .metadata_bytes = 8,
      .object_count = 2,
      .slot_count = 3,
      .internal_kernel_handles = 1,
      .alignment = 8,
  };
  ogi::resource_requirements second{
      .backing_bytes = 9,
      .committed_bytes = 4,
      .stack_bytes = 5,
      .object_count = 4,
      .slot_count = 7,
      .external_kernel_admissions = 6,
      .alignment = 16,
      .bound = ogi::resource_bound::conservative_upper_bound,
  };
  ogi::resource_layout<2> layout{};
  CHECK(layout.try_append_subplan(11, first, {91}));
  CHECK(layout.try_append_subplan(12, second, {91}));
  CHECK(layout[0].kind == ogi::resource_memory_kind::aggregate);
  CHECK(layout[0].offset == 0);
  CHECK(layout[0].bytes == 13);
  CHECK(layout[1].offset == 16);
  CHECK(layout[1].bytes == 9);
  CHECK(layout.requirements().backing_bytes == 25);
  CHECK(layout.requirements().virtual_bytes == 5);
  CHECK(layout.requirements().committed_bytes == 4);
  CHECK(layout.requirements().metadata_bytes == 8);
  CHECK(layout.requirements().stack_bytes == 5);
  CHECK(layout.requirements().object_count == 6);
  CHECK(layout.requirements().slot_count == 10);
  CHECK(layout.requirements().internal_kernel_handles == 1);
  CHECK(layout.requirements().external_kernel_admissions == 6);
  CHECK(layout.requirements().alignment == 16);

  alignas(16) ogi::byte bytes[25]{};
  auto root = ogi::borrowed_region<plan_region_tag>::try_make(
      bytes, sizeof(bytes), 16, {91});
  CHECK(root);
  auto bound = layout.try_bind(*root);
  CHECK(bound);
  CHECK((*bound)[0].data() == bytes);
  CHECK((*bound)[0].size() == 13);
  CHECK((*bound)[1].data() == bytes + 16);
  CHECK((*bound)[1].size() == 9);

  auto prior = layout.requirements();
  auto duplicate = layout.try_append_subplan(12, first);
  CHECK(!duplicate);
  CHECK(duplicate.error() == ogi::resource_errc::layout_capacity_exhausted);
  CHECK(layout.requirements() == prior);

  ogi::resource_layout<2> validation{};
  CHECK(validation.try_append_subplan(1, first));
  auto duplicate_before_capacity = validation.try_append_subplan(1, second);
  CHECK(!duplicate_before_capacity);
  CHECK(duplicate_before_capacity.error() ==
        ogi::resource_errc::duplicate_resource_id);
  ogi::resource_requirements invalid{.alignment = 3};
  auto invalid_result = validation.try_append_subplan(2, invalid);
  CHECK(!invalid_result);
  CHECK(invalid_result.error() == ogi::resource_errc::invalid_alignment);
  CHECK(validation.size() == 1);

  ogi::resource_layout<2> overflow{};
  ogi::resource_requirements maximum{
      .backing_bytes = static_cast<ogi::size_t>(-1), .alignment = 1};
  CHECK(overflow.try_append_subplan(1, maximum));
  auto overflow_result = overflow.try_append_subplan(2, first);
  CHECK(!overflow_result);
  CHECK(overflow_result.error() == ogi::resource_errc::arithmetic_overflow);
  CHECK(overflow.size() == 1);

  ogi::resource_layout<1> leaves_only{};
  auto aggregate_leaf = leaves_only.try_append(
      1, ogi::resource_memory_kind::aggregate, 1, 1);
  CHECK(!aggregate_leaf);
  CHECK(aggregate_leaf.error() == ogi::resource_errc::policy_mismatch);

  printf("  nested_layout: ok\n");
}

void test_domains_and_failure_injection() {
  alignas(64) ogi::byte storage[128]{};
  auto region = ogi::borrowed_region<arena_region_tag>::try_make(
      storage, sizeof(storage), 64, ogi::resource_provenance{91});
  CHECK(region);

  ogi::monotonic_region_provider provider{*region};
  auto domain = ogi::allocation_domain_ref::bind(provider);
  CHECK(domain.valid());
  CHECK(domain.is_sealed_safe());
  CHECK(domain.policy() == ogi::allocation_domain_policy::borrowed_monotonic);

  auto first = domain.try_allocate({.bytes = 1, .alignment = 1});
  auto second = domain.try_allocate({.bytes = 16, .alignment = 16});
  CHECK(first && first->data == storage);
  CHECK(second);
  CHECK((reinterpret_cast<ogi::uintptr_t>(second->data) & 15) == 0);
  CHECK(second->provenance == ogi::resource_provenance{91});
  auto before_rejection = provider.consumed_bytes();
  auto rejected = domain.try_allocate({.bytes = 256, .alignment = 1});
  CHECK(!rejected);
  CHECK(rejected.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(provider.consumed_bytes() == before_rejection);
  CHECK(domain.snapshot().rejections == 1);

  auto invalid_alignment = domain.try_allocate({.bytes = 1, .alignment = 3});
  CHECK(!invalid_alignment);
  CHECK(invalid_alignment.error() == ogi::resource_errc::invalid_alignment);
  CHECK(provider.consumed_bytes() == before_rejection);

  auto foreign = *first;
  foreign.provenance = ogi::resource_provenance{92};
  auto foreign_release = domain.try_deallocate(foreign);
  CHECK(!foreign_release);
  CHECK(foreign_release.error() == ogi::resource_errc::provenance_mismatch);
  CHECK(domain.try_deallocate(*second));
  auto invalid_block = *second;
  invalid_block.alignment = 3;
  auto invalid_release = domain.try_deallocate(invalid_block);
  CHECK(!invalid_release);
  CHECK(invalid_release.error() == ogi::resource_errc::invalid_deallocation);

  auto short_region = ogi::one_byte_short(*region);
  ogi::monotonic_region_provider short_provider{*short_region};
  auto short_domain = ogi::allocation_domain_ref::bind(short_provider);
  auto exact_fit = domain.try_allocate(
      {.bytes = sizeof(storage) - provider.consumed_bytes(), .alignment = 1});
  CHECK(exact_fit);
  auto one_byte_too_large =
      short_domain.try_allocate({.bytes = sizeof(storage), .alignment = 1});
  CHECK(!one_byte_too_large);
  CHECK(short_provider.consumed_bytes() == 0);

  alignas(64) ogi::byte injected_storage[64]{};
  auto injected_region = ogi::borrowed_region<arena_region_tag>::try_make(
      injected_storage, sizeof(injected_storage), 64,
      ogi::resource_provenance{93});
  ogi::monotonic_region_provider injected_upstream{*injected_region};
  auto upstream_domain = ogi::allocation_domain_ref::bind(injected_upstream);
  ogi::failure_injection_provider injected{upstream_domain, 1};
  auto injected_domain = ogi::allocation_domain_ref::bind(injected);
  CHECK(injected_domain.try_allocate({.bytes = 8, .alignment = 8}));
  auto upstream_before_failure = injected_upstream.consumed_bytes();
  auto forced = injected_domain.try_allocate({.bytes = 8, .alignment = 8});
  CHECK(!forced);
  CHECK(forced.error() == ogi::resource_errc::injected_failure);
  CHECK(injected_upstream.consumed_bytes() == upstream_before_failure);
  CHECK(injected_domain.try_allocate({.bytes = 8, .alignment = 8}));
  CHECK(injected.attempts() == 3);
  CHECK(injected_domain.snapshot().failures == 1);

  printf("  domains_and_failure_injection: ok\n");
}

struct counter_thread_context {
  ogi::resource_counters* counters;
  ogi::size_t iterations;
};

void* exercise_counters(void* opaque) {
  auto& context = *static_cast<counter_thread_context*>(opaque);
  for (ogi::size_t i = 0; i < context.iterations; ++i) {
    while (!context.counters->try_acquire()) {
    }
    context.counters->release();
  }
  return nullptr;
}

void test_counters() {
  ogi::resource_counters counters{2};
  CHECK(counters.try_acquire(2));
  CHECK(!counters.try_acquire());
  counters.release(2);
  counters.record_failure(2);
  counters.record_fallback(3);
  counters.record_mapping(4);
  counters.record_syscall(5);
  auto snapshot = counters.snapshot();
  CHECK(snapshot.current == 0);
  CHECK(snapshot.capacity == 2);
  CHECK(snapshot.high_water == 2);
  CHECK(snapshot.rejections == 1);
  CHECK(snapshot.failures == 2);
  CHECK(snapshot.fallbacks == 3);
  CHECK(snapshot.mappings == 4);
  CHECK(snapshot.syscalls == 5);

  ogi::resource_counters saturated{1};
  saturated.record_failure(static_cast<ogi::size_t>(-1));
  saturated.record_failure();
  CHECK(saturated.snapshot().failures == static_cast<ogi::size_t>(-1));

  ogi::resource_counters concurrent{2};
#if defined(OGI_TSAN)
  constexpr ogi::size_t iterations = 500;
#else
  constexpr ogi::size_t iterations = 4000;
#endif
  counter_thread_context context{&concurrent, iterations};
  pthread_t threads[4]{};
  for (auto& thread : threads)
    CHECK(pthread_create(&thread, nullptr, exercise_counters, &context) == 0);
  for (auto thread : threads) CHECK(pthread_join(thread, nullptr) == 0);
  auto concurrent_snapshot = concurrent.snapshot();
  CHECK(concurrent_snapshot.current == 0);
  CHECK(concurrent_snapshot.capacity == 2);
  CHECK(concurrent_snapshot.high_water >= 1);
  CHECK(concurrent_snapshot.high_water <= 2);

  ogi::optional_resource_counters<false> disabled{100};
  CHECK(disabled.try_acquire(1000));
  disabled.release(1000);
  disabled.record_failure();
  CHECK(disabled.snapshot() == ogi::resource_snapshot{});

  printf("  allocation_free_counters: ok\n");
}

}  // namespace

int main() {
  printf("test_resource:\n");
  test_checked_requirements();
  test_layout_and_regions();
  test_nested_layout();
  test_domains_and_failure_injection();
  test_counters();
  return ogi::test::report("test_resource");
}
