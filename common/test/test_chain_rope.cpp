#include <ogi/chain.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/test.hpp>

// 4 GiB region with 16 KiB pages — same config as test_chain_allocator.cpp
using alloc_t = ogi::page_allocator<32, 14>;
using CA = ogi::chain_allocator<alloc_t>;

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

// ── basic push_back / iterate ─────────────────────────────────────────

static void test_push_back() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 10; ++i) c.push_back(i);

  CHECK(c.size() == 10);
  CHECK(!c.empty());
  CHECK(c.front() == 0);
  CHECK(c.back() == 9);

  int expected = 0;
  for (auto it = c.begin(); it != c.end(); ++it) {
    CHECK(*it == expected);
    ++expected;
  }
  CHECK(expected == 10);

  printf("  push_back: ok\n");
}

static void test_increment_end_contract() {
  expect_contract_death([] {
    test_env env;
    ogi::chain<int, CA> c{env.ca};
    c.push_back(1);
    auto it = c.end();
    ++it;
  });
  expect_contract_death([] {
    test_env env;
    ogi::chain<int, CA> c{env.ca};
    auto it = c.end();
    ++it;
  });
  printf("  increment_end_contract: ok\n");
}

// ── push_front ────────────────────────────────────────────────────────

static void test_push_front() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 10; ++i) c.push_front(i);

  CHECK(c.size() == 10);
  CHECK(c.front() == 9);
  CHECK(c.back() == 0);

  int expected = 9;
  for (auto it = c.begin(); it != c.end(); ++it) {
    CHECK(*it == expected);
    --expected;
  }

  printf("  push_front: ok\n");
}

// ── emplace in middle ─────────────────────────────────────────────────

static void test_emplace_middle() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  c.push_back(1);
  c.push_back(3);

  // Insert 2 before the second element (3).
  auto it = c.begin();
  ++it;  // points to 3
  c.emplace(ogi::chain<int, CA>::const_iterator{it}, 2);

  CHECK(c.size() == 3);

  auto ci = c.begin();
  CHECK(*ci == 1);
  ++ci;
  CHECK(*ci == 2);
  ++ci;
  CHECK(*ci == 3);

  printf("  emplace_middle: ok\n");
}

// ── erase ─────────────────────────────────────────────────────────────

static void test_erase() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 5; ++i) c.push_back(i);

  // Erase element at index 2 (value == 2).
  auto it = c.begin();
  ++it;
  ++it;
  auto next = c.erase(ogi::chain<int, CA>::const_iterator{it});
  CHECK(c.size() == 4);
  CHECK(*next == 3);

  // Verify order: 0, 1, 3, 4
  auto ci = c.begin();
  CHECK(*ci == 0);
  ++ci;
  CHECK(*ci == 1);
  ++ci;
  CHECK(*ci == 3);
  ++ci;
  CHECK(*ci == 4);

  printf("  erase: ok\n");
}

// ── stable_ptr ────────────────────────────────────────────────────────

static void test_stable_ptr() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  auto it1 = c.push_back(42);
  int* p = it1.stable_ptr();
  CHECK(*p == 42);

  // Inserting more elements should not invalidate the pointer.
  for (int i = 0; i < 100; ++i) c.push_back(i);
  CHECK(*p == 42);

  printf("  stable_ptr: ok\n");
}

// ── pop_back / pop_front ──────────────────────────────────────────────

static void test_pop() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  c.push_back(1);
  c.push_back(2);
  c.push_back(3);

  c.pop_back();
  CHECK(c.size() == 2);
  CHECK(c.back() == 2);

  c.pop_front();
  CHECK(c.size() == 1);
  CHECK(c.front() == 2);

  printf("  pop: ok\n");
}

// ── clear ─────────────────────────────────────────────────────────────

static void test_clear() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 50; ++i) c.push_back(i);
  CHECK(c.size() == 50);

  c.clear();
  CHECK(c.empty());
  CHECK(c.size() == 0);

  // Reuse after clear.
  for (int i = 0; i < 10; ++i) c.push_back(i * 10);
  CHECK(c.size() == 10);
  CHECK(c.front() == 0);
  CHECK(c.back() == 90);

  printf("  clear: ok\n");
}

