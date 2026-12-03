#include <ogi/chain.hpp>

#include <stdio.h>

#include <ogi/test.hpp>

template <class A>
consteval ogi::size_t allocator_size_type_max_for_test() {
  using S = typename A::size_type;
  return static_cast<ogi::size_t>(static_cast<S>(~S{0}));
}

template <class A>
consteval ogi::size_t allocator_safe_request_limit_for_test() {
  auto limit = allocator_size_type_max_for_test<A>();
  if constexpr (requires { A::max_allocation_request_bytes; }) {
    auto backing_limit =
        static_cast<ogi::size_t>(A::max_allocation_request_bytes);
    if (backing_limit < limit) limit = backing_limit;
  }
  if constexpr (requires { A::allocation_granularity; }) {
    auto granularity = static_cast<ogi::size_t>(A::allocation_granularity);
    return limit - (limit % granularity);
  } else {
    return limit;
  }
}

template <class A>
consteval ogi::size_t scratch_pointer_count_limit_for_test() {
  auto limit = allocator_safe_request_limit_for_test<A>();
  auto pad = alignof(void*) - ogi::size_t{1};
  if (limit <= pad) return 0;
  return (limit - pad) / sizeof(void*);
}

static bool checked_page_round_up_for_test(ogi::size_t bytes,
                                           ogi::size_t page_size,
                                           ogi::size_t& out) noexcept {
  if (bytes == 0 || page_size == 0) return false;
  if (bytes > ~ogi::size_t{0} - (page_size - 1)) return false;
  auto pages = (bytes + page_size - 1) / page_size;
  if (pages > ~ogi::size_t{0} / page_size) return false;
  out = pages * page_size;
  return true;
}

using bump_alloc_t = ogi::bump_allocator<32>;
using int_chain_t = ogi::chain<int, bump_alloc_t>;

#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
static_assert(int_chain_t::debug_largest_block_bytes() == 4096);
static_assert(int_chain_t::debug_largest_block_request_bytes() == 4096);
#endif
static_assert(int_chain_t::debug_largest_block_bytes() <=
              allocator_size_type_max_for_test<bump_alloc_t>());
static_assert(int_chain_t::debug_largest_block_bytes() %
                  int_chain_t::debug_block_alignment() ==
              0);
static_assert(int_chain_t::debug_max_piece_elems() > 0);

using tiny_bump_alloc_t = ogi::bump_allocator<8>;
using tiny_chain_t = ogi::chain<ogi::uint8_t, tiny_bump_alloc_t>;
static_assert(tiny_chain_t::debug_largest_block_bytes() <=
              allocator_size_type_max_for_test<tiny_bump_alloc_t>());
static_assert(tiny_chain_t::debug_largest_block_request_bytes() <=
              allocator_size_type_max_for_test<tiny_bump_alloc_t>());
constexpr ogi::size_t tiny_scratch_count_limit =
    scratch_pointer_count_limit_for_test<tiny_bump_alloc_t>();
static_assert(tiny_scratch_count_limit > 0);
static_assert(tiny_chain_t::debug_scratch_pointer_array_request_admissible(
    tiny_scratch_count_limit));
static_assert(!tiny_chain_t::debug_scratch_pointer_array_request_admissible(
    tiny_scratch_count_limit + 1));
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
static_assert(tiny_chain_t::debug_largest_block_bytes() <
              OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES);
#endif

struct alignas(32) aligned_payload {
  ogi::byte bytes[17];
};

using aligned_chain_t = ogi::chain<aligned_payload, bump_alloc_t>;
static_assert(aligned_chain_t::debug_block_alignment() >= 32);
static_assert(aligned_chain_t::debug_largest_block_bytes() %
                  aligned_chain_t::debug_block_alignment() ==
              0);
static_assert(aligned_chain_t::debug_max_piece_elems() > 0);

using page_alloc_t = ogi::page_allocator<32, 14>;
using chain_alloc_t = ogi::chain_allocator<page_alloc_t>;
using page_chain_t = ogi::chain<int, chain_alloc_t>;
using byte_page_chain_t = ogi::chain<ogi::uint8_t, chain_alloc_t>;

struct odd_payload {
  ogi::uint8_t bytes[3];
};

using odd_page_chain_t = ogi::chain<odd_payload, chain_alloc_t>;

