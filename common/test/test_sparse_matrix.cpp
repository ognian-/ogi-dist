#include <ogi/sparse_matrix.hpp>
#include <ogi/semiring.hpp>
#include <ogi/memory.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/test.hpp>

using alloc_t = ogi::page_allocator<32, 14>;
using chain_alloc_t = ogi::chain_allocator<alloc_t>;
using P = ogi::probabilistic_semiring;
using T = ogi::tropical_semiring;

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

template <class Inner>
struct failing_chain_allocator {
  using size_type = typename Inner::size_type;
  using segment = typename Inner::segment;

  struct allocation_attempt {
    segment memory;
    explicit operator bool() const noexcept { return memory.data != nullptr; }
  };

  Inner* inner{};
  ogi::size_t attempts{};
  ogi::size_t successful_limit{~ogi::size_t{0}};
  ogi::size_t deallocations{};

  explicit failing_chain_allocator(Inner& allocator) noexcept
      : inner{&allocator} {}

  allocation_attempt try_allocate(size_type count) noexcept {
    ++attempts;
    if (attempts > successful_limit) return {{nullptr, 0}};
    auto admitted = inner->try_allocate(count);
    if (!admitted) return {{nullptr, 0}};
    return {admitted.memory};
  }

  segment allocate(size_type count) noexcept {
    return try_allocate(count).memory;
  }

  void deallocate(ogi::byte* pointer, size_type count) noexcept {
    ++deallocations;
    inner->deallocate(pointer, count);
  }

  void fail_after(ogi::size_t successes) noexcept {
    attempts = 0;
    deallocations = 0;
    successful_limit = successes;
  }
};

static_assert(ogi::ChainAllocator<failing_chain_allocator<chain_alloc_t>>);

struct failing_test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<alloc_t> metadata_pg;
  ogi::test::metadata_buffer<chain_alloc_t> metadata_ch;
  alloc_t pg_alloc;
  chain_alloc_t base_alloc;
  failing_chain_allocator<chain_alloc_t> alloc;

  failing_test_env() noexcept
      : region{ogi::size_t{1} << 32},
        metadata_pg{},
        metadata_ch{},
        pg_alloc{metadata_pg.data(), region.as_span().data},
        base_alloc{pg_alloc, metadata_ch.data()},
        alloc{base_alloc} {}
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

struct raw_csr_parts {
  ogi::small_vector<ogi::uint32_t, 0, chain_alloc_t> rp;
  ogi::small_vector<ogi::uint32_t, 0, chain_alloc_t> ci;
  ogi::small_vector<P, 0, chain_alloc_t> values;

  explicit raw_csr_parts(chain_alloc_t& alloc)
      : rp{alloc}, ci{alloc}, values{alloc} {}
};

// ── helpers ─────────────────────────────────────────────────────────

template <ogi::Semiring V, ogi::ChainAllocator CA>
static void check_csr_invariants(const ogi::sparse_matrix<V, CA>& m) {
  using u32 = ogi::uint32_t;

  // row_ptr has nrows+1 entries
  CHECK(m.row_ptr().size() == m.nrows() + 1);

  auto rp = m.row_ptr().cbegin();
  auto ci = m.col_idx().cbegin();
  u32 prev = *rp;
  ++rp;
  CHECK(prev == 0);

  for (u32 i = 0; i < m.nrows(); ++i) {
    u32 cur = *rp;
    ++rp;
    // non-decreasing
    CHECK(cur >= prev);
    // col_idx sorted within row
    u32 last_col = 0;
    for (u32 j = prev; j < cur; ++j) {
      u32 c = *ci;
      ++ci;
      CHECK(c < m.ncols());
      if (j > prev) CHECK(c > last_col);
      last_col = c;
    }
    prev = cur;
  }

  // final row_ptr == nnz
  CHECK(prev == static_cast<u32>(m.nnz()));
}

// Build identity matrix.
template <ogi::Semiring V, ogi::ChainAllocator CA>
static ogi::sparse_matrix<V, CA> make_identity(CA& alloc, ogi::uint32_t n) {
  ogi::triplet<V> trips[64];
  for (ogi::uint32_t i = 0; i < n; ++i) trips[i] = {i, i, V::one()};
  return ogi::from_triplets<V, CA>(alloc, n, n, trips, n);
}

// ── test_empty ──────────────────────────────────────────────────────

static void test_empty() {
  test_env env;
  ogi::sparse_matrix<P, chain_alloc_t> m(env.ch_alloc, 3, 4);

  CHECK(m.nrows() == 3);
  CHECK(m.ncols() == 4);
  CHECK(m.nnz() == 0);
  CHECK(m.row_ptr().size() == 4);
  check_csr_invariants(m);
  printf("  test_empty: ok\n");
}

