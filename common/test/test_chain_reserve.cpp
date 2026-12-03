#include <ogi/chain.hpp>
#include <ogi/test.hpp>

namespace {

// 4 GiB region with 16 KiB pages — same config as chain allocator tests.
using page_alloc_t = ogi::page_allocator<32, 14>;
using base_chain_alloc_t = ogi::chain_allocator<page_alloc_t>;

template <class Inner, size_t MinHoleSize = Inner::min_hole_size>
struct counting_chain_allocator {
  using size_type = typename Inner::size_type;
  using segment = typename Inner::segment;

  static constexpr size_t min_hole_size = MinHoleSize;

  static constexpr size_t forwarded_allocation_granularity() noexcept {
    if constexpr (requires { Inner::allocation_granularity; })
      return Inner::allocation_granularity;
    else
      return 1;
  }

  static constexpr size_t forwarded_max_allocation_request_bytes() noexcept {
    if constexpr (requires { Inner::max_allocation_request_bytes; })
      return Inner::max_allocation_request_bytes;
    else
      return ~size_t{0};
  }

  static constexpr size_t allocation_granularity =
      forwarded_allocation_granularity();
  static constexpr size_t max_allocation_request_bytes =
      forwarded_max_allocation_request_bytes();

  Inner* inner{};
  size_t allocate_calls{};
  size_t deallocate_calls{};
  size_t successful_allocation_limit{~size_t{0}};

  explicit counting_chain_allocator(Inner& a) noexcept : inner{&a} {}

  segment allocate(size_type n) noexcept {
    ++allocate_calls;
    if (allocate_calls > successful_allocation_limit) return {nullptr, 0};
    return inner->allocate(n);
  }

  void deallocate(ogi::byte* p, size_type n) noexcept {
    ++deallocate_calls;
    inner->deallocate(p, n);
  }

  void reset_counts() noexcept {
    allocate_calls = 0;
    deallocate_calls = 0;
    successful_allocation_limit = ~size_t{0};
  }

  bool backing_may_overlap(const void* pointer, size_t bytes) const noexcept {
    if constexpr (requires { inner->backing_may_overlap(pointer, bytes); })
      return inner->backing_may_overlap(pointer, bytes);
    return true;
  }
};

static_assert(
    ogi::ChainAllocator<counting_chain_allocator<base_chain_alloc_t>>);

struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<page_alloc_t> pa_meta;
  page_alloc_t pa;
  ogi::test::metadata_buffer<base_chain_alloc_t> ca_meta;
  base_chain_alloc_t ca;
  counting_chain_allocator<base_chain_alloc_t> counted;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()},
        counted{ca} {}
};

using counted_alloc_t = counting_chain_allocator<base_chain_alloc_t>;
using chain_t = ogi::chain<int, counted_alloc_t>;

using no_hole_counted_alloc_t =
    counting_chain_allocator<base_chain_alloc_t, (size_t{1} << 20)>;

struct no_hole_test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<page_alloc_t> pa_meta;
  page_alloc_t pa;
  ogi::test::metadata_buffer<base_chain_alloc_t> ca_meta;
  base_chain_alloc_t ca;
  no_hole_counted_alloc_t counted;

  no_hole_test_env() noexcept
      : region{ogi::size_t{1} << 32},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()},
        counted{ca} {}
};

struct large_clear_value {
  int id{};
  unsigned char padding[3000]{};
};

using large_no_hole_chain_t =
    ogi::chain<large_clear_value, no_hole_counted_alloc_t>;

large_clear_value make_large_clear_value(int id) noexcept {
  large_clear_value v{};
  v.id = id;
  return v;
}

struct tracked_value {
  static inline int live{};

  int value{};

  explicit tracked_value(int v = 0) noexcept : value{v} { ++live; }
  tracked_value(tracked_value const& o) noexcept : value{o.value} { ++live; }
  tracked_value(tracked_value&& o) noexcept : value{o.value} {
    o.value = -1;
    ++live;
  }
  ~tracked_value() noexcept { --live; }
};

struct bulk_erase_value {
  static inline size_t destructions{};

  int value{};
  unsigned char padding[508]{};

  explicit bulk_erase_value(int v = 0) noexcept : value{v} {}
  bulk_erase_value(bulk_erase_value const&) noexcept = default;
  bulk_erase_value(bulk_erase_value&&) noexcept = default;
  ~bulk_erase_value() noexcept { ++destructions; }
};