// ── move construction / assignment ────────────────────────────────────

static void test_move() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  c.push_back(1);
  c.push_back(2);
  c.push_back(3);

  // Move construct.
  ogi::chain<int, CA> c2{ogi::move(c)};
  CHECK(c.empty());
  CHECK(c2.size() == 3);
  CHECK(c2.front() == 1);
  CHECK(c2.back() == 3);

  // Move assign.
  ogi::chain<int, CA> c3{env.ca};
  c3.push_back(99);
  c3 = ogi::move(c2);
  CHECK(c2.empty());
  CHECK(c3.size() == 3);
  CHECK(c3.front() == 1);

  printf("  move: ok\n");
}

// ── backward iteration ────────────────────────────────────────────────

static void test_backward_iter() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 5; ++i) c.push_back(i);

  auto it = c.end();
  int expected = 4;
  while (it != c.begin()) {
    --it;
    CHECK(*it == expected);
    --expected;
  }
  CHECK(expected == -1);

  printf("  backward_iter: ok\n");
}

// ── erase_range ───────────────────────────────────────────────────────

static void test_erase_range() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 1; i <= 5; ++i) c.push_back(i);

  // Erase elements 2, 3, 4 (indices 1, 2, 3).
  auto first = c.begin();
  ++first;  // points to 2
  auto last = first;
  ++last;
  ++last;
  ++last;  // points to 5

  using ci = ogi::chain<int, CA>::const_iterator;
  auto ret = c.erase_range(ogi::range<ci>{ci{first}, ci{last}});
  CHECK(c.size() == 2);
  CHECK(*ret == 5);

  auto it = c.begin();
  CHECK(*it == 1);
  ++it;
  CHECK(*it == 5);

  printf("  erase_range: ok\n");
}

// ── push_back fast path (many appends share one piece) ────────────────

static void test_push_back_fast_path() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Push many elements.  The fast path should extend the tail piece
  // in-place without creating new nodes for each element.
  for (int i = 0; i < 1000; ++i) c.push_back(i);

  CHECK(c.size() == 1000);
  CHECK(c.front() == 0);
  CHECK(c.back() == 999);

  // Verify all elements are correct.
  int expected = 0;
  for (auto it = c.begin(); it != c.end(); ++it) {
    CHECK(*it == expected);
    ++expected;
  }
  CHECK(expected == 1000);

  printf("  push_back_fast_path: ok\n");
}

// ── piece splitting (mid-piece insert) ────────────────────────────────

static void test_piece_splitting() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Build a single piece via fast-path appends.
  for (int i = 0; i < 10; ++i) c.push_back(i * 10);

  // Insert in the middle (after element 5, value 50).
  auto it = c.begin();
  for (int i = 0; i < 5; ++i) ++it;  // points to 50

  c.emplace(ogi::chain<int, CA>::const_iterator{it}, 45);

  CHECK(c.size() == 11);

  // Verify order: 0, 10, 20, 30, 40, 45, 50, 60, 70, 80, 90
  int expect[] = {0, 10, 20, 30, 40, 45, 50, 60, 70, 80, 90};
  int idx = 0;
  for (auto ci = c.begin(); ci != c.end(); ++ci) {
    CHECK(*ci == expect[idx]);
    ++idx;
  }
  CHECK(idx == 11);

  printf("  piece_splitting: ok\n");
}

// ── erase from middle of a piece ──────────────────────────────────────

static void test_erase_mid_piece() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 10; ++i) c.push_back(i);

  // Erase element at index 5 (value 5).
  auto it = c.begin();
  for (int i = 0; i < 5; ++i) ++it;

  auto next = c.erase(ogi::chain<int, CA>::const_iterator{it});
  CHECK(c.size() == 9);
  CHECK(*next == 6);

  // Verify: 0, 1, 2, 3, 4, 6, 7, 8, 9
  int expect[] = {0, 1, 2, 3, 4, 6, 7, 8, 9};
  int idx = 0;
  for (auto ci = c.begin(); ci != c.end(); ++ci) {
    CHECK(*ci == expect[idx]);
    ++idx;
  }
  CHECK(idx == 9);

  printf("  erase_mid_piece: ok\n");
}

