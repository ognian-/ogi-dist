#include <ogi/chain.hpp>
#include <ogi/memory.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

#if !OGI_CHAIN_ALLOCATOR_DEBUG
#  error "test_alloc_observability requires OGI_CHAIN_ALLOCATOR_DEBUG=1"
#endif

#if !OGI_CONTAINER_OBSERVABILITY
#  error "test_alloc_observability requires OGI_CONTAINER_OBSERVABILITY=1"
#endif

using page_alloc_t = ogi::page_allocator<21, 12>;
using no_slab_ca_t =
    ogi::chain_allocator<page_alloc_t, ogi::chain_allocator_no_slab_policy>;
using slab_ca_t =
    ogi::chain_allocator<page_alloc_t, ogi::chain_allocator_slab_policy>;

using tiny_page_alloc_t = ogi::page_allocator<16, 6>;
using tiny_no_slab_ca_t =
    ogi::chain_allocator<tiny_page_alloc_t,
                         ogi::chain_allocator_no_slab_policy>;

using int_chain_t = ogi::chain<int, slab_ca_t>;

struct big_chain_value {
  int id{};
  unsigned char padding[96]{};
};

struct three_byte_value {
  unsigned char bytes[3]{};
};

using big_chain_t = ogi::chain<big_chain_value, slab_ca_t>;
using three_byte_chain_t = ogi::chain<three_byte_value, slab_ca_t>;

template <class PA, class CA>
struct ca_env_for {
  ogi::mapped_region<PA::bits> region;
  ogi::test::metadata_buffer<PA> pa_meta;
  PA pa;
  ogi::test::metadata_buffer<CA> ca_meta;
  CA ca;

