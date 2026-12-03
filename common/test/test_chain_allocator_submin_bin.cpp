#include <ogi/memory.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

using page_alloc_t = ogi::page_allocator<32, 14>;
using off_ca_t = ogi::chain_allocator<page_alloc_t,
                                      ogi::chain_allocator_no_slab_policy>;
using on_ca_t = ogi::chain_allocator<
    page_alloc_t, ogi::chain_allocator_no_slab_policy,
    ogi::chain_allocator_sub_min_bin_policy>;
using default_slab_on_ca_t = ogi::chain_allocator<
    page_alloc_t, ogi::chain_allocator_default_slab_policy,
    ogi::chain_allocator_sub_min_bin_policy>;

static_assert(!off_ca_t::debug_sub_min_bin_enabled());
static_assert(on_ca_t::debug_sub_min_bin_enabled());
static_assert(on_ca_t::sub_min_bin_record_bytes == 8);
static_assert(on_ca_t::sub_min_bin_record_bytes < on_ca_t::min_hole_size);
static_assert(on_ca_t::debug_sub_min_bin_record_bytes() ==
              on_ca_t::sub_min_bin_record_bytes);
static_assert(default_slab_on_ca_t::debug_slab_enabled());
static_assert(default_slab_on_ca_t::debug_sub_min_bin_enabled());

template <class CA>
struct env_t {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<page_alloc_t> pa_meta;
  page_alloc_t pa;
  ogi::test::metadata_buffer<CA> ca_meta;
  CA ca;

