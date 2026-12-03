#include <ogi/chain.hpp>

#include <stdio.h>
#include <stdlib.h>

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

static void check_storage(test_env& env, int_chain& c) {
  auto storage = c.debug_storage_stats_snapshot();
  CHECK(storage.size == c.size());
  CHECK(storage.committed_blocks_representable);
  CHECK(storage.reserved_blocks_representable);
  CHECK(storage.free_interval_metadata_valid);
  if (c.tree_valid()) CHECK(c.debug_verify_heap());
  CHECK(env.ca.debug_validate_state());
}

static void check_no_rebuild(int_chain& c) {
  auto stats = c.debug_treap_stats_snapshot();
  CHECK(stats.rebuild_count == 0);
}

static void prime_tree_and_reset(int_chain& c) {
  CHECK(c.size() > 0);
  (void)c.at(0);
  c.debug_reset_treap_stats();
}

static void check_equal(int_chain& a, int_chain& b) {
  CHECK(a.size() == b.size());
  for (size_t i = 0; i < a.size(); ++i) CHECK(a.at(i) == b.at(i));
}

struct unsized_int_range {
  struct iter {
    int* p{};
    int& operator*() const noexcept { return *p; }
    iter& operator++() noexcept {
      ++p;
      return *this;
    }
    bool operator==(iter other) const noexcept { return p == other.p; }
  };

  int* first{};
  int* last{};

  iter begin() noexcept { return iter{first}; }
  iter end() noexcept { return iter{last}; }
};

static void fill_back(int_chain& c, int n) {
  for (int i = 0; i < n; ++i) c.push_back(i);
}

static void test_push_back_tail_incremental() {
  test_env env;
  int_chain c{env.ca};

  c.push_back(0);
  prime_tree_and_reset(c);
  int* stable_zero = c.begin().stable_ptr();

  for (int i = 1; i < 2048; ++i) {
    auto it = c.push_back(i);
    CHECK(*it == i);
    CHECK(c.at(c.size() - 1) == i);
    check_no_rebuild(c);
    if ((i % 257) == 0) check_storage(env, c);
  }

  CHECK(*stable_zero == 0);
  auto storage = c.debug_storage_stats_snapshot();
  CHECK(storage.live_piece_count > 1);
  check_storage(env, c);
  printf("  push_back_tail_incremental: ok\n");
}

static void test_push_front_incremental() {
  test_env env;
  int_chain c{env.ca};

  c.push_front(0);
  prime_tree_and_reset(c);
  int* stable_zero = c.begin().stable_ptr();

  for (int i = 1; i < 96; ++i) {
    auto it = c.push_front(i);
    CHECK(*it == i);
    CHECK(c.at(0) == i);
    check_no_rebuild(c);
  }

  CHECK(*stable_zero == 0);
  auto storage = c.debug_storage_stats_snapshot();
  CHECK(storage.live_piece_count > 1);
  check_storage(env, c);
  printf("  push_front_incremental: ok\n");
}

static void test_predecessor_extend_incremental() {
  test_env env;
  int_chain c{env.ca};

  fill_back(c, 8);
  c.push_front(-1);
  prime_tree_and_reset(c);

  auto it = c.begin();
  ++it;  // first element of the old back piece.
  auto inserted = c.emplace(const_iter{it}, -2);

  CHECK(*inserted == -2);
  CHECK(c.size() == 10);
  CHECK(c.at(0) == -1);
  CHECK(c.at(1) == -2);
  CHECK(c.at(2) == 0);
  check_no_rebuild(c);
  check_storage(env, c);
  printf("  predecessor_extend_incremental: ok\n");
}

static void test_insert_before_incremental() {
  test_env env;
  int_chain c{env.ca};
  int_chain ref{env.ca};

  fill_back(c, 32);
  fill_back(ref, 32);
  prime_tree_and_reset(c);
  prime_tree_and_reset(ref);

  auto stable_it = c.iter_at(5);
  int* stable_five = stable_it.stable_ptr();
  c.debug_reset_treap_stats();

  for (int i = 0; i < 96; ++i) {
    size_t pos = (static_cast<size_t>(i) * 13u + 5u) % c.size();
    int value = 1000 + i;
    auto where = c.iter_at(pos);
    auto inserted = c.emplace(const_iter{where}, value);
    ref.emplace_at(pos, value);

    CHECK(*inserted == value);
    CHECK(c.at(pos) == value);
    check_equal(c, ref);
    CHECK(*stable_five == 5);
    check_no_rebuild(c);
  }

  check_storage(env, c);
  printf("  insert_before_incremental: ok\n");
}

static void test_erase_single_piece_incremental() {
  test_env env;
  int_chain c{env.ca};

  fill_back(c, 5);
  c.push_front(-1);
  prime_tree_and_reset(c);

  auto next = c.erase(const_iter{c.begin()});
  CHECK(*next == 0);
  CHECK(c.at(0) == 0);
  CHECK(c.size() == 5);
  check_no_rebuild(c);
  check_storage(env, c);
  printf("  erase_single_piece_incremental: ok\n");
}

static void test_erase_head_shrink_incremental() {
  test_env env;
  int_chain c{env.ca};

  fill_back(c, 6);
  prime_tree_and_reset(c);
  int* stable_three = c.iter_at(3).stable_ptr();
  c.debug_reset_treap_stats();

  auto next = c.erase(const_iter{c.begin()});
  CHECK(*next == 1);
  CHECK(c.at(0) == 1);
  CHECK(*stable_three == 3);
  check_no_rebuild(c);
  check_storage(env, c);
  printf("  erase_head_shrink_incremental: ok\n");
}