  ca_env_for() noexcept
      : region{size_t{1} << PA::bits},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

template <class CA>
using ca_env = ca_env_for<page_alloc_t, CA>;

template <class CA>
static typename CA::debug_memory_stats snapshot_checked(CA& ca) noexcept {
  CHECK(ca.debug_validate_state());
  auto stats = ca.debug_memory_stats_snapshot();
  CHECK(ca.debug_validate_state());
  return stats;
}

template <class Chain>
static typename Chain::debug_storage_stats chain_snapshot_checked(
    Chain const& c) noexcept {
  auto stats = c.debug_storage_stats_snapshot();
  CHECK(stats.committed_blocks_representable);
  CHECK(stats.reserved_blocks_representable);
  CHECK(stats.free_interval_metadata_valid);
  return stats;
}

static void check_treap_stats_zero(
    int_chain_t::debug_treap_stats const& stats) noexcept {
  CHECK(stats.rebuild_count == 0);
  CHECK(stats.tail_flush_count == 0);
  CHECK(stats.last_rebuild_piece_count == 0);
  CHECK(stats.max_rebuild_piece_count == 0);
  CHECK(stats.total_rebuild_piece_count == 0);
  CHECK(stats.last_rebuild_scratch_bytes == 0);
  CHECK(stats.total_rebuild_scratch_bytes == 0);
}

static void check_treap_stats_equal(
    int_chain_t::debug_treap_stats const& a,
    int_chain_t::debug_treap_stats const& b) noexcept {
  CHECK(a.rebuild_count == b.rebuild_count);
  CHECK(a.tail_flush_count == b.tail_flush_count);
  CHECK(a.last_rebuild_piece_count == b.last_rebuild_piece_count);
  CHECK(a.max_rebuild_piece_count == b.max_rebuild_piece_count);
  CHECK(a.total_rebuild_piece_count == b.total_rebuild_piece_count);
  CHECK(a.last_rebuild_scratch_bytes == b.last_rebuild_scratch_bytes);
  CHECK(a.total_rebuild_scratch_bytes == b.total_rebuild_scratch_bytes);
}

static void test_no_slab_large_allocation_no_holes() {
  ca_env<no_slab_ca_t> env;
  auto empty = snapshot_checked(env.ca);
  CHECK(empty.current_live_actual_bytes == 0);
  CHECK(empty.backing_live_page_count == 0);

  auto request = static_cast<no_slab_ca_t::size_type>(
      page_alloc_t::page_size + 17);
  auto seg = env.ca.allocate(request);
  CHECK(seg.data != nullptr);
  CHECK(seg.count == page_alloc_t::page_size * 2);

  auto stats = snapshot_checked(env.ca);
  CHECK(stats.current_live_requested_bytes == request);
  CHECK(stats.current_live_actual_bytes == seg.count);
  CHECK(stats.current_live_slack_estimate == seg.count - request);
  CHECK(stats.total_requested_bytes == request);
  CHECK(stats.total_actual_bytes == seg.count);
  CHECK(stats.total_trimmed_bytes == 0);
  CHECK(stats.active_slab_pages == 0);
  CHECK(stats.promoted_slab_pages == 0);
  CHECK(stats.large_page_count == 2);
  CHECK(stats.backing_live_page_count == 2);
  CHECK(stats.backing_live_page_bytes == page_alloc_t::page_size * 2);
  CHECK(stats.backing_live_page_bytes >= stats.current_live_actual_bytes);
  CHECK(stats.free_hole_count == 0);
  CHECK(stats.free_hole_bytes == 0);
  CHECK(stats.largest_free_hole_bytes == 0);
  CHECK(stats.sub_min_hole_waste_estimate == 0);
  CHECK(stats.reclaimed_page_count == 0);

  env.ca.deallocate(seg.data, seg.count);
  auto after = snapshot_checked(env.ca);
  CHECK(after.current_live_actual_bytes == 0);
  CHECK(after.backing_live_page_count == 0);
  CHECK(after.reclaimed_page_count == 2);

  printf("  no_slab_large_allocation_no_holes: ok\n");
}

static void test_represented_free_hole_shape() {
  ca_env<no_slab_ca_t> env;
  auto seg = env.ca.allocate(
      static_cast<no_slab_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(seg.data != nullptr);
  CHECK(seg.count == page_alloc_t::page_size);

  auto offset = static_cast<no_slab_ca_t::size_type>(512);
  auto hole = static_cast<no_slab_ca_t::size_type>(
      no_slab_ca_t::min_hole_size * 2);
  env.ca.deallocate(seg.data + offset, hole);

  auto stats = snapshot_checked(env.ca);
  CHECK(stats.current_live_requested_bytes == seg.count - hole);
  CHECK(stats.current_live_actual_bytes == seg.count - hole);
  CHECK(stats.current_live_slack_estimate == 0);
  CHECK(stats.total_trimmed_bytes == hole);
  CHECK(stats.large_page_count == 1);
  CHECK(stats.backing_live_page_count == 1);
  CHECK(stats.free_hole_count == 1);
  CHECK(stats.free_hole_bytes == hole);
  CHECK(stats.largest_free_hole_bytes == hole);
  CHECK(stats.sub_min_hole_waste_estimate == 0);

  env.ca.deallocate(seg.data, offset);
  env.ca.deallocate(seg.data + offset + hole,
                    static_cast<no_slab_ca_t::size_type>(seg.count - offset -
                                                         hole));
  auto after = snapshot_checked(env.ca);
  CHECK(after.current_live_actual_bytes == 0);
  CHECK(after.free_hole_count == 0);
  CHECK(after.free_hole_bytes == 0);
  CHECK(after.sub_min_hole_waste_estimate == 0);
  CHECK(after.large_page_count == 0);
  CHECK(after.reclaimed_page_count == 1);

  printf("  represented_free_hole_shape: ok\n");
}

static void test_sub_min_hole_waste_and_reclaim() {
  ca_env<no_slab_ca_t> env;
  auto seg = env.ca.allocate(
      static_cast<no_slab_ca_t::size_type>(page_alloc_t::page_size));
  CHECK(seg.data != nullptr);
  CHECK(seg.count == page_alloc_t::page_size);

  auto offset = static_cast<no_slab_ca_t::size_type>(512);
  auto tiny = static_cast<no_slab_ca_t::size_type>(
      no_slab_ca_t::min_hole_size - 1);
  CHECK(tiny > 0);
  env.ca.deallocate(seg.data + offset, tiny);

  auto stats = snapshot_checked(env.ca);
  CHECK(stats.current_live_requested_bytes == seg.count - tiny);
  CHECK(stats.current_live_actual_bytes == seg.count - tiny);
  CHECK(stats.free_hole_count == 0);
  CHECK(stats.free_hole_bytes == 0);
  CHECK(stats.largest_free_hole_bytes == 0);
  CHECK(stats.sub_min_hole_waste_estimate == tiny);
  CHECK(stats.large_page_count == 1);
  CHECK(stats.reclaimed_page_count == 0);

  env.ca.deallocate(seg.data, offset);
  env.ca.deallocate(seg.data + offset + tiny,
                    static_cast<no_slab_ca_t::size_type>(seg.count - offset -
                                                         tiny));
  auto after = snapshot_checked(env.ca);
  CHECK(after.current_live_actual_bytes == 0);
  CHECK(after.free_hole_count == 0);
  CHECK(after.free_hole_bytes == 0);
  CHECK(after.sub_min_hole_waste_estimate == 0);
  CHECK(after.large_page_count == 0);
  CHECK(after.backing_live_page_count == 0);
  CHECK(after.reclaimed_page_count == 1);

  printf("  sub_min_hole_waste_and_reclaim: ok\n");
}

static void test_slab_allocation_footprint_and_reclaim() {
  ca_env<slab_ca_t> env;
  CHECK(slab_ca_t::debug_slab_enabled());

  auto seg = env.ca.allocate(static_cast<slab_ca_t::size_type>(1));
  CHECK(seg.data != nullptr);
  CHECK(seg.count == slab_ca_t::debug_slab_min_slot_bytes());

  auto stats = snapshot_checked(env.ca);
  CHECK(stats.current_live_requested_bytes == 1);
  CHECK(stats.current_live_actual_bytes == seg.count);
  CHECK(stats.current_live_slack_estimate == seg.count - 1);
  CHECK(stats.total_requested_bytes == 1);
  CHECK(stats.total_actual_bytes == seg.count);
  CHECK(stats.active_slab_pages == 1);
  CHECK(stats.promoted_slab_pages == 0);
  CHECK(stats.large_page_count == 0);
  CHECK(stats.backing_live_page_count == 1);
  CHECK(stats.backing_live_page_bytes == page_alloc_t::page_size);
  CHECK(stats.free_hole_count == 0);
  CHECK(stats.free_hole_bytes == 0);
  CHECK(stats.sub_min_hole_waste_estimate == 0);

  env.ca.deallocate(seg.data, seg.count);
  auto after = snapshot_checked(env.ca);
  CHECK(after.current_live_requested_bytes == 0);
  CHECK(after.current_live_actual_bytes == 0);
  CHECK(after.current_live_slack_estimate == 0);
  CHECK(after.total_requested_bytes == 1);
  CHECK(after.total_actual_bytes == seg.count);
  CHECK(after.active_slab_pages == 0);
  CHECK(after.large_page_count == 0);
  CHECK(after.backing_live_page_count == 0);
  CHECK(after.reclaimed_page_count == 1);

  printf("  slab_allocation_footprint_and_reclaim: ok\n");
}

static void test_debug_totals_widen_past_size_type() {
  ca_env_for<tiny_page_alloc_t, tiny_no_slab_ca_t> env;
  constexpr size_t address_space_bytes = size_t{1} << tiny_page_alloc_t::bits;
  constexpr size_t narrow_max = address_space_bytes - 1;
  constexpr size_t iterations = address_space_bytes /
                                tiny_page_alloc_t::page_size + 1;
  constexpr size_t expected_total = iterations * tiny_page_alloc_t::page_size;
  static_assert(expected_total > narrow_max);

  for (size_t i = 0; i < iterations; ++i) {
    auto seg = env.ca.allocate(static_cast<tiny_no_slab_ca_t::size_type>(
        tiny_page_alloc_t::page_size));
    CHECK(seg.data != nullptr);
    CHECK(seg.count == tiny_page_alloc_t::page_size);
    env.ca.deallocate(seg.data, seg.count);
  }

  auto stats = snapshot_checked(env.ca);
  CHECK(stats.current_live_requested_bytes == 0);
  CHECK(stats.current_live_actual_bytes == 0);
  CHECK(stats.current_live_slack_estimate == 0);
  CHECK(stats.total_requested_bytes == expected_total);
  CHECK(stats.total_actual_bytes == expected_total);
  CHECK(stats.total_requested_bytes > narrow_max);
  CHECK(stats.total_actual_bytes > narrow_max);
  CHECK(stats.total_trimmed_bytes == 0);
  CHECK(stats.backing_live_page_count == 0);
  CHECK(stats.reclaimed_page_count == iterations);

  printf("  debug_totals_widen_past_size_type: ok\n");
}

static void test_debug_current_live_widens_to_address_space_size() {
  ca_env_for<tiny_page_alloc_t, tiny_no_slab_ca_t> env;
  constexpr size_t address_space_bytes = size_t{1} << tiny_page_alloc_t::bits;
  constexpr size_t first_request =
      tiny_no_slab_ca_t::max_allocation_request_bytes;
  static_assert(first_request ==
                address_space_bytes - tiny_page_alloc_t::page_size);

  auto first = env.ca.allocate(
      static_cast<tiny_no_slab_ca_t::size_type>(first_request));
  CHECK(first.data != nullptr);
  CHECK(first.count == first_request);
  auto second = env.ca.allocate(static_cast<tiny_no_slab_ca_t::size_type>(
      tiny_page_alloc_t::page_size));
  CHECK(second.data != nullptr);
  CHECK(second.count == tiny_page_alloc_t::page_size);

  auto stats = snapshot_checked(env.ca);
  CHECK(stats.current_live_requested_bytes == address_space_bytes);
  CHECK(stats.current_live_actual_bytes == address_space_bytes);
  CHECK(stats.current_live_slack_estimate == 0);
  CHECK(stats.total_requested_bytes == address_space_bytes);
  CHECK(stats.total_actual_bytes == address_space_bytes);
  CHECK(stats.large_page_count == address_space_bytes /
                                    tiny_page_alloc_t::page_size);
  CHECK(stats.backing_live_page_count == stats.large_page_count);
  CHECK(stats.backing_live_page_bytes == address_space_bytes);
  CHECK(stats.free_hole_count == 0);
  CHECK(stats.sub_min_hole_waste_estimate == 0);

  printf("  debug_current_live_widens_to_address_space_size: ok\n");
}

static void test_partial_slab_deallocation_promotes_page() {
  ca_env<slab_ca_t> env;
  CHECK(slab_ca_t::debug_slab_enabled());

  auto slot = slab_ca_t::debug_slab_min_slot_bytes();
  auto partial = slab_ca_t::min_hole_size;
  CHECK(partial < slot);
  auto seg = env.ca.allocate(static_cast<slab_ca_t::size_type>(slot));
  CHECK(seg.data != nullptr);
  CHECK(seg.count == slot);

  env.ca.deallocate(seg.data, static_cast<slab_ca_t::size_type>(partial));

  auto live = slot - partial;
  auto stats = snapshot_checked(env.ca);
  CHECK(stats.current_live_requested_bytes == live);
  CHECK(stats.current_live_actual_bytes == live);
  CHECK(stats.current_live_slack_estimate == 0);
  CHECK(stats.active_slab_pages == 0);
  CHECK(stats.promoted_slab_pages == 1);
  CHECK(stats.large_page_count == 1);
  CHECK(stats.backing_live_page_count == 1);
  CHECK(stats.backing_live_page_bytes == page_alloc_t::page_size);
  CHECK(stats.free_hole_count == 2);
  CHECK(stats.free_hole_bytes == page_alloc_t::page_size - live);
  CHECK(stats.largest_free_hole_bytes == page_alloc_t::page_size - slot);
  CHECK(stats.sub_min_hole_waste_estimate == 0);

  env.ca.deallocate(seg.data + partial,
                    static_cast<slab_ca_t::size_type>(live));
  auto after = snapshot_checked(env.ca);
  CHECK(after.current_live_requested_bytes == 0);
  CHECK(after.current_live_actual_bytes == 0);
  CHECK(after.free_hole_count == 0);
  CHECK(after.free_hole_bytes == 0);
  CHECK(after.sub_min_hole_waste_estimate == 0);
  CHECK(after.active_slab_pages == 0);
  CHECK(after.large_page_count == 0);
  CHECK(after.backing_live_page_count == 0);
  CHECK(after.promoted_slab_pages == 1);
  CHECK(after.reclaimed_page_count == 1);

  printf("  partial_slab_deallocation_promotes_page: ok\n");
}

static void test_chain_empty_storage_snapshot() {
  ca_env<slab_ca_t> env;
  int_chain_t c{env.ca};

  auto stats = chain_snapshot_checked(c);
  CHECK(stats.size == 0);
  CHECK(stats.payload_live_bytes == 0);
  CHECK(stats.capacity == 0);
  CHECK(stats.tail_append_capacity == 0);
  CHECK(stats.reserved_append_capacity == 0);
  CHECK(stats.committed_block_count == 0);
  CHECK(stats.reserved_block_count == 0);
  CHECK(stats.committed_block_bytes == 0);
  CHECK(stats.reserved_block_bytes == 0);
  CHECK(stats.largest_accepted_block_bytes == 0);
  CHECK(stats.live_piece_count == 0);
  CHECK(stats.live_rope_node_count == 0);
  CHECK(stats.known_metadata_slot_count == 0);
  CHECK(stats.node_wm_bytes == 0);
  CHECK(stats.returned_interval_count == 0);
  CHECK(stats.returned_interval_bytes == 0);

  printf("  chain_empty_storage_snapshot: ok\n");
}

static void test_chain_append_reserve_storage_snapshot() {
  ca_env<slab_ca_t> env;
  int_chain_t c{env.ca};

  c.reserve(100);
  auto reserved = chain_snapshot_checked(c);
  CHECK(reserved.size == 0);
  CHECK(reserved.payload_live_bytes == 0);
  CHECK(reserved.committed_block_count == 0);
  CHECK(reserved.reserved_block_count > 0);
  CHECK(reserved.reserved_block_bytes > 0);
  CHECK(reserved.largest_reserved_block_bytes > 0);
  CHECK(reserved.largest_accepted_block_bytes ==
        reserved.largest_reserved_block_bytes);
  CHECK(reserved.capacity >= 100);
  CHECK(reserved.capacity == reserved.reserved_append_capacity);

  for (int i = 0; i < 10; ++i) c.push_back(i);

  auto stats = chain_snapshot_checked(c);
  CHECK(stats.size == 10);
  CHECK(stats.payload_live_bytes == 10 * sizeof(int));
  CHECK(stats.committed_block_count > 0);
  CHECK(stats.committed_block_bytes > 0);
  CHECK(stats.largest_committed_block_bytes <=
        int_chain_t::debug_largest_block_bytes());
  CHECK(stats.largest_accepted_block_bytes ==
        stats.largest_committed_block_bytes);
  CHECK(c.debug_largest_actual_accepted_block_bytes() ==
        stats.largest_accepted_block_bytes);
  CHECK(stats.capacity >= stats.size);
  CHECK(stats.tail_append_capacity > 0);
  CHECK(stats.live_piece_count == 1);
  CHECK(stats.live_rope_node_count == stats.live_piece_count);
  CHECK(stats.live_rope_node_bytes > 0);
  CHECK(stats.known_metadata_slot_count == stats.live_rope_node_count);
  CHECK(stats.known_metadata_slot_bytes == stats.live_rope_node_bytes);
  CHECK(stats.node_wm_bytes >= stats.live_rope_node_bytes);
  CHECK(stats.returned_interval_count == 0);

  printf("  chain_append_reserve_storage_snapshot: ok\n");
}

static void test_chain_middle_insert_metadata_snapshot() {
  ca_env<slab_ca_t> env;
  int_chain_t c{env.ca};

  for (int i = 0; i < 20; ++i) c.push_back(i);
  for (int i = 0; i < 10; ++i) {
    auto pos = c.iter_at(c.size() / 2);
    c.emplace(pos, -i - 1);
  }

  auto stats = chain_snapshot_checked(c);
  CHECK(stats.size == 30);
  CHECK(stats.payload_live_bytes == 30 * sizeof(int));
  CHECK(stats.live_piece_count > 1);
  CHECK(stats.live_rope_node_count == stats.live_piece_count);
  CHECK(stats.known_metadata_slot_count >= stats.live_rope_node_count);
  CHECK(stats.known_metadata_slot_bytes >= stats.live_rope_node_bytes);
  CHECK(stats.node_wm_bytes >= stats.known_metadata_slot_bytes);
  CHECK(stats.committed_block_count > 0);
  CHECK(stats.largest_accepted_block_bytes <=
        int_chain_t::debug_largest_block_bytes());

  printf("  chain_middle_insert_metadata_snapshot: ok\n");
}

static void test_chain_erase_returned_interval_snapshot() {
  ca_env<slab_ca_t> env;
  big_chain_t c{env.ca};

  for (int i = 0; i < 8; ++i) c.push_back(big_chain_value{i, {}});
  auto before = chain_snapshot_checked(c);
  CHECK(before.returned_interval_count == 0);
  CHECK(before.returned_interval_bytes == 0);

  auto pos = c.iter_at(3);
  c.erase(pos);

  auto erased = chain_snapshot_checked(c);
  CHECK(erased.size == 7);
  CHECK(erased.payload_live_bytes == 7 * sizeof(big_chain_value));
  CHECK(erased.returned_interval_count >= 1);
  CHECK(erased.returned_interval_bytes >= sizeof(big_chain_value));
  CHECK(erased.free_interval_record_slot_count == 0);
  CHECK(erased.known_metadata_slot_count == erased.live_rope_node_count);

  c.erase(c.iter_at(4));
  auto erased_twice = chain_snapshot_checked(c);
  CHECK(erased_twice.size == 6);
  CHECK(erased_twice.payload_live_bytes == 6 * sizeof(big_chain_value));
  CHECK(erased_twice.returned_interval_count >= 2);
  CHECK(erased_twice.returned_interval_bytes >=
        2 * sizeof(big_chain_value));
  CHECK(erased_twice.free_interval_record_slot_count >= 1);
  CHECK(erased_twice.known_metadata_slot_count ==
        erased_twice.live_rope_node_count +
            erased_twice.free_interval_record_slot_count);
  CHECK(erased_twice.known_metadata_slot_bytes ==
        erased_twice.live_rope_node_bytes +
            erased_twice.free_interval_record_slot_bytes);

  c.trim();
  auto trimmed = chain_snapshot_checked(c);
  CHECK(trimmed.returned_interval_count >=
        erased_twice.returned_interval_count);
  CHECK(trimmed.returned_interval_bytes >= erased_twice.returned_interval_bytes);
  CHECK(trimmed.node_wm_bytes >= erased_twice.node_wm_bytes);

  printf("  chain_erase_returned_interval_snapshot: ok\n");
}

static void test_chain_trim_tail_gap_node_wm_snapshot() {
  ca_env<slab_ca_t> env;
  three_byte_chain_t c{env.ca};

  c.push_back(three_byte_value{{1, 2, 3}});
  auto before = chain_snapshot_checked(c);
  CHECK(before.live_rope_node_count == 1);
  CHECK(before.returned_interval_count == 0);

  c.trim();
  auto trimmed = chain_snapshot_checked(c);
  CHECK(trimmed.size == 1);
  CHECK(trimmed.payload_live_bytes == sizeof(three_byte_value));
  CHECK(trimmed.live_rope_node_count == 1);
  CHECK(trimmed.free_interval_record_slot_count == 0);
  CHECK(trimmed.returned_interval_count == 1);
  CHECK(trimmed.returned_interval_bytes > 0);
  CHECK(trimmed.node_wm_bytes > before.node_wm_bytes);
  CHECK(trimmed.node_wm_bytes > trimmed.known_metadata_slot_bytes);

  printf("  chain_trim_tail_gap_node_wm_snapshot: ok\n");
}

static void test_chain_corrupt_free_interval_metadata_snapshot() {
  ca_env<slab_ca_t> env;
  big_chain_t c{env.ca};

  for (int i = 0; i < 4; ++i) c.push_back(big_chain_value{i, {}});
  c.erase(c.iter_at(1));
  auto valid = chain_snapshot_checked(c);
  CHECK(valid.returned_interval_count == 1);

#ifdef OGI_CHAIN_ENABLE_TEST_HOOKS
  CHECK(c.debug_set_first_free_interval_next_for_testing(1));
  auto corrupt = c.debug_storage_stats_snapshot();
  CHECK(corrupt.committed_blocks_representable);
  CHECK(corrupt.reserved_blocks_representable);
  CHECK(!corrupt.free_interval_metadata_valid);
  CHECK(c.debug_set_first_free_interval_next_for_testing(0));
  auto restored = chain_snapshot_checked(c);
  CHECK(restored.returned_interval_count == 1);

  c.erase(c.iter_at(1));
  auto with_record = chain_snapshot_checked(c);
  CHECK(with_record.returned_interval_count >= 2);
  CHECK(with_record.free_interval_record_slot_count >= 1);

  CHECK(c.debug_make_first_free_interval_record_self_cycle_for_testing());
  auto cycle = c.debug_storage_stats_snapshot();
  CHECK(cycle.committed_blocks_representable);
  CHECK(cycle.reserved_blocks_representable);
  CHECK(!cycle.free_interval_metadata_valid);
  CHECK(c.debug_set_first_free_interval_record_next_for_testing(0));
  auto cycle_restored = chain_snapshot_checked(c);
  CHECK(cycle_restored.returned_interval_count ==
        with_record.returned_interval_count);
#else
  CHECK(false && "OGI_CHAIN_ENABLE_TEST_HOOKS required");
#endif

  printf("  chain_corrupt_free_interval_metadata_snapshot: ok\n");
}

static void test_chain_consolidate_clear_linearize_and_move_snapshot() {
  ca_env<slab_ca_t> env;

  {
    int_chain_t c{env.ca};
    for (int i = 0; i < 10; ++i) c.push_back(i);
    auto inserted = c.emplace(c.iter_at(5), -1);
    c.erase(inserted);
    auto fragmented = chain_snapshot_checked(c);
    CHECK(fragmented.size == 10);
    CHECK(fragmented.live_piece_count > 1);

    c.consolidate();
    auto consolidated = chain_snapshot_checked(c);
    CHECK(consolidated.size == fragmented.size);
    CHECK(consolidated.payload_live_bytes == fragmented.payload_live_bytes);
    CHECK(consolidated.live_piece_count < fragmented.live_piece_count);
    CHECK(c.tree_valid());
  }

  {
    int_chain_t c{env.ca};
    for (int i = 0; i < 16; ++i) c.push_back(i);
    auto before_clear = chain_snapshot_checked(c);
    CHECK(before_clear.committed_block_count > 0);
    CHECK(before_clear.reserved_block_count == 0);

    c.clear();
    auto cleared = chain_snapshot_checked(c);
    CHECK(cleared.size == 0);
    CHECK(cleared.committed_block_count == 0);
    CHECK(cleared.committed_block_bytes == 0);
    CHECK(cleared.reserved_block_count == before_clear.committed_block_count);
    CHECK(cleared.reserved_block_bytes == before_clear.committed_block_bytes);
    CHECK(cleared.capacity == cleared.reserved_append_capacity);
    CHECK(cleared.capacity > 0);
  }

  {
    int_chain_t c{env.ca};
    for (int i = 0; i < 12; ++i) c.push_back(i);
    c.reserve(c.capacity() + 50);
    auto before_linearize = chain_snapshot_checked(c);
    CHECK(before_linearize.reserved_block_count > 0);

    c.linearize();
    auto linear = chain_snapshot_checked(c);
    CHECK(linear.size == 12);
    CHECK(linear.payload_live_bytes == 12 * sizeof(int));
    CHECK(linear.reserved_block_count == 0);
    CHECK(linear.reserved_block_bytes == 0);
    CHECK(linear.committed_block_count > 0);
    CHECK(c.tree_valid());
  }

  {
    int_chain_t source{env.ca};
    for (int i = 0; i < 18; ++i) source.push_back(i);
    source.reserve(source.capacity() + 32);
    auto before_move = chain_snapshot_checked(source);

    int_chain_t moved{ogi::move(source)};
    auto moved_stats = chain_snapshot_checked(moved);
    CHECK(moved_stats.size == before_move.size);
    CHECK(moved_stats.payload_live_bytes == before_move.payload_live_bytes);
    CHECK(moved_stats.committed_block_bytes ==
          before_move.committed_block_bytes);
    CHECK(moved_stats.reserved_block_bytes == before_move.reserved_block_bytes);

    auto source_stats = chain_snapshot_checked(source);
    CHECK(source_stats.size == 0);
    CHECK(source_stats.capacity == 0);
    CHECK(source_stats.committed_block_count == 0);
    CHECK(source_stats.reserved_block_count == 0);

    int_chain_t assigned{env.ca};
    assigned = ogi::move(moved);
    auto assigned_stats = chain_snapshot_checked(assigned);
    CHECK(assigned_stats.size == before_move.size);
    CHECK(assigned_stats.committed_block_bytes ==
          before_move.committed_block_bytes);
    CHECK(assigned_stats.reserved_block_bytes ==
          before_move.reserved_block_bytes);

    auto moved_from = chain_snapshot_checked(moved);
    CHECK(moved_from.size == 0);
    CHECK(moved_from.capacity == 0);
    CHECK(moved_from.committed_block_count == 0);
    CHECK(moved_from.reserved_block_count == 0);
  }

  printf("  chain_consolidate_clear_linearize_and_move_snapshot: ok\n");
}

static void test_chain_treap_rebuild_and_tail_flush_counters() {
  ca_env<slab_ca_t> env;
  int_chain_t c{env.ca};
  check_treap_stats_zero(c.debug_treap_stats_snapshot());

  c.reserve(64);
  for (int i = 0; i < 8; ++i) c.push_back(i);
  CHECK(!c.tree_valid());
  check_treap_stats_zero(c.debug_treap_stats_snapshot());

  CHECK(c.at(0) == 0);
  auto first = c.debug_treap_stats_snapshot();
  auto storage = chain_snapshot_checked(c);
  CHECK(first.rebuild_count == 1);
  CHECK(first.tail_flush_count == 0);
  CHECK(first.last_rebuild_piece_count == storage.live_piece_count);
  CHECK(first.last_rebuild_piece_count > 0);
  CHECK(first.max_rebuild_piece_count == first.last_rebuild_piece_count);
  CHECK(first.total_rebuild_piece_count == first.last_rebuild_piece_count);
  CHECK(first.last_rebuild_scratch_bytes == 0);
  CHECK(first.total_rebuild_scratch_bytes == 0);
  CHECK(c.tree_valid());

  CHECK(c.at(1) == 1);
  auto it = c.iter_at(2);
  CHECK(!(it == c.end()));
  CHECK(*it == 2);
  check_treap_stats_equal(c.debug_treap_stats_snapshot(), first);

  c.push_back(99);
  CHECK(c.tree_valid());
  check_treap_stats_equal(c.debug_treap_stats_snapshot(), first);
  CHECK(c.at(c.size() - 1) == 99);
  auto flushed = c.debug_treap_stats_snapshot();
  CHECK(flushed.rebuild_count == 1);
  CHECK(flushed.tail_flush_count == 1);
  CHECK(flushed.last_rebuild_piece_count == first.last_rebuild_piece_count);
  CHECK(flushed.max_rebuild_piece_count == first.max_rebuild_piece_count);
  CHECK(flushed.total_rebuild_piece_count == first.total_rebuild_piece_count);
  CHECK(flushed.last_rebuild_scratch_bytes == 0);
  CHECK(flushed.total_rebuild_scratch_bytes == 0);

  CHECK(c.at(0) == 0);
  check_treap_stats_equal(c.debug_treap_stats_snapshot(), flushed);

  printf("  chain_treap_rebuild_and_tail_flush_counters: ok\n");
}

static void test_chain_treap_mutation_and_const_access_counters() {
  ca_env<slab_ca_t> env;

  int_chain_t c{env.ca};
  c.reserve(64);
  for (int i = 0; i < 12; ++i) c.push_back(i);
  CHECK(c.at(0) == 0);
  c.debug_reset_treap_stats();
  check_treap_stats_zero(c.debug_treap_stats_snapshot());

  auto mid = c.iter_at(6);
  CHECK(!(mid == c.end()));
  c.emplace(mid, -1);
  CHECK(c.tree_valid());
  auto after_emplace_no_sync = c.debug_treap_stats_snapshot();
  check_treap_stats_zero(after_emplace_no_sync);

  auto after_insert_it = c.iter_at(3);
  CHECK(!(after_insert_it == c.end()));
  auto after_insert = c.debug_treap_stats_snapshot();
  check_treap_stats_zero(after_insert);

  c.erase(c.iter_at(3));
  CHECK(c.tree_valid());
  auto after_erase_no_sync = c.debug_treap_stats_snapshot();
  check_treap_stats_zero(after_erase_no_sync);

  auto after_erase_it = c.iter_at(0);
  CHECK(!(after_erase_it == c.end()));
  CHECK(*after_erase_it == 0);
  auto after_erase = c.debug_treap_stats_snapshot();
  check_treap_stats_zero(after_erase);

  int_chain_t const_target{env.ca};
  for (int i = 0; i < 5; ++i) const_target.push_back(i);
  int_chain_t const& cref = const_target;
  CHECK(cref.at(2) == 2);
  auto const_stats = const_target.debug_treap_stats_snapshot();
  CHECK(const_stats.rebuild_count == 1);
  CHECK(const_stats.tail_flush_count == 0);
  CHECK(const_stats.last_rebuild_piece_count ==
        chain_snapshot_checked(const_target).live_piece_count);

  printf("  chain_treap_mutation_and_const_access_counters: ok\n");
}

static void test_chain_treap_explicit_maintenance_and_reset_counters() {
  ca_env<slab_ca_t> env;

  {
    int_chain_t c{env.ca};
    c.reserve(64);
    for (int i = 0; i < 12; ++i) c.push_back(i);
    CHECK(c.at(0) == 0);
    c.debug_reset_treap_stats();

    auto pos = c.iter_at(5);
    CHECK(!(pos == c.end()));
    int bulk1[3] = {-1, -2, -3};
    c.insert_range(pos, bulk1, 3);
    CHECK(!c.tree_valid());
    c.consolidate();
    CHECK(c.tree_valid());
    check_treap_stats_zero(c.debug_treap_stats_snapshot());
    CHECK(c.at(0) == 0);
    check_treap_stats_zero(c.debug_treap_stats_snapshot());

    auto pos2 = c.iter_at(3);
    CHECK(!(pos2 == c.end()));
    int bulk2[2] = {-4, -5};
    c.insert_range(pos2, bulk2, 2);
    CHECK(!c.tree_valid());
    c.linearize();
    CHECK(c.tree_valid());
    check_treap_stats_zero(c.debug_treap_stats_snapshot());
    CHECK(c.at(0) == 0);
    check_treap_stats_zero(c.debug_treap_stats_snapshot());
  }

  {
    int_chain_t c{env.ca};
    c.reserve(32);
    for (int i = 0; i < 4; ++i) c.push_back(i);
    CHECK(c.at(0) == 0);
    c.push_back(4);
    CHECK(c.tree_valid());

    auto size_before = c.size();
    auto back_before = c.back();
    c.debug_reset_treap_stats();
    check_treap_stats_zero(c.debug_treap_stats_snapshot());
    CHECK(c.size() == size_before);
    CHECK(c.back() == back_before);
    CHECK(c.tree_valid());

    CHECK(c.at(size_before - 1) == back_before);
    auto after_reset_flush = c.debug_treap_stats_snapshot();
    CHECK(after_reset_flush.rebuild_count == 0);
    CHECK(after_reset_flush.tail_flush_count == 1);
    CHECK(after_reset_flush.last_rebuild_piece_count == 0);
    CHECK(after_reset_flush.max_rebuild_piece_count == 0);
    CHECK(after_reset_flush.total_rebuild_piece_count == 0);
  }

  printf("  chain_treap_explicit_maintenance_and_reset_counters: ok\n");
}

static void test_chain_treap_move_and_scratch_counters() {
  ca_env<slab_ca_t> env;

  {
    int_chain_t source{env.ca};
    source.reserve(64);
    for (int i = 0; i < 8; ++i) source.push_back(i);
    CHECK(source.at(0) == 0);
    source.push_back(8);
    CHECK(source.at(8) == 8);
    source.emplace(source.iter_at(4), -1);
    CHECK(!(source.iter_at(0) == source.end()));

    auto before_move = source.debug_treap_stats_snapshot();
    CHECK(before_move.rebuild_count == 1);
    CHECK(before_move.tail_flush_count == 1);
    CHECK(before_move.max_rebuild_piece_count > 0);

    int_chain_t moved{ogi::move(source)};
    check_treap_stats_equal(moved.debug_treap_stats_snapshot(), before_move);
    check_treap_stats_zero(source.debug_treap_stats_snapshot());

    int_chain_t assigned{env.ca};
    assigned.push_back(123);
    CHECK(assigned.at(0) == 123);
    CHECK(assigned.debug_treap_stats_snapshot().rebuild_count == 1);

    assigned = ogi::move(moved);
    check_treap_stats_equal(assigned.debug_treap_stats_snapshot(),
                            before_move);
    check_treap_stats_zero(moved.debug_treap_stats_snapshot());
  }

  {
    int_chain_t c{env.ca};
    c.push_back(0);
    for (int i = 0; i < 520; ++i) {
      c.emplace_at(c.size() / 2, i + 1);
    }
    auto generated = chain_snapshot_checked(c);
    CHECK(generated.live_piece_count > 512);
    c.debug_reset_treap_stats();

    int front_value[1] = {-1};
    c.insert_range(c.begin(), front_value, 1);
    CHECK(!c.tree_valid());
    CHECK(c.at(0) == -1);
    auto scratch = c.debug_treap_stats_snapshot();
    auto rebuilt = chain_snapshot_checked(c);
    CHECK(scratch.rebuild_count == 1);
    CHECK(scratch.tail_flush_count == 0);
    CHECK(scratch.last_rebuild_piece_count == rebuilt.live_piece_count);
    CHECK(scratch.last_rebuild_piece_count > 512);
    CHECK(scratch.max_rebuild_piece_count == scratch.last_rebuild_piece_count);
    CHECK(scratch.total_rebuild_piece_count ==
          scratch.last_rebuild_piece_count);
    CHECK(scratch.last_rebuild_scratch_bytes > 0);
    CHECK(scratch.total_rebuild_scratch_bytes ==
          scratch.last_rebuild_scratch_bytes);
  }

  printf("  chain_treap_move_and_scratch_counters: ok\n");
}

int main() {
  test_no_slab_large_allocation_no_holes();
  test_represented_free_hole_shape();
  test_sub_min_hole_waste_and_reclaim();
  test_slab_allocation_footprint_and_reclaim();
  test_debug_totals_widen_past_size_type();
  test_debug_current_live_widens_to_address_space_size();
  test_partial_slab_deallocation_promotes_page();
  test_chain_empty_storage_snapshot();
  test_chain_append_reserve_storage_snapshot();
  test_chain_middle_insert_metadata_snapshot();
  test_chain_erase_returned_interval_snapshot();
  test_chain_trim_tail_gap_node_wm_snapshot();
  test_chain_corrupt_free_interval_metadata_snapshot();
  test_chain_consolidate_clear_linearize_and_move_snapshot();
  test_chain_treap_rebuild_and_tail_flush_counters();
  test_chain_treap_mutation_and_const_access_counters();
  test_chain_treap_explicit_maintenance_and_reset_counters();
  test_chain_treap_move_and_scratch_counters();
  return ogi::test::report("test_alloc_observability");
}