struct large_payload {
  ogi::uint32_t id;
  ogi::byte padding[64 - sizeof(ogi::uint32_t)];
};

using large_page_chain_t = ogi::chain<large_payload, chain_alloc_t>;
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
static_assert(page_chain_t::debug_largest_block_bytes() == 4096);
static_assert(page_chain_t::debug_largest_block_request_bytes() == 4096);
#endif
static_assert(page_chain_t::debug_largest_block_bytes() <=
              allocator_size_type_max_for_test<chain_alloc_t>());
static_assert(page_chain_t::debug_max_nodes_per_node_block() > 0);
static_assert(byte_page_chain_t::debug_max_piece_elems() > 0);
static_assert(odd_page_chain_t::debug_max_piece_elems() > 0);
static_assert(large_page_chain_t::debug_max_piece_elems() > 0);
constexpr ogi::size_t page_scratch_count_limit =
    scratch_pointer_count_limit_for_test<chain_alloc_t>();
static_assert(page_scratch_count_limit > 0);
static_assert(page_chain_t::debug_scratch_pointer_array_request_admissible(
    page_scratch_count_limit));
static_assert(!page_chain_t::debug_scratch_pointer_array_request_admissible(
    page_scratch_count_limit + 1));

#ifndef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
using wide_page_alloc_t = ogi::page_allocator<36, 30>;
using wide_chain_alloc_t = ogi::chain_allocator<wide_page_alloc_t>;
using wide_chain_t = ogi::chain<int, wide_chain_alloc_t>;
constexpr ogi::size_t wide_page_address_space_bytes =
    ogi::size_t{1} << wide_page_alloc_t::bits;
static_assert(wide_chain_alloc_t::max_allocation_request_bytes ==
              wide_page_address_space_bytes);
static_assert(wide_chain_alloc_t::max_allocation_request_bytes <
              allocator_size_type_max_for_test<wide_chain_alloc_t>());
constexpr ogi::size_t wide_scratch_count_limit =
    (wide_page_address_space_bytes - (alignof(void*) - ogi::size_t{1})) /
    sizeof(void*);
static_assert(wide_scratch_count_limit > 0);
static_assert(wide_chain_t::debug_scratch_pointer_array_request_admissible(
    wide_scratch_count_limit));
static_assert(!wide_chain_t::debug_scratch_pointer_array_request_admissible(
    wide_scratch_count_limit + 1));
#endif

template <ogi::size_t ActualBytes>
struct fixed_extent_allocator {
  using size_type = ogi::uint32_t;
  using segment = ogi::writable_memory<32>;
  static constexpr ogi::size_t allocation_granularity = 1;
  static constexpr ogi::size_t min_hole_size = 1;

  struct deallocation {
    ogi::byte* data;
    size_type len;
  };

  alignas(64) ogi::byte storage[ActualBytes]{};
  ogi::size_t allocate_calls{0};
  size_type last_request{0};
  ogi::size_t deallocate_calls{0};
  deallocation deallocs[8]{};

  segment allocate(size_type bytes) noexcept {
    ++allocate_calls;
    last_request = bytes;
    OGI_UNPOISON(storage, ActualBytes);
    return {storage, static_cast<size_type>(ActualBytes)};
  }

  void deallocate(ogi::byte* data, size_type len) noexcept {
    OGI_UNPOISON(data, len);
    CHECK(deallocate_calls < 8);
    if (deallocate_calls < 8) deallocs[deallocate_calls] = {data, len};
    ++deallocate_calls;
  }
};

struct page_test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<page_alloc_t> pa_meta;
  page_alloc_t pa;
  ogi::test::metadata_buffer<chain_alloc_t> ca_meta;
  chain_alloc_t ca;

  page_test_env() noexcept
      : region{ogi::size_t{1} << 32},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

static bump_alloc_t make_bump(ogi::byte* data, ogi::size_t count) noexcept {
  return bump_alloc_t{ogi::writable_memory<32>{
      data, static_cast<bump_alloc_t::size_type>(count)}};
}

static odd_payload make_odd(ogi::size_t i) noexcept {
  return odd_payload{{static_cast<ogi::uint8_t>(i & 0xff),
                      static_cast<ogi::uint8_t>((i >> 8) & 0xff),
                      static_cast<ogi::uint8_t>((i * 17) & 0xff)}};
}