// ── test_from_triplets ──────────────────────────────────────────────

static void test_from_triplets() {
  test_env env;

  //  [1 0 2]
  //  [0 3 0]
  //  [4 0 5]
  ogi::triplet<P> trips[] = {
      {0, 0, P{1.0}}, {0, 2, P{2.0}}, {1, 1, P{3.0}},
      {2, 0, P{4.0}}, {2, 2, P{5.0}},
  };

  auto m = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 3, 3, trips, 5);

  CHECK(m.nrows() == 3);
  CHECK(m.ncols() == 3);
  CHECK(m.nnz() == 5);
  check_csr_invariants(m);

  // Verify row_ptr = [0, 2, 3, 5]
  auto rp = m.row_ptr().cbegin();
  CHECK(*rp == 0);
  ++rp;
  CHECK(*rp == 2);
  ++rp;
  CHECK(*rp == 3);
  ++rp;
  CHECK(*rp == 5);

  // Verify col_idx = [0, 2, 1, 0, 2]
  auto ci = m.col_idx().cbegin();
  CHECK(*ci == 0);
  ++ci;
  CHECK(*ci == 2);
  ++ci;
  CHECK(*ci == 1);
  ++ci;
  CHECK(*ci == 0);
  ++ci;
  CHECK(*ci == 2);

  // Verify values = [1, 2, 3, 4, 5]
  auto vi = m.values().cbegin();
  CHECK(*vi == P{1.0});
  ++vi;
  CHECK(*vi == P{2.0});
  ++vi;
  CHECK(*vi == P{3.0});
  ++vi;
  CHECK(*vi == P{4.0});
  ++vi;
  CHECK(*vi == P{5.0});

  printf("  test_from_triplets: ok\n");
}

// ── test_from_triplets_duplicates ───────────────────────────────────

static void test_from_triplets_duplicates() {
  test_env env;

  ogi::triplet<P> trips[] = {
      {0, 0, P{1.0}},
      {0, 0, P{2.0}},
      {0, 1, P{3.0}},
  };

  auto m = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 1, 2, trips, 3);

  CHECK(m.nnz() == 2);
  auto vi = m.values().cbegin();
  CHECK(*vi == P{3.0});  // 1.0 + 2.0
  ++vi;
  CHECK(*vi == P{3.0});

  printf("  test_from_triplets_duplicates: ok\n");
}

// ── test_from_triplets_unsorted ─────────────────────────────────────

static void test_from_triplets_unsorted() {
  test_env env;

  // Feed in reverse order.
  ogi::triplet<P> trips[] = {
      {2, 2, P{5.0}}, {2, 0, P{4.0}}, {1, 1, P{3.0}},
      {0, 2, P{2.0}}, {0, 0, P{1.0}},
  };

  auto m = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 3, 3, trips, 5);

  CHECK(m.nnz() == 5);
  check_csr_invariants(m);

  // Should produce the same CSR as ordered input.
  auto ci = m.col_idx().cbegin();
  CHECK(*ci == 0);
  ++ci;
  CHECK(*ci == 2);
  ++ci;
  CHECK(*ci == 1);
  ++ci;
  CHECK(*ci == 0);
  ++ci;
  CHECK(*ci == 2);

  printf("  test_from_triplets_unsorted: ok\n");
}

static raw_csr_parts valid_raw_parts(chain_alloc_t& alloc) {
  raw_csr_parts p{alloc};
  p.rp.push_back(0);
  p.rp.push_back(2);
  p.rp.push_back(3);
  p.ci.push_back(0);
  p.ci.push_back(2);
  p.ci.push_back(1);
  p.values.push_back(P{1.0});
  p.values.push_back(P{2.0});
  p.values.push_back(P{3.0});
  return p;
}

static void test_checked_and_trusted_raw_csr() {
  test_env env;
  static_assert(ogi::sparse_matrix<P, chain_alloc_t>::max_dimension() ==
                ~ogi::uint32_t{0} - 1);
  static_assert(ogi::sparse_matrix<P, chain_alloc_t>::max_nnz() ==
                ~ogi::uint32_t{0});

  auto checked_parts = valid_raw_parts(env.ch_alloc);
  ogi::sparse_matrix<P, chain_alloc_t> checked{env.ch_alloc,
                                               2,
                                               3,
                                               ogi::move(checked_parts.rp),
                                               ogi::move(checked_parts.ci),
                                               ogi::move(checked_parts.values)};

  auto trusted_parts = valid_raw_parts(env.ch_alloc);
  ogi::sparse_matrix<P, chain_alloc_t> trusted{ogi::trusted_unchecked_csr,
                                               env.ch_alloc,
                                               2,
                                               3,
                                               ogi::move(trusted_parts.rp),
                                               ogi::move(trusted_parts.ci),
                                               ogi::move(trusted_parts.values)};

  CHECK(checked == trusted);
  check_csr_invariants(checked);
  check_csr_invariants(trusted);
  printf("  test_checked_and_trusted_raw_csr: ok\n");
}