using bulk_erase_chain_t = ogi::chain<bulk_erase_value, counted_alloc_t>;

void fill_values(int* values, size_t n, int base = 0) noexcept {
  for (size_t i = 0; i < n; ++i) values[i] = base + static_cast<int>(i);
}

void check_chain_values(chain_t& c, size_t n, int base = 0) noexcept {
  CHECK(c.size() == n);
  size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it) {
    CHECK(*it == base + static_cast<int>(i));
    ++i;
  }
  CHECK(i == n);
}

void test_empty_observability() {
  test_env env;
  chain_t c{env.counted};

  CHECK(c.empty());
  CHECK(c.size() == 0);
  CHECK(c.capacity() == 0);
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_reserved_append_capacity() == 0);
  CHECK(c.debug_tail_append_capacity() == 0);
  CHECK(c.debug_capacity() == 0);
  CHECK(c.debug_reserved_all_blocks_representable());
  CHECK(c.debug_all_blocks_representable());
}

void test_logical_tail_capacity_uses_tail_node_block() {
  test_env env;
  chain_t c{env.counted};

  c.emplace_front(7);

  CHECK(c.size() == 1);
  CHECK(c.front() == 7);
  CHECK(c.back() == 7);
  CHECK(c.debug_block_count() == 1);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_tail_append_capacity() > 0);
  CHECK(c.capacity() == c.size() + c.debug_tail_append_capacity());
  CHECK(c.debug_capacity() == c.capacity());
  CHECK(c.debug_all_blocks_representable());
}

void test_manual_reserved_block_and_release_storage() {
  test_env env;
  chain_t c{env.counted};

  auto cap1 = c.debug_add_reserved_append_block_for_testing();
  auto cap2 = c.debug_add_reserved_append_block_for_testing();

  CHECK(cap1 > 0);
  CHECK(cap2 > 0);
  CHECK(env.counted.allocate_calls == 2);
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_reserved_block_count() == 2);
  CHECK(c.debug_reserved_append_capacity() == cap1 + cap2);
  CHECK(c.capacity() == cap1 + cap2);
  CHECK(c.debug_capacity() == c.capacity());
  CHECK(c.debug_reserved_all_blocks_representable());
  CHECK(c.debug_all_blocks_representable());

  auto dealloc_before = env.counted.deallocate_calls;
  c.release_storage();

  CHECK(env.counted.deallocate_calls > dealloc_before);
  CHECK(c.size() == 0);
  CHECK(c.capacity() == 0);
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_reserved_append_capacity() == 0);
  CHECK(c.debug_capacity() == 0);
  CHECK(c.debug_reserved_all_blocks_representable());
  CHECK(c.debug_all_blocks_representable());
}

void test_reserved_blocks_destroyed() {
  test_env env;
  size_t dealloc_after_create = 0;

  {
    chain_t c{env.counted};
    c.debug_add_reserved_append_block_for_testing();
    c.debug_add_reserved_append_block_for_testing();
    CHECK(c.debug_reserved_block_count() == 2);
    dealloc_after_create = env.counted.deallocate_calls;
  }

  CHECK(env.counted.deallocate_calls > dealloc_after_create);
}

void test_move_construction_transfers_reserve_list() {
  test_env env;
  chain_t src{env.counted};
  auto cap1 = src.debug_add_reserved_append_block_for_testing();
  auto cap2 = src.debug_add_reserved_append_block_for_testing();
  auto expected = cap1 + cap2;

  chain_t dst{ogi::move(src)};

  CHECK(src.debug_reserved_block_count() == 0);
  CHECK(src.debug_reserved_append_capacity() == 0);
  CHECK(src.capacity() == 0);
  CHECK(src.debug_all_blocks_representable());

  CHECK(dst.debug_reserved_block_count() == 2);
  CHECK(dst.debug_reserved_append_capacity() == expected);
  CHECK(dst.capacity() == expected);
  CHECK(dst.debug_reserved_all_blocks_representable());
  CHECK(dst.debug_all_blocks_representable());
}

