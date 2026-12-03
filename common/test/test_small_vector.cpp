#include <ogi/small_vector.hpp>

#include <ogi/type_traits.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/test.hpp>

// 4 GiB region, 16 KiB pages — same shape as test_flat_map.
using alloc_t = ogi::page_allocator<32, 14>;
using CA = ogi::chain_allocator<alloc_t>;

struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<alloc_t> metadata;
  alloc_t alloc;
  ogi::test::metadata_buffer<CA> ca_meta;
  CA ca;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        metadata{},
        alloc{metadata.data(), region.as_span().data},
        ca_meta{},
        ca{alloc, ca_meta.data()} {}
};

template <class T, ogi::size_t N>
using svec = ogi::small_vector<T, N, CA>;

struct fallible_probe_allocator {
  using size_type = ogi::uint32_t;
  using segment = ogi::writable_memory<32>;

  struct allocation_attempt {
    segment memory;
    explicit operator bool() const noexcept { return memory.data != nullptr; }
  };

  ogi::size_t try_calls{};
  ogi::size_t hard_calls{};

  allocation_attempt try_allocate(size_type) noexcept {
    ++try_calls;
    return {{nullptr, 0}};
  }

  segment allocate(size_type) noexcept {
    ++hard_calls;
    return {nullptr, 0};
  }

  void deallocate(ogi::byte*, size_type) noexcept {}
};

static_assert(ogi::ChainAllocator<fallible_probe_allocator>);

// ── tracker: counts live instances + records moves ────────────────
//
// Lets every test verify that destructors run the right number of
// times across growth, move, clear, and destruction.

struct tracker {
  static int alive;
  static int total_constructed;
  static int total_moved;

  int value;

  tracker() noexcept : value{0} {
    ++alive;
    ++total_constructed;
  }
  explicit tracker(int v) noexcept : value{v} {
    ++alive;
    ++total_constructed;
  }
  tracker(tracker const& o) noexcept : value{o.value} {
    ++alive;
    ++total_constructed;
  }
  tracker(tracker&& o) noexcept : value{o.value} {
    o.value = -1;
    ++alive;
    ++total_constructed;
    ++total_moved;
  }
  tracker& operator=(tracker const& o) noexcept {
    value = o.value;
    return *this;
  }
  tracker& operator=(tracker&& o) noexcept {
    value = o.value;
    o.value = -1;
    return *this;
  }
  ~tracker() noexcept { --alive; }

  static void reset() noexcept {
    alive = 0;
    total_constructed = 0;
    total_moved = 0;
  }
};

int tracker::alive = 0;
int tracker::total_constructed = 0;
int tracker::total_moved = 0;

struct odd_sized {
  ogi::uint8_t bytes[3];

  odd_sized() noexcept : bytes{0, 0, 0} {}
  explicit odd_sized(int v) noexcept
      : bytes{static_cast<ogi::uint8_t>(v), 0, 0} {}
};

static_assert(sizeof(odd_sized) == 3);

struct mutation_probe {
  int value;
  volatile int* mutations;

  mutation_probe(int v, volatile int* counter) noexcept
      : value{v}, mutations{counter} {}
  mutation_probe(mutation_probe const& other) noexcept
      : value{other.value}, mutations{other.mutations} {
    *mutations = *mutations + 1;
  }
  mutation_probe(mutation_probe&& other) noexcept
      : value{other.value}, mutations{other.mutations} {
    *mutations = *mutations + 1;
    other.value = -1;
  }
  mutation_probe& operator=(mutation_probe const& other) noexcept {
    *mutations = *mutations + 1;
    value = other.value;
    return *this;
  }
  mutation_probe& operator=(mutation_probe&& other) noexcept {
    *mutations = *mutations + 1;
    value = other.value;
    other.value = -1;
    return *this;
  }
};

// ── compile-time checks ────────────────────────────────────────────

static_assert(sizeof(svec<int, 4>) >= 4 * sizeof(int));
static_assert(svec<int, 4>::inline_capacity() == 4);
static_assert(svec<int, 0>::inline_capacity() == 0);

template <class F>
static void expect_contract_death(F&& f) {
  auto pid = ::fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    f();
    ::_exit(0);
  }
  int status = 0;
  CHECK(::waitpid(pid, &status, 0) == pid);
  CHECK(WIFSIGNALED(status));
}