static void test_input_contract_rejections() {
  expect_contract_death([] {
    test_env env;
    ogi::sparse_matrix<P, chain_alloc_t> m{env.ch_alloc, ~ogi::uint32_t{0}, 1};
    (void)m;
  });
  expect_contract_death([] {
    test_env env;
    ogi::triplet<P> bad[] = {{2, 0, P{1.0}}};
    (void)ogi::from_triplets<P>(env.ch_alloc, 2, 2, bad, 1);
  });
  expect_contract_death([] {
    test_env env;
    ogi::triplet<P> bad[] = {{0, 2, P{1.0}}};
    (void)ogi::from_triplets<P>(env.ch_alloc, 2, 2, bad, 1);
  });
  expect_contract_death([] {
    test_env env;
    (void)ogi::from_triplets<P>(env.ch_alloc, 2, 2, nullptr, 1);
  });
  expect_contract_death([] {
    test_env env;
    ogi::triplet<P> one[] = {{0, 0, P{1.0}}};
    (void)ogi::from_triplets<P>(env.ch_alloc, 1, 1, one, ~ogi::uint32_t{0});
  });

  // Wrong row-pointer length.
  expect_contract_death([] {
    test_env env;
    raw_csr_parts p{env.ch_alloc};
    p.rp.push_back(0);
    p.rp.push_back(0);
    ogi::sparse_matrix<P, chain_alloc_t> m{
        env.ch_alloc,       2, 2, ogi::move(p.rp), ogi::move(p.ci),
        ogi::move(p.values)};
    (void)m;
  });

  // Non-monotone row pointers.
  expect_contract_death([] {
    test_env env;
    raw_csr_parts p{env.ch_alloc};
    p.rp.push_back(0);
    p.rp.push_back(2);
    p.rp.push_back(1);
    p.ci.push_back(0);
    p.values.push_back(P{1.0});
    ogi::sparse_matrix<P, chain_alloc_t> m{
        env.ch_alloc,       2, 2, ogi::move(p.rp), ogi::move(p.ci),
        ogi::move(p.values)};
    (void)m;
  });

  // Column bounds, strict sorting, duplicate columns, and value-count parity.
  expect_contract_death([] {
    test_env env;
    auto p = valid_raw_parts(env.ch_alloc);
    p.ci[2] = 3;
    ogi::sparse_matrix<P, chain_alloc_t> m{
        env.ch_alloc,       2, 3, ogi::move(p.rp), ogi::move(p.ci),
        ogi::move(p.values)};
    (void)m;
  });
  expect_contract_death([] {
    test_env env;
    auto p = valid_raw_parts(env.ch_alloc);
    p.ci[0] = 2;
    p.ci[1] = 0;
    ogi::sparse_matrix<P, chain_alloc_t> m{
        env.ch_alloc,       2, 3, ogi::move(p.rp), ogi::move(p.ci),
        ogi::move(p.values)};
    (void)m;
  });
  expect_contract_death([] {
    test_env env;
    auto p = valid_raw_parts(env.ch_alloc);
    p.ci[1] = 0;
    ogi::sparse_matrix<P, chain_alloc_t> m{
        env.ch_alloc,       2, 3, ogi::move(p.rp), ogi::move(p.ci),
        ogi::move(p.values)};
    (void)m;
  });
  expect_contract_death([] {
    test_env env;
    auto p = valid_raw_parts(env.ch_alloc);
    p.values.pop_back();
    ogi::sparse_matrix<P, chain_alloc_t> m{
        env.ch_alloc,       2, 3, ogi::move(p.rp), ogi::move(p.ci),
        ogi::move(p.values)};
    (void)m;
  });
  printf("  test_input_contract_rejections: ok\n");
}