void test_move_assignment_releases_old_and_transfers_new_reserve_list() {
  test_env env;
  chain_t src{env.counted};
  auto cap1 = src.debug_add_reserved_append_block_for_testing();
  auto cap2 = src.debug_add_reserved_append_block_for_testing();
  auto expected = cap1 + cap2;

  chain_t dst{env.counted};
  dst.debug_add_reserved_append_block_for_testing();
  auto dealloc_before = env.counted.deallocate_calls;

  dst = ogi::move(src);

  CHECK(env.counted.deallocate_calls > dealloc_before);
  CHECK(src.debug_reserved_block_count() == 0);
  CHECK(src.debug_reserved_append_capacity() == 0);
  CHECK(src.capacity() == 0);
  CHECK(src.debug_all_blocks_representable());

  CHECK(dst.debug_reserved_block_count() == 2);
  CHECK(dst.debug_reserved_append_capacity() == expected);
  CHECK(dst.capacity() == expected);
  CHECK(dst.debug_reserved_all_blocks_representable());
  CHECK(dst.debug_all_blocks_representable());
}

void test_manual_reserved_block_consumed_by_append() {
  test_env env;
  chain_t c{env.counted};
  auto cap = c.debug_add_reserved_append_block_for_testing();

  env.counted.reset_counts();
  c.push_back(42);

  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.size() == 1);
  CHECK(c.front() == 42);
  CHECK(c.debug_block_count() == 1);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_reserved_append_capacity() == 0);
  CHECK(c.capacity() == cap);
  CHECK(c.debug_tail_append_capacity() + c.size() == cap);
  CHECK(c.debug_reserved_all_blocks_representable());
  CHECK(c.debug_all_blocks_representable());
}

void test_reserve_noops() {
  test_env env;
  chain_t c{env.counted};

  c.reserve(0);
  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.capacity() == 0);

  c.push_back(11);
  auto cap = c.capacity();
  CHECK(cap >= c.size());

  env.counted.reset_counts();
  c.reserve(c.size());
  c.reserve(cap);
  if (cap > 0) c.reserve(cap - 1);

  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.capacity() == cap);
  CHECK(c.size() == 1);
  CHECK(c.front() == 11);
  CHECK(c.debug_all_blocks_representable());
}

void test_reserve_does_not_construct_elements() {
  test_env env;
  using tracked_chain_t = ogi::chain<tracked_value, counted_alloc_t>;
  tracked_value::live = 0;

  {
    tracked_chain_t c{env.counted};
    c.reserve(32);
    CHECK(c.size() == 0);
    CHECK(c.capacity() >= 32);
    CHECK(tracked_value::live == 0);
    CHECK(c.debug_all_blocks_representable());
  }

  CHECK(tracked_value::live == 0);
}

void test_reserve_moves_push_back_allocations_before_producer_loop() {
  test_env env;
  chain_t c{env.counted};
  constexpr size_t n = 128;

  c.reserve(n);
  CHECK(env.counted.allocate_calls > 0);
  CHECK(c.size() == 0);
  CHECK(c.capacity() >= n);
  CHECK(c.debug_reserved_block_count() > 0);
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  for (size_t i = 0; i < n; ++i) c.push_back(static_cast<int>(i));

  CHECK(env.counted.allocate_calls == 0);
  check_chain_values(c, n);
  CHECK(c.capacity() >= n);
  CHECK(c.debug_all_blocks_representable());
}

void test_non_empty_reserve_counts_existing_tail_capacity() {
  test_env env;
  chain_t c{env.counted};

  c.push_back(1);
  auto tail_cap = c.debug_tail_append_capacity();
  CHECK(tail_cap > 0);
  auto exact_capacity = c.size() + tail_cap;

  env.counted.reset_counts();
  c.reserve(exact_capacity);
  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.capacity() == exact_capacity);

  c.reserve(exact_capacity + 1);
  CHECK(env.counted.allocate_calls > 0);
  CHECK(c.capacity() >= exact_capacity + 1);
  CHECK(c.size() == 1);
  CHECK(c.front() == 1);
  CHECK(c.debug_all_blocks_representable());
}

void test_reserve_capacity_matches_append_after_tail_hint_cleared() {
  test_env env;
  chain_t c{env.counted};

  c.push_back(1);
  c.push_back(2);
  c.consolidate();
  auto tail_cap = c.debug_tail_append_capacity();
  CHECK(tail_cap > 0);

  env.counted.reset_counts();
  c.reserve(c.size() + tail_cap);
  CHECK(env.counted.allocate_calls == 0);

  for (size_t i = 0; i < tail_cap; ++i) c.push_back(1000 + static_cast<int>(i));

  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.size() == 2 + tail_cap);
  CHECK(c.front() == 1);
  CHECK(c.back() == 1000 + static_cast<int>(tail_cap - 1));
  CHECK(c.debug_all_blocks_representable());
}