template <class F>
static void expect_contract_death_without_element_mutation(F&& f) {
  constexpr ogi::size_t shared_bytes = 4096;
  auto* shared = static_cast<volatile int*>(
      ::mmap(nullptr, shared_bytes, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_ANON, -1, 0));
  CHECK(shared != MAP_FAILED);
  *shared = 0;

  auto pid = ::fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    f(shared);
    ::_exit(0);
  }
  int status = 0;
  CHECK(::waitpid(pid, &status, 0) == pid);
  CHECK(WIFSIGNALED(status));
  CHECK(*shared == 0);
  CHECK(::munmap(const_cast<int*>(shared), shared_bytes) == 0);
}

// ── empty / inline-only ────────────────────────────────────────────

static void test_default_constructed_is_empty() {
  svec<int, 4> v;
  CHECK(v.empty());
  CHECK(v.size() == 0);
  CHECK(v.capacity() == 4);
  CHECK(v.is_inline());
  CHECK(v.begin() == v.end());
  printf("  default_constructed_is_empty: ok\n");
}

static void test_alloc_bound_is_empty() {
  test_env env;
  svec<int, 4> v{env.ca};
  CHECK(v.empty());
  CHECK(v.size() == 0);
  CHECK(v.capacity() == 4);
  CHECK(v.is_inline());
  printf("  alloc_bound_is_empty: ok\n");
}

static void test_push_inline_only() {
  test_env env;
  svec<int, 4> v{env.ca};
  v.push_back(10);
  v.push_back(20);
  v.push_back(30);
  v.push_back(40);
  CHECK(v.size() == 4);
  CHECK(v.capacity() == 4);
  CHECK(v.is_inline());
  CHECK(v[0] == 10);
  CHECK(v[1] == 20);
  CHECK(v[2] == 30);
  CHECK(v[3] == 40);
  CHECK(v.front() == 10);
  CHECK(v.back() == 40);
  printf("  push_inline_only: ok\n");
}

// ── inline → heap transition ───────────────────────────────────────

static void test_grow_past_inline() {
  test_env env;
  svec<int, 4> v{env.ca};
  for (int i = 0; i < 4; ++i) v.push_back(i);
  CHECK(v.is_inline());

  v.push_back(4);  // triggers heap allocation
  CHECK(!v.is_inline());
  CHECK(v.size() == 5);
  CHECK(v.capacity() >= 5);
  for (int i = 0; i < 5; ++i) CHECK(v[i] == i);
  printf("  grow_past_inline: ok\n");
}

static void test_grow_many_doublings() {
  test_env env;
  svec<int, 4> v{env.ca};
  for (int i = 0; i < 1000; ++i) v.push_back(i);
  CHECK(v.size() == 1000);
  CHECK(v.capacity() >= 1000);
  CHECK(!v.is_inline());
  for (int i = 0; i < 1000; ++i) CHECK(v[i] == i);
  printf("  grow_many_doublings: ok\n");
}

// ── element lifetime ───────────────────────────────────────────────

static void test_destructors_run_on_clear() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(2);
    v.emplace_back(3);
    CHECK(tracker::alive == 3);
    v.clear();
    CHECK(tracker::alive == 0);
    CHECK(v.size() == 0);
  }
  CHECK(tracker::alive == 0);
  printf("  destructors_run_on_clear: ok\n");
}

static void test_destructors_run_on_destruction_inline() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(2);
    CHECK(tracker::alive == 2);
  }
  CHECK(tracker::alive == 0);
  printf("  destructors_run_on_destruction_inline: ok\n");
}

static void test_destructors_run_on_destruction_heap() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 2> v{env.ca};
    for (int i = 0; i < 10; ++i) v.emplace_back(i);
    CHECK(tracker::alive == 10);
    CHECK(!v.is_inline());
  }
  CHECK(tracker::alive == 0);
  printf("  destructors_run_on_destruction_heap: ok\n");
}

static void test_destructors_run_on_pop_back() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(2);
    v.emplace_back(3);
    CHECK(tracker::alive == 3);
    v.pop_back();
    CHECK(tracker::alive == 2);
    v.pop_back();
    CHECK(tracker::alive == 1);
    v.pop_back();
    CHECK(tracker::alive == 0);
    CHECK(v.empty());
  }
  printf("  destructors_run_on_pop_back: ok\n");
}

static void test_destructors_run_across_growth() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 2> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(2);
    CHECK(tracker::alive == 2);
    CHECK(v.is_inline());

    v.emplace_back(3);  // triggers grow; old elements moved + destroyed
    CHECK(tracker::alive == 3);
    CHECK(!v.is_inline());
    CHECK(v[0].value == 1);
    CHECK(v[1].value == 2);
    CHECK(v[2].value == 3);
  }
  CHECK(tracker::alive == 0);
  printf("  destructors_run_across_growth: ok\n");
}