static void test_dimension_and_numeric_rejections() {
  expect_contract_death([] {
    test_env env;
    ogi::sparse_matrix<P, chain_alloc_t> a{env.ch_alloc, 2, 3};
    ogi::sparse_matrix<P, chain_alloc_t> b{env.ch_alloc, 2, 2};
    (void)ogi::spmm(a, b, env.ch_alloc);
  });
  expect_contract_death([] {
    test_env env;
    ogi::sparse_matrix<P, chain_alloc_t> a{env.ch_alloc, 2, 3};
    ogi::sparse_matrix<P, chain_alloc_t> b{env.ch_alloc, 2, 2};
    (void)ogi::add(a, b, env.ch_alloc);
  });
  expect_contract_death([] {
    test_env env;
    ogi::sparse_matrix<P, chain_alloc_t> a{env.ch_alloc, 1, 1};
    P y[1];
    ogi::spmv(a, static_cast<P const*>(nullptr), y);
  });
  expect_contract_death([] {
    test_env env;
    ogi::sparse_matrix<P, chain_alloc_t> a{env.ch_alloc, 1, 1};
    P x[1];
    ogi::spmv(a, x, static_cast<P*>(nullptr));
  });
  expect_contract_death([] {
    (void)ogi::detail::checked_sparse_nnz(
        static_cast<ogi::size_t>(~ogi::uint32_t{0}) + 1);
  });
  expect_contract_death([] {
    (void)ogi::detail::checked_sparse_scratch_mul(~ogi::size_t{0}, 2);
  });
  expect_contract_death([] {
    (void)ogi::detail::checked_sparse_scratch_size(
        static_cast<ogi::size_t>(~ogi::uint32_t{0}) + 1);
  });
  printf("  test_dimension_and_numeric_rejections: ok\n");
}

// ── test_transpose ──────────────────────────────────────────────────

static void test_transpose() {
  test_env env;

  //  A = [1 0 2]    A^T = [1 0 4]
  //      [0 3 0]          [0 3 0]
  //      [4 0 5]          [2 0 5]
  ogi::triplet<P> trips[] = {
      {0, 0, P{1.0}}, {0, 2, P{2.0}}, {1, 1, P{3.0}},
      {2, 0, P{4.0}}, {2, 2, P{5.0}},
  };
  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 3, 3, trips, 5);
  auto At = ogi::transpose(A, env.ch_alloc);

  CHECK(At.nrows() == 3);
  CHECK(At.ncols() == 3);
  CHECK(At.nnz() == 5);
  check_csr_invariants(At);

  // A^T row 0: (0,1) (2,4)
  auto ci = At.col_idx().cbegin();
  auto vi = At.values().cbegin();
  CHECK(*ci == 0);
  CHECK(*vi == P{1.0});
  ++ci;
  ++vi;
  CHECK(*ci == 2);
  CHECK(*vi == P{4.0});
  ++ci;
  ++vi;
  // A^T row 1: (1,3)
  CHECK(*ci == 1);
  CHECK(*vi == P{3.0});
  ++ci;
  ++vi;
  // A^T row 2: (0,2) (2,5)
  CHECK(*ci == 0);
  CHECK(*vi == P{2.0});
  ++ci;
  ++vi;
  CHECK(*ci == 2);
  CHECK(*vi == P{5.0});

  printf("  test_transpose: ok\n");
}

// ── test_transpose_involution ───────────────────────────────────────

static void test_transpose_involution() {
  test_env env;

  ogi::triplet<P> trips[] = {
      {0, 0, P{1.0}}, {0, 2, P{2.0}}, {1, 1, P{3.0}},
      {2, 0, P{4.0}}, {2, 2, P{5.0}},
  };
  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 3, 3, trips, 5);
  auto Att = ogi::transpose(ogi::transpose(A, env.ch_alloc), env.ch_alloc);

  CHECK(A == Att);
  printf("  test_transpose_involution: ok\n");
}

// ── test_transpose_rectangular ──────────────────────────────────────

static void test_transpose_rectangular() {
  test_env env;

  // 2x4 matrix
  ogi::triplet<P> trips[] = {
      {0, 1, P{1.0}},
      {0, 3, P{2.0}},
      {1, 0, P{3.0}},
      {1, 2, P{4.0}},
  };
  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 4, trips, 4);
  auto At = ogi::transpose(A, env.ch_alloc);

  CHECK(At.nrows() == 4);
  CHECK(At.ncols() == 2);
  CHECK(At.nnz() == 4);
  check_csr_invariants(At);

  auto Att = ogi::transpose(At, env.ch_alloc);
  CHECK(A == Att);

  printf("  test_transpose_rectangular: ok\n");
}

// ── test_spmv ───────────────────────────────────────────────────────

