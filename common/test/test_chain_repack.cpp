#include <ogi/chain.hpp>

#include <stdint.h>
#include <stdio.h>

#include <ogi/test.hpp>

using alloc_t = ogi::page_allocator<32, 14>;
using CA = ogi::chain_allocator<alloc_t>;
using int_chain = ogi::chain<int, CA>;
using const_iter = int_chain::const_iterator;

struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<alloc_t> pa_meta;
  alloc_t pa;
  ogi::test::metadata_buffer<CA> ca_meta;
  CA ca;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

struct lcg32 {
  uint32_t state;

  explicit lcg32(uint32_t seed) noexcept : state{seed} {}

  uint32_t next() noexcept {
    state = state * 1664525u + 1013904223u;
    return state;
  }
};

static int_chain::iterator iter_at_linear(int_chain& c, size_t pos) noexcept {
  auto it = c.begin();
  for (size_t i = 0; i < pos; ++i) ++it;
  return it;
}

static void fill_back(int_chain& c, int n) {
  for (int i = 0; i < n; ++i) c.push_back(i);
}

static void check_storage(test_env& env, int_chain& c) {
  auto storage = c.debug_storage_stats_snapshot();
  CHECK(storage.size == c.size());
  CHECK(storage.committed_blocks_representable);
  CHECK(storage.reserved_blocks_representable);
  CHECK(storage.free_interval_metadata_valid);
  if (c.tree_valid()) CHECK(c.debug_verify_heap());
  CHECK(env.ca.debug_validate_state());
}

static void check_equal_contents(int_chain& a, int_chain& b) {
  CHECK(a.size() == b.size());
  auto ia = a.begin();
  auto ib = b.begin();
  auto ea = a.end();
  auto eb = b.end();
  for (; !(ia == ea) && !(ib == eb); ++ia, ++ib) CHECK(*ia == *ib);
  CHECK(ia == ea);
  CHECK(ib == eb);
}

static void check_storage_stats_equal(
    int_chain::debug_storage_stats const& a,
    int_chain::debug_storage_stats const& b) {
  CHECK(a.size == b.size);
  CHECK(a.payload_live_bytes == b.payload_live_bytes);
  CHECK(a.capacity == b.capacity);
  CHECK(a.tail_append_capacity == b.tail_append_capacity);
  CHECK(a.reserved_append_capacity == b.reserved_append_capacity);
  CHECK(a.committed_block_count == b.committed_block_count);
  CHECK(a.reserved_block_count == b.reserved_block_count);
  CHECK(a.committed_block_bytes == b.committed_block_bytes);
  CHECK(a.reserved_block_bytes == b.reserved_block_bytes);
  CHECK(a.largest_committed_block_bytes == b.largest_committed_block_bytes);
  CHECK(a.largest_reserved_block_bytes == b.largest_reserved_block_bytes);
  CHECK(a.largest_accepted_block_bytes == b.largest_accepted_block_bytes);
  CHECK(a.live_piece_count == b.live_piece_count);
  CHECK(a.live_rope_node_count == b.live_rope_node_count);
  CHECK(a.live_rope_node_bytes == b.live_rope_node_bytes);
  CHECK(a.free_interval_record_slot_count == b.free_interval_record_slot_count);
  CHECK(a.free_interval_record_slot_bytes == b.free_interval_record_slot_bytes);
  CHECK(a.known_metadata_slot_count == b.known_metadata_slot_count);
  CHECK(a.known_metadata_slot_bytes == b.known_metadata_slot_bytes);
  CHECK(a.node_wm_bytes == b.node_wm_bytes);
  CHECK(a.returned_interval_count == b.returned_interval_count);
  CHECK(a.returned_interval_bytes == b.returned_interval_bytes);
  CHECK(a.repack_count == b.repack_count);
  CHECK(a.committed_blocks_representable == b.committed_blocks_representable);
  CHECK(a.reserved_blocks_representable == b.reserved_blocks_representable);
  CHECK(a.free_interval_metadata_valid == b.free_interval_metadata_valid);
}

static void check_treap_stats_equal(int_chain& a, int_chain& b) {
  auto ta = a.debug_treap_stats_snapshot();
  auto tb = b.debug_treap_stats_snapshot();
  CHECK(ta.rebuild_count == tb.rebuild_count);
  CHECK(ta.tail_flush_count == tb.tail_flush_count);
  CHECK(ta.last_rebuild_piece_count == tb.last_rebuild_piece_count);
  CHECK(ta.max_rebuild_piece_count == tb.max_rebuild_piece_count);
  CHECK(ta.total_rebuild_piece_count == tb.total_rebuild_piece_count);
  CHECK(ta.last_rebuild_scratch_bytes == tb.last_rebuild_scratch_bytes);
  CHECK(ta.total_rebuild_scratch_bytes == tb.total_rebuild_scratch_bytes);
}