// ── push_back / emplace_back overloads ─────────────────────────────

static void test_push_back_lvalue_and_rvalue() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 4> v{env.ca};
    tracker t{42};
    v.push_back(t);            // copy
    v.push_back(tracker{99});  // move
    CHECK(v.size() == 2);
    CHECK(v[0].value == 42);
    CHECK(v[1].value == 99);
    CHECK(t.value == 42);  // unchanged after copy
  }
  CHECK(tracker::alive == 0);
  printf("  push_back_lvalue_and_rvalue: ok\n");
}

static void test_emplace_back_returns_reference() {
  test_env env;
  svec<int, 4> v{env.ca};
  int& r = v.emplace_back(7);
  CHECK(&r == &v[0]);
  r = 8;
  CHECK(v[0] == 8);
  printf("  emplace_back_returns_reference: ok\n");
}

static void test_self_alias_rejected_before_mutation() {
  // lvalue/rvalue push, both within existing capacity and across growth
  expect_contract_death([] {
    test_env env;
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    v.push_back(v[0]);
  });
  expect_contract_death([] {
    test_env env;
    svec<tracker, 1> v{env.ca};
    v.emplace_back(1);
    v.push_back(v[0]);
  });
  expect_contract_death([] {
    test_env env;
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    v.push_back(static_cast<tracker&&>(v[0]));
  });
  expect_contract_death([] {
    test_env env;
    svec<tracker, 1> v{env.ca};
    v.emplace_back(1);
    v.push_back(static_cast<tracker&&>(v[0]));
  });

  // emplace-back and positional insert/emplace, before/inside/after the
  // shifted range and both with and without reallocation
  expect_contract_death([] {
    test_env env;
    svec<tracker, 1> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(v[0]);
  });
  expect_contract_death([] {
    test_env env;
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(2);
    v.emplace(v.begin() + 1, v[0]);
  });
  expect_contract_death([] {
    test_env env;
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(2);
    v.emplace_back(3);
    v.insert(v.begin() + 2, v[0]);
  });
  expect_contract_death([] {
    test_env env;
    svec<tracker, 5> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(2);
    v.emplace_back(3);
    v.insert(v.begin(), v[1]);
  });
  expect_contract_death([] {
    test_env env;
    svec<tracker, 3> v{env.ca};
    v.emplace_back(1);
    v.emplace_back(2);
    v.emplace_back(3);
    v.insert(v.begin() + 1, static_cast<tracker&&>(v[2]));
  });

  // resize-with-value within capacity and across growth
  expect_contract_death([] {
    test_env env;
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    v.resize(3, v[0]);
  });
  expect_contract_death([] {
    test_env env;
    svec<tracker, 1> v{env.ca};
    v.emplace_back(1);
    v.resize(3, v[0]);
  });

  // Bulk and no-grow surfaces use the same no-self-alias contract.
  expect_contract_death([] {
    test_env env;
    svec<int, 8> v{env.ca};
    v.push_back(1);
    v.push_back(2);
    v.append_range(v.data(), 2);
  });
  expect_contract_death([] {
    test_env env;
    svec<int, 8> v{env.ca};
    v.push_back(1);
    v.push_back(2);
    v.assign_range(v.data() + 1, 1);
  });
  {
    test_env env;
    svec<int, 8> v{env.ca};
    v.push_back(1);
    auto result = v.try_append_range_no_grow(v.data(), 1);
    CHECK(!result && result.error() == ogi::resource_errc::region_overlap);
    CHECK(v.size() == 1 && v[0] == 1);
  }
  {
    test_env env;
    svec<int, 8> v{env.ca};
    v.push_back(1);
    auto result = v.try_assign_range_no_grow(v.data(), 1);
    CHECK(!result && result.error() == ogi::resource_errc::region_overlap);
    CHECK(v.size() == 1 && v[0] == 1);
  }
  expect_contract_death([] {
    test_env env;
    svec<tracker, 4> v{env.ca};
    v.emplace_back(1);
    tracker elsewhere{2};
    v.emplace(&elsewhere, 3);
  });
  printf("  self_alias_rejected_before_mutation: ok\n");
}