static bool same_odd(odd_payload const& a, odd_payload const& b) noexcept {
  return a.bytes[0] == b.bytes[0] && a.bytes[1] == b.bytes[1] &&
         a.bytes[2] == b.bytes[2];
}

static large_payload make_large(ogi::uint32_t id) noexcept {
  large_payload p{};
  p.id = id;
  return p;
}

static void test_empty_debug_accessors() {
  alignas(16) ogi::byte storage[8192];
  auto arena = make_bump(storage, sizeof(storage));
  int_chain_t c{arena};

  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());
  CHECK(int_chain_t::debug_largest_block_bytes() <=
        allocator_size_type_max_for_test<bump_alloc_t>());
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  CHECK(int_chain_t::debug_largest_block_bytes() == 4096);
  CHECK(int_chain_t::debug_largest_block_request_bytes() == 4096);
#endif

  printf("  empty_debug_accessors: ok\n");
}

static void test_request_limit_helper() {
  auto limit = page_chain_t::debug_largest_block_request_bytes();
  CHECK(limit > 0);
  CHECK(page_chain_t::debug_block_request_admissible(limit));
  CHECK(!page_chain_t::debug_block_request_admissible(limit + 1));

  ogi::size_t rounded = 0;
  CHECK(checked_page_round_up_for_test(limit, page_alloc_t::page_size,
                                       rounded));
  CHECK(rounded <= allocator_size_type_max_for_test<chain_alloc_t>());

#ifndef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  ogi::size_t rounded_plus_one = 0;
  bool rounded_plus_one_ok = checked_page_round_up_for_test(
      limit + 1, page_alloc_t::page_size, rounded_plus_one);
  CHECK(!rounded_plus_one_ok ||
        rounded_plus_one > allocator_size_type_max_for_test<chain_alloc_t>());
#endif

  printf("  request_limit_helper: ok\n");
}

static void test_scratch_request_limit_helper() {
  CHECK(tiny_chain_t::debug_scratch_pointer_array_request_admissible(
      tiny_scratch_count_limit));
  CHECK(!tiny_chain_t::debug_scratch_pointer_array_request_admissible(
      tiny_scratch_count_limit + 1));
  CHECK(page_chain_t::debug_scratch_pointer_array_request_admissible(
      page_scratch_count_limit));
  CHECK(!page_chain_t::debug_scratch_pointer_array_request_admissible(
      page_scratch_count_limit + 1));

  printf("  scratch_request_limit_helper: ok\n");
}

static void test_uncapped_wide_scratch_request_limit_helper() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  printf("  uncapped_wide_scratch_request_limit_helper: skipped in capped "
         "binary\n");
#else
  CHECK(wide_chain_alloc_t::max_allocation_request_bytes ==
        wide_page_address_space_bytes);
  CHECK(wide_chain_t::debug_scratch_pointer_array_request_admissible(
      wide_scratch_count_limit));
  CHECK(!wide_chain_t::debug_scratch_pointer_array_request_admissible(
      wide_scratch_count_limit + 1));

  printf("  uncapped_wide_scratch_request_limit_helper: ok\n");
#endif
}

static void test_bump_smoke_block_representable() {
  alignas(16) ogi::byte storage[16384];
  {
    auto arena = make_bump(storage, sizeof(storage));
    int_chain_t c{arena};

    for (int i = 0; i < 128; ++i) c.push_back(i);

    CHECK(c.size() == 128);
    CHECK(c.debug_block_count() == 1);
    CHECK(c.debug_all_blocks_representable());
    CHECK(c.front() == 0);
    CHECK(c.back() == 127);

    int expected = 0;
    for (auto it = c.begin(); it != c.end(); ++it) {
      CHECK(*it == expected);
      ++expected;
    }
    CHECK(expected == 128);

    c.clear();
    CHECK(c.empty());
    CHECK(c.debug_all_blocks_representable());
  }
  OGI_UNPOISON(storage, sizeof(storage));

  printf("  bump_smoke_block_representable: ok\n");
}