static void test_spmv() {
  test_env env;

  //  A = [1 0 2]    x = [1]    y = [1*1 + 2*3] = [7 ]
  //      [0 3 0]        [2]        [3*2]         = [6 ]
  //      [4 0 5]        [3]        [4*1 + 5*3]   = [19]
  ogi::triplet<P> trips[] = {
      {0, 0, P{1.0}}, {0, 2, P{2.0}}, {1, 1, P{3.0}},
      {2, 0, P{4.0}}, {2, 2, P{5.0}},
  };
  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 3, 3, trips, 5);

  P x[] = {P{1.0}, P{2.0}, P{3.0}};
  P y[3];
  ogi::spmv(A, x, y);

  CHECK(y[0] == P{7.0});
  CHECK(y[1] == P{6.0});
  CHECK(y[2] == P{19.0});

  printf("  test_spmv: ok\n");
}

// ── test_spmv_identity ──────────────────────────────────────────────

static void test_spmv_identity() {
  test_env env;

  auto I = make_identity<P, chain_alloc_t>(env.ch_alloc, 3);
  P x[] = {P{7.0}, P{11.0}, P{13.0}};
  P y[3];
  ogi::spmv(I, x, y);

  CHECK(y[0] == P{7.0});
  CHECK(y[1] == P{11.0});
  CHECK(y[2] == P{13.0});

  printf("  test_spmv_identity: ok\n");
}

// ── test_spmm ───────────────────────────────────────────────────────

static void test_spmm() {
  test_env env;

  //  A = [1 2]    B = [5 6]    C = A*B = [1*5+2*7  1*6+2*8] = [19 22]
  //      [3 4]        [7 8]              [3*5+4*7  3*6+4*8]   [43 50]
  ogi::triplet<P> a_trips[] = {
      {0, 0, P{1.0}},
      {0, 1, P{2.0}},
      {1, 0, P{3.0}},
      {1, 1, P{4.0}},
  };
  ogi::triplet<P> b_trips[] = {
      {0, 0, P{5.0}},
      {0, 1, P{6.0}},
      {1, 0, P{7.0}},
      {1, 1, P{8.0}},
  };
  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, a_trips, 4);
  auto B = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, b_trips, 4);
  auto C = ogi::spmm(A, B, env.ch_alloc);

  CHECK(C.nrows() == 2);
  CHECK(C.ncols() == 2);
  CHECK(C.nnz() == 4);
  check_csr_invariants(C);

  // Verify via spmv: C*[1,0] should give first column.
  P x0[] = {P{1.0}, P{0.0}};
  P y[2];
  ogi::spmv(C, x0, y);
  CHECK(y[0] == P{19.0});
  CHECK(y[1] == P{43.0});

  P x1[] = {P{0.0}, P{1.0}};
  ogi::spmv(C, x1, y);
  CHECK(y[0] == P{22.0});
  CHECK(y[1] == P{50.0});

  printf("  test_spmm: ok\n");
}

// ── test_spmm_transpose_property ────────────────────────────────────

static void test_spmm_transpose_property() {
  test_env env;

  // (A*B)^T == B^T * A^T
  ogi::triplet<P> a_trips[] = {
      {0, 0, P{1.0}},
      {0, 1, P{2.0}},
      {1, 0, P{3.0}},
      {1, 1, P{4.0}},
  };
  ogi::triplet<P> b_trips[] = {
      {0, 0, P{5.0}},
      {0, 1, P{6.0}},
      {1, 0, P{7.0}},
      {1, 1, P{8.0}},
  };
  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, a_trips, 4);
  auto B = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, b_trips, 4);

  auto lhs = ogi::transpose(ogi::spmm(A, B, env.ch_alloc), env.ch_alloc);
  auto rhs = ogi::spmm(ogi::transpose(B, env.ch_alloc),
                       ogi::transpose(A, env.ch_alloc), env.ch_alloc);

  CHECK(lhs == rhs);
  printf("  test_spmm_transpose_property: ok\n");
}

// ── test_add ────────────────────────────────────────────────────────

static void test_add() {
  test_env env;

  //  A = [1 0]    B = [0 2]    A+B = [1 2]
  //      [0 3]        [4 0]          [4 3]
  ogi::triplet<P> a_trips[] = {{0, 0, P{1.0}}, {1, 1, P{3.0}}};
  ogi::triplet<P> b_trips[] = {{0, 1, P{2.0}}, {1, 0, P{4.0}}};

  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, a_trips, 2);
  auto B = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, b_trips, 2);
  auto C = ogi::add(A, B, env.ch_alloc);

  CHECK(C.nrows() == 2);
  CHECK(C.ncols() == 2);
  CHECK(C.nnz() == 4);
  check_csr_invariants(C);

  // Verify via spmv.
  P x[] = {P{1.0}, P{1.0}};
  P y[2];
  ogi::spmv(C, x, y);
  CHECK(y[0] == P{3.0});  // 1+2
  CHECK(y[1] == P{7.0});  // 4+3

  printf("  test_add: ok\n");
}