void test_reduced_cap_reserve_allocates_multiple_bounded_blocks() {
  test_env env;
  chain_t c{env.counted};
  auto one_block = chain_t::debug_max_fresh_dense_piece_elems();
  auto n = one_block * 2 + 7;

  c.reserve(n);
  auto reserved_blocks = c.debug_reserved_block_count();
  CHECK(reserved_blocks >= 2);
  CHECK(c.capacity() >= n);
  CHECK(c.debug_reserved_all_blocks_representable());
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  for (size_t i = 0; i < n; ++i) c.push_back(static_cast<int>(i));

  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_block_count() == reserved_blocks);
  check_chain_values(c, n);
  CHECK(c.debug_all_blocks_representable());
}

void test_append_range_and_insert_end_consume_reserved_blocks() {
  test_env env;
  constexpr size_t n = 96;
  int values[n];
  fill_values(values, n, 1000);

  chain_t appended{env.counted};
  appended.reserve(n);
  env.counted.reset_counts();
  appended.append_range(values, n);
  CHECK(env.counted.allocate_calls == 0);
  check_chain_values(appended, n, 1000);
  CHECK(appended.debug_all_blocks_representable());

  chain_t inserted{env.counted};
  inserted.reserve(n);
  env.counted.reset_counts();
  inserted.insert_range(inserted.end(), values, n);
  CHECK(env.counted.allocate_calls == 0);
  check_chain_values(inserted, n, 1000);
  CHECK(inserted.debug_all_blocks_representable());
}

void test_reserve_preserves_tree_state_size_order_and_stable_pointers() {
  test_env env;
  chain_t c{env.counted};

  c.push_back(10);
  c.push_back(20);
  CHECK(c.at(0) == 10);
  CHECK(c.tree_valid());
  auto* first = c.begin().stable_ptr();
  auto second_it = c.begin();
  ++second_it;
  auto* second = second_it.stable_ptr();

  c.push_back(30);
  CHECK(c.tree_valid());
  auto size_before = c.size();
  auto capacity_before = c.capacity();
  c.reserve(capacity_before + 50);

  CHECK(c.size() == size_before);
  CHECK(c.tree_valid());
  CHECK(c.begin().stable_ptr() == first);
  auto after_second_it = c.begin();
  ++after_second_it;
  CHECK(after_second_it.stable_ptr() == second);
  CHECK(*first == 10);
  CHECK(*second == 20);
  CHECK(c.at(2) == 30);
  auto it = c.begin();
  CHECK(*it == 10);
  ++it;
  CHECK(*it == 20);
  ++it;
  CHECK(*it == 30);
  ++it;
  CHECK(it == c.end());
  CHECK(c.debug_all_blocks_representable());
}

void test_exact_capacity_append_then_next_append_allocates_normally() {
  test_env env;
  chain_t c{env.counted};

  c.reserve(16);
  auto cap = c.capacity();
  CHECK(cap >= 16);

  env.counted.reset_counts();
  for (size_t i = 0; i < cap; ++i) c.push_back(static_cast<int>(i));

  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.size() == cap);
  CHECK(c.capacity() == cap);
  check_chain_values(c, cap);

  c.push_back(static_cast<int>(cap));
  CHECK(env.counted.allocate_calls > 0);
  CHECK(c.size() == cap + 1);
  CHECK(c.back() == static_cast<int>(cap));
  CHECK(c.debug_all_blocks_representable());
}

void test_clear_moves_committed_blocks_to_reserve_and_reuses_them() {
  test_env env;
  chain_t c{env.counted};
  constexpr size_t n = 96;

  for (size_t i = 0; i < n; ++i) c.push_back(static_cast<int>(i));
  auto blocks_before = c.debug_block_count();
  CHECK(blocks_before > 0);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  c.clear();

  CHECK(env.counted.allocate_calls == 0);
  CHECK(env.counted.deallocate_calls == 0);
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_reserved_block_count() == blocks_before);
  CHECK(c.debug_reserved_append_capacity() >= n);
  CHECK(c.capacity() == c.debug_reserved_append_capacity());
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  for (size_t i = 0; i < n; ++i) c.push_back(1000 + static_cast<int>(i));

  CHECK(env.counted.allocate_calls == 0);
  check_chain_values(c, n, 1000);
  CHECK(c.debug_all_blocks_representable());
}