static void test_self_alias_traps_before_element_mutation() {
  expect_contract_death_without_element_mutation([](volatile int* changes) {
    test_env env;
    svec<mutation_probe, 4> v{env.ca};
    v.emplace_back(1, changes);
    v.emplace_back(2, changes);
    v.emplace_back(3, changes);
    *changes = 0;
    v.insert(v.begin() + 1, v[2]);
  });

  expect_contract_death_without_element_mutation([](volatile int* changes) {
    test_env env;
    svec<mutation_probe, 1> v{env.ca};
    v.emplace_back(1, changes);
    *changes = 0;
    v.push_back(static_cast<mutation_probe&&>(v[0]));
  });

  expect_contract_death_without_element_mutation([](volatile int* changes) {
    test_env env;
    svec<mutation_probe, 4> v{env.ca};
    v.emplace_back(1, changes);
    *changes = 0;
    v.resize(3, v[0]);
  });

  printf("  self_alias_traps_before_element_mutation: ok\n");
}

static void test_explicit_index_copy_operations() {
  test_env env;

  // Source before, inside, and after the shifted suffix.
  {
    svec<int, 8> v{env.ca};
    int values[] = {10, 20, 30, 40};
    v.append_range(values, 4);
    auto p = v.insert_copy_at(v.begin() + 3, 0);
    CHECK(p == v.begin() + 3);
    int expected[] = {10, 20, 30, 10, 40};
    for (ogi::size_t i = 0; i < 5; ++i) CHECK(v[i] == expected[i]);
  }
  {
    svec<int, 8> v{env.ca};
    int values[] = {10, 20, 30, 40};
    v.append_range(values, 4);
    v.insert_copy_at(v.begin() + 1, 2);
    int expected[] = {10, 30, 20, 30, 40};
    for (ogi::size_t i = 0; i < 5; ++i) CHECK(v[i] == expected[i]);
  }
  {
    svec<int, 8> v{env.ca};
    int values[] = {10, 20, 30, 40};
    v.append_range(values, 4);
    v.insert_copy_at(v.begin() + 1, 3);
    int expected[] = {10, 40, 20, 30, 40};
    for (ogi::size_t i = 0; i < 5; ++i) CHECK(v[i] == expected[i]);
  }

  // The snapshot is also taken before a relocation.
  {
    svec<int, 4> v{env.ca};
    int values[] = {1, 2, 3, 4};
    v.append_range(values, 4);
    auto* old_data = v.data();
    v.insert_copy_at(v.begin() + 1, 3);
    CHECK(v.data() != old_data);
    int expected[] = {1, 4, 2, 3, 4};
    for (ogi::size_t i = 0; i < 5; ++i) CHECK(v[i] == expected[i]);
    auto& appended = v.push_back_copy_at(2);
    CHECK(appended == 2);
    CHECK(v.back() == 2);
  }

  {
    svec<int, 6> v{env.ca};
    v.push_back(7);
    v.push_back(9);
    v.resize_copy_at(6, 1);
    CHECK(v[0] == 7);
    for (ogi::size_t i = 1; i < 6; ++i) CHECK(v[i] == 9);
  }
  {
    svec<int, 2> v{env.ca};
    v.push_back(7);
    v.push_back(9);
    auto* old_data = v.data();
    v.resize_copy_at(5, 0);
    CHECK(v.data() != old_data);
    CHECK(v[0] == 7 && v[1] == 9);
    for (ogi::size_t i = 2; i < 5; ++i) CHECK(v[i] == 7);
  }

  printf("  explicit_index_copy_operations: ok\n");
}