static void test_exact_kept_extent_has_no_suffix_deallocation() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  using exact_alloc_t = fixed_extent_allocator<4096>;
  using exact_chain_t = ogi::chain<int, exact_alloc_t>;
  static_assert(exact_chain_t::debug_largest_block_bytes() == 4096);

  exact_alloc_t alloc;
  {
    exact_chain_t c{alloc};
    c.push_back(11);
    CHECK(alloc.allocate_calls == 1);
    CHECK(alloc.last_request == exact_chain_t::debug_largest_block_bytes());
    CHECK(alloc.deallocate_calls == 0);
    CHECK(c.debug_block_count() == 1);
    CHECK(c.debug_all_blocks_representable());
  }

  CHECK(alloc.deallocate_calls == 1);
  CHECK(alloc.deallocs[0].data == alloc.storage);
  CHECK(alloc.deallocs[0].len == exact_chain_t::debug_largest_block_bytes());
#endif

  printf("  exact_kept_extent_has_no_suffix_deallocation: ok\n");
}

static void test_oversized_extent_suffix_is_returned_immediately() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  using over_alloc_t = fixed_extent_allocator<4097>;
  using over_chain_t = ogi::chain<int, over_alloc_t>;
  static_assert(over_chain_t::debug_largest_block_bytes() == 4096);

  over_alloc_t alloc;
  {
    over_chain_t c{alloc};
    c.push_back(22);
    CHECK(alloc.allocate_calls == 1);
    CHECK(alloc.last_request == over_chain_t::debug_largest_block_bytes());
    CHECK(alloc.deallocate_calls == 1);
    CHECK(alloc.deallocs[0].data ==
          alloc.storage + over_chain_t::debug_largest_block_bytes());
    CHECK(alloc.deallocs[0].len == 1);
    CHECK(c.debug_block_count() == 1);
    CHECK(c.debug_all_blocks_representable());
  }

  CHECK(alloc.deallocate_calls == 2);
  CHECK(alloc.deallocs[1].data == alloc.storage);
  CHECK(alloc.deallocs[1].len == over_chain_t::debug_largest_block_bytes());
#endif

  printf("  oversized_extent_suffix_is_returned_immediately: ok\n");
}

static void test_capped_page_allocator_first_block_is_trimmed() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  page_test_env env;
  page_chain_t c{env.ca};

  c.push_back(1234);
  CHECK(c.size() == 1);
  CHECK(c.front() == 1234);
  CHECK(c.debug_block_count() == 1);
  CHECK(c.debug_all_blocks_representable());

  c.trim();
  CHECK(c.debug_all_blocks_representable());

  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());

  c.push_back(5678);
  CHECK(c.size() == 1);
  CHECK(c.front() == 5678);
  CHECK(c.debug_block_count() == 1);
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_page_allocator_first_block_is_trimmed: ok\n");
}

static void test_capped_append_range_exact_fill_then_push_back() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t cap = byte_page_chain_t::debug_max_piece_elems();
  ogi::uint8_t values[cap];
  for (ogi::size_t i = 0; i < cap; ++i)
    values[i] = static_cast<ogi::uint8_t>(i % 251);

  page_test_env env;
  byte_page_chain_t c{env.ca};
  c.append_range(values, cap);

  CHECK(c.size() == cap);
  CHECK(c.debug_block_count() == 1);
  CHECK(c.debug_count_nodes() == 1);
  CHECK(c.debug_all_blocks_representable());

  for (ogi::size_t i = 0; i < cap; ++i) CHECK(c.at(i) == values[i]);

  c.push_back(0xee);
  CHECK(c.size() == cap + 1);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(c.back() == 0xee);
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_append_range_exact_fill_then_push_back: ok\n");
}

static void test_capped_append_range_straddles_then_front_trim_clear() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t cap = byte_page_chain_t::debug_max_piece_elems();
  ogi::uint8_t values[cap + 1];
  for (ogi::size_t i = 0; i < cap + 1; ++i)
    values[i] = static_cast<ogi::uint8_t>((i * 3) % 251);

  page_test_env env;
  byte_page_chain_t c{env.ca};
  c.append_range(values, cap + 1);

  CHECK(c.size() == cap + 1);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(c.debug_all_blocks_representable());

  ogi::size_t idx = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++idx)
    CHECK(*it == values[idx]);
  CHECK(idx == cap + 1);

  c.push_front(0xaa);
  c.push_back(0xbb);
  CHECK(c.size() == cap + 3);
  CHECK(c.front() == 0xaa);
  CHECK(c.back() == 0xbb);
  for (ogi::size_t i = 0; i < cap + 1; ++i) CHECK(c.at(i + 1) == values[i]);

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.size() == cap + 3);
  CHECK(c.front() == 0xaa);
  CHECK(c.back() == 0xbb);

  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_append_range_straddles_then_front_trim_clear: ok\n");
}