// ── test_add_disjoint ───────────────────────────────────────────────

static void test_add_disjoint() {
  test_env env;

  ogi::triplet<P> a_trips[] = {{0, 0, P{1.0}}, {1, 1, P{2.0}}};
  ogi::triplet<P> b_trips[] = {{0, 1, P{3.0}}, {1, 0, P{4.0}}};

  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, a_trips, 2);
  auto B = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, b_trips, 2);
  auto C = ogi::add(A, B, env.ch_alloc);

  CHECK(C.nnz() == 4);
  check_csr_invariants(C);

  printf("  test_add_disjoint: ok\n");
}

// ── test_add_overlap ────────────────────────────────────────────────

static void test_add_overlap() {
  test_env env;

  ogi::triplet<P> a_trips[] = {{0, 0, P{1.0}}, {0, 1, P{2.0}}};
  ogi::triplet<P> b_trips[] = {{0, 0, P{3.0}}, {0, 1, P{4.0}}};

  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 1, 2, a_trips, 2);
  auto B = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 1, 2, b_trips, 2);
  auto C = ogi::add(A, B, env.ch_alloc);

  CHECK(C.nnz() == 2);
  auto vi = C.values().cbegin();
  CHECK(*vi == P{4.0});  // 1+3
  ++vi;
  CHECK(*vi == P{6.0});  // 2+4

  printf("  test_add_overlap: ok\n");
}

// ── test_tropical ───────────────────────────────────────────────────

static void test_tropical() {
  test_env env;

  // Tropical semiring: + = min, * = addition, zero = inf, one = 0.
  // Shortest-path style: A*x computes min-plus product.
  //
  //  A = [0   inf 2 ]    x = [0]    y = [min(0+0, inf, 2+5)] = [0]
  //      [inf 0   3 ]        [1]        [min(inf, 0+1, 3+5)] = [1]
  //      [2   3   0 ]        [5]        [min(2+0, 3+1, 0+5)] = [2]
  ogi::triplet<T> trips[] = {
      {0, 0, T{0}}, {0, 2, T{2}}, {1, 1, T{0}}, {1, 2, T{3}},
      {2, 0, T{2}}, {2, 1, T{3}}, {2, 2, T{0}},
  };
  auto A = ogi::from_triplets<T, chain_alloc_t>(env.ch_alloc, 3, 3, trips, 7);
  check_csr_invariants(A);

  T x[] = {T{0}, T{1}, T{5}};
  T y[3];
  ogi::spmv(A, x, y);

  CHECK(y[0] == T{0});
  CHECK(y[1] == T{1});
  CHECK(y[2] == T{2});

  // Transpose involution.
  auto Att = ogi::transpose(ogi::transpose(A, env.ch_alloc), env.ch_alloc);
  CHECK(A == Att);

  // (A*A)^T == A^T * A^T  (A is symmetric here, so both sides equal A*A)
  auto AA = ogi::spmm(A, A, env.ch_alloc);
  auto lhs = ogi::transpose(AA, env.ch_alloc);
  auto At = ogi::transpose(A, env.ch_alloc);
  auto rhs = ogi::spmm(At, At, env.ch_alloc);
  CHECK(lhs == rhs);

  printf("  test_tropical: ok\n");
}

template <class Tag>
static ogi::borrowed_region<Tag> make_workspace(
    ogi::byte* storage, ogi::size_t capacity,
    const ogi::resource_requirements& required) {
  CHECK(required.backing_bytes <= capacity);
  auto made = ogi::borrowed_region<Tag>::try_make(
      storage, required.backing_bytes, required.alignment);
  CHECK(made.has_value());
  return *made;
}