static void test_bulk_append_assign_and_exact_no_grow_admission() {
  test_env env;
  svec<int, 4> v{env.ca};
  int first[] = {1, 2};
  int second[] = {3, 4};
  int extra[] = {5};

  CHECK(v.try_append_range_no_grow(first, 2));
  CHECK(v.try_append_range_no_grow(second, 2));
  CHECK(v.size() == 4);
  auto append_full = v.try_append_range_no_grow(extra, 1);
  CHECK(!append_full &&
        append_full.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(v.size() == 4);
  for (ogi::size_t i = 0; i < 4; ++i) CHECK(v[i] == static_cast<int>(i + 1));

  int replacement[] = {8, 9, 10, 11};
  CHECK(v.try_assign_range_no_grow(replacement, 4));
  CHECK(v.size() == 4);
  for (ogi::size_t i = 0; i < 4; ++i) CHECK(v[i] == replacement[i]);

  int too_many[] = {20, 21, 22, 23, 24};
  auto assign_full = v.try_assign_range_no_grow(too_many, 5);
  CHECK(!assign_full &&
        assign_full.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(v.size() == 4);
  for (ogi::size_t i = 0; i < 4; ++i) CHECK(v[i] == replacement[i]);
  auto push_full = v.try_push_back_no_grow(12);
  CHECK(!push_full &&
        push_full.error() == ogi::resource_errc::capacity_exhausted);
  auto emplace_full = v.try_emplace_back_no_grow(13);
  CHECK(!emplace_full &&
        emplace_full.error() == ogi::resource_errc::capacity_exhausted);
  auto no_grow_routes = env.ca.routing_statistics_snapshot();
  CHECK(no_grow_routes.slab_only_requests == 0);
  CHECK(no_grow_routes.prefer_slab_then_extent_requests == 0);
  CHECK(no_grow_routes.slab_route_successes == 0);
  CHECK(no_grow_routes.extent_route_successes == 0);

  int grown[] = {30, 31, 32, 33, 34, 35};
  v.assign_range(grown, 6);
  CHECK(v.size() == 6);
  CHECK(v.capacity() >= 6);
  for (ogi::size_t i = 0; i < 6; ++i) CHECK(v[i] == grown[i]);
  v.append_range(first, 2);
  CHECK(v.size() == 8);
  CHECK(v[6] == 1 && v[7] == 2);

  printf("  bulk_append_assign_and_exact_no_grow_admission: ok\n");
}

static void test_bulk_nontrivial_lifetime() {
  test_env env;
  tracker::reset();
  {
    tracker source[] = {tracker{1}, tracker{2}, tracker{3}};
    CHECK(tracker::alive == 3);
    svec<tracker, 2> v{env.ca};
    v.append_range(source, 3);
    CHECK(v.size() == 3);
    CHECK(tracker::alive == 6);
    CHECK(v[0].value == 1 && v[1].value == 2 && v[2].value == 3);

    tracker replacement[] = {tracker{8}, tracker{9}};
    CHECK(tracker::alive == 8);
    v.assign_range(replacement, 2);
    CHECK(v.size() == 2);
    CHECK(v[0].value == 8 && v[1].value == 9);
    CHECK(tracker::alive == 7);
  }
  CHECK(tracker::alive == 0);
  printf("  bulk_nontrivial_lifetime: ok\n");
}

// ── reserve / resize ───────────────────────────────────────────────

static void test_reserve_grows() {
  test_env env;
  svec<int, 4> v{env.ca};
  v.reserve(100);
  CHECK(v.capacity() >= 100);
  CHECK(!v.is_inline());
  CHECK(v.empty());
  for (int i = 0; i < 50; ++i) v.push_back(i);
  CHECK(v.size() == 50);
  printf("  reserve_grows: ok\n");
}

static void test_reserve_noop_when_smaller() {
  test_env env;
  svec<int, 4> v{env.ca};
  v.reserve(2);
  CHECK(v.capacity() == 4);
  CHECK(v.is_inline());
  printf("  reserve_noop_when_smaller: ok\n");
}

static void test_resize_grow_default() {
  test_env env;
  svec<int, 4> v{env.ca};
  v.resize(3);
  CHECK(v.size() == 3);
  CHECK(v[0] == 0);
  CHECK(v[1] == 0);
  CHECK(v[2] == 0);
  v.resize(10);
  CHECK(v.size() == 10);
  CHECK(!v.is_inline());
  for (int i = 0; i < 10; ++i) CHECK(v[i] == 0);
  printf("  resize_grow_default: ok\n");
}

static void test_resize_grow_with_value() {
  test_env env;
  svec<int, 4> v{env.ca};
  v.resize(6, 7);
  CHECK(v.size() == 6);
  for (int i = 0; i < 6; ++i) CHECK(v[i] == 7);
  printf("  resize_grow_with_value: ok\n");
}

static void test_resize_shrink_destroys() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 8> v{env.ca};
    for (int i = 0; i < 6; ++i) v.emplace_back(i);
    CHECK(tracker::alive == 6);
    v.resize(2);
    CHECK(v.size() == 2);
    CHECK(tracker::alive == 2);
    CHECK(v[0].value == 0);
    CHECK(v[1].value == 1);
  }
  CHECK(tracker::alive == 0);
  printf("  resize_shrink_destroys: ok\n");
}

// ── iteration ──────────────────────────────────────────────────────

static void test_iteration_inline() {
  test_env env;
  svec<int, 4> v{env.ca};
  for (int i = 0; i < 4; ++i) v.push_back(i * 10);
  int sum = 0;
  for (int x : v) sum += x;
  CHECK(sum == 60);
  printf("  iteration_inline: ok\n");
}