// ── large scale ───────────────────────────────────────────────────────

static void test_large_scale() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  constexpr int N = 100000;
  for (int i = 0; i < N; ++i) c.push_back(i);

  CHECK(c.size() == N);
  CHECK(c.front() == 0);
  CHECK(c.back() == N - 1);

  // Spot check a few values via iteration.
  int idx = 0;
  for (auto it = c.begin(); it != c.end(); ++it) {
    if (idx % 10000 == 0) CHECK(*it == idx);
    ++idx;
  }
  CHECK(idx == N);

  printf("  large_scale: ok\n");
}

// ── at() positional access ─────────────────────────────────────────────

static void test_at() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 100; ++i) c.push_back(i * 3);

  // Verify at() returns correct element for every index.
  for (int i = 0; i < 100; ++i) {
    CHECK(c.at(i) == i * 3);
  }

  // Verify const at() works.
  const auto& cc = c;
  CHECK(cc.at(0) == 0);
  CHECK(cc.at(99) == 297);

  printf("  at: ok\n");
}

// ── at() after iterator mutations (tree rebuild) ──────────────────────

static void test_at_after_mutations() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 20; ++i) c.push_back(i);

  // at() should work — triggers tree build.
  CHECK(c.at(10) == 10);

  // Now mutate via iterators (invalidates tree).
  auto it = c.begin();
  for (int i = 0; i < 5; ++i) ++it;
  c.emplace(ogi::chain<int, CA>::const_iterator{it}, 99);
  // Now: 0, 1, 2, 3, 4, 99, 5, 6, ..., 19  (size=21)

  CHECK(c.size() == 21);
  CHECK(c.at(5) == 99);
  CHECK(c.at(6) == 5);
  CHECK(c.at(0) == 0);
  CHECK(c.at(20) == 19);

  printf("  at_after_mutations: ok\n");
}

// ── deferred weight flush ─────────────────────────────────────────────

static void test_deferred_weights() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Push many elements via fast path (deferred weight).
  for (int i = 0; i < 500; ++i) c.push_back(i);

  // at() should flush deferred weights and work correctly.
  CHECK(c.at(0) == 0);
  CHECK(c.at(250) == 250);
  CHECK(c.at(499) == 499);

  // Push more (again deferred).
  for (int i = 500; i < 1000; ++i) c.push_back(i);

  CHECK(c.at(999) == 999);
  CHECK(c.at(500) == 500);

  printf("  deferred_weights: ok\n");
}

// ── emplace_at (insert by position) ───────────────────────────────────

static void test_emplace_at() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 5; ++i) c.push_back(i * 10);
  // [0, 10, 20, 30, 40]

  // Insert 15 at position 2.
  c.emplace_at(2, 15);
  // [0, 10, 15, 20, 30, 40]
  CHECK(c.size() == 6);
  CHECK(c.at(0) == 0);
  CHECK(c.at(1) == 10);
  CHECK(c.at(2) == 15);
  CHECK(c.at(3) == 20);
  CHECK(c.at(5) == 40);

  // Insert at beginning.
  c.emplace_at(0, -1);
  CHECK(c.size() == 7);
  CHECK(c.at(0) == -1);
  CHECK(c.at(1) == 0);

  // Insert at end.
  c.emplace_at(c.size(), 50);
  CHECK(c.size() == 8);
  CHECK(c.at(7) == 50);

  printf("  emplace_at: ok\n");
}

// ── emplace_at preserves tree validity ────────────────────────────────