static void test_erase_tail_shrink_incremental() {
  test_env env;
  int_chain c{env.ca};

  fill_back(c, 6);
  prime_tree_and_reset(c);

  auto tail = c.iter_at(c.size() - 1);
  auto next = c.erase(const_iter{tail});
  CHECK(next == c.end());
  CHECK(c.at(c.size() - 1) == 4);
  check_no_rebuild(c);
  check_storage(env, c);
  printf("  erase_tail_shrink_incremental: ok\n");
}

static void test_erase_mid_split_incremental() {
  test_env env;
  int_chain c{env.ca};

  fill_back(c, 6);
  prime_tree_and_reset(c);

  auto mid = c.iter_at(2);
  auto next = c.erase(const_iter{mid});
  CHECK(*next == 3);
  CHECK(c.at(2) == 3);
  CHECK(c.size() == 5);
  auto storage = c.debug_storage_stats_snapshot();
  CHECK(storage.live_piece_count == 2);
  check_no_rebuild(c);
  check_storage(env, c);
  printf("  erase_mid_split_incremental: ok\n");
}

static void test_bulk_append_still_rebuilds() {
  test_env env;
  int_chain c{env.ca};

  c.push_back(7);
  prime_tree_and_reset(c);

  int values[4096];
  for (int i = 0; i < 4096; ++i) values[i] = 10000 + i;

  c.append_range(values, 4096);
  CHECK(c.at(1) == 10000);
  auto stats = c.debug_treap_stats_snapshot();
  CHECK(stats.rebuild_count == 1);

  c.push_back(99999);
  CHECK(c.at(c.size() - 1) == 99999);
  stats = c.debug_treap_stats_snapshot();
  CHECK(stats.rebuild_count == 1);
  check_storage(env, c);
  printf("  bulk_append_still_rebuilds: ok\n");
}

static void test_unsized_insert_range_invalidates_before_scalar_loop() {
  test_env env;
  int_chain c{env.ca};

  c.push_back(0);
  prime_tree_and_reset(c);
  c.push_back(1);  // leaves a pending tail delta on a valid tree

  int values[2] = {10, 11};
  unsized_int_range r{values, values + 2};
  c.insert_range(c.begin(), r);

  auto stats = c.debug_treap_stats_snapshot();
  CHECK(stats.tail_flush_count == 0);
  CHECK(stats.rebuild_count == 0);
  CHECK(!c.tree_valid());
  CHECK(c.at(0) == 10);
  CHECK(c.at(1) == 11);
  CHECK(c.at(2) == 0);
  CHECK(c.at(3) == 1);
  stats = c.debug_treap_stats_snapshot();
  CHECK(stats.tail_flush_count == 0);
  CHECK(stats.rebuild_count == 1);
  check_storage(env, c);
  printf("  unsized_insert_range_invalidates_before_scalar_loop: ok\n");
}

static void test_erase_range_invalidates_before_scalar_loop() {
  test_env env;
  int_chain c{env.ca};

  c.push_back(0);
  prime_tree_and_reset(c);
  c.push_back(1);  // leaves a pending tail delta on a valid tree

  auto first = c.begin();
  auto last = first;
  ++last;
  auto next = c.erase_range(ogi::range{const_iter{first}, const_iter{last}});
  CHECK(*next == 1);

  auto stats = c.debug_treap_stats_snapshot();
  CHECK(stats.tail_flush_count == 0);
  CHECK(stats.rebuild_count == 0);
  CHECK(!c.tree_valid());
  CHECK(c.at(0) == 1);
  stats = c.debug_treap_stats_snapshot();
  CHECK(stats.tail_flush_count == 0);
  CHECK(stats.rebuild_count == 1);
  check_storage(env, c);
  printf("  erase_range_invalidates_before_scalar_loop: ok\n");
}

static void test_stale_iterator_hint_falls_back_to_invalidation() {
  test_env env;
  int_chain c{env.ca};

  fill_back(c, 8);
  prime_tree_and_reset(c);
  auto stale = c.iter_at(4);
  c.push_front(-1);
  CHECK(c.tree_valid());
  c.debug_reset_treap_stats();

  auto inserted = c.emplace(const_iter{stale}, 99);
  CHECK(*inserted == 99);
  CHECK(!c.tree_valid());
  auto stats = c.debug_treap_stats_snapshot();
  CHECK(stats.rebuild_count == 0);
  CHECK(c.at(5) == 99);
  CHECK(c.at(6) == 4);
  stats = c.debug_treap_stats_snapshot();
  CHECK(stats.rebuild_count == 1);
  check_storage(env, c);
  printf("  stale_iterator_hint_falls_back_to_invalidation: ok\n");
}

int main() {
  printf("chain treap incremental tests...\n");
  test_push_back_tail_incremental();
  test_push_front_incremental();
  test_predecessor_extend_incremental();
  test_insert_before_incremental();
  test_erase_single_piece_incremental();
  test_erase_head_shrink_incremental();
  test_erase_tail_shrink_incremental();
  test_erase_mid_split_incremental();
  test_bulk_append_still_rebuilds();
  test_unsized_insert_range_invalidates_before_scalar_loop();
  test_erase_range_invalidates_before_scalar_loop();
  test_stale_iterator_hint_falls_back_to_invalidation();
  printf("all chain treap incremental tests passed\n");
  return 0;
}