static void test_iteration_heap() {
  test_env env;
  svec<int, 2> v{env.ca};
  for (int i = 1; i <= 10; ++i) v.push_back(i);
  int sum = 0;
  for (auto it = v.begin(); it != v.end(); ++it) sum += *it;
  CHECK(sum == 55);
  printf("  iteration_heap: ok\n");
}

// ── move semantics ─────────────────────────────────────────────────

static void test_move_construct_inline() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 4> a{env.ca};
    a.emplace_back(1);
    a.emplace_back(2);

    svec<tracker, 4> b{static_cast<svec<tracker, 4>&&>(a)};
    CHECK(b.size() == 2);
    CHECK(a.size() == 0);
    CHECK(b[0].value == 1);
    CHECK(b[1].value == 2);
    CHECK(tracker::alive == 2);
  }
  CHECK(tracker::alive == 0);
  printf("  move_construct_inline: ok\n");
}

static void test_move_construct_heap() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 2> a{env.ca};
    for (int i = 0; i < 6; ++i) a.emplace_back(i);
    CHECK(!a.is_inline());

    svec<tracker, 2> b{static_cast<svec<tracker, 2>&&>(a)};
    CHECK(b.size() == 6);
    CHECK(!b.is_inline());
    CHECK(a.size() == 0);
    CHECK(a.is_inline());  // reset to inline mode
    for (int i = 0; i < 6; ++i) CHECK(b[i].value == i);
    CHECK(tracker::alive == 6);
  }
  CHECK(tracker::alive == 0);
  printf("  move_construct_heap: ok\n");
}

static void test_move_assign_heap_to_inline() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 4> a{env.ca};
    a.emplace_back(99);

    svec<tracker, 4> b{env.ca};
    for (int i = 0; i < 10; ++i) b.emplace_back(i);
    CHECK(!b.is_inline());

    a = static_cast<svec<tracker, 4>&&>(b);
    CHECK(a.size() == 10);
    CHECK(!a.is_inline());
    CHECK(b.size() == 0);
    for (int i = 0; i < 10; ++i) CHECK(a[i].value == i);
    CHECK(tracker::alive == 10);
  }
  CHECK(tracker::alive == 0);
  printf("  move_assign_heap_to_inline: ok\n");
}

static void test_move_assign_self() {
  test_env env;
  svec<int, 4> v{env.ca};
  v.push_back(1);
  v.push_back(2);
  v = static_cast<svec<int, 4>&&>(v);
  CHECK(v.size() == 2);
  CHECK(v[0] == 1);
  CHECK(v[1] == 2);
  printf("  move_assign_self: ok\n");
}

// ── N == 0 (pure heap) ─────────────────────────────────────────────

static void test_zero_inline_capacity() {
  test_env env;
  svec<int, 0> v{env.ca};
  CHECK(v.capacity() == 0);
  CHECK(v.is_inline() == false);  // never inline when N == 0
  CHECK(v.empty());

  v.push_back(42);
  CHECK(v.size() == 1);
  CHECK(v[0] == 42);
  CHECK(!v.is_inline());

  for (int i = 1; i < 100; ++i) v.push_back(i);
  CHECK(v.size() == 100);
  CHECK(v[0] == 42);
  for (int i = 1; i < 100; ++i) CHECK(v[i] == i);
  printf("  zero_inline_capacity: ok\n");
}

static void test_zero_inline_destruction() {
  test_env env;
  tracker::reset();
  {
    svec<tracker, 0> v{env.ca};
    for (int i = 0; i < 20; ++i) v.emplace_back(i);
    CHECK(tracker::alive == 20);
  }
  CHECK(tracker::alive == 0);
  printf("  zero_inline_destruction: ok\n");
}

// ── byte storage (the dogfood case) ────────────────────────────────

static void test_byte_storage() {
  test_env env;
  svec<ogi::byte, 0> buf{env.ca};
  buf.resize(1u << 16);  // 64 KiB
  CHECK(buf.size() == (1u << 16));
  // Write a pattern, read it back.
  for (ogi::size_t i = 0; i < buf.size(); ++i)
    buf[i] = static_cast<ogi::byte>(i & 0xff);
  for (ogi::size_t i = 0; i < buf.size(); ++i)
    CHECK(buf[i] == static_cast<ogi::byte>(i & 0xff));
  printf("  byte_storage: ok\n");
}

// ── data() pointer matches storage ─────────────────────────────────