static void test_emplace_at_no_rebuild() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Build a single large piece via fast-path appends.
  for (int i = 0; i < 100; ++i) c.push_back(i * 10);

  // Trigger initial tree build.
  CHECK(c.at(0) == 0);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());

  // Multiple emplace_at calls: tree must stay valid with correct
  // max-heap property (no rebuild, no priority violations).
  c.emplace_at(50, 495);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.at(50) == 495);
  CHECK(c.at(51) == 500);

  c.emplace_at(25, 245);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.at(25) == 245);
  CHECK(c.at(26) == 250);

  c.emplace_at(0, -1);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.at(0) == -1);
  CHECK(c.at(1) == 0);

  c.emplace_at(c.size(), 9999);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.at(c.size() - 1) == 9999);

  CHECK(c.size() == 104);

  // Stress: many within-piece splits to exercise rotations.
  for (int i = 0; i < 50; ++i) c.emplace_at(c.size() / 2, i + 10000);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.size() == 154);

  // Verify all elements accessible via at().
  for (ogi::size_t i = 0; i < c.size(); ++i) (void)c.at(i);

  // Verify iteration count matches.
  int count = 0;
  for (auto it = c.begin(); it != c.end(); ++it) ++count;
  CHECK(count == 154);

  printf("  emplace_at_no_rebuild: ok\n");
}

// ── mixed iterator/index workloads ────────────────────────────────────

static void test_mixed_workload() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Build via push_back.
  for (int i = 0; i < 50; ++i) c.push_back(i);

  // Check via at().
  CHECK(c.at(25) == 25);

  // Insert via iterator.
  auto it = c.begin();
  for (int i = 0; i < 10; ++i) ++it;
  c.emplace(ogi::chain<int, CA>::const_iterator{it}, 999);

  // Check via at() — tree rebuilt.
  CHECK(c.at(10) == 999);
  CHECK(c.at(11) == 10);

  // Insert via position.
  c.emplace_at(0, -1);
  CHECK(c.at(0) == -1);
  CHECK(c.at(1) == 0);

  // Verify full sequence via iteration.
  int count = 0;
  for (auto ci = c.begin(); ci != c.end(); ++ci) ++count;
  CHECK(count == 52);
  CHECK(c.size() == 52);

  printf("  mixed_workload: ok\n");
}

// ── erase_at ──────────────────────────────────────────────────────────

static void test_erase_at() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 10; ++i) c.push_back(i);

  // Erase at position 5 (value 5).
  auto ret = c.erase_at(5);
  CHECK(c.size() == 9);
  // erase_at should return a valid iterator to the next element.
  CHECK(*ret == 6);

  // Erase at position 0.
  ret = c.erase_at(0);
  CHECK(c.size() == 8);
  CHECK(*ret == 1);

  // Erase at last position.
  ret = c.erase_at(c.size() - 1);
  CHECK(c.size() == 7);
  CHECK(ret == c.end());

  // Verify remaining: 1, 2, 3, 4, 6, 7, 8
  int expect[] = {1, 2, 3, 4, 6, 7, 8};
  int idx = 0;
  for (auto it = c.begin(); it != c.end(); ++it) {
    CHECK(*it == expect[idx]);
    ++idx;
  }
  CHECK(idx == 7);

  printf("  erase_at: ok\n");
}

// ── large erase returns element storage without double-free ───────────

static void test_large_erase_then_destroy() {
  struct big_value {
    char bytes[64];
    int id;
  };

  test_env env;
  {
    ogi::chain<big_value, CA> c{env.ca};
    for (int i = 0; i < 4; ++i) c.push_back(big_value{{}, i});
    auto it = c.begin();
    ++it;
    c.erase(ogi::chain<big_value, CA>::const_iterator{it});
    CHECK(c.size() == 3);
  }

  auto seg = env.ca.allocate(static_cast<CA::size_type>(CA::min_hole_size));
  CHECK(seg.data != nullptr);
  env.ca.deallocate(seg.data, seg.count);

  printf("  large_erase_then_destroy: ok\n");
}

// ── multiple disjoint returned holes keep intervening live bytes ─────

static void test_disjoint_large_erases_then_destroy() {
#if defined(OGI_ASAN)
  struct big_value {
    char bytes[64];
    int id;
  };

  test_env env;
  ogi::byte* survivor = nullptr;
  {
    ogi::chain<big_value, CA> c{env.ca};
    for (int i = 0; i < 6; ++i) c.push_back(big_value{{}, i});

    auto erase_it = c.begin();
    ++erase_it;  // id 1
    auto survivor_it = c.erase(ogi::chain<big_value, CA>::const_iterator{
        erase_it});  // id 2 remains between the holes
    survivor = reinterpret_cast<ogi::byte*>(survivor_it.stable_ptr());

    erase_it = survivor_it;
    ++erase_it;  // id 3
    c.erase(ogi::chain<big_value, CA>::const_iterator{erase_it});

    CHECK(c.size() == 4);
    CHECK(reinterpret_cast<big_value*>(survivor)->id == 2);
  }

  CHECK(ogi::sanitizer::address_is_poisoned(survivor));
  printf("  disjoint_large_erases_then_destroy: ok\n");
#else
  printf("  disjoint_large_erases_then_destroy: skipped (ASan disabled)\n");
#endif
}