static void test_capped_append_range_uneven_element_size() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t cap = odd_page_chain_t::debug_max_piece_elems();
  odd_payload values[cap + 2];
  for (ogi::size_t i = 0; i < cap + 2; ++i) values[i] = make_odd(i);

  page_test_env env;
  odd_page_chain_t c{env.ca};
  c.append_range(values, cap + 1);

  CHECK(c.size() == cap + 1);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(c.debug_all_blocks_representable());
  for (ogi::size_t i = 0; i < cap + 1; ++i)
    CHECK(same_odd(c.at(i), values[i]));

  c.push_back(values[cap + 1]);
  CHECK(c.size() == cap + 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(same_odd(c.back(), values[cap + 1]));
#endif

  printf("  capped_append_range_uneven_element_size: ok\n");
}

static void test_capped_erase_trim_multiple_free_intervals() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  page_test_env env;
  large_page_chain_t c{env.ca};

  for (ogi::uint32_t i = 0; i < 10; ++i) c.push_back(make_large(i));
  CHECK(c.debug_block_count() == 1);

  auto it = c.iter_at(2);
  c.erase(large_page_chain_t::const_iterator{it});
  it = c.iter_at(5);
  c.erase(large_page_chain_t::const_iterator{it});

  constexpr ogi::uint32_t expected[] = {0, 1, 3, 4, 5, 7, 8, 9};
  CHECK(c.size() == sizeof(expected) / sizeof(expected[0]));
  for (ogi::size_t i = 0; i < c.size(); ++i) CHECK(c.at(i).id == expected[i]);

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_erase_trim_multiple_free_intervals: ok\n");
}

static void test_capped_rebuild_tree_scratch_many_pieces() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t inserts = 520;
  static_assert(inserts > 512);

  page_test_env env;
  page_chain_t c{env.ca};
  c.push_back(0);
  c.push_back(1);

  for (ogi::size_t i = 0; i < inserts; ++i) {
    page_chain_t::const_iterator pos = c.iter_at(1);
    c.emplace(pos, 1000 + static_cast<int>(i));
  }

  CHECK(c.size() == inserts + 2);
  CHECK(c.debug_count_nodes() > 512);
  CHECK(c.tree_valid());

  int invalidating_value = -7;
  auto invalidating_pos = c.iter_at(1);
  c.insert_range(invalidating_pos, &invalidating_value, 1);
  CHECK(!c.tree_valid());

  // The indexed access rebuilds from more nodes than the inline pointer
  // buffer, exercising the checked temporary scratch allocation path.
  CHECK(c.at(0) == 0);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.at(1) == invalidating_value);
  for (ogi::size_t i = 0; i < inserts; ++i) {
    CHECK(c.at(2 + i) == 1000 + static_cast<int>(inserts - 1 - i));
  }
  CHECK(c.at(inserts + 2) == 1);

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_rebuild_tree_scratch_many_pieces: ok\n");
}

static void test_capped_linearize_exactly_two_dense_blocks() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t cap = byte_page_chain_t::debug_max_piece_elems();
  constexpr ogi::size_t total = cap + 1;
  ogi::uint8_t values[total];
  for (ogi::size_t i = 0; i < total; ++i)
    values[i] = static_cast<ogi::uint8_t>((i * 5) % 251);

  page_test_env env;
  byte_page_chain_t c{env.ca};
  c.push_front(values[0]);
  c.append_range(values + 1, total - 1);

  c.linearize();
  CHECK(c.size() == total);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  for (ogi::size_t i = 0; i < total; ++i) CHECK(c.at(i) == values[i]);

  c.push_back(0xee);
  CHECK(c.size() == total + 1);
  CHECK(c.back() == 0xee);
  CHECK(c.at(total) == 0xee);
  CHECK(c.debug_all_blocks_representable());

  c.push_front(0xdd);
  CHECK(c.front() == 0xdd);
  CHECK(c.at(1) == values[0]);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_linearize_exactly_two_dense_blocks: ok\n");
}