void test_clear_preserves_existing_reserve_when_committed_intervals_release() {
  test_env env;
  chain_t c{env.counted};
  auto one_block = chain_t::debug_max_fresh_dense_piece_elems();

  c.reserve(one_block + 64);
  for (size_t i = 0; i < 8; ++i) c.push_back(static_cast<int>(i));

  auto reserved_blocks_before = c.debug_reserved_block_count();
  auto reserved_capacity_before = c.debug_reserved_append_capacity();
  CHECK(reserved_blocks_before > 0);
  CHECK(reserved_capacity_before > 0);

  c.trim();
  CHECK(c.debug_reserved_block_count() == reserved_blocks_before);
  CHECK(c.debug_reserved_append_capacity() == reserved_capacity_before);
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  c.clear();

  CHECK(env.counted.deallocate_calls > 0);
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_reserved_block_count() == reserved_blocks_before);
  CHECK(c.debug_reserved_append_capacity() == reserved_capacity_before);
  CHECK(c.capacity() == reserved_capacity_before);
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  for (size_t i = 0; i < 8; ++i) c.push_back(2000 + static_cast<int>(i));

  CHECK(env.counted.allocate_calls == 0);
  check_chain_values(c, 8, 2000);
  CHECK(c.debug_all_blocks_representable());
}

void test_trim_after_erase_preserves_reserved_blocks_for_later_append() {
  test_env env;
  chain_t c{env.counted};
  auto one_block = chain_t::debug_max_fresh_dense_piece_elems();

  c.reserve(one_block + 64);
  for (size_t i = 0; i < 64; ++i) c.push_back(static_cast<int>(i));

  CHECK(c.debug_reserved_block_count() > 0);
  auto reserved_blocks_before = c.debug_reserved_block_count();
  auto reserved_capacity_before = c.debug_reserved_append_capacity();

  c.erase(chain_t::const_iterator{c.iter_at(10)});
  c.erase(chain_t::const_iterator{c.iter_at(20)});
  c.trim();

  CHECK(c.size() == 62);
  CHECK(c.debug_reserved_block_count() == reserved_blocks_before);
  CHECK(c.debug_reserved_append_capacity() == reserved_capacity_before);
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  for (size_t i = 0; i < 32; ++i) c.push_back(3000 + static_cast<int>(i));

  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.size() == 94);
  CHECK(c.back() == 3031);
  CHECK(c.debug_all_blocks_representable());
}

void test_consolidate_does_not_consume_reserved_blocks_for_nodes() {
  test_env env;
  chain_t c{env.counted};
  auto one_block = chain_t::debug_max_fresh_dense_piece_elems();

  c.reserve(one_block + 64);
  c.push_back(1);

  auto reserved_blocks_before = c.debug_reserved_block_count();
  auto reserved_capacity_before = c.debug_reserved_append_capacity();
  CHECK(reserved_blocks_before > 0);
  CHECK(reserved_capacity_before > 0);

  env.counted.reset_counts();
  c.consolidate();

  CHECK(env.counted.allocate_calls > 0);
  CHECK(c.size() == 1);
  CHECK(c.front() == 1);
  CHECK(c.debug_reserved_block_count() == reserved_blocks_before);
  CHECK(c.debug_reserved_append_capacity() == reserved_capacity_before);
  CHECK(c.debug_all_blocks_representable());
}

void test_append_after_consolidate_uses_existing_tail_and_reserved_capacity() {
  test_env env;
  chain_t c{env.counted};
  auto one_block = chain_t::debug_max_fresh_dense_piece_elems();
  constexpr size_t initial = 64;

  CHECK(one_block > initial);
  c.reserve(one_block + initial);
  for (size_t i = 0; i < initial; ++i) c.push_back(static_cast<int>(i));

  auto reserved_blocks_before = c.debug_reserved_block_count();
  auto reserved_capacity_before = c.debug_reserved_append_capacity();
  CHECK(reserved_blocks_before > 0);
  CHECK(reserved_capacity_before >= initial);

  c.consolidate();

  CHECK(c.size() == initial);
  CHECK(c.debug_reserved_block_count() == reserved_blocks_before);
  CHECK(c.debug_reserved_append_capacity() == reserved_capacity_before);
  auto tail_capacity_after_consolidate = c.debug_tail_append_capacity();
  CHECK(tail_capacity_after_consolidate > 0);

  auto spill_into_reserved = initial;
  auto append_count = tail_capacity_after_consolidate + spill_into_reserved;

  env.counted.reset_counts();
  for (size_t i = 0; i < append_count; ++i)
    c.push_back(1000 + static_cast<int>(i));

  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.size() == initial + append_count);

  size_t index = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++index) {
    if (index < initial)
      CHECK(*it == static_cast<int>(index));
    else
      CHECK(*it == 1000 + static_cast<int>(index - initial));
  }
  CHECK(index == c.size());
  CHECK(c.back() == 1000 + static_cast<int>(append_count - 1));
  CHECK(c.debug_all_blocks_representable());
}