static void test_data_pointer_inline_vs_heap() {
  test_env env;
  svec<int, 4> v{env.ca};
  CHECK(v.data() != nullptr);  // inline buffer is real memory
  int* inline_p = v.data();
  v.push_back(1);
  CHECK(v.data() == inline_p);  // still inline
  for (int i = 0; i < 10; ++i) v.push_back(i);
  CHECK(v.data() != inline_p);  // moved to heap
  printf("  data_pointer_inline_vs_heap: ok\n");
}

static void test_slab_surplus_deallocated_by_segment_bytes() {
  test_env env;
  CHECK(CA::debug_slab_enabled());
  constexpr ogi::size_t slot = CA::debug_slab_class_size(0);

  {
    svec<odd_sized, 0> v{env.ca};
    v.emplace_back(7);
    CHECK(v.size() == 1);
    CHECK(v.capacity() == slot / sizeof(odd_sized));
    CHECK(env.ca.debug_active_slab_pages() == 1);
    CHECK(env.ca.debug_current_live_actual_bytes() == slot);
  }

  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  printf("  slab_surplus_deallocated_by_segment_bytes: ok\n");
}

static void test_growth_frees_old_odd_sized_segment() {
  test_env env;
  constexpr ogi::size_t first_slot = CA::debug_slab_class_size(0);
  constexpr ogi::size_t first_capacity = first_slot / sizeof(odd_sized);
  constexpr ogi::size_t next_request_elems = first_capacity * 2;
  constexpr ogi::size_t next_request_bytes =
      next_request_elems * sizeof(odd_sized);
  constexpr ogi::size_t second_slot = CA::debug_slab_class_size(
      CA::debug_slab_class_index_for(next_request_bytes));
  static_assert(first_slot % sizeof(odd_sized) != 0);
  static_assert(second_slot > first_slot);

  {
    svec<odd_sized, 0> v{env.ca};
    v.emplace_back(0);
    CHECK(v.capacity() == first_capacity);
    CHECK(env.ca.debug_current_live_actual_bytes() == first_slot);
    auto* first_data = v.data();

    for (ogi::size_t i = 1; i < first_capacity; ++i) {
      v.emplace_back(static_cast<int>(i));
      CHECK(v.data() == first_data);
    }
    CHECK(v.size() == first_capacity);
    CHECK(env.ca.debug_current_live_actual_bytes() == first_slot);

    v.emplace_back(42);
    CHECK(v.size() == first_capacity + 1);
    CHECK(v.capacity() == second_slot / sizeof(odd_sized));
    CHECK(v.data() != first_data);
    CHECK(v[0].bytes[0] == 0);
    CHECK(v[first_capacity - 1].bytes[0] == first_capacity - 1);
    CHECK(v[first_capacity].bytes[0] == 42);
    CHECK(env.ca.debug_active_slab_pages() == 1);
    CHECK(env.ca.debug_current_live_actual_bytes() == second_slot);
  }

  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  printf("  growth_frees_old_odd_sized_segment: ok\n");
}

static void test_move_construct_heap_preserves_segment_owner() {
  test_env env;
  constexpr ogi::size_t slot = CA::debug_slab_class_size(0);

  {
    svec<odd_sized, 0> a{env.ca};
    a.emplace_back(11);
    CHECK(env.ca.debug_current_live_actual_bytes() == slot);

    {
      svec<odd_sized, 0> b{static_cast<svec<odd_sized, 0>&&>(a)};
      CHECK(a.size() == 0);
      CHECK(a.data() == nullptr);
      CHECK(b.size() == 1);
      CHECK(b[0].bytes[0] == 11);
      CHECK(env.ca.debug_current_live_actual_bytes() == slot);
    }

    CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  }

  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  printf("  move_construct_heap_preserves_segment_owner: ok\n");
}

static void test_move_assign_heap_frees_old_segment_bytes() {
  test_env env;
  constexpr ogi::size_t slot = CA::debug_slab_class_size(0);

  {
    svec<odd_sized, 0> src{env.ca};
    src.emplace_back(1);
    svec<odd_sized, 0> dst{env.ca};
    dst.emplace_back(2);
    CHECK(env.ca.debug_current_live_actual_bytes() == slot * 2);

    dst = static_cast<svec<odd_sized, 0>&&>(src);
    CHECK(src.size() == 0);
    CHECK(src.data() == nullptr);
    CHECK(dst.size() == 1);
    CHECK(dst[0].bytes[0] == 1);
    CHECK(env.ca.debug_current_live_actual_bytes() == slot);
  }

  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  printf("  move_assign_heap_frees_old_segment_bytes: ok\n");
}