static void test_capped_linearize_many_dense_blocks() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t cap = byte_page_chain_t::debug_max_piece_elems();
  constexpr ogi::size_t total = cap * 3 + 17;
  constexpr ogi::size_t expected_nodes = (total + cap - 1) / cap;
  ogi::uint8_t values[total];
  for (ogi::size_t i = 0; i < total; ++i)
    values[i] = static_cast<ogi::uint8_t>((i * 7 + 3) % 251);

  page_test_env env;
  byte_page_chain_t c{env.ca};
  c.append_range(values, total);

  c.linearize();
  CHECK(c.size() == total);
  CHECK(c.debug_block_count() == expected_nodes);
  CHECK(c.debug_count_nodes() == expected_nodes);
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  for (ogi::size_t i = 0; i < total; ++i) CHECK(c.at(i) == values[i]);

  c.push_back(0xab);
  CHECK(c.size() == total + 1);
  CHECK(c.back() == 0xab);
  CHECK(c.at(total) == 0xab);
  CHECK(c.debug_all_blocks_representable());

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_linearize_many_dense_blocks: ok\n");
}

static void test_capped_trim_then_split_linearize() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t cap = byte_page_chain_t::debug_max_piece_elems();
  constexpr ogi::size_t total = cap + 1;
  ogi::uint8_t values[total];
  for (ogi::size_t i = 0; i < total; ++i)
    values[i] = static_cast<ogi::uint8_t>((i * 11) % 251);

  page_test_env env;
  byte_page_chain_t c{env.ca};
  c.append_range(values, total);
  c.trim();
  CHECK(c.debug_all_blocks_representable());

  c.linearize();
  CHECK(c.size() == total);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(c.debug_all_blocks_representable());
  for (ogi::size_t i = 0; i < total; ++i) CHECK(c.at(i) == values[i]);

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  if constexpr (chain_alloc_t::debug_slab_enabled()) {
    CHECK(c.debug_reserved_block_count() == 2);
    c.release_storage();
    CHECK(c.debug_block_count() == 0);
    CHECK(c.debug_reserved_block_count() == 0);
  } else {
    CHECK(c.debug_reserved_block_count() == 0);
  }
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_trim_then_split_linearize: ok\n");
}

static void test_capped_erased_gap_then_split_linearize() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t cap = large_page_chain_t::debug_max_piece_elems();
  constexpr ogi::size_t total = cap + 2;
  large_payload values[total];
  for (ogi::size_t i = 0; i < total; ++i)
    values[i] = make_large(static_cast<ogi::uint32_t>(i));

  page_test_env env;
  large_page_chain_t c{env.ca};
  c.append_range(values, total);
  auto it = c.iter_at(1);
  c.erase(large_page_chain_t::const_iterator{it});

  c.linearize();
  CHECK(c.size() == total - 1);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.at(0).id == 0);
  for (ogi::size_t i = 1; i < c.size(); ++i)
    CHECK(c.at(i).id == static_cast<ogi::uint32_t>(i + 1));

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  if constexpr (chain_alloc_t::debug_slab_enabled()) {
    CHECK(c.debug_reserved_block_count() == 2);
    c.release_storage();
    CHECK(c.debug_block_count() == 0);
    CHECK(c.debug_reserved_block_count() == 0);
  } else {
    CHECK(c.debug_reserved_block_count() == 0);
  }
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_erased_gap_then_split_linearize: ok\n");
}

#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
static void populate_mid_inserted_nodes(page_chain_t& c,
                                        ogi::size_t target_nodes,
                                        int*& first_ptr, int*& last_ptr,
                                        int*& inserted_first_ptr,
                                        int*& inserted_mid_ptr,
                                        int*& inserted_last_ptr) {
  CHECK(target_nodes > 2);
  auto first = c.push_back(0);
  first_ptr = first.stable_ptr();
  auto last = c.push_back(1);
  last_ptr = last.stable_ptr();

  auto inserts = target_nodes - 2;
  auto mid_insert = inserts / 2;
  inserted_first_ptr = nullptr;
  inserted_mid_ptr = nullptr;
  inserted_last_ptr = nullptr;

  for (ogi::size_t i = 0; i < inserts; ++i) {
    int value = 100000 + static_cast<int>(i);
    auto it = c.emplace_at(1, value);
    if (i == 0) inserted_first_ptr = it.stable_ptr();
    if (i == mid_insert) inserted_mid_ptr = it.stable_ptr();
    if (i + 1 == inserts) inserted_last_ptr = it.stable_ptr();
  }
}

