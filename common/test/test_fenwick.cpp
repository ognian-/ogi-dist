#define OGI_TEST_FENWICK_BOUNDARIES 1
#include <ogi/fenwick.hpp>
#include <ogi/memory.hpp>
#include <ogi/test.hpp>

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

using alloc_t = ogi::page_allocator<32, 14>;
using chain_alloc_t = ogi::chain_allocator<alloc_t>;

struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<alloc_t> metadata_pg;
  ogi::test::metadata_buffer<chain_alloc_t> metadata_ch;
  alloc_t pg_alloc;
  chain_alloc_t ch_alloc;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        metadata_pg{},
        metadata_ch{},
        pg_alloc{metadata_pg.data(), region.as_span().data},
        ch_alloc{pg_alloc, metadata_ch.data()} {}
};

struct odd_weight {
  ogi::int8_t value;
  ogi::uint8_t pad[2];

  explicit odd_weight(int v = 0) noexcept
      : value{static_cast<ogi::int8_t>(v)}, pad{0, 0} {}

  odd_weight& operator+=(odd_weight o) noexcept {
    value = static_cast<ogi::int8_t>(value + o.value);
    return *this;
  }
  odd_weight& operator-=(odd_weight o) noexcept {
    value = static_cast<ogi::int8_t>(value - o.value);
    return *this;
  }
  friend odd_weight operator-(odd_weight a, odd_weight b) noexcept {
    a -= b;
    return a;
  }
  friend bool operator==(odd_weight a, odd_weight b) noexcept {
    return a.value == b.value;
  }
};

static_assert(sizeof(odd_weight) == 3);

struct alignas(64) aligned_weight {
  int value{};

  aligned_weight() noexcept = default;
  explicit aligned_weight(int v) noexcept : value{v} {}
  aligned_weight& operator+=(aligned_weight const& o) noexcept {
    value += o.value;
    return *this;
  }
  aligned_weight& operator-=(aligned_weight const& o) noexcept {
    value -= o.value;
    return *this;
  }
  friend aligned_weight operator-(aligned_weight a,
                                  aligned_weight const& b) noexcept {
    a -= b;
    return a;
  }
  friend bool operator==(aligned_weight const& a,
                         aligned_weight const& b) noexcept {
    return a.value == b.value;
  }
};

static_assert(sizeof(aligned_weight) == 64);

template <class F>
static void expect_contract_death(F&& f) {
  pid_t pid = ::fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    f();
    ::_exit(0);
  }
  int status = 0;
  CHECK(::waitpid(pid, &status, 0) == pid);
  CHECK(WIFSIGNALED(status));
}

static void test_empty() {
  test_env env;
  ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
  CHECK(fw.empty());
  CHECK(fw.size() == 0);
  CHECK(fw.total() == 0);
  CHECK(fw.prefix(0) == 0);
  printf("  test_empty: ok\n");
}

static void test_build() {
  test_env env;
  ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
  int vals[] = {3, 1, 4, 1, 5};
  fw.build(vals, 5);

  CHECK(fw.size() == 5);
  CHECK(fw.total() == 14);
  CHECK(fw.prefix(0) == 0);
  CHECK(fw.prefix(1) == 3);
  CHECK(fw.prefix(2) == 4);
  CHECK(fw.prefix(3) == 8);
  CHECK(fw.prefix(4) == 9);
  CHECK(fw.prefix(5) == 14);
  printf("  test_build: ok\n");
}

static void test_update() {
  test_env env;
  ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
  int vals[] = {3, 1, 4, 1, 5};
  fw.build(vals, 5);

  fw.update(2, 10);  // change 4 to 14
  CHECK(fw.total() == 24);
  CHECK(fw.prefix(2) == 4);
  CHECK(fw.prefix(3) == 18);
  CHECK(fw.prefix(5) == 24);

  fw.update(0, -2);  // change 3 to 1
  CHECK(fw.total() == 22);
  CHECK(fw.prefix(1) == 1);
  CHECK(fw.prefix(5) == 22);
  printf("  test_update: ok\n");
}