static void apply_insert(int_chain& c, size_t pos, int value) {
  auto it = iter_at_linear(c, pos);
  c.emplace(const_iter{it}, value);
}

static void apply_erase(int_chain& c, size_t pos) {
  auto it = iter_at_linear(c, pos);
  (void)c.erase(const_iter{it});
}

static void run_mixed_disabled_workload(int_chain& a, int_chain& b) {
  lcg32 rng{0x12345678u};
  int next_value = 1000;

  for (size_t step = 0; step < 240; ++step) {
    uint32_t choice = rng.next() % 6u;
    if (a.empty() && choice == 3u) choice = 0u;

    if (choice == 0u) {
      int value = next_value++;
      a.push_back(value);
      b.push_back(value);
    } else if (choice == 1u) {
      int value = next_value++;
      a.push_front(value);
      b.push_front(value);
    } else if (choice == 2u) {
      auto pos = static_cast<size_t>(rng.next()) % (a.size() + 1);
      int value = next_value++;
      apply_insert(a, pos, value);
      apply_insert(b, pos, value);
    } else if (choice == 3u) {
      auto pos = static_cast<size_t>(rng.next()) % a.size();
      apply_erase(a, pos);
      apply_erase(b, pos);
    } else if (choice == 4u) {
      int values[5];
      auto n = static_cast<size_t>(rng.next() % 5u) + 1;
      for (size_t i = 0; i < n; ++i) values[i] = next_value++;
      a.append_range(values, n);
      b.append_range(values, n);
    } else {
      a.trim();
      b.trim();
    }

    CHECK(a.size() == b.size());
  }
}

static void run_random_insert_workload(int_chain& c, uint32_t seed,
                                       size_t ops, int base_value) {
  lcg32 rng{seed};
  for (size_t i = 0; i < ops; ++i) {
    auto pos = static_cast<size_t>(rng.next()) % (c.size() + 1);
    apply_insert(c, pos, base_value + static_cast<int>(i));
  }
}

static void test_disabled_policy_is_observably_noop() {
  test_env env_a;
  test_env env_b;
  int_chain with_disabled_policy{env_a.ca};
  int_chain never_set{env_b.ca};

  ogi::chain_repack_policy disabled{};
  with_disabled_policy.set_repack_policy(disabled);

  run_mixed_disabled_workload(with_disabled_policy, never_set);
  check_equal_contents(with_disabled_policy, never_set);
  check_storage_stats_equal(with_disabled_policy.debug_storage_stats_snapshot(),
                            never_set.debug_storage_stats_snapshot());
  check_treap_stats_equal(with_disabled_policy, never_set);
  check_storage(env_a, with_disabled_policy);
  check_storage(env_b, never_set);
  printf("  disabled_policy_is_observably_noop: ok\n");
}

static void test_enabled_policy_matches_manual_consolidate() {
  test_env env_auto;
  test_env env_manual;
  int_chain auto_repack{env_auto.ca};
  int_chain manual{env_manual.ca};

  fill_back(auto_repack, 16);
  fill_back(manual, 16);

  int* stable_ptrs[8];
  for (size_t i = 0; i < 8; ++i) {
    auto it = iter_at_linear(auto_repack, i);
    stable_ptrs[i] = it.stable_ptr();
  }

  constexpr size_t ops = 64;
  ogi::chain_repack_policy policy{};
  policy.enabled = true;
  policy.piece_count_threshold = 1;
  policy.min_ops_between_repacks = ops;
  auto_repack.set_repack_policy(policy);

  run_random_insert_workload(auto_repack, 0xabcdef01u, ops, 10000);
  run_random_insert_workload(manual, 0xabcdef01u, ops, 10000);
  manual.consolidate();

  for (size_t i = 0; i < 8; ++i) CHECK(*stable_ptrs[i] == static_cast<int>(i));
  check_equal_contents(auto_repack, manual);

  auto auto_stats = auto_repack.debug_storage_stats_snapshot();
  auto manual_stats = manual.debug_storage_stats_snapshot();
  CHECK(auto_stats.repack_count == 1);
  CHECK(auto_stats.live_piece_count <= manual_stats.live_piece_count);
  CHECK(auto_stats.live_rope_node_count <= manual_stats.live_rope_node_count);
  check_storage(env_auto, auto_repack);
  check_storage(env_manual, manual);
  printf("  enabled_policy_matches_manual_consolidate: ok\n");
}