void test_clear_deallocates_zero_capacity_node_blocks_after_consolidate() {
  no_hole_test_env env;
  large_no_hole_chain_t c{env.counted};

  c.push_back(make_large_clear_value(7));
  c.consolidate();

  CHECK(c.size() == 1);
  CHECK(c.front().id == 7);
  CHECK(c.debug_node_only_block_count() > 0);
  CHECK(c.debug_block_count() >= 2);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  c.clear();

  CHECK(env.counted.deallocate_calls > 0);
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_reserved_block_count() == 1);
  CHECK(c.debug_reserved_append_capacity() > 0);
  CHECK(c.debug_all_blocks_representable());

  env.counted.reset_counts();
  c.push_back(make_large_clear_value(9));

  CHECK(env.counted.allocate_calls == 0);
  CHECK(c.size() == 1);
  CHECK(c.front().id == 9);
  CHECK(c.debug_all_blocks_representable());
}

void test_linearize_releases_reserved_blocks() {
  test_env env;
  chain_t c{env.counted};
  auto one_block = chain_t::debug_max_fresh_dense_piece_elems();

  c.reserve(one_block + 64);
  for (size_t i = 0; i < 16; ++i) c.push_back(static_cast<int>(i));

  CHECK(c.debug_reserved_block_count() > 0);
  auto dealloc_before = env.counted.deallocate_calls;

  c.linearize();

  CHECK(env.counted.deallocate_calls > dealloc_before);
  CHECK(c.size() == 16);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_reserved_append_capacity() == 0);
  CHECK(c.capacity() == c.size() + c.debug_tail_append_capacity());
  check_chain_values(c, 16);
  CHECK(c.debug_all_blocks_representable());
}

void test_empty_linearize_releases_reserved_blocks() {
  test_env env;
  chain_t c{env.counted};

  c.reserve(16);
  CHECK(c.debug_reserved_block_count() > 0);

  auto dealloc_before = env.counted.deallocate_calls;
  c.linearize();

  CHECK(env.counted.deallocate_calls > dealloc_before);
  CHECK(c.empty());
  CHECK(c.capacity() == 0);
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(c.debug_reserved_append_capacity() == 0);
  CHECK(c.debug_all_blocks_representable());
}