static void test_push_zero() {
  test_env env;
  ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
  fw.push_zero();
  CHECK(fw.size() == 1);
  CHECK(fw.total() == 0);
  CHECK(fw.prefix(1) == 0);

  fw.update(0, 10);
  CHECK(fw.total() == 10);

  fw.push_zero();
  CHECK(fw.size() == 2);
  CHECK(fw.total() == 10);
  CHECK(fw.prefix(2) == 10);

  // Test capacity growth
  for (int i = 0; i < 20; ++i) fw.push_zero();
  CHECK(fw.size() == 22);
  CHECK(fw.total() == 10);
  printf("  test_push_zero: ok\n");
}

static void test_push_zero_after_build() {
  test_env env;
  ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
  int vals[] = {3, 1, 4, 1, 5};
  fw.build(vals, 5);  // total=14

  fw.push_zero();
  CHECK(fw.size() == 6);
  CHECK(fw.total() == 14);
  CHECK(fw.prefix(6) == 14);

  fw.update(5, 7);  // new element gets value 7
  CHECK(fw.size() == 6);
  CHECK(fw.total() == 21);
  CHECK(fw.prefix(6) == 21);
  printf("  test_push_zero_after_build: ok\n");
}

static void test_materialize() {
  test_env env;
  ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
  int vals[] = {3, 1, 4, 1, 5};
  fw.build(vals, 5);

  int sums[6];
  fw.materialize_prefix_sums(sums, 5);
  CHECK(sums[0] == 0);
  CHECK(sums[1] == 3);
  CHECK(sums[2] == 4);
  CHECK(sums[3] == 8);
  CHECK(sums[4] == 9);
  CHECK(sums[5] == 14);
  printf("  test_materialize: ok\n");
}

static void test_build_vs_incremental() {
  test_env env;
  ogi::fenwick<int, chain_alloc_t> fw_build{env.ch_alloc};
  ogi::fenwick<int, chain_alloc_t> fw_inc{env.ch_alloc};

  int vals[] = {3, 1, 4, 1, 5, 9, 2, 6, 5};
  constexpr int n = sizeof(vals) / sizeof(vals[0]);

  fw_build.build(vals, n);

  fw_inc.reset(n);
  for (int i = 0; i < n; ++i) fw_inc.update(i, vals[i]);

  CHECK(fw_build.size() == n);
  CHECK(fw_inc.size() == n);
  CHECK(fw_build.total() == fw_inc.total());
  for (int i = 0; i <= n; ++i) {
    CHECK(fw_build.prefix(i) == fw_inc.prefix(i));
  }
  printf("  test_build_vs_incremental: ok\n");
}

static void test_move() {
  test_env env;
  ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
  int vals[] = {1, 2, 3};
  fw.build(vals, 3);

  // Move-construction transfers ownership and leaves the source in a
  // deterministic empty, unbound state.
  ogi::fenwick<int, chain_alloc_t> fw2 = ogi::move(fw);
  CHECK(fw2.size() == 3);
  CHECK(fw2.total() == 6);
  CHECK(fw2.prefix(2) == 3);
  CHECK(fw.empty());
  CHECK(fw.size() == 0);
  CHECK(fw.total() == 0);
  CHECK(fw.prefix(0) == 0);
  fw.bind(env.ch_alloc);
  fw.push_zero();
  CHECK(fw.size() == 1);

  ogi::fenwick<int, chain_alloc_t> fw3;
  fw3 = ogi::move(fw2);
  CHECK(fw3.size() == 3);
  CHECK(fw3.total() == 6);
  CHECK(fw3.prefix(2) == 3);
  CHECK(fw2.empty());
  CHECK(fw2.total() == 0);
  printf("  test_move: ok\n");
}