static void test_amortization_floor_bounds_repack_count() {
  test_env env;
  int_chain c{env.ca};
  fill_back(c, 8);

  constexpr size_t k = 7;
  constexpr size_t ops = k * 10;
  ogi::chain_repack_policy policy{};
  policy.enabled = true;
  policy.piece_count_threshold = 1;
  policy.min_ops_between_repacks = k;
  c.set_repack_policy(policy);

  run_random_insert_workload(c, 0x31415926u, ops, 20000);
  auto stats = c.debug_storage_stats_snapshot();
  auto max_repack_count = (ops + k - 1) / k;
  CHECK(stats.repack_count > 0);
  CHECK(stats.repack_count <= max_repack_count);
  check_storage(env, c);
  printf("  amortization_floor_bounds_repack_count: ok\n");
}

static void test_ratio_threshold_percent_and_return_iterator() {
  test_env env;
  int_chain c{env.ca};
  fill_back(c, 16);

  ogi::chain_repack_policy policy{};
  policy.enabled = true;
  policy.node_byte_ratio_threshold_percent = 1;
  policy.min_ops_between_repacks = 1;
  c.set_repack_policy(policy);

  auto it = iter_at_linear(c, 8);
  auto inserted = c.emplace(const_iter{it}, 424242);
  CHECK(*inserted == 424242);
  CHECK(c.debug_storage_stats_snapshot().repack_count == 1);
  check_storage(env, c);
  printf("  ratio_threshold_percent_and_return_iterator: ok\n");
}

static void test_stale_iterator_emplace_repack_returns_inserted() {
  test_env env;
  int_chain c{env.ca};
  fill_back(c, 20);

  auto stale = c.iter_at(10);
  CHECK(*stale == 10);
  c.push_front(-1);
  CHECK(*stale == 10);
  CHECK(c.at(11) == 10);

  ogi::chain_repack_policy policy{};
  policy.enabled = true;
  policy.piece_count_threshold = 1;
  c.set_repack_policy(policy);

  auto inserted = c.emplace(const_iter{stale}, 4242);
  CHECK(*inserted == 4242);
  CHECK(c.at(10) == 9);
  CHECK(c.at(11) == 4242);
  CHECK(c.at(12) == 10);
  CHECK(c.debug_storage_stats_snapshot().repack_count == 1);
  check_storage(env, c);
  printf("  stale_iterator_emplace_repack_returns_inserted: ok\n");
}

static void test_stale_iterator_erase_repack_returns_next() {
  test_env env;
  int_chain c{env.ca};
  fill_back(c, 20);

  auto stale = c.iter_at(10);
  CHECK(*stale == 10);
  c.push_front(-1);
  CHECK(*stale == 10);
  CHECK(c.at(11) == 10);

  ogi::chain_repack_policy policy{};
  policy.enabled = true;
  policy.piece_count_threshold = 1;
  c.set_repack_policy(policy);

  auto next = c.erase(const_iter{stale});
  CHECK(*next == 11);
  CHECK(c.at(10) == 9);
  CHECK(c.at(11) == 11);
  CHECK(c.debug_storage_stats_snapshot().repack_count == 1);
  check_storage(env, c);
  printf("  stale_iterator_erase_repack_returns_next: ok\n");
}

static void test_repack_now_preserves_stable_pointers() {
  test_env env;
  int_chain c{env.ca};
  fill_back(c, 12);
  int* stable = iter_at_linear(c, 5).stable_ptr();
  apply_insert(c, 6, 7777);

  c.repack_now();

  CHECK(*stable == 5);
  CHECK(c.debug_storage_stats_snapshot().repack_count == 1);
  check_storage(env, c);
  printf("  repack_now_preserves_stable_pointers: ok\n");
}

int main() {
  printf("chain repack tests...\n");
  test_disabled_policy_is_observably_noop();
  test_enabled_policy_matches_manual_consolidate();
  test_amortization_floor_bounds_repack_count();
  test_ratio_threshold_percent_and_return_iterator();
  test_stale_iterator_emplace_repack_returns_inserted();
  test_stale_iterator_erase_repack_returns_next();
  test_repack_now_preserves_stable_pointers();
  printf("all chain repack tests passed\n");
  return 0;
}