static void verify_mid_inserted_order(page_chain_t& c,
                                      ogi::size_t target_nodes) {
  CHECK(c.size() == target_nodes);
  CHECK(c.at(0) == 0);
  auto inserts = target_nodes - 2;
  for (ogi::size_t i = 0; i < inserts; ++i) {
    int expected = 100000 + static_cast<int>(inserts - 1 - i);
    CHECK(c.at(1 + i) == expected);
  }
  CHECK(c.at(target_nodes - 1) == 1);
}

static void exercise_capped_consolidate_node_blocks(
    ogi::size_t target_nodes, ogi::size_t expected_node_blocks) {
  page_test_env env;
  page_chain_t c{env.ca};

  int* first_ptr = nullptr;
  int* last_ptr = nullptr;
  int* inserted_first_ptr = nullptr;
  int* inserted_mid_ptr = nullptr;
  int* inserted_last_ptr = nullptr;
  populate_mid_inserted_nodes(c, target_nodes, first_ptr, last_ptr,
                              inserted_first_ptr, inserted_mid_ptr,
                              inserted_last_ptr);

  CHECK(c.debug_count_nodes() == target_nodes);
  verify_mid_inserted_order(c, target_nodes);

  c.consolidate();
  CHECK(c.size() == target_nodes);
  CHECK(c.debug_count_nodes() == target_nodes);
  CHECK(c.debug_node_only_block_count() == expected_node_blocks);
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  verify_mid_inserted_order(c, target_nodes);

  CHECK(first_ptr && *first_ptr == 0);
  CHECK(last_ptr && *last_ptr == 1);
  CHECK(inserted_first_ptr && *inserted_first_ptr == 100000);
  CHECK(inserted_mid_ptr && *inserted_mid_ptr ==
                                100000 + static_cast<int>((target_nodes - 2) /
                                                          2));
  CHECK(inserted_last_ptr && *inserted_last_ptr ==
                                 100000 + static_cast<int>(target_nodes - 3));
  CHECK(&c.at(0) == first_ptr);
  CHECK(&c.at(target_nodes - 1) == last_ptr);

  c.push_back(200000);
  c.push_front(-200000);
  CHECK(c.size() == target_nodes + 2);
  CHECK(c.front() == -200000);
  CHECK(c.back() == 200000);
  CHECK(c.at(1) == 0);
  CHECK(c.at(target_nodes) == 1);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.debug_all_blocks_representable());

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.size() == target_nodes + 2);
  CHECK(c.front() == -200000);
  CHECK(c.back() == 200000);

  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());
}
#endif

static void test_capped_consolidate_exactly_two_node_blocks() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t node_cap =
      page_chain_t::debug_max_nodes_per_node_block();
  constexpr ogi::size_t target_nodes = node_cap + 1;
  exercise_capped_consolidate_node_blocks(target_nodes, 2);
#endif

  printf("  capped_consolidate_exactly_two_node_blocks: ok\n");
}

static void test_capped_consolidate_many_node_blocks() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t node_cap =
      page_chain_t::debug_max_nodes_per_node_block();
  constexpr ogi::size_t target_blocks = (512 + node_cap - 1) / node_cap + 1;
  constexpr ogi::size_t target_nodes = node_cap * target_blocks + 5;
  constexpr ogi::size_t expected_blocks =
      (target_nodes + node_cap - 1) / node_cap;
  static_assert(target_nodes > 512);
  static_assert(expected_blocks > 2);
  exercise_capped_consolidate_node_blocks(target_nodes, expected_blocks);
#endif

  printf("  capped_consolidate_many_node_blocks: ok\n");
}