// ── trim ──────────────────────────────────────────────────────────────

static void test_trim() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 100; ++i) c.push_back(i);

  // Grab a stable pointer before trim.
  int* p = c.begin().stable_ptr();
  CHECK(*p == 0);

  c.trim();

  // Pointer must still be valid (trim doesn't move elements).
  CHECK(*p == 0);
  CHECK(c.size() == 100);
  CHECK(c.front() == 0);
  CHECK(c.back() == 99);

  // Iteration still works.
  int idx = 0;
  for (auto it = c.begin(); it != c.end(); ++it) {
    CHECK(*it == idx);
    ++idx;
  }
  CHECK(idx == 100);

  printf("  trim: ok\n");
}

// ── consolidate ───────────────────────────────────────────────────────

static void test_consolidate() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Build, then fragment by inserting in the middle.
  for (int i = 0; i < 20; ++i) c.push_back(i);

  // Insert several elements in the middle to create multiple pieces.
  auto it = c.begin();
  for (int i = 0; i < 10; ++i) ++it;
  c.emplace(ogi::chain<int, CA>::const_iterator{it}, 100);
  c.emplace(ogi::chain<int, CA>::const_iterator{it}, 101);

  // Grab stable pointer to an original element.
  int* p = c.begin().stable_ptr();
  CHECK(*p == 0);

  c.consolidate();

  // Element pointers still valid.
  CHECK(*p == 0);
  CHECK(c.size() == 22);

  // Verify all elements in order.
  int expect[] = {0,   1,  2,  3,  4,  5,  6,  7,  8,  9,  101,
                  100, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
  int idx = 0;
  for (auto ci = c.begin(); ci != c.end(); ++ci) {
    CHECK(*ci == expect[idx]);
    ++idx;
  }
  CHECK(idx == 22);

  // at() should work after consolidate (tree rebuilt).
  CHECK(c.at(0) == 0);
  CHECK(c.at(10) == 101);
  CHECK(c.at(21) == 19);

  printf("  consolidate: ok\n");
}

// ── consolidate soft coalesce ─────────────────────────────────────────

static void test_consolidate_soft_coalesce() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Push 10 elements (all in one piece via fast path).
  for (int i = 0; i < 10; ++i) c.push_back(i);

  // Erase element 5 (splits the piece into [0..4] and [6..9]).
  auto it = c.begin();
  for (int i = 0; i < 5; ++i) ++it;
  c.erase(ogi::chain<int, CA>::const_iterator{it});

  // Size should be 9 now.
  CHECK(c.size() == 9);

  // After consolidation, the pieces that are still contiguous should merge.
  // The [0..4] and [6..9] pieces are NOT contiguous (there's a gap at
  // element 5's old position), so they should remain separate.
  c.consolidate();

  CHECK(c.size() == 9);
  int expect[] = {0, 1, 2, 3, 4, 6, 7, 8, 9};
  int idx = 0;
  for (auto ci = c.begin(); ci != c.end(); ++ci) {
    CHECK(*ci == expect[idx]);
    ++idx;
  }
  CHECK(idx == 9);

  printf("  consolidate_soft_coalesce: ok\n");
}

// ── linearize ─────────────────────────────────────────────────────────