static void test_planned_capacity_and_no_grow_contract() {
  auto inline_required = svec<int, 4>::requirements_for_capacity(4);
  CHECK(inline_required.has_value());
  CHECK(inline_required->backing_bytes == 0);
  CHECK(inline_required->slot_count == 4);

  auto heap_required = svec<int, 0>::requirements_for_capacity(8);
  CHECK(heap_required.has_value());
  CHECK(heap_required->backing_bytes == 8 * sizeof(int));
  CHECK(heap_required->slot_count == 8);

  alignas(16) ogi::byte exact_storage[8 * sizeof(int)]{};
  ogi::bump_allocator<8> exact_allocator{
      {exact_storage, static_cast<ogi::uint8_t>(sizeof(exact_storage))}};
  ogi::small_vector<int, 0, decltype(exact_allocator)> exact{exact_allocator};
  CHECK(exact.try_reserve(8).has_value());
  CHECK(exact.capacity() == 8);

  alignas(16) ogi::byte short_storage[8 * sizeof(int) - 1]{};
  ogi::bump_allocator<8> short_allocator{
      {short_storage, static_cast<ogi::uint8_t>(sizeof(short_storage))}};
  ogi::small_vector<int, 0, decltype(short_allocator)> one_short{
      short_allocator};
  auto rejected_reserve = one_short.try_reserve(8);
  CHECK(!rejected_reserve.has_value());
  CHECK(rejected_reserve.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(one_short.size() == 0);
  CHECK(one_short.capacity() == 0);
  CHECK(one_short.data() == nullptr);

  fallible_probe_allocator probe;
  ogi::small_vector<int, 0, fallible_probe_allocator> probed{probe};
  auto probe_rejection = probed.try_reserve(1);
  CHECK(!probe_rejection.has_value());
  CHECK(probe_rejection.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(probe.try_calls == 1);
  CHECK(probe.hard_calls == 0);

  test_env env;
  svec<int, 0> values{env.ca};
  CHECK(values.try_reserve(4).has_value());
  CHECK(values.try_push_back_no_grow(1).has_value());
  CHECK(values.try_push_back_no_grow(3).has_value());
  auto inserted = values.try_insert_no_grow(values.begin() + 1, 2);
  CHECK(inserted.has_value());
  CHECK(**inserted == 2);
  CHECK(values.size() == 3);
  CHECK(values[0] == 1 && values[1] == 2 && values[2] == 3);
  CHECK(values.try_resize_no_grow(values.capacity(), 7).has_value());
  auto* old_data = values.data();
  auto old_size = values.size();
  auto old_capacity = values.capacity();
  auto full = values.try_insert_no_grow(values.begin(), 9);
  CHECK(!full.has_value());
  CHECK(full.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(values.data() == old_data);
  CHECK(values.size() == old_size);
  CHECK(values.capacity() == old_capacity);
  CHECK(values[0] == 1 && values[1] == 2 && values[2] == 3);

  printf("  planned_capacity_and_no_grow_contract: ok\n");
}

// ── main ───────────────────────────────────────────────────────────

int main() {
  test_default_constructed_is_empty();
  test_alloc_bound_is_empty();
  test_push_inline_only();

  test_grow_past_inline();
  test_grow_many_doublings();

  test_destructors_run_on_clear();
  test_destructors_run_on_destruction_inline();
  test_destructors_run_on_destruction_heap();
  test_destructors_run_on_pop_back();
  test_destructors_run_across_growth();

  test_push_back_lvalue_and_rvalue();
  test_emplace_back_returns_reference();
  test_self_alias_rejected_before_mutation();
  test_self_alias_traps_before_element_mutation();
  test_explicit_index_copy_operations();
  test_bulk_append_assign_and_exact_no_grow_admission();
  test_bulk_nontrivial_lifetime();

  test_reserve_grows();
  test_reserve_noop_when_smaller();
  test_resize_grow_default();
  test_resize_grow_with_value();
  test_resize_shrink_destroys();

  test_iteration_inline();
  test_iteration_heap();

  test_move_construct_inline();
  test_move_construct_heap();
  test_move_assign_heap_to_inline();
  test_move_assign_self();

  test_zero_inline_capacity();
  test_zero_inline_destruction();

  test_byte_storage();
  test_data_pointer_inline_vs_heap();
  test_slab_surplus_deallocated_by_segment_bytes();
  test_growth_frees_old_odd_sized_segment();
  test_move_construct_heap_preserves_segment_owner();
  test_move_assign_heap_frees_old_segment_bytes();
  test_planned_capacity_and_no_grow_contract();

  return ::ogi::test::report("test_small_vector");
}