static void test_boundary_arithmetic() {
  using fw_t = ogi::fenwick<int, chain_alloc_t>;
  using u32 = ogi::uint32_t;
  using u64 = ogi::uint64_t;
  constexpr u32 max = static_cast<u32>(~u32{0} - 1);
  static_assert(fw_t::max_size() == max);

  u64 path[32]{};
  auto count = fw_t::debug_update_path(0, max, path, 32);
  CHECK(count == 32);
  for (ogi::size_t i = 0; i < count; ++i) {
    CHECK(path[i] != 0);
    if (i != 0) CHECK(path[i] > path[i - 1]);
  }
  CHECK(path[31] == (u64{1} << 31));

  count = fw_t::debug_update_path((u32{1} << 31) - 2, max, path, 32);
  CHECK(count == 2);
  CHECK(path[0] == (u64{1} << 31) - 1);
  CHECK(path[1] == (u64{1} << 31));

  count = fw_t::debug_update_path((u32{1} << 31) - 1, max, path, 32);
  CHECK(count == 1);
  CHECK(path[0] == (u64{1} << 31));
  printf("  test_boundary_arithmetic: ok\n");
}

static void test_contract_rejections() {
  expect_contract_death([] {
    ogi::fenwick<int, chain_alloc_t> fw;
    fw.push_zero();
  });
  expect_contract_death([] {
    test_env env;
    ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
    int vals[] = {1, 2, 3};
    fw.build(vals, 3);
    fw.update(3, 7);
  });
  expect_contract_death([] {
    test_env env;
    ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
    int vals[] = {1, 2, 3};
    fw.build(vals, 3);
    (void)fw.prefix(4);
  });
  expect_contract_death([] {
    test_env env;
    ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
    fw.build(nullptr, 1);
  });
  expect_contract_death([] {
    test_env env;
    ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
    fw.reset(~ogi::uint32_t{0});
  });
  expect_contract_death([] {
    test_env env;
    ogi::fenwick<int, chain_alloc_t> fw{env.ch_alloc};
    fw.materialize_prefix_sums(nullptr, 0);
  });
  printf("  test_contract_rejections: ok\n");
}

static void test_invalid_update_is_pre_mutation() {
  test_env env;
  using fw_t = ogi::fenwick<int, chain_alloc_t>;
  void* storage = ::mmap(nullptr, sizeof(fw_t), PROT_READ | PROT_WRITE,
                         MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  CHECK(storage != MAP_FAILED);
  auto* fw = ::new (storage) fw_t{env.ch_alloc};
  int vals[] = {1, 2, 3};
  fw->build(vals, 3);
  CHECK(fw->total() == 6);

  auto pid = ::fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    fw->update(3, 99);
    ::_exit(0);
  }
  int status = 0;
  CHECK(::waitpid(pid, &status, 0) == pid);
  CHECK(WIFSIGNALED(status));
  CHECK(fw->total() == 6);

  fw->~fw_t();
  CHECK(::munmap(storage, sizeof(fw_t)) == 0);
  printf("  test_invalid_update_is_pre_mutation: ok\n");
}