static void test_linearize() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Fragment the chain.
  for (int i = 0; i < 50; ++i) c.push_back(i);
  auto it = c.begin();
  for (int i = 0; i < 25; ++i) ++it;
  c.emplace(ogi::chain<int, CA>::const_iterator{it}, 999);

  CHECK(c.size() == 51);

  c.linearize();

  CHECK(c.size() == 51);
  CHECK(c.front() == 0);
  CHECK(c.back() == 49);

  // Verify order: 0..24, 999, 25..49
  int idx = 0;
  for (auto ci = c.begin(); ci != c.end(); ++ci) {
    if (idx < 25)
      CHECK(*ci == idx);
    else if (idx == 25)
      CHECK(*ci == 999);
    else
      CHECK(*ci == idx - 1);
    ++idx;
  }
  CHECK(idx == 51);

  // at() should work after linearize.
  CHECK(c.at(0) == 0);
  CHECK(c.at(25) == 999);
  CHECK(c.at(50) == 49);

  // Further push_back should work after linearize.
  c.push_back(100);
  CHECK(c.size() == 52);
  CHECK(c.back() == 100);
  printf("  linearize: ok\n");
}

// ── trim + linearize must not return trimmed gaps twice ──────────────

static void test_trim_then_linearize() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  for (int i = 0; i < 32; ++i) c.push_back(i);
  c.trim();
  c.linearize();

  CHECK(c.size() == 32);
  for (int i = 0; i < 32; ++i) CHECK(c.at(static_cast<ogi::size_t>(i)) == i);

  printf("  trim_then_linearize: ok\n");
}

// ── linearize initializes block free-interval metadata ────────────────

static void test_linearize_resets_free_interval_metadata() {
#if defined(OGI_ASAN)
  using small_pa = ogi::page_allocator<13, 6>;
  using small_ca =
      ogi::chain_allocator<small_pa, ogi::chain_allocator_no_slab_policy>;

  struct small_env {
    ogi::mapped_region<13> region;
    ogi::test::metadata_buffer<small_pa> pa_meta;
    small_pa pa;
    ogi::test::metadata_buffer<small_ca> ca_meta;
    small_ca ca;

    small_env() noexcept
        : region{ogi::size_t{1} << 13},
          pa_meta{},
          pa{pa_meta.data(), region.as_span().data},
          ca_meta{},
          ca{pa, ca_meta.data()} {}
  } env;

  // Mirror the chain block prefix.  linearize() used to leave free_start/end
  // uninitialized in its replacement block; stale nonzero values made the
  // destructor skip part of the block when returning it to the allocator.
  struct block_prefix {
    void* prev;
    void* next;
    small_ca::size_type total_size;
    ogi::uint32_t elem_wm;
    ogi::uint32_t node_wm;
    ogi::uint32_t free_start;
    ogi::uint32_t free_end;
    ogi::uint32_t free_next;
  };

  ogi::byte* polluted = nullptr;
  {
    ogi::chain<int, small_ca> c{env.ca};
    for (int i = 0; i < 8; ++i) c.push_back(i);

    auto scratch = env.ca.allocate(4096);
    CHECK(scratch.data != nullptr);
    polluted = scratch.data;
    auto* prefix = reinterpret_cast<block_prefix*>(scratch.data);
    prefix->free_start = 16;
    prefix->free_end = 32;
    env.ca.deallocate(scratch.data, scratch.count);

    c.linearize();
    auto* replacement = static_cast<ogi::byte const*>(
        c.debug_first_block_address_for_testing());
    CHECK(replacement != nullptr);
    CHECK(replacement == polluted);
    CHECK(!ogi::sanitizer::address_is_poisoned(replacement + 28));
    CHECK(c.debug_storage_stats_snapshot().free_interval_metadata_valid);
    polluted = const_cast<ogi::byte*>(replacement);
  }

  CHECK(ogi::sanitizer::address_is_poisoned(polluted + 28));
  printf("  linearize_resets_free_interval_metadata: ok\n");
#else
  printf("  linearize_resets_free_interval_metadata: skipped (ASan disabled)\n");
#endif
}

// ── push_front fast path (many appends share one piece) ───────────────