  env_t() noexcept
      : region{ogi::size_t{1} << 32},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

struct tiny_hole {
  on_ca_t::size_type offset;
  on_ca_t::size_type size;
};

static size_t sum_holes(tiny_hole const* holes, size_t n) noexcept {
  size_t total = 0;
  for (size_t i = 0; i < n; ++i) total += static_cast<size_t>(holes[i].size);
  return total;
}

template <class CA>
static void free_page_including_holes(CA& ca, typename CA::segment page,
                                      tiny_hole const* holes,
                                      size_t n) noexcept {
  auto cursor = static_cast<typename CA::size_type>(0);
  for (size_t i = 0; i < n; ++i) {
    auto off = static_cast<typename CA::size_type>(holes[i].offset);
    auto sz = static_cast<typename CA::size_type>(holes[i].size);
    if (off > cursor) ca.deallocate(page.data + cursor, off - cursor);
    ca.deallocate(page.data + off, sz);
    cursor = static_cast<typename CA::size_type>(off + sz);
  }
  if (cursor < page.count) ca.deallocate(page.data + cursor, page.count - cursor);
}

template <class CA>
static void free_page_excluding_holes(CA& ca, typename CA::segment page,
                                      tiny_hole const* holes,
                                      size_t n) noexcept {
  auto cursor = static_cast<typename CA::size_type>(0);
  for (size_t i = 0; i < n; ++i) {
    auto off = static_cast<typename CA::size_type>(holes[i].offset);
    auto sz = static_cast<typename CA::size_type>(holes[i].size);
    if (off > cursor) ca.deallocate(page.data + cursor, off - cursor);
    cursor = static_cast<typename CA::size_type>(off + sz);
  }
  if (cursor < page.count) ca.deallocate(page.data + cursor, page.count - cursor);
}

static size_t run_positive_off() {
  env_t<off_ca_t> env;
  tiny_hole holes[] = {
      {static_cast<on_ca_t::size_type>(256),
       static_cast<on_ca_t::size_type>(on_ca_t::sub_min_bin_record_bytes)},
      {static_cast<on_ca_t::size_type>(512),
       static_cast<on_ca_t::size_type>(on_ca_t::sub_min_bin_record_bytes + 4)},
      {static_cast<on_ca_t::size_type>(640),
       static_cast<on_ca_t::size_type>(on_ca_t::sub_min_bin_record_bytes * 2)},
      {static_cast<on_ca_t::size_type>(768),
       static_cast<on_ca_t::size_type>(on_ca_t::min_hole_size - 1)},
  };
  constexpr size_t hole_count = sizeof(holes) / sizeof(holes[0]);
  auto expected = sum_holes(holes, hole_count);

  auto page = env.ca.allocate(
      static_cast<off_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(page.data != nullptr);
  CHECK(page.count == page_alloc_t::page_size);

  for (size_t i = 0; i < hole_count; ++i) {
    env.ca.deallocate(page.data + holes[i].offset,
                      static_cast<off_ca_t::size_type>(holes[i].size));
    CHECK(env.ca.debug_validate_state());
  }

  auto before = env.ca.debug_memory_stats_snapshot();
  CHECK(before.sub_min_hole_waste_estimate == expected);
  CHECK(before.reclaimed_sub_min_bytes == 0);
  CHECK(before.unrecyclable_sub_min_hole_bytes == expected);

  off_ca_t::segment fresh[hole_count];
  for (size_t i = 0; i < hole_count; ++i) {
    fresh[i] = env.ca.allocate(static_cast<off_ca_t::size_type>(holes[i].size));
    CHECK(fresh[i].data != nullptr);
    CHECK(fresh[i].data != page.data + holes[i].offset);
    CHECK(env.ca.debug_validate_state());
  }

  auto after = env.ca.debug_memory_stats_snapshot();
  CHECK(after.sub_min_hole_waste_estimate == expected);
  CHECK(after.reclaimed_sub_min_bytes == 0);
  CHECK(after.unrecyclable_sub_min_hole_bytes == expected);

  for (size_t i = 0; i < hole_count; ++i)
    env.ca.deallocate(fresh[i].data, fresh[i].count);
  free_page_excluding_holes(env.ca, page, holes, hole_count);
  CHECK(env.ca.debug_validate_state());
  return after.sub_min_hole_waste_estimate;
}

static void test_recyclable_window_reuses_sub_min_holes() {
  auto off_waste_after_realloc = run_positive_off();

  env_t<on_ca_t> env;
  tiny_hole holes[] = {
      {static_cast<on_ca_t::size_type>(256),
       static_cast<on_ca_t::size_type>(on_ca_t::sub_min_bin_record_bytes)},
      {static_cast<on_ca_t::size_type>(512),
       static_cast<on_ca_t::size_type>(on_ca_t::sub_min_bin_record_bytes + 4)},
      {static_cast<on_ca_t::size_type>(640),
       static_cast<on_ca_t::size_type>(on_ca_t::sub_min_bin_record_bytes * 2)},
      {static_cast<on_ca_t::size_type>(768),
       static_cast<on_ca_t::size_type>(on_ca_t::min_hole_size - 1)},
  };
  constexpr size_t hole_count = sizeof(holes) / sizeof(holes[0]);
  auto expected = sum_holes(holes, hole_count);

  auto page = env.ca.allocate(
      static_cast<on_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(page.data != nullptr);
  CHECK(page.count == page_alloc_t::page_size);

  for (size_t i = 0; i < hole_count; ++i) {
    env.ca.deallocate(page.data + holes[i].offset, holes[i].size);
    CHECK(env.ca.debug_validate_state());
  }

  auto before = env.ca.debug_memory_stats_snapshot();
  CHECK(before.sub_min_hole_waste_estimate == expected);
  CHECK(before.reclaimed_sub_min_bytes == 0);
  CHECK(before.unrecyclable_sub_min_hole_bytes == 0);

  on_ca_t::segment reused[hole_count];
  for (size_t i = 0; i < hole_count; ++i) {
    reused[i] = env.ca.allocate(holes[i].size);
    CHECK(reused[i].data == page.data + holes[i].offset);
    CHECK(reused[i].count == holes[i].size);
    CHECK(env.ca.debug_validate_state());
  }

  auto after = env.ca.debug_memory_stats_snapshot();
  CHECK(after.reclaimed_sub_min_bytes == expected);
  CHECK(after.sub_min_hole_waste_estimate < off_waste_after_realloc);
  CHECK(after.sub_min_hole_waste_estimate == 0);
  CHECK(after.unrecyclable_sub_min_hole_bytes == 0);

  free_page_including_holes(env.ca, page, holes, hole_count);
  auto reclaimed = env.ca.debug_memory_stats_snapshot();
  CHECK(reclaimed.large_page_count == 0);
  CHECK(reclaimed.sub_min_hole_waste_estimate == 0);
  CHECK(reclaimed.unrecyclable_sub_min_hole_bytes == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  recyclable_window_reuses_sub_min_holes: ok\n");
}

static void test_slab_path_reuses_sub_min_bin_before_slab_pages() {
  env_t<default_slab_on_ca_t> env;
  auto hole_size = static_cast<default_slab_on_ca_t::size_type>(
      default_slab_on_ca_t::sub_min_bin_record_bytes);
  auto offset = static_cast<default_slab_on_ca_t::size_type>(512);
  CHECK(hole_size < default_slab_on_ca_t::min_hole_size);
  CHECK(static_cast<size_t>(hole_size) <=
        default_slab_on_ca_t::debug_slab_max_slot_bytes());

  auto seed_slot = env.ca.allocate(hole_size);
  CHECK(seed_slot.data != nullptr);
  CHECK(seed_slot.count >= hole_size);
  auto seeded = env.ca.debug_memory_stats_snapshot();
  CHECK(seeded.active_slab_pages == 1);

  auto page = env.ca.allocate(
      static_cast<default_slab_on_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(page.data != nullptr);
  CHECK(page.count == page_alloc_t::page_size);

  env.ca.deallocate(page.data + offset, hole_size);
  auto before = env.ca.debug_memory_stats_snapshot();
  CHECK(before.sub_min_hole_waste_estimate == hole_size);
  CHECK(before.reclaimed_sub_min_bytes == 0);
  CHECK(before.unrecyclable_sub_min_hole_bytes == 0);
  CHECK(before.active_slab_pages == 1);
  CHECK(env.ca.debug_validate_state());

  auto reused = env.ca.allocate(hole_size);
  CHECK(reused.data == page.data + offset);
  CHECK(reused.count == hole_size);
  auto after = env.ca.debug_memory_stats_snapshot();
  CHECK(after.reclaimed_sub_min_bytes == hole_size);
  CHECK(after.sub_min_hole_waste_estimate == 0);
  CHECK(after.unrecyclable_sub_min_hole_bytes == 0);
  CHECK(after.active_slab_pages == 1);
  CHECK(env.ca.debug_validate_state());

  env.ca.deallocate(seed_slot.data, seed_slot.count);
  tiny_hole hole{static_cast<on_ca_t::size_type>(offset),
                 static_cast<on_ca_t::size_type>(hole_size)};
  free_page_including_holes(env.ca, page, &hole, 1);
  auto reclaimed = env.ca.debug_memory_stats_snapshot();
  CHECK(reclaimed.large_page_count == 0);
  CHECK(reclaimed.active_slab_pages == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  slab_path_reuses_sub_min_bin_before_slab_pages: ok\n");
}

static void test_whole_page_reclaim_drops_binned_records() {
  env_t<on_ca_t> env;
  auto page = env.ca.allocate(
      static_cast<on_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(page.data != nullptr);
  CHECK(page.count == page_alloc_t::page_size);

  tiny_hole hole{
      static_cast<on_ca_t::size_type>(512),
      static_cast<on_ca_t::size_type>(on_ca_t::sub_min_bin_record_bytes)};
  env.ca.deallocate(page.data + hole.offset, hole.size);
  auto before = env.ca.debug_memory_stats_snapshot();
  CHECK(before.sub_min_hole_waste_estimate == hole.size);
  CHECK(before.reclaimed_sub_min_bytes == 0);
  CHECK(before.unrecyclable_sub_min_hole_bytes == 0);
  CHECK(env.ca.debug_validate_state());

  free_page_excluding_holes(env.ca, page, &hole, 1);
  auto after = env.ca.debug_memory_stats_snapshot();
  CHECK(after.large_page_count == 0);
  CHECK(after.sub_min_hole_waste_estimate == 0);
  CHECK(after.unrecyclable_sub_min_hole_bytes == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  whole_page_reclaim_drops_binned_records: ok\n");
}

static void test_unaligned_record_sized_hole_remains_unrecyclable() {
  env_t<on_ca_t> env;
  auto page = env.ca.allocate(
      static_cast<on_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(page.data != nullptr);
  CHECK(page.count == page_alloc_t::page_size);

  auto offset = static_cast<on_ca_t::size_type>(513);
  auto size = static_cast<on_ca_t::size_type>(
      on_ca_t::sub_min_bin_record_bytes);
  CHECK(size < on_ca_t::min_hole_size);
  CHECK(static_cast<size_t>(offset) % alignof(on_ca_t::size_type) != 0);

  env.ca.deallocate(page.data + offset, size);
  CHECK(env.ca.debug_validate_state());

  auto before = env.ca.debug_memory_stats_snapshot();
  CHECK(before.sub_min_hole_waste_estimate == size);
  CHECK(before.reclaimed_sub_min_bytes == 0);
  CHECK(before.unrecyclable_sub_min_hole_bytes == size);

  auto fresh = env.ca.allocate(size);
  CHECK(fresh.data != nullptr);
  CHECK(fresh.data != page.data + offset);
  auto after = env.ca.debug_memory_stats_snapshot();
  CHECK(after.reclaimed_sub_min_bytes == 0);
  CHECK(after.sub_min_hole_waste_estimate == size);
  CHECK(after.unrecyclable_sub_min_hole_bytes == size);
  CHECK(env.ca.debug_validate_state());

  env.ca.deallocate(fresh.data, fresh.count);
  tiny_hole hole{offset, size};
  free_page_excluding_holes(env.ca, page, &hole, 1);
  auto reclaimed = env.ca.debug_memory_stats_snapshot();
  CHECK(reclaimed.large_page_count == 0);
  CHECK(reclaimed.sub_min_hole_waste_estimate == 0);
  CHECK(reclaimed.unrecyclable_sub_min_hole_bytes == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  unaligned_record_sized_hole_remains_unrecyclable: ok\n");
}

static void test_below_record_floor_remains_unrecyclable() {
  env_t<on_ca_t> env;
  auto page = env.ca.allocate(
      static_cast<on_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(page.data != nullptr);
  CHECK(page.count == page_alloc_t::page_size);

  auto offset = static_cast<on_ca_t::size_type>(512);
  auto tiny = static_cast<on_ca_t::size_type>(1);
  CHECK(tiny < on_ca_t::sub_min_bin_record_bytes);
  env.ca.deallocate(page.data + offset, tiny);
  CHECK(env.ca.debug_validate_state());

  auto before = env.ca.debug_memory_stats_snapshot();
  CHECK(before.sub_min_hole_waste_estimate == tiny);
  CHECK(before.reclaimed_sub_min_bytes == 0);
  CHECK(before.unrecyclable_sub_min_hole_bytes == tiny);

  auto fresh = env.ca.allocate(tiny);
  CHECK(fresh.data != nullptr);
  CHECK(fresh.data != page.data + offset);
  auto after = env.ca.debug_memory_stats_snapshot();
  CHECK(after.reclaimed_sub_min_bytes == 0);
  CHECK(after.sub_min_hole_waste_estimate == tiny);
  CHECK(after.unrecyclable_sub_min_hole_bytes == tiny);
  CHECK(env.ca.debug_validate_state());

  env.ca.deallocate(fresh.data, fresh.count);
  tiny_hole hole{offset, tiny};
  free_page_excluding_holes(env.ca, page, &hole, 1);
  auto reclaimed = env.ca.debug_memory_stats_snapshot();
  CHECK(reclaimed.large_page_count == 0);
  CHECK(reclaimed.sub_min_hole_waste_estimate == 0);
  CHECK(reclaimed.unrecyclable_sub_min_hole_bytes == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  below_record_floor_remains_unrecyclable: ok\n");
}

static void test_default_policy_stays_off() {
  env_t<off_ca_t> env;
  auto page = env.ca.allocate(
      static_cast<off_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(page.data != nullptr);

  auto offset = static_cast<off_ca_t::size_type>(1024);
  auto recyclable = static_cast<off_ca_t::size_type>(
      off_ca_t::sub_min_bin_record_bytes);
  CHECK(recyclable < off_ca_t::min_hole_size);
  env.ca.deallocate(page.data + offset, recyclable);

  auto before = env.ca.debug_memory_stats_snapshot();
  CHECK(before.sub_min_hole_waste_estimate == recyclable);
  CHECK(before.reclaimed_sub_min_bytes == 0);
  CHECK(before.unrecyclable_sub_min_hole_bytes == recyclable);

  auto fresh = env.ca.allocate(recyclable);
  CHECK(fresh.data != nullptr);
  CHECK(fresh.data != page.data + offset);
  auto after = env.ca.debug_memory_stats_snapshot();
  CHECK(after.sub_min_hole_waste_estimate == recyclable);
  CHECK(after.reclaimed_sub_min_bytes == 0);
  CHECK(after.unrecyclable_sub_min_hole_bytes == recyclable);
  CHECK(env.ca.debug_validate_state());

  env.ca.deallocate(fresh.data, fresh.count);
  tiny_hole hole{static_cast<on_ca_t::size_type>(offset),
                 static_cast<on_ca_t::size_type>(recyclable)};
  free_page_excluding_holes(env.ca, page, &hole, 1);
  CHECK(env.ca.debug_validate_state());

  printf("  default_policy_stays_off: ok\n");
}

int main() {
  test_default_policy_stays_off();
  test_recyclable_window_reuses_sub_min_holes();
  test_slab_path_reuses_sub_min_bin_before_slab_pages();
  test_whole_page_reclaim_drops_binned_records();
  test_unaligned_record_sized_hole_remains_unrecyclable();
  test_below_record_floor_remains_unrecyclable();
  return ogi::test::report("test_chain_allocator_submin_bin");
}