static void test_planned_sparse_workspaces() {
  test_env env;
  ogi::triplet<P> a_trips[] = {
      {1, 1, P{3.0}},
      {0, 1, P{2.0}},
      {0, 0, P{1.0}},
  };
  ogi::triplet<P> b_trips[] = {
      {0, 0, P{4.0}},
      {1, 1, P{6.0}},
      {1, 0, P{5.0}},
  };
  auto A = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, a_trips, 3);
  auto B = ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, b_trips, 3);
  auto expected_a =
      ogi::from_triplets<P, chain_alloc_t>(env.ch_alloc, 2, 2, a_trips, 3);
  auto expected_transpose = ogi::transpose(A, env.ch_alloc);
  auto expected_product = ogi::spmm(A, B, env.ch_alloc);
  auto expected_sum = ogi::add(A, B, env.ch_alloc);

  alignas(64) ogi::byte triplet_storage[1024]{};
  alignas(64) ogi::byte transpose_storage[1024]{};
  alignas(64) ogi::byte multiply_storage[1024]{};

  auto triplet_required = ogi::from_triplets_workspace_requirements<P>(3);
  CHECK(triplet_required.has_value());
  CHECK(triplet_required->backing_bytes > 0);
  auto triplet_workspace = make_workspace<ogi::sparse_triplet_workspace_tag<P>>(
      triplet_storage, sizeof(triplet_storage), *triplet_required);
  auto short_workspace =
      ogi::borrowed_region<ogi::sparse_triplet_workspace_tag<P>>::try_make(
          triplet_storage, triplet_required->backing_bytes - 1,
          triplet_required->alignment);
  CHECK(short_workspace.has_value());
  auto short_result = ogi::try_from_triplets_planned<P, chain_alloc_t>(
      env.ch_alloc, 2, 2, a_trips, 3, *short_workspace);
  CHECK(!short_result.has_value());
  CHECK(short_result.error() == ogi::resource_errc::insufficient_bytes);
  auto overlapping_triplet_workspace =
      ogi::borrowed_region<ogi::sparse_triplet_workspace_tag<P>>::try_make(
          reinterpret_cast<ogi::byte*>(a_trips),
          triplet_required->backing_bytes, triplet_required->alignment);
  CHECK(overlapping_triplet_workspace.has_value());
  auto overlap_result = ogi::try_from_triplets_planned<P, chain_alloc_t>(
      env.ch_alloc, 2, 2, a_trips, 3, *overlapping_triplet_workspace);
  CHECK(!overlap_result.has_value());
  CHECK(overlap_result.error() == ogi::resource_errc::region_overlap);

  auto transpose_required = ogi::transpose_workspace_requirements(A);
  CHECK(transpose_required.has_value());
  CHECK(transpose_required->backing_bytes > 0);
  auto transpose_workspace =
      make_workspace<ogi::sparse_transpose_workspace_tag<P>>(
          transpose_storage, sizeof(transpose_storage), *transpose_required);
  auto multiply_required = ogi::spmm_workspace_requirements(A, B);
  CHECK(multiply_required.has_value());
  CHECK(multiply_required->backing_bytes > 0);
  auto multiply_workspace =
      make_workspace<ogi::sparse_multiply_workspace_tag<P>>(
          multiply_storage, sizeof(multiply_storage), *multiply_required);
  auto add_required = ogi::add_workspace_requirements(A, B);
  CHECK(add_required.has_value());
  CHECK(add_required->backing_bytes == 0);

  auto live_before_short = env.ch_alloc.debug_current_live_actual_bytes();
  auto short_transpose_workspace =
      ogi::borrowed_region<ogi::sparse_transpose_workspace_tag<P>>::try_make(
          transpose_storage, transpose_required->backing_bytes - 1,
          transpose_required->alignment);
  CHECK(short_transpose_workspace.has_value());
  auto short_transpose =
      ogi::try_transpose_planned(A, env.ch_alloc, *short_transpose_workspace);
  CHECK(!short_transpose.has_value());
  CHECK(short_transpose.error() == ogi::resource_errc::insufficient_bytes);
  CHECK(env.ch_alloc.debug_current_live_actual_bytes() == live_before_short);

  auto short_multiply_workspace =
      ogi::borrowed_region<ogi::sparse_multiply_workspace_tag<P>>::try_make(
          multiply_storage, multiply_required->backing_bytes - 1,
          multiply_required->alignment);
  CHECK(short_multiply_workspace.has_value());
  auto short_product =
      ogi::try_spmm_planned(A, B, env.ch_alloc, *short_multiply_workspace);
  CHECK(!short_product.has_value());
  CHECK(short_product.error() == ogi::resource_errc::insufficient_bytes);
  CHECK(env.ch_alloc.debug_current_live_actual_bytes() == live_before_short);

  ogi::detail::runtime_backing_test_hooks hooks{};
  ogi::atomic_store(&hooks.deny, ogi::uint8_t{1}, ogi::memory_order::release);
  ogi::atomic_store(&ogi::detail::runtime_backing_active_test_hooks, &hooks,
                    ogi::memory_order::release);

  auto planned_a = ogi::try_from_triplets_planned<P, chain_alloc_t>(
      env.ch_alloc, 2, 2, a_trips, 3, triplet_workspace);
  CHECK(planned_a.has_value());
  auto planned_transpose =
      ogi::try_transpose_planned(A, env.ch_alloc, transpose_workspace);
  CHECK(planned_transpose.has_value());
  auto planned_product =
      ogi::try_spmm_planned(A, B, env.ch_alloc, multiply_workspace);
  CHECK(planned_product.has_value());
  auto planned_sum = ogi::try_add_planned(A, B, env.ch_alloc);
  CHECK(planned_sum.has_value());

  ogi::atomic_store(
      &ogi::detail::runtime_backing_active_test_hooks,
      static_cast<ogi::detail::runtime_backing_test_hooks*>(nullptr),
      ogi::memory_order::release);
  CHECK(hooks.map_calls == 0);
  CHECK(hooks.unmap_calls == 0);
  CHECK(hooks.advise_calls == 0);
  CHECK(hooks.residency_calls == 0);
  CHECK(hooks.lock_calls == 0);
  CHECK(hooks.unlock_calls == 0);

  CHECK(*planned_a == expected_a);
  CHECK(*planned_transpose == expected_transpose);
  CHECK(*planned_product == expected_product);
  CHECK(*planned_sum == expected_sum);
  check_csr_invariants(*planned_a);
  check_csr_invariants(*planned_transpose);
  check_csr_invariants(*planned_product);
  check_csr_invariants(*planned_sum);

  ogi::sparse_matrix<P, chain_alloc_t> incompatible(env.ch_alloc, 3, 2);
  auto wrong_product_shape = ogi::spmm_workspace_requirements(A, incompatible);
  CHECK(!wrong_product_shape.has_value());
  CHECK(wrong_product_shape.error() == ogi::resource_errc::policy_mismatch);
  auto wrong_add_shape = ogi::add_workspace_requirements(A, incompatible);
  CHECK(!wrong_add_shape.has_value());
  CHECK(wrong_add_shape.error() == ogi::resource_errc::policy_mismatch);
  auto invalid_triplet = a_trips[0];
  invalid_triplet.row = 2;
  auto invalid = ogi::try_from_triplets_planned<P, chain_alloc_t>(
      env.ch_alloc, 2, 2, &invalid_triplet, 1, triplet_workspace);
  CHECK(!invalid.has_value());
  CHECK(invalid.error() == ogi::resource_errc::policy_mismatch);

  printf("  test_planned_sparse_workspaces: ok\n");
}