static void test_push_front_fast_path() {
  test_env env;
  ogi::chain<int, CA> c{env.ca};

  // Push many elements.  The fast path should extend the head piece
  // backward into pre-reserved space without creating new nodes for
  // each element.
  for (int i = 0; i < 100; ++i) c.push_front(i);

  CHECK(c.size() == 100);
  CHECK(c.front() == 99);
  CHECK(c.back() == 0);

  // Verify all elements are correct.
  int expected = 99;
  for (auto it = c.begin(); it != c.end(); ++it) {
    CHECK(*it == expected);
    --expected;
  }
  CHECK(expected == -1);

  // Verify that nodes were batched.
  // 100 elements / 16 reserve = ~7 nodes.
  ogi::size_t nodes = c.debug_count_nodes();
  CHECK(nodes >= 6 && nodes <= 10);

  printf("  push_front_fast_path: ok\n");
}

// ── push_front after move (verifies front_slack_ transfer) ────────────

static void test_push_front_after_move() {
  test_env env;
  ogi::chain<int, CA> c1{env.ca};

  // 1. Initial push_front to set up a block with slack.
  c1.push_front(1);
  ogi::size_t initial_nodes = c1.debug_count_nodes();
  CHECK(initial_nodes == 1);
  // 2. Move construct.
  ogi::chain<int, CA> c2{ogi::move(c1)};
  CHECK(c2.size() == 1);
  CHECK(c2.debug_count_nodes() == 1);

  // 3. push_front on moved-to chain should use slack.
  for (int i = 0; i < 5; ++i) c2.push_front(i + 2);
  CHECK(c2.size() == 6);
  // Should still be 1 node if slack was transferred.
  CHECK(c2.debug_count_nodes() == 1);

  // 4. Move assign.
  ogi::chain<int, CA> c3{env.ca};
  c3 = ogi::move(c2);
  CHECK(c3.size() == 6);
  CHECK(c3.debug_count_nodes() == 1);

  // 5. push_front on moved-assigned chain should use slack.
  for (int i = 0; i < 5; ++i) c3.push_front(i + 7);
  CHECK(c3.size() == 11);
  CHECK(c3.debug_count_nodes() == 1);

  printf("  push_front_after_move: ok\n");
}

// ── ASan element lifecycle ──────────────────────────────────────────

static void test_asan_erase_poison() {
  test_env env;
  ogi::chain<ogi::uint64_t, CA> c{env.ca};

  auto it0 = c.push_back(10ULL);
  auto it1 = c.push_back(20ULL);
  auto it2 = c.push_back(30ULL);
  auto* left = it0.stable_ptr();
  auto* erased = it1.stable_ptr();
  auto* right = it2.stable_ptr();

  CHECK(!ogi::sanitizer::address_is_poisoned(left));
  CHECK(!ogi::sanitizer::address_is_poisoned(erased));
  CHECK(!ogi::sanitizer::address_is_poisoned(right));

  auto next = c.erase(ogi::chain<ogi::uint64_t, CA>::const_iterator{it1});
  CHECK(*next == 30ULL);
#if defined(OGI_ASAN)
  CHECK(!ogi::sanitizer::address_is_poisoned(left));
  CHECK(ogi::sanitizer::address_is_poisoned(erased));
  CHECK(!ogi::sanitizer::address_is_poisoned(right));
#endif

  printf("  asan_erase_poison: ok\n");
}

// ── main ────────────────────────────────────────────────────────────
int main() {
  printf("chain_rope:\n");

  test_push_back();
  test_increment_end_contract();
  test_push_front();
  test_push_front_fast_path();
  test_push_front_after_move();
  test_emplace_middle();
  test_erase();
  test_stable_ptr();
  test_pop();
  test_clear();
  test_move();
  test_backward_iter();
  test_erase_range();
  test_push_back_fast_path();
  test_piece_splitting();
  test_erase_mid_piece();
  test_large_scale();
  test_at();
  test_at_after_mutations();
  test_deferred_weights();
  test_emplace_at();
  test_emplace_at_no_rebuild();
  test_mixed_workload();
  test_erase_at();
  test_large_erase_then_destroy();
  test_disjoint_large_erases_then_destroy();
  test_trim();
  test_consolidate();
  test_consolidate_soft_coalesce();
  test_linearize();
  test_trim_then_linearize();
  test_linearize_resets_free_interval_metadata();
  test_asan_erase_poison();
  return ::ogi::test::report("test_chain_rope");
}