static void test_capped_consolidate_frees_fully_erased_block() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  constexpr ogi::size_t cap = large_page_chain_t::debug_max_piece_elems();
  constexpr ogi::size_t total = cap * 2;
  large_payload values[total];
  for (ogi::size_t i = 0; i < total; ++i)
    values[i] = make_large(static_cast<ogi::uint32_t>(i));

  page_test_env env;
  large_page_chain_t c{env.ca};
  c.append_range(values, total);
  CHECK(c.size() == total);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(c.debug_all_blocks_representable());

  for (ogi::size_t i = 0; i < cap; ++i) c.pop_front();
  CHECK(c.size() == cap);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_count_nodes() == 1);
  CHECK(c.front().id == values[cap].id);

  auto survivor = c.begin();
  auto* survivor_ptr = survivor.stable_ptr();
  CHECK(survivor_ptr && survivor_ptr->id == values[cap].id);

  c.consolidate();
  CHECK(c.size() == cap);
  CHECK(c.debug_block_count() == 2);
  CHECK(c.debug_node_only_block_count() == 1);
  CHECK(c.debug_count_nodes() == 1);
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.begin().stable_ptr() == survivor_ptr);
  for (ogi::size_t i = 0; i < cap; ++i)
    CHECK(c.at(i).id == values[cap + i].id);

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.size() == cap);
  CHECK(c.front().id == values[cap].id);

  c.clear();
  CHECK(c.empty());
  CHECK(c.debug_block_count() == 0);
  CHECK(c.debug_all_blocks_representable());
#endif

  printf("  capped_consolidate_frees_fully_erased_block: ok\n");
}

static void test_slow_oversized_production_hole() {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
  fprintf(stderr,
          "FAIL: slow_oversized_production_hole requires the uncapped "
          "test binary; run "
          "ogi_common_test_chain_extent_bounds_uncapped --slow\n");
  CHECK(false);
#elif defined(OGI_ASAN)
  printf("  slow_oversized_production_hole: skipped under ASan\n");
#else
  using slow_page_alloc_t = ogi::page_allocator<36, 30>;
  using slow_chain_alloc_t = ogi::chain_allocator<slow_page_alloc_t>;
  using slow_chain_t = ogi::chain<int, slow_chain_alloc_t>;

  struct slow_env {
    ogi::mapped_region<36> region;
    ogi::test::metadata_buffer<slow_page_alloc_t> pa_meta;
    slow_page_alloc_t pa;
    ogi::test::metadata_buffer<slow_chain_alloc_t> ca_meta;
    slow_chain_alloc_t ca;

    slow_env() noexcept
        : region{ogi::size_t{1} << 36},
          pa_meta{},
          pa{pa_meta.data(), region.as_span().data},
          ca_meta{},
          ca{pa, ca_meta.data()} {}
  } env;

  auto huge = env.ca.allocate(static_cast<slow_chain_alloc_t::size_type>(
      ogi::size_t{1} << 32));
  CHECK(huge.data != nullptr);
  CHECK(static_cast<ogi::size_t>(huge.count) >
        slow_chain_t::debug_largest_block_bytes());
  env.ca.deallocate(huge.data, huge.count);

  {
    slow_chain_t c{env.ca};
    c.push_back(99);
    CHECK(c.size() == 1);
    CHECK(c.front() == 99);
    CHECK(c.debug_block_count() == 1);
    CHECK(c.debug_all_blocks_representable());
    c.trim();
    CHECK(c.debug_all_blocks_representable());
  }

  printf("  slow_oversized_production_hole: ok\n");
#endif
}

int main(int argc, char** argv) {
  ogi::test::parse_args(argc, argv);

  test_empty_debug_accessors();
  test_request_limit_helper();
  test_scratch_request_limit_helper();
  test_uncapped_wide_scratch_request_limit_helper();
  test_bump_smoke_block_representable();
  test_exact_kept_extent_has_no_suffix_deallocation();
  test_oversized_extent_suffix_is_returned_immediately();
  test_capped_page_allocator_first_block_is_trimmed();
  test_capped_append_range_exact_fill_then_push_back();
  test_capped_append_range_straddles_then_front_trim_clear();
  test_capped_append_range_uneven_element_size();
  test_capped_erase_trim_multiple_free_intervals();
  test_capped_rebuild_tree_scratch_many_pieces();
  test_capped_linearize_exactly_two_dense_blocks();
  test_capped_linearize_many_dense_blocks();
  test_capped_trim_then_split_linearize();
  test_capped_erased_gap_then_split_linearize();
  test_capped_consolidate_exactly_two_node_blocks();
  test_capped_consolidate_many_node_blocks();
  test_capped_consolidate_frees_fully_erased_block();

  if (ogi::test::slow()) {
    test_slow_oversized_production_hole();
  }

  return ogi::test::report("test_chain_extent_bounds");
}