void test_fallible_reserve_is_transactional() {
  test_env env;
  chain_t c{env.counted};
  auto one_block = chain_t::debug_max_fresh_dense_piece_elems();
  auto requested = one_block * 2 + 7;
  auto requirements = chain_t::requirements_for_append_capacity(requested);
  CHECK(requirements);
  CHECK(requirements->slot_count == requested);
  CHECK(requirements->backing_bytes > 0);

  env.counted.successful_allocation_limit = 1;
  auto failed = c.try_reserve(requested);
  CHECK(!failed && failed.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(c.size() == 0);
  CHECK(c.capacity() == 0);
  CHECK(c.debug_reserved_block_count() == 0);
  CHECK(env.counted.allocate_calls == 2);
  CHECK(env.counted.deallocate_calls > 0);

  env.counted.reset_counts();
  CHECK(c.try_reserve(requested));
  CHECK(c.capacity() >= requested);
  CHECK(c.debug_all_blocks_representable());
  printf("  fallible_reserve_is_transactional: ok\n");
}

void test_no_grow_single_and_bulk_operations() {
  test_env env;
  chain_t c{env.counted};
  CHECK(c.try_reserve(8));
  env.counted.reset_counts();
  CHECK(c.try_emplace_back_no_grow(0));
  CHECK(c.try_push_back_no_grow(10));
  int middle[] = {3, 4, 5};
  CHECK(c.try_reserve_insert_range(3));
  auto allocations_after_reserve = env.counted.allocate_calls;
  auto middle_pos = c.iter_at(1);
  CHECK(c.try_insert_range_no_grow(middle_pos, middle, 3));
  CHECK(env.counted.allocate_calls == allocations_after_reserve);
  int expected[] = {0, 3, 4, 5, 10};
  size_t index = 0;
  for (auto value : c) CHECK(value == expected[index++]);
  CHECK(index == 5);

  auto before_size = c.size();
  auto before_capacity = c.capacity();
  int rejected[] = {7, 8};
  auto no_mid_reserve = c.try_insert_range_no_grow(c.iter_at(2), rejected, 2);
  CHECK(!no_mid_reserve &&
        no_mid_reserve.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(c.size() == before_size);
  CHECK(c.capacity() == before_capacity);
  index = 0;
  for (auto value : c) CHECK(value == expected[index++]);

  chain_t filled{env.counted};
  CHECK(filled.try_reserve(1));
  auto exact_capacity = filled.capacity();
  env.counted.reset_counts();
  for (size_t i = 0; i < exact_capacity; ++i)
    CHECK(filled.try_emplace_back_no_grow(static_cast<int>(i)));
  auto full_size = filled.size();
  auto full = filled.try_push_back_no_grow(99);
  CHECK(!full && full.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(filled.size() == full_size);
  CHECK(filled.capacity() == exact_capacity);
  CHECK(env.counted.allocate_calls == 0);

  chain_t positional{env.counted};
  CHECK(positional.try_reserve_insert_range(1));
  CHECK(positional.try_emplace_at_no_grow(0, 41));
  CHECK(positional.front() == 41);
  auto invalid_position = positional.try_emplace_at_no_grow(2, 42);
  CHECK(!invalid_position &&
        invalid_position.error() == ogi::resource_errc::invalid_region);
  CHECK(positional.size() == 1 && positional.front() == 41);
  printf("  no_grow_single_and_bulk_operations: ok\n");
}

void test_extent_prefilter_and_noalias_verification() {
  test_env env;
  chain_t c{env.counted};
  for (int i = 0; i < 64; ++i) {
    auto pos = c.empty() ? c.end() : c.iter_at(c.size() / 2);
    c.emplace(pos, i);
  }
  CHECK(c.debug_count_pieces() > 8);
  CHECK(c.try_reserve(c.size() + 2));

  int external = 700;
  c.debug_reset_alias_piece_scan_count();
  CHECK(c.try_append_range_no_grow(&external, 1));
  CHECK(c.debug_alias_piece_scan_count() == 0);
  c.pop_back();

  auto scratch = env.counted.allocate(sizeof(int));
  CHECK(scratch.data != nullptr && scratch.count >= sizeof(int));
  auto* same_extent = ::new (scratch.data) int{701};
  CHECK(c.try_reserve(c.size() + 2));
  env.counted.reset_counts();
  c.debug_reset_alias_piece_scan_count();
  CHECK(c.try_append_range_no_grow(same_extent, 1));
  auto checked_visits = c.debug_alias_piece_scan_count();
#if OGI_CONTAINER_OBSERVABILITY
  CHECK(checked_visits >= c.debug_count_pieces() - 1);
#else
  CHECK(checked_visits == 0);
#endif
  c.pop_back();

  CHECK(c.try_reserve(c.size() + 1));
  env.counted.reset_counts();
  c.debug_reset_alias_piece_scan_count();
  CHECK(c.try_append_range_no_grow_noalias(same_extent, 1));
#if OGI_CONTAINER_OBSERVABILITY
  CHECK(c.debug_alias_piece_scan_count() >= c.debug_count_pieces() - 1);
#else
  CHECK(c.debug_alias_piece_scan_count() == 0);
#endif
  c.pop_back();
#if OGI_CONTAINER_OBSERVABILITY
  auto overlap = c.try_append_range_no_grow_noalias(c.begin().stable_ptr(), 1);
  CHECK(!overlap && overlap.error() == ogi::resource_errc::region_overlap);
#endif
  env.counted.deallocate(scratch.data, scratch.count);
  CHECK(env.counted.allocate_calls == 0);
  printf("  extent_prefilter_and_noalias_verification: ok\n");
}

void test_block_list_tail_lifecycle() {
  test_env env;
  chain_t values{env.counted};
  CHECK(values.debug_block_list_tail_valid());

  values.reserve(2048);
  CHECK(values.debug_block_list_tail_valid());
  for (int i = 0; i < 2048; ++i) values.emplace_back(i);
  CHECK(values.debug_block_count() > 1);
  CHECK(values.debug_block_list_tail_valid());

  auto first = values.iter_at(128);
  auto last = values.iter_at(1792);
  values.erase_range(ogi::range<typename chain_t::const_iterator>{first, last});
  CHECK(values.debug_block_list_tail_valid());
  values.trim();
  CHECK(values.debug_block_list_tail_valid());
  values.consolidate();
  CHECK(values.debug_block_list_tail_valid());
  values.linearize();
  CHECK(values.debug_block_list_tail_valid());

  chain_t moved{ogi::move(values)};
  CHECK(values.debug_block_list_tail_valid());
  CHECK(moved.debug_block_list_tail_valid());
  chain_t assigned{env.counted};
  assigned.emplace_back(-1);
  assigned = ogi::move(moved);
  CHECK(moved.debug_block_list_tail_valid());
  CHECK(assigned.debug_block_list_tail_valid());
  assigned.release_storage();
  CHECK(assigned.debug_block_list_tail_valid());
  printf("  block_list_tail_lifecycle: ok\n");
}

void test_bulk_erase_returns_contiguous_runs() {
  test_env env;
  bulk_erase_chain_t values{env.counted};
  constexpr size_t element_count = 96;
  constexpr size_t erase_count = element_count - 2;
  for (size_t i = 0; i < element_count; ++i)
    values.emplace_back(static_cast<int>(i));
  auto blocks_before = values.debug_block_count();
  CHECK(blocks_before > 1);

  auto first = values.begin();
  ++first;
  auto last = first;
  for (size_t i = 0; i < erase_count; ++i) ++last;
  env.counted.reset_counts();
  bulk_erase_value::destructions = 0;
  auto next = values.erase_range(
      ogi::range<typename bulk_erase_chain_t::const_iterator>{first, last});

  CHECK(values.size() == 2);
  CHECK(values.front().value == 0);
  CHECK(next != values.end());
  CHECK(next->value == static_cast<int>(element_count - 1));
  CHECK(bulk_erase_value::destructions == erase_count);
  CHECK(env.counted.deallocate_calls <= blocks_before);
  CHECK(env.counted.deallocate_calls < erase_count / 2);
  CHECK(values.debug_storage_stats_snapshot().free_interval_metadata_valid);
  CHECK(values.debug_block_list_tail_valid());
  printf("  bulk_erase_returns_contiguous_runs: ok\n");
}

}  // namespace

int main() {
  test_empty_observability();
  test_logical_tail_capacity_uses_tail_node_block();
  test_manual_reserved_block_and_release_storage();
  test_reserved_blocks_destroyed();
  test_move_construction_transfers_reserve_list();
  test_move_assignment_releases_old_and_transfers_new_reserve_list();
  test_manual_reserved_block_consumed_by_append();
  test_reserve_noops();
  test_reserve_does_not_construct_elements();
  test_reserve_moves_push_back_allocations_before_producer_loop();
  test_non_empty_reserve_counts_existing_tail_capacity();
  test_reserve_capacity_matches_append_after_tail_hint_cleared();
  test_reduced_cap_reserve_allocates_multiple_bounded_blocks();
  test_append_range_and_insert_end_consume_reserved_blocks();
  test_reserve_preserves_tree_state_size_order_and_stable_pointers();
  test_exact_capacity_append_then_next_append_allocates_normally();
  test_clear_moves_committed_blocks_to_reserve_and_reuses_them();
  test_clear_preserves_existing_reserve_when_committed_intervals_release();
  test_trim_after_erase_preserves_reserved_blocks_for_later_append();
  test_consolidate_does_not_consume_reserved_blocks_for_nodes();
  test_append_after_consolidate_uses_existing_tail_and_reserved_capacity();
  test_clear_deallocates_zero_capacity_node_blocks_after_consolidate();
  test_linearize_releases_reserved_blocks();
  test_empty_linearize_releases_reserved_blocks();
  test_fallible_reserve_is_transactional();
  test_no_grow_single_and_bulk_operations();
  test_extent_prefilter_and_noalias_verification();
  test_block_list_tail_lifecycle();
  test_bulk_erase_returns_contiguous_runs();
  return ogi::test::report("test_chain_reserve");
}