static void test_slab_actual_capacity_and_release() {
  test_env env;
  CHECK(chain_alloc_t::debug_slab_enabled());
  constexpr ogi::size_t slot = chain_alloc_t::debug_slab_class_size(0);

  {
    ogi::fenwick<odd_weight, chain_alloc_t> fw{env.ch_alloc};
    odd_weight vals[] = {odd_weight{1}, odd_weight{2}, odd_weight{3}};
    fw.build(vals, 3);
    CHECK(fw.size() == 3);
    CHECK(fw.total() == odd_weight{6});
    CHECK(env.ch_alloc.debug_active_slab_pages() == 1);
    CHECK(env.ch_alloc.debug_current_live_actual_bytes() == slot);
#if OGI_CHAIN_ALLOCATOR_DEBUG
    auto total_actual_after_build = env.ch_alloc.debug_total_actual_bytes();
#endif

    for (int i = 0; i < 6; ++i) fw.push_zero();
    CHECK(fw.size() == 9);
    CHECK(fw.total() == odd_weight{6});
    CHECK(env.ch_alloc.debug_current_live_actual_bytes() == slot);
#if OGI_CHAIN_ALLOCATOR_DEBUG
    CHECK(env.ch_alloc.debug_total_actual_bytes() == total_actual_after_build);
#endif

    fw.reset(2);
    CHECK(fw.size() == 2);
    CHECK(fw.total() == odd_weight{0});
    CHECK(env.ch_alloc.debug_current_live_actual_bytes() == slot);
  }

  CHECK(env.ch_alloc.debug_active_slab_pages() == 0);
  CHECK(env.ch_alloc.debug_large_page_count() == 0);
  CHECK(env.ch_alloc.debug_current_live_actual_bytes() == 0);
  printf("  test_slab_actual_capacity_and_release: ok\n");
}

static void test_over_aligned_value_storage() {
  test_env env;
  ogi::fenwick<aligned_weight, chain_alloc_t> fw{env.ch_alloc};
  aligned_weight vals[] = {aligned_weight{1}, aligned_weight{2},
                           aligned_weight{3}};
  fw.build(vals, 3);
  CHECK(fw.total() == aligned_weight{6});
  CHECK(fw.prefix(2) == aligned_weight{3});
  CHECK(fw.prefix(3) == aligned_weight{6});
  printf("  test_over_aligned_value_storage: ok\n");
}

static void test_planned_no_grow_contract() {
  test_env env;
  using fw_t = ogi::fenwick<int, chain_alloc_t>;
  fw_t fw{env.ch_alloc};

  auto required = fw_t::requirements_for_capacity(8);
  CHECK(required.has_value());
  CHECK(required->slot_count == 8);
  CHECK(required->alignment == alignof(int));
  CHECK(fw.try_reserve(8).has_value());
  CHECK(fw.capacity() >= 8);
  CHECK(fw.capacity() < 256);

  int values[256]{};
  for (ogi::size_t i = 0; i < fw.capacity(); ++i)
    values[i] = static_cast<int>(i + 1);
  CHECK(fw.try_build_no_grow(values, fw.capacity()).has_value());
  auto old_size = fw.size();
  auto old_capacity = fw.capacity();
  auto old_total = fw.total();
  auto old_prefix = fw.prefix(old_size);

  auto full = fw.try_push_zero_no_grow();
  CHECK(!full.has_value());
  CHECK(full.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(fw.size() == old_size);
  CHECK(fw.capacity() == old_capacity);
  CHECK(fw.total() == old_total);
  CHECK(fw.prefix(old_size) == old_prefix);

  auto too_large = fw.try_reset_no_grow(old_capacity + 1);
  CHECK(!too_large.has_value());
  CHECK(too_large.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(fw.size() == old_size);
  CHECK(fw.total() == old_total);

  auto invalid = fw.try_build_no_grow(nullptr, 1);
  CHECK(!invalid.has_value());
  CHECK(invalid.error() == ogi::resource_errc::invalid_region);
  CHECK(fw.size() == old_size);
  CHECK(fw.total() == old_total);

  printf("  test_planned_no_grow_contract: ok\n");
}

int main() {
  printf("fenwick:\n");
  test_empty();
  test_build();
  test_update();
  test_push_zero();
  test_push_zero_after_build();
  test_materialize();
  test_build_vs_incremental();
  test_move();
  test_boundary_arithmetic();
  test_contract_rejections();
  test_invalid_update_is_pre_mutation();
  test_slab_actual_capacity_and_release();
  test_over_aligned_value_storage();
  test_planned_no_grow_contract();

  return ogi::test::report("test_fenwick");
}