static void test_planned_sparse_output_rollback() {
  failing_test_env env;
  using failing_alloc_t = decltype(env.alloc);
  ogi::triplet<P> entries[] = {
      {0, 0, P{1.0}},
      {1, 1, P{2.0}},
  };
  auto matrix =
      ogi::from_triplets_owned<P, failing_alloc_t>(env.alloc, 2, 2, entries, 2);
  auto required = ogi::transpose_workspace_requirements(matrix);
  CHECK(required.has_value());
  alignas(64) ogi::byte storage[256]{};
  auto workspace = make_workspace<ogi::sparse_transpose_workspace_tag<P>>(
      storage, sizeof(storage), *required);

  auto live_before = env.base_alloc.debug_current_live_actual_bytes();
  env.alloc.fail_after(1);
  auto failed = ogi::try_transpose_planned(matrix, env.alloc, workspace);
  CHECK(!failed.has_value());
  CHECK(failed.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(env.alloc.attempts == 2);
  CHECK(env.alloc.deallocations == 1);
  CHECK(env.base_alloc.debug_current_live_actual_bytes() == live_before);
  CHECK(matrix.nrows() == 2);
  CHECK(matrix.ncols() == 2);
  CHECK(matrix.nnz() == 2);
  check_csr_invariants(matrix);

  printf("  test_planned_sparse_output_rollback: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  printf("sparse_matrix:\n");

  test_empty();
  test_from_triplets();
  test_from_triplets_duplicates();
  test_from_triplets_unsorted();
  test_checked_and_trusted_raw_csr();
  test_input_contract_rejections();
  test_dimension_and_numeric_rejections();
  test_transpose();
  test_transpose_involution();
  test_transpose_rectangular();
  test_spmv();
  test_spmv_identity();
  test_spmm();
  test_spmm_transpose_property();
  test_add();
  test_add_disjoint();
  test_add_overlap();
  test_tropical();
  test_planned_sparse_workspaces();
  test_planned_sparse_output_rollback();

  return ::ogi::test::report("test_sparse_matrix");
}
