#include <ogi/chain.hpp>

#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/test.hpp>

namespace {

// 4 GiB region with 16 KiB pages — same config as chain allocator tests.
using alloc_t = ogi::page_allocator<32, 14>;
using CA = ogi::chain_allocator<alloc_t>;

template <class Alloc = CA>
struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<alloc_t> pa_meta;
  alloc_t pa;
  ogi::test::metadata_buffer<Alloc> ca_meta;
  Alloc ca;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

struct sentinel_only_iter {
  int* p{};

  int& operator*() const noexcept { return *p; }

  sentinel_only_iter& operator++() noexcept {
    ++p;
    return *this;
  }
};

struct sentinel_only_sentinel {
  int* p{};
};

bool operator==(sentinel_only_iter it,
                sentinel_only_sentinel last) noexcept {
  return it.p == last.p;
}

bool operator!=(sentinel_only_iter,
                sentinel_only_sentinel) noexcept = delete;

struct sentinel_only_range {
  int* first{};
  int* last{};

  sentinel_only_iter begin() noexcept { return {first}; }
  sentinel_only_sentinel end() noexcept { return {last}; }
};

struct stride_iter {
  int* p{};

  int& operator*() const noexcept { return *p; }

  stride_iter& operator++() noexcept {
    p += 2;
    return *this;
  }

  friend bool operator==(stride_iter a, stride_iter b) noexcept {
    return a.p == b.p;
  }

  friend ogi::ptrdiff_t operator-(stride_iter a, stride_iter b) noexcept {
    return (a.p - b.p) / 2;
  }
};

struct stride_range {
  int* first{};
  int* last{};

  stride_iter begin() noexcept { return {first}; }
  stride_iter end() noexcept { return {last}; }
};

struct negative_count_iter {
  int* p{};

  int& operator*() const noexcept { return *p; }

  negative_count_iter& operator++() noexcept {
    ++p;
    return *this;
  }

  friend bool operator==(negative_count_iter a,
                         negative_count_iter b) noexcept {
    return a.p == b.p;
  }

  friend ogi::ptrdiff_t operator-(negative_count_iter,
                                  negative_count_iter) noexcept {
    return -1;
  }
};

struct negative_count_range {
  int* first{};
  int* last{};

  negative_count_iter begin() noexcept { return {first}; }
  negative_count_iter end() noexcept { return {last}; }
};

struct copy_only_iter {
  int* p{};

  explicit copy_only_iter(int* ptr) noexcept : p{ptr} {}
  copy_only_iter(copy_only_iter const&) noexcept = default;
  copy_only_iter& operator=(copy_only_iter const&) noexcept = default;
  copy_only_iter(copy_only_iter&&) = delete;
  copy_only_iter& operator=(copy_only_iter&&) = delete;

  int& operator*() const noexcept { return *p; }

  copy_only_iter& operator++() noexcept {
    ++p;
    return *this;
  }

  friend bool operator==(copy_only_iter const& a,
                         copy_only_iter const& b) noexcept {
    return a.p == b.p;
  }

  friend ogi::ptrdiff_t operator-(copy_only_iter const& a,
                                  copy_only_iter const& b) noexcept {
    return a.p - b.p;
  }
};

struct copy_only_range {
  int* first{};
  int* last{};

  copy_only_iter begin() noexcept { return copy_only_iter{first}; }
  copy_only_iter end() noexcept { return copy_only_iter{last}; }
};

struct reference_sentinel_iter {
  int* p{};

  int& operator*() const noexcept { return *p; }

  reference_sentinel_iter& operator++() noexcept {
    ++p;
    return *this;
  }
};

struct noncopyable_reference_sentinel {
  int* p{};

  explicit noncopyable_reference_sentinel(int* ptr = nullptr) noexcept
      : p{ptr} {}
  noncopyable_reference_sentinel(
      noncopyable_reference_sentinel const&) = delete;
  noncopyable_reference_sentinel& operator=(
      noncopyable_reference_sentinel const&) = delete;
  noncopyable_reference_sentinel(noncopyable_reference_sentinel&&) = delete;
  noncopyable_reference_sentinel& operator=(
      noncopyable_reference_sentinel&&) = delete;
};

bool operator==(reference_sentinel_iter it,
                noncopyable_reference_sentinel const& last) noexcept {
  return it.p == last.p;
}

bool operator!=(reference_sentinel_iter,
                noncopyable_reference_sentinel const&) noexcept = delete;

struct reference_sentinel_range {
  int* first{};
  noncopyable_reference_sentinel last;

  reference_sentinel_range(int* f, int* l) noexcept : first{f}, last{l} {}

  reference_sentinel_iter begin() noexcept { return {first}; }
  noncopyable_reference_sentinel& end() noexcept { return last; }
};

template <class T>
struct counted_iter {
  T* p{};

  T& operator*() const noexcept { return *p; }

  counted_iter& operator++() noexcept {
    ++p;
    return *this;
  }

  friend bool operator==(counted_iter a, counted_iter b) noexcept {
    return a.p == b.p;
  }

  friend ogi::ptrdiff_t operator-(counted_iter a,
                                  counted_iter b) noexcept {
    return a.p - b.p;
  }
};

template <class T>
struct counted_range {
  T* first{};
  T* last{};

  counted_iter<T> begin() noexcept { return {first}; }
  counted_iter<T> end() noexcept { return {last}; }
};

template <class T>
struct const_counted_iter {
  T const* p{};

  T const& operator*() const noexcept { return *p; }

  const_counted_iter& operator++() noexcept {
    ++p;
    return *this;
  }

  friend bool operator==(const_counted_iter a,
                         const_counted_iter b) noexcept {
    return a.p == b.p;
  }

  friend ogi::ptrdiff_t operator-(const_counted_iter a,
                                  const_counted_iter b) noexcept {
    return a.p - b.p;
  }
};

template <class T>
struct const_counted_range {
  T const* first{};
  T const* last{};

  const_counted_iter<T> begin() noexcept { return {first}; }
  const_counted_iter<T> end() noexcept { return {last}; }
};

struct move_only_value {
  int value{};
  bool moved_from{false};

  move_only_value() noexcept = default;
  explicit move_only_value(int v) noexcept : value{v} {}

  move_only_value(move_only_value const&) = delete;
  move_only_value& operator=(move_only_value const&) = delete;

  move_only_value(move_only_value&& o) noexcept : value{o.value} {
    o.value = -1;
    o.moved_from = true;
  }
};

struct copy_move_counted {
  int value{};

  static inline int copies = 0;
  static inline int moves = 0;

  copy_move_counted() noexcept = default;
  explicit copy_move_counted(int v) noexcept : value{v} {}

  copy_move_counted(copy_move_counted const& o) noexcept : value{o.value} {
    ++copies;
  }

  copy_move_counted(copy_move_counted&& o) noexcept : value{o.value} {
    ++moves;
    o.value = -1;
  }

  static void reset() noexcept {
    copies = 0;
    moves = 0;
  }
};

struct tracked_copy {
  int value{};

  static inline int copies = 0;
  static inline int destructors = 0;

  tracked_copy() noexcept = default;
  explicit tracked_copy(int v) noexcept : value{v} {}

  tracked_copy(tracked_copy const& o) noexcept : value{o.value} { ++copies; }
  tracked_copy(tracked_copy&& o) noexcept : value{o.value} { ++copies; }

  ~tracked_copy() noexcept { ++destructors; }

  static void reset() noexcept {
    copies = 0;
    destructors = 0;
  }
};

struct throwing_copy_error {};

struct throwing_copy {
  int value{};

  static inline int copies = 0;
  static inline int throw_on_copy = 0;

  throwing_copy() noexcept = default;
  explicit throwing_copy(int v) noexcept : value{v} {}
  throwing_copy(throwing_copy&& o) noexcept : value{o.value} {}

  throwing_copy(throwing_copy const& o) : value{o.value} {
    ++copies;
    if (throw_on_copy > 0 && copies == throw_on_copy)
      throw throwing_copy_error{};
  }

  ~throwing_copy() noexcept = default;

  static void reset() noexcept {
    copies = 0;
    throw_on_copy = 0;
  }
};

struct odd_payload {
  ogi::uint8_t bytes[3];
};

struct large_payload {
  ogi::uint32_t id{};
  ogi::byte padding[64 - sizeof(ogi::uint32_t)]{};
};

struct alignas(8) asan_payload {
  ogi::uint64_t value{};
};

static odd_payload make_odd(ogi::size_t i) noexcept {
  return odd_payload{{static_cast<ogi::uint8_t>(i & 0xff),
                      static_cast<ogi::uint8_t>((i >> 8) & 0xff),
                      static_cast<ogi::uint8_t>((i * 17) & 0xff)}};
}

static bool same_odd(odd_payload const& a,
                     odd_payload const& b) noexcept {
  return a.bytes[0] == b.bytes[0] && a.bytes[1] == b.bytes[1] &&
         a.bytes[2] == b.bytes[2];
}

static large_payload make_large(ogi::uint32_t id) noexcept {
  large_payload p{};
  p.id = id;
  return p;
}

template <ogi::size_t Max>
struct int_reference_model {
  int values[Max]{};
  ogi::size_t size{};

  void insert(ogi::size_t pos, int const* src, ogi::size_t count) noexcept {
    CHECK(pos <= size);
    CHECK(size + count <= Max);
    for (ogi::size_t i = size; i > pos; --i)
      values[i + count - 1] = values[i - 1];
    for (ogi::size_t i = 0; i < count; ++i) values[pos + i] = src[i];
    size += count;
  }

  void erase(ogi::size_t pos) noexcept {
    CHECK(pos < size);
    for (ogi::size_t i = pos + 1; i < size; ++i)
      values[i - 1] = values[i];
    --size;
  }
};

template <class Chain>
static void check_int_values(Chain& c, int const* expected,
                             ogi::size_t count) {
  CHECK(c.size() == count);
  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it) {
    CHECK(i < count);
    CHECK(*it == expected[i]);
    ++i;
  }
  CHECK(i == count);
}

template <class Chain, class V>
static void append_separate_tail_piece(Chain& c, V&& v) {
  // These boundary tests need two adjacent pieces while preserving the
  // predecessor's physical append capacity.  push_back may now use that
  // capacity directly, so force a positional end insertion instead.
  c.emplace_at(c.size(), ogi::forward<V>(v));
}

template <class Chain, ogi::size_t Max>
static void check_int_model(Chain& c,
                            int_reference_model<Max> const& model) {
  check_int_values(c, model.values, model.size);
  if (model.size > 0) {
    CHECK(c.at(0) == model.values[0]);
    CHECK(c.at(model.size / 2) == model.values[model.size / 2]);
    CHECK(c.at(model.size - 1) == model.values[model.size - 1]);
  }
  CHECK(c.debug_verify_heap());
  CHECK(c.debug_all_blocks_representable());
}

template <class Fn>
static bool child_traps(Fn fn) noexcept {
  pid_t pid = fork();
  if (pid < 0) {
    CHECK(false && "fork failed");
    return false;
  }

  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  if (waitpid(pid, &status, 0) != pid) {
    CHECK(false && "waitpid failed");
    return false;
  }

  return WIFSIGNALED(status) ||
         (WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

static_assert(ogi::Range<sentinel_only_range>);
static_assert(ogi::Range<reference_sentinel_range>);
static_assert(!ogi::SizedRange<reference_sentinel_range>);

static_assert(ogi::Range<ogi::span<const int>>);
static_assert(ogi::SizedRange<ogi::span<const int>>);
static_assert(ogi::Range<ogi::span<int>>);
static_assert(ogi::SizedRange<ogi::span<int>>);
static_assert(ogi::Range<ogi::range<int*, int*>>);
static_assert(ogi::SizedRange<ogi::range<int*, int*>>);
static_assert(ogi::Range<stride_range>);
static_assert(ogi::SizedRange<stride_range>);
static_assert(ogi::Range<negative_count_range>);
static_assert(ogi::SizedRange<negative_count_range>);
static_assert(ogi::Range<copy_only_range>);
static_assert(ogi::SizedRange<copy_only_range>);
static_assert(ogi::Range<counted_range<move_only_value>>);
static_assert(ogi::SizedRange<counted_range<move_only_value>>);
static_assert(ogi::Range<const_counted_range<copy_move_counted>>);
static_assert(ogi::SizedRange<const_counted_range<copy_move_counted>>);

static void test_detached_contiguous_run_splits() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t chunk_cap = chain_t::debug_max_fresh_dense_piece_elems();
  constexpr ogi::size_t count = chunk_cap + 1;

  test_env<> env;
  chain_t c{env.ca};
  ogi::array<int, count> values{};
  for (ogi::size_t i = 0; i < count; ++i)
    values[i] = static_cast<int>(i + 10);

  auto summary = c.debug_build_destroy_dense_run(values.data(), count);

  CHECK(summary.elem_count == count);
  CHECK(summary.node_count == 2);
  CHECK(summary.block_count == 2);
  CHECK(summary.min_piece_count == 1);
  CHECK(summary.max_piece_count == chunk_cap);
  CHECK(summary.max_piece_count <= chain_t::debug_max_piece_elems());
  CHECK(summary.all_piece_counts_representable);

  CHECK(c.size() == 0);
  CHECK(c.debug_count_nodes() == 0);
  CHECK(c.debug_block_count() == 0);

  printf("  detached contiguous dense run split: ok\n");
}

static void test_detached_non_trivial_copy_destroy_balance() {
  using chain_t = ogi::chain<tracked_copy, CA>;
  constexpr ogi::size_t count = 17;

  test_env<> env;
  chain_t c{env.ca};
  ogi::array<tracked_copy, count> values{};
  for (ogi::size_t i = 0; i < count; ++i)
    values[i].value = static_cast<int>(i);

  tracked_copy::reset();
  auto summary = c.debug_build_destroy_dense_run(values.data(), count);

  CHECK(summary.elem_count == count);
  CHECK(summary.node_count == 1);
  CHECK(summary.block_count == 1);
  CHECK(summary.all_piece_counts_representable);
  CHECK(tracked_copy::copies == static_cast<int>(count));
  CHECK(tracked_copy::destructors == static_cast<int>(count));
  CHECK(c.debug_block_count() == 0);

  printf("  detached non-trivial dense run cleanup: ok\n");
}

static void test_detached_sized_range_run() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t count = 9;

  test_env<> env;
  chain_t c{env.ca};
  ogi::array<int, count * 2> storage{};
  for (ogi::size_t i = 0; i < count * 2; ++i)
    storage[i] = static_cast<int>(100 + i);

  stride_range r{storage.data(), storage.data() + count * 2};
  auto summary = c.debug_build_destroy_dense_run_from_range(r);

  CHECK(summary.elem_count == count);
  CHECK(summary.node_count == 1);
  CHECK(summary.block_count == 1);
  CHECK(summary.min_piece_count == count);
  CHECK(summary.max_piece_count == count);
  CHECK(summary.all_piece_counts_representable);
  CHECK(c.size() == 0);
  CHECK(c.debug_count_nodes() == 0);
  CHECK(c.debug_block_count() == 0);

  printf("  detached sized-range dense run: ok\n");
}

static void test_pointer_insert_end_bulk() {
  using chain_t = ogi::chain<int, CA>;

  test_env<> env;
  chain_t c{env.ca};
  int values[] = {1, 2, 3, 4, 5};

  c.insert_range(c.end(), values, 5);

  check_int_values(c, values, 5);
  CHECK(c.debug_count_nodes() == 1);
  CHECK(c.back() == 5);

  printf("  pointer insert_range at end: ok\n");
}

static void test_const_span_insert_begin_preserves_stable_pointers() {
  using chain_t = ogi::chain<int, CA>;

  test_env<> env;
  chain_t c{env.ca};
  int base[] = {10, 20, 30};
  c.append_range(base, 3);
  int* old_first = c.begin().stable_ptr();
  int* old_last = c.iter_at(2).stable_ptr();

  int inserted[] = {1, 2, 3};
  ogi::span<const int> src{inserted, 3};
  c.insert_range(c.begin(), src);

  int expected[] = {1, 2, 3, 10, 20, 30};
  check_int_values(c, expected, 6);
  CHECK(*old_first == 10);
  CHECK(*old_last == 30);
  CHECK(c.debug_count_nodes() == 2);

  printf("  span<const T> insert_range at begin: ok\n");
}

static void test_begin_insert_splices_multi_block_run() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t count =
      chain_t::debug_max_fresh_dense_piece_elems() + 1;

  test_env<> env;
  chain_t c{env.ca};
  c.push_back(42);
  int* old_value = c.begin().stable_ptr();

  ogi::array<int, count> inserted{};
  for (ogi::size_t i = 0; i < count; ++i)
    inserted[i] = static_cast<int>(1000 + i);

  c.insert_range(c.begin(), inserted.data(), count);

  CHECK(c.size() == count + 1);
  CHECK(c.debug_count_nodes() == 3);
  CHECK(*old_value == 42);
  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    if (i < count)
      CHECK(*it == static_cast<int>(1000 + i));
    else
      CHECK(*it == 42);
  }
  CHECK(i == count + 1);

  printf("  begin insert_range splices multi-block run: ok\n");
}

static void test_boundary_insert_splices_one_run_without_split() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t cap = chain_t::debug_max_piece_elems();
  constexpr ogi::size_t base_count = cap + 3;

  test_env<> env;
  chain_t c{env.ca};
  ogi::array<int, base_count> base{};
  for (ogi::size_t i = 0; i < base_count; ++i)
    base[i] = static_cast<int>(i);
  c.append_range(base.data(), base_count);
  CHECK(c.debug_count_nodes() == 2);

  auto pos = c.iter_at(cap);
  CHECK(c.tree_valid());
  auto before_nodes = c.debug_count_nodes();
  int inserted[] = {1000, 1001, 1002};
  c.insert_range(pos, inserted, 3);

  CHECK(!c.tree_valid());
  CHECK(c.size() == base_count + 3);
  CHECK(c.debug_count_nodes() == before_nodes + 1);

  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    if (i < cap) {
      CHECK(*it == static_cast<int>(i));
    } else if (i < cap + 3) {
      CHECK(*it == inserted[i - cap]);
    } else {
      CHECK(*it == static_cast<int>(i - 3));
    }
  }
  CHECK(i == base_count + 3);

  printf("  boundary insert_range splices one run: ok\n");
}

static void test_boundary_insert_extends_predecessor_when_it_fits() {
  using chain_t = ogi::chain<int, CA>;

  test_env<> env;
  chain_t c{env.ca};
  c.push_front(10);
  append_separate_tail_piece(c, 20);
  CHECK(c.debug_count_nodes() == 2);

  int inserted[] = {11, 12, 13};
  auto pos = c.iter_at(1);
  auto before_nodes = c.debug_count_nodes();
  c.insert_range(pos, inserted, 3);

  int expected[] = {10, 11, 12, 13, 20};
  check_int_values(c, expected, 5);
  CHECK(c.debug_count_nodes() == before_nodes);

  printf("  boundary insert_range extends predecessor: ok\n");
}

static void test_boundary_insert_exact_predecessor_capacity() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t max_values = chain_t::debug_max_piece_elems() + 1;

  test_env<> env;
  chain_t c{env.ca};
  c.push_front(10);
  append_separate_tail_piece(c, 20);

  auto pos = c.iter_at(1);
  auto capacity = c.debug_predecessor_appendable_capacity(pos);
  CHECK(capacity > 0);
  CHECK(capacity < max_values);

  ogi::array<int, max_values> inserted{};
  for (ogi::size_t i = 0; i < capacity; ++i)
    inserted[i] = static_cast<int>(100 + i);

  auto before_nodes = c.debug_count_nodes();
  c.insert_range(pos, inserted.data(), capacity);

  CHECK(c.debug_count_nodes() == before_nodes);
  CHECK(c.size() == capacity + 2);
  CHECK(c.front() == 10);
  CHECK(c.back() == 20);

  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    if (i == 0)
      CHECK(*it == 10);
    else if (i <= capacity)
      CHECK(*it == inserted[i - 1]);
    else
      CHECK(*it == 20);
  }
  CHECK(i == capacity + 2);

  printf("  boundary insert_range exact predecessor capacity: ok\n");
}

static void test_boundary_insert_predecessor_capacity_plus_one() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t max_values = chain_t::debug_max_piece_elems() + 1;

  test_env<> env;
  chain_t c{env.ca};
  c.push_front(10);
  append_separate_tail_piece(c, 20);

  auto pos = c.iter_at(1);
  auto capacity = c.debug_predecessor_appendable_capacity(pos);
  CHECK(capacity > 0);
  CHECK(capacity < max_values);

  ogi::array<int, max_values> inserted{};
  for (ogi::size_t i = 0; i < capacity + 1; ++i)
    inserted[i] = static_cast<int>(200 + i);

  auto before_nodes = c.debug_count_nodes();
  c.insert_range(pos, inserted.data(), capacity + 1);

  CHECK(c.debug_count_nodes() == before_nodes + 1);
  CHECK(c.size() == capacity + 3);
  CHECK(c.front() == 10);
  CHECK(c.back() == 20);

  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    if (i == 0)
      CHECK(*it == 10);
    else if (i <= capacity + 1)
      CHECK(*it == inserted[i - 1]);
    else
      CHECK(*it == 20);
  }
  CHECK(i == capacity + 3);

  printf("  boundary insert_range predecessor capacity + 1: ok\n");
}

static void test_boundary_prefix_rolls_back_if_suffix_copy_throws() {
  using chain_t = ogi::chain<throwing_copy, CA>;
  constexpr ogi::size_t max_values = chain_t::debug_max_piece_elems() + 1;

  test_env<> env;
  chain_t c{env.ca};

  throwing_copy a{10};
  throwing_copy b{20};
  throwing_copy::reset();
  c.push_front(a);
  append_separate_tail_piece(c, b);

  auto pos = c.iter_at(1);
  CHECK(c.tree_valid());
  auto capacity = c.debug_predecessor_appendable_capacity(pos);
  CHECK(capacity > 0);
  CHECK(capacity < max_values);

  ogi::array<throwing_copy, max_values> inserted{};
  for (ogi::size_t i = 0; i < capacity + 1; ++i)
    inserted[i].value = static_cast<int>(300 + i);

  throwing_copy::reset();
  throwing_copy::throw_on_copy = static_cast<int>(capacity + 1);

  bool threw = false;
  try {
    c.insert_range(pos, inserted.data(), capacity + 1);
  } catch (throwing_copy_error const&) {
    threw = true;
  }
  throwing_copy::throw_on_copy = 0;

  CHECK(threw);
  CHECK(c.size() == 2);
  CHECK(c.debug_count_nodes() == 2);
  CHECK(c.tree_valid());
  CHECK(c.front().value == 10);
  CHECK(c.back().value == 20);
  CHECK(c.debug_predecessor_appendable_capacity(pos) == capacity);

  printf("  boundary prefix rollback on suffix throw: ok\n");
}

static void test_self_overlap_policy_traps() {
  auto insert_overlaps = []() noexcept {
    test_env<> env;
    ogi::chain<int, CA> c{env.ca};
    int values[] = {1, 2, 3, 4};
    c.append_range(values, 4);
    int* src = c.begin().stable_ptr();
    c.insert_range(c.end(), src, 2);
  };

  auto append_overlaps = []() noexcept {
    test_env<> env;
    ogi::chain<int, CA> c{env.ca};
    int values[] = {1, 2, 3, 4};
    c.append_range(values, 4);
    int* src = c.begin().stable_ptr();
    c.append_range(src, 2);
  };

  CHECK(child_traps(insert_overlaps));
  CHECK(child_traps(append_overlaps));

  printf("  contiguous self-overlap policy traps: ok\n");
}

static void test_middle_insert_splits_destination_once() {
  using chain_t = ogi::chain<int, CA>;

  test_env<> env;
  chain_t c{env.ca};
  int base[] = {0, 1, 2, 3, 4, 5, 6, 7};
  c.append_range(base, 8);
  CHECK(c.debug_count_nodes() == 1);

  int* old_left = c.iter_at(1).stable_ptr();
  int* old_right = c.iter_at(5).stable_ptr();
  auto pos = c.iter_at(4);
  CHECK(c.tree_valid());

  int inserted[] = {100, 101, 102};
  c.insert_range(pos, inserted, 3);

  int expected[] = {0, 1, 2, 3, 100, 101, 102, 4, 5, 6, 7};
  check_int_values(c, expected, 11);
  CHECK(c.debug_count_nodes() == 3);
  CHECK(*old_left == 1);
  CHECK(*old_right == 5);
  CHECK(!c.tree_valid());
  CHECK(c.at(4) == 100);
  CHECK(c.tree_valid());

  printf("  middle insert_range splits once: ok\n");
}

static void test_end_insert_keeps_tail_growth_optimization() {
  using chain_t = ogi::chain<int, CA>;

  test_env<> env;
  chain_t c{env.ca};
  int base[] = {0, 1, 2, 3};
  c.append_range(base, 4);
  CHECK(c.at(0) == 0);
  CHECK(c.tree_valid());

  c.push_back(4);
  CHECK(c.tree_valid());

  int inserted[] = {5, 6, 7};
  c.insert_range(c.end(), inserted, 3);
  CHECK(c.tree_valid());

  int expected[] = {0, 1, 2, 3, 4, 5, 6, 7};
  check_int_values(c, expected, 8);
  CHECK(c.at(7) == 7);
  CHECK(c.tree_valid());

  printf("  end insert_range keeps tail growth: ok\n");
}

static void test_split_node_block_does_not_become_tail_block() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t cap = chain_t::debug_max_piece_elems();
  constexpr ogi::size_t base_count = cap + 5;

  test_env<> env;
  chain_t c{env.ca};
  ogi::array<int, base_count> base{};
  for (ogi::size_t i = 0; i < base_count; ++i)
    base[i] = static_cast<int>(i);
  c.append_range(base.data(), base_count);
  CHECK(c.debug_count_nodes() == 2);

  int* old_tail = c.iter_at(base_count - 1).stable_ptr();
  auto pos = c.iter_at(cap / 2);
  auto node_only_before = c.debug_node_only_block_count();
  int inserted[] = {777};
  c.insert_range(pos, inserted, 1);

  CHECK(c.debug_node_only_block_count() >= node_only_before + 1);
  CHECK(*old_tail == static_cast<int>(base_count - 1));

  auto nodes_before_push = c.debug_count_nodes();
  c.push_back(888);
  CHECK(c.debug_count_nodes() == nodes_before_push);
  CHECK(c.back() == 888);
  CHECK(*old_tail == static_cast<int>(base_count - 1));

  c.trim();
  CHECK(c.debug_all_blocks_representable());
  CHECK(*old_tail == static_cast<int>(base_count - 1));

  printf("  split node block does not become tail block: ok\n");
}

static void test_sized_non_contiguous_insert_bulk() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t inserted_count =
      chain_t::debug_max_fresh_dense_piece_elems() + 1;
  constexpr ogi::size_t base_count = 6;

  test_env<> env;
  chain_t c{env.ca};
  int base[] = {0, 1, 2, 3, 4, 5};
  c.append_range(base, base_count);
  CHECK(c.debug_count_nodes() == 1);

  ogi::array<int, inserted_count * 2> storage{};
  for (ogi::size_t i = 0; i < inserted_count; ++i) {
    storage[i * 2] = static_cast<int>(1000 + i);
    storage[i * 2 + 1] = -1;
  }

  stride_range r{storage.data(), storage.data() + inserted_count * 2};
  c.insert_range(c.iter_at(3), r);

  CHECK(c.size() == base_count + inserted_count);
  CHECK(c.debug_count_nodes() == 4);

  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    if (i < 3) {
      CHECK(*it == static_cast<int>(i));
    } else if (i < 3 + inserted_count) {
      CHECK(*it == static_cast<int>(1000 + (i - 3)));
    } else {
      CHECK(*it == static_cast<int>(i - inserted_count));
    }
  }
  CHECK(i == base_count + inserted_count);

  printf("  sized non-contiguous insert_range bulk: ok\n");
}

static void test_mutable_sized_range_moves_move_only() {
  using chain_t = ogi::chain<move_only_value, CA>;
  constexpr ogi::size_t count = 5;

  test_env<> env;
  chain_t c{env.ca};
  ogi::array<move_only_value, count> storage{};
  for (ogi::size_t i = 0; i < count; ++i)
    storage[i].value = static_cast<int>(10 + i);

  counted_range<move_only_value> r{storage.data(), storage.data() + count};
  c.insert_range(c.end(), r);

  CHECK(c.size() == count);
  CHECK(c.debug_count_nodes() == 1);

  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    CHECK(it->value == static_cast<int>(10 + i));
    CHECK(storage[i].moved_from);
  }
  CHECK(i == count);

  printf("  mutable sized range moves move-only values: ok\n");
}

static void test_const_sized_range_copies() {
  using chain_t = ogi::chain<copy_move_counted, CA>;
  constexpr ogi::size_t count = 4;

  test_env<> env;
  chain_t c{env.ca};
  ogi::array<copy_move_counted, count> storage{};
  for (ogi::size_t i = 0; i < count; ++i)
    storage[i].value = static_cast<int>(30 + i);

  const_counted_range<copy_move_counted> r{storage.data(),
                                           storage.data() + count};
  copy_move_counted::reset();
  c.insert_range(c.end(), r);

  CHECK(c.size() == count);
  CHECK(copy_move_counted::copies == static_cast<int>(count));
  CHECK(copy_move_counted::moves == 0);

  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i)
    CHECK(it->value == static_cast<int>(30 + i));
  CHECK(i == count);

  printf("  const sized range copies: ok\n");
}

static void test_copy_only_sized_iterator_bulk() {
  test_env<> env;
  ogi::chain<int, CA> c{env.ca};
  int base[] = {0, 1, 2, 3};
  c.append_range(base, 4);

  int middle[] = {10, 11, 12};
  copy_only_range r{middle, middle + 3};
  c.insert_range(c.iter_at(2), r);

  int tail[] = {20, 21};
  copy_only_range tail_r{tail, tail + 2};
  c.insert_range(c.end(), tail_r);

  int expected[] = {0, 1, 10, 11, 12, 2, 3, 20, 21};
  check_int_values(c, expected, 9);

  printf("  copy-only sized iterator insert_range bulk: ok\n");
}

static void test_sentinel_only_unsized_range_fallback() {
  test_env<> env;
  ogi::chain<int, CA> c{env.ca};
  int values[] = {7, 8, 9};
  sentinel_only_range r{values, values + 3};

  c.insert_range(c.end(), r);

  check_int_values(c, values, 3);
  printf("  sentinel-only unsized insert_range fallback: ok\n");
}

static void test_reference_sentinel_unsized_range_fallback() {
  test_env<> env;
  ogi::chain<int, CA> c{env.ca};
  int values[] = {17, 18, 19};
  reference_sentinel_range r{values, values + 3};

  c.insert_range(c.end(), r);

  check_int_values(c, values, 3);
  printf("  reference-sentinel unsized insert_range fallback: ok\n");
}

static void test_negative_sized_range_falls_back_scalar() {
  test_env<> env;
  ogi::chain<int, CA> c{env.ca};
  int values[] = {4, 5, 6};
  negative_count_range r{values, values + 3};

  c.insert_range(c.end(), r);

  check_int_values(c, values, 3);
  printf("  unsafe sized range falls back to scalar: ok\n");
}

static void test_empty_ranges_are_noops() {
  test_env<> env;
  ogi::chain<int, CA> c{env.ca};
  int base[] = {1, 2, 3};
  c.append_range(base, 3);
  CHECK(c.at(0) == 1);
  CHECK(c.tree_valid());

  auto size_before = c.size();
  auto nodes_before = c.debug_count_nodes();
  auto blocks_before = c.debug_block_count();

  int empty[] = {0};
  stride_range sized_empty{empty, empty};
  c.insert_range(c.begin(), sized_empty);
  CHECK(c.size() == size_before);
  CHECK(c.debug_count_nodes() == nodes_before);
  CHECK(c.debug_block_count() == blocks_before);
  CHECK(c.tree_valid());

  sentinel_only_range unsized_empty{empty, empty};
  c.insert_range(c.begin(), unsized_empty);
  CHECK(c.size() == size_before);
  CHECK(c.debug_count_nodes() == nodes_before);
  CHECK(c.debug_block_count() == blocks_before);
  CHECK(c.tree_valid());

  printf("  empty sized and unsized ranges are no-ops: ok\n");
}

static void verify_middle_inserted_int_order(ogi::chain<int, CA>& c,
                                             ogi::size_t inserted_count) {
  constexpr ogi::size_t base_count = 8;
  constexpr ogi::size_t insert_pos = 4;
  CHECK(c.size() == base_count + inserted_count);

  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    if (i < insert_pos) {
      CHECK(*it == static_cast<int>(i));
    } else if (i < insert_pos + inserted_count) {
      CHECK(*it == static_cast<int>(100000 + (i - insert_pos)));
    } else {
      CHECK(*it == static_cast<int>(i - inserted_count));
    }
  }
  CHECK(i == base_count + inserted_count);
}

static void test_middle_insert_exact_max_piece_elems() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t count = chain_t::debug_max_piece_elems();
  constexpr ogi::size_t run_nodes =
      (count + chain_t::debug_max_fresh_dense_piece_elems() - 1) /
      chain_t::debug_max_fresh_dense_piece_elems();

  test_env<> env;
  chain_t c{env.ca};
  int base[] = {0, 1, 2, 3, 4, 5, 6, 7};
  c.append_range(base, 8);
  int* old_left = c.iter_at(1).stable_ptr();
  int* old_right = c.iter_at(6).stable_ptr();

  ogi::array<int, count> inserted{};
  for (ogi::size_t i = 0; i < count; ++i)
    inserted[i] = static_cast<int>(100000 + i);

  c.insert_range(c.iter_at(4), inserted.data(), count);

  verify_middle_inserted_int_order(c, count);
  CHECK(c.debug_count_nodes() == run_nodes + 2);
  CHECK(c.debug_all_blocks_representable());
  CHECK(*old_left == 1);
  CHECK(*old_right == 6);
  CHECK(c.at(4) == 100000);
  CHECK(c.debug_verify_heap());

  printf("  middle insert exactly max_piece_elems: ok\n");
}

static void test_middle_insert_max_piece_plus_one_splits_run() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t count = chain_t::debug_max_piece_elems() + 1;
  constexpr ogi::size_t run_nodes =
      (count + chain_t::debug_max_fresh_dense_piece_elems() - 1) /
      chain_t::debug_max_fresh_dense_piece_elems();
  static_assert(run_nodes >= 2);

  test_env<> env;
  chain_t c{env.ca};
  int base[] = {0, 1, 2, 3, 4, 5, 6, 7};
  c.append_range(base, 8);

  ogi::array<int, count> inserted{};
  for (ogi::size_t i = 0; i < count; ++i)
    inserted[i] = static_cast<int>(100000 + i);

  c.insert_range(c.iter_at(4), inserted.data(), count);

  verify_middle_inserted_int_order(c, count);
  CHECK(c.debug_count_nodes() == run_nodes + 2);
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.at(4 + count) == 4);
  CHECK(c.debug_verify_heap());

  printf("  middle insert max_piece_elems + 1 splits run: ok\n");
}

static void populate_multi_dense_middle_insert(ogi::chain<int, CA>& c,
                                               int*& old_left,
                                               int*& old_right) {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t count =
      chain_t::debug_max_fresh_dense_piece_elems() * 2 + 17;
  int base[] = {0, 1, 2, 3, 4, 5, 6, 7};
  c.append_range(base, 8);
  old_left = c.iter_at(1).stable_ptr();
  old_right = c.iter_at(6).stable_ptr();

  ogi::array<int, count> inserted{};
  for (ogi::size_t i = 0; i < count; ++i)
    inserted[i] = static_cast<int>(100000 + i);
  c.insert_range(c.iter_at(4), inserted.data(), count);
}

static void test_multi_dense_insert_then_trim() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t count =
      chain_t::debug_max_fresh_dense_piece_elems() * 2 + 17;
  constexpr ogi::size_t run_nodes =
      (count + chain_t::debug_max_fresh_dense_piece_elems() - 1) /
      chain_t::debug_max_fresh_dense_piece_elems();

  test_env<> env;
  chain_t c{env.ca};
  int* old_left = nullptr;
  int* old_right = nullptr;
  populate_multi_dense_middle_insert(c, old_left, old_right);
  CHECK(c.debug_count_nodes() == run_nodes + 2);

  c.trim();
  verify_middle_inserted_int_order(c, count);
  CHECK(c.debug_all_blocks_representable());
  CHECK(old_left && *old_left == 1);
  CHECK(old_right && *old_right == 6);
  CHECK(c.iter_at(1).stable_ptr() == old_left);
  CHECK(c.iter_at(6 + count).stable_ptr() == old_right);
  CHECK(env.ca.debug_validate_state());

  printf("  multi-block middle insert then trim: ok\n");
}

static void test_multi_dense_insert_then_consolidate() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t count =
      chain_t::debug_max_fresh_dense_piece_elems() * 2 + 17;
  constexpr ogi::size_t run_nodes =
      (count + chain_t::debug_max_fresh_dense_piece_elems() - 1) /
      chain_t::debug_max_fresh_dense_piece_elems();

  test_env<> env;
  chain_t c{env.ca};
  int* old_left = nullptr;
  int* old_right = nullptr;
  populate_multi_dense_middle_insert(c, old_left, old_right);

  c.consolidate();
  verify_middle_inserted_int_order(c, count);
  CHECK(c.debug_count_nodes() == run_nodes + 2);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.debug_all_blocks_representable());
  CHECK(old_left && *old_left == 1);
  CHECK(old_right && *old_right == 6);
  CHECK(c.iter_at(1).stable_ptr() == old_left);
  CHECK(c.iter_at(6 + count).stable_ptr() == old_right);
  CHECK(env.ca.debug_validate_state());

  printf("  multi-block middle insert then consolidate: ok\n");
}

static void test_multi_dense_insert_then_linearize() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t count =
      chain_t::debug_max_fresh_dense_piece_elems() * 2 + 17;
  constexpr ogi::size_t final_size = 8 + count;
  constexpr ogi::size_t expected_nodes =
      (final_size + chain_t::debug_max_fresh_dense_piece_elems() - 1) /
      chain_t::debug_max_fresh_dense_piece_elems();

  test_env<> env;
  chain_t c{env.ca};
  int* old_left = nullptr;
  int* old_right = nullptr;
  populate_multi_dense_middle_insert(c, old_left, old_right);
  (void)old_left;
  (void)old_right;

  c.linearize();
  verify_middle_inserted_int_order(c, count);
  CHECK(c.debug_count_nodes() == expected_nodes);
  CHECK(c.debug_block_count() == expected_nodes);
  CHECK(c.tree_valid());
  CHECK(c.debug_verify_heap());
  CHECK(c.debug_all_blocks_representable());
  CHECK(env.ca.debug_validate_state());

  printf("  multi-block middle insert then linearize: ok\n");
}

static void verify_large_ids(ogi::chain<large_payload, CA>& c,
                             ogi::uint32_t const* expected,
                             ogi::size_t count) {
  CHECK(c.size() == count);
  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    CHECK(i < count);
    CHECK(it->id == expected[i]);
  }
  CHECK(i == count);
}

static void test_large_erase_holes_then_bulk_insert_destroy_clean() {
  using chain_t = ogi::chain<large_payload, CA>;
  constexpr ogi::size_t base_count = chain_t::debug_max_piece_elems() + 8;
  constexpr ogi::size_t insert_count = 3;

  test_env<> env;
  {
    chain_t c{env.ca};
    ogi::array<large_payload, base_count> values{};
    ogi::array<ogi::uint32_t, base_count + insert_count> expected{};
    ogi::size_t expected_count = base_count;
    for (ogi::size_t i = 0; i < base_count; ++i) {
      values[i] = make_large(static_cast<ogi::uint32_t>(i));
      expected[i] = static_cast<ogi::uint32_t>(i);
    }

    c.append_range(values.data(), base_count);

    auto erase_expected = [&](ogi::size_t pos) noexcept {
      CHECK(pos < expected_count);
      for (ogi::size_t i = pos + 1; i < expected_count; ++i)
        expected[i - 1] = expected[i];
      --expected_count;
    };

    c.erase(chain_t::const_iterator{c.iter_at(2)});
    erase_expected(2);
    c.erase(chain_t::const_iterator{c.iter_at(5)});
    erase_expected(5);
    CHECK(env.ca.debug_validate_state());

    large_payload inserted[insert_count] = {make_large(1000), make_large(1001),
                                            make_large(1002)};
    constexpr ogi::size_t insert_pos = 4;
    c.insert_range(c.iter_at(insert_pos), inserted, insert_count);
    for (ogi::size_t i = expected_count; i > insert_pos; --i)
      expected[i + insert_count - 1] = expected[i - 1];
    for (ogi::size_t i = 0; i < insert_count; ++i)
      expected[insert_pos + i] = inserted[i].id;
    expected_count += insert_count;

    verify_large_ids(c, expected.data(), expected_count);
    c.trim();
    CHECK(c.debug_all_blocks_representable());
    c.consolidate();
    CHECK(c.tree_valid());
    CHECK(c.debug_verify_heap());
    verify_large_ids(c, expected.data(), expected_count);
    CHECK(env.ca.debug_validate_state());
  }

  CHECK(env.ca.debug_validate_state());
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);

  printf("  bulk insert with returned erase holes destroys cleanly: ok\n");
}

static void test_odd_sized_middle_insert_boundaries() {
  using chain_t = ogi::chain<odd_payload, CA>;
  constexpr ogi::size_t count = chain_t::debug_max_piece_elems() + 1;
  constexpr ogi::size_t run_nodes =
      (count + chain_t::debug_max_fresh_dense_piece_elems() - 1) /
      chain_t::debug_max_fresh_dense_piece_elems();
  constexpr ogi::size_t base_count = 7;
  constexpr ogi::size_t insert_pos = 3;

  test_env<> env;
  chain_t c{env.ca};
  ogi::array<odd_payload, base_count> base{};
  for (ogi::size_t i = 0; i < base_count; ++i) base[i] = make_odd(i);
  c.append_range(base.data(), base_count);
  auto* old_first = c.iter_at(1).stable_ptr();

  ogi::array<odd_payload, count> inserted{};
  for (ogi::size_t i = 0; i < count; ++i)
    inserted[i] = make_odd(10000 + i);

  c.insert_range(c.iter_at(insert_pos), inserted.data(), count);
  CHECK(c.debug_count_nodes() == run_nodes + 2);

  auto verify = [&]() {
    CHECK(c.size() == base_count + count);
    for (ogi::size_t i = 0; i < c.size(); ++i) {
      if (i < insert_pos)
        CHECK(same_odd(c.at(i), make_odd(i)));
      else if (i < insert_pos + count)
        CHECK(same_odd(c.at(i), make_odd(10000 + (i - insert_pos))));
      else
        CHECK(same_odd(c.at(i), make_odd(i - count)));
    }
  };

  verify();
  CHECK(old_first && same_odd(*old_first, make_odd(1)));
  c.trim();
  verify();
  CHECK(c.iter_at(1).stable_ptr() == old_first);
  c.consolidate();
  verify();
  CHECK(c.iter_at(1).stable_ptr() == old_first);
  c.linearize();
  verify();
  CHECK(c.debug_all_blocks_representable());
  CHECK(c.debug_verify_heap());

  printf("  odd-sized middle insert boundaries: ok\n");
}

static void test_asan_inserted_bytes_and_erase_poisoning() {
  using chain_t = ogi::chain<asan_payload, CA>;

  test_env<> env;
  chain_t c{env.ca};
  asan_payload base[] = {{0}, {1}, {2}, {3}};
  c.append_range(base, 4);
  asan_payload inserted[] = {{100}, {101}, {102}};
  c.insert_range(c.iter_at(2), inserted, 3);

  asan_payload* inserted_ptr = c.iter_at(2).stable_ptr();
  CHECK(inserted_ptr->value == 100);
#ifdef OGI_ASAN
  for (ogi::size_t i = 0; i < sizeof(asan_payload); ++i) {
    auto* p = reinterpret_cast<unsigned char*>(inserted_ptr) + i;
    CHECK(!ogi::sanitizer::address_is_poisoned(p));
  }
#endif

  c.erase(chain_t::const_iterator{c.iter_at(2)});
#ifdef OGI_ASAN
  CHECK(ogi::sanitizer::range_is_poisoned(inserted_ptr,
                                          sizeof(asan_payload)));
#endif

  ogi::uint64_t expected[] = {0, 1, 101, 102, 2, 3};
  CHECK(c.size() == 6);
  ogi::size_t i = 0;
  for (auto it = c.begin(); it != c.end(); ++it, ++i) {
    CHECK(i < 6);
    CHECK(it->value == expected[i]);
  }
  CHECK(i == 6);
  CHECK(env.ca.debug_validate_state());

  printf("  ASan inserted/erased byte poisoning: ok\n");
}

static void test_randomized_bulk_insert_stress() {
  using chain_t = ogi::chain<int, CA>;
  constexpr ogi::size_t max_values = 4096;
  constexpr ogi::size_t steps = 240;

  test_env<> env;
  chain_t c{env.ca};
  int_reference_model<max_values> model{};

  ogi::uint32_t rng = 0x12345678u;
  auto next_rand = [&]() noexcept {
    rng = rng * 1664525u + 1013904223u;
    return rng;
  };

  int next_value = 1;
  int first = next_value++;
  c.push_back(first);
  model.insert(0, &first, 1);
  ogi::size_t saved_idx = 0;
  int saved_value = first;
  int* saved_ptr = c.begin().stable_ptr();

  auto fill_values = [&](int* out, ogi::size_t count) noexcept {
    for (ogi::size_t i = 0; i < count; ++i) out[i] = next_value++;
  };

  auto verify_saved = [&]() {
    CHECK(saved_idx < model.size);
    CHECK(model.values[saved_idx] == saved_value);
    CHECK(saved_ptr != nullptr);
    CHECK(*saved_ptr == saved_value);
  };

  auto bulk_insert = [&](ogi::size_t pos, ogi::size_t count) {
    int buf[64];
    fill_values(buf, count);
    c.insert_range(c.iter_at(pos), buf, count);
    model.insert(pos, buf, count);
    if (pos <= saved_idx) saved_idx += count;
  };

  for (ogi::size_t step = 0; step < steps; ++step) {
    auto op = next_rand() % 10;
    if (model.size + 64 >= max_values && op <= 4) op = 5;

    if (op == 0) {
      auto count = static_cast<ogi::size_t>(next_rand() % 31u) + 1;
      if (model.size + count <= max_values) {
        int buf[64];
        fill_values(buf, count);
        c.append_range(buf, count);
        model.insert(model.size, buf, count);
      }
    } else if (op == 1) {
      auto count = static_cast<ogi::size_t>(next_rand() % 23u) + 1;
      if (model.size + count <= max_values) bulk_insert(0, count);
    } else if (op == 2) {
      auto count = static_cast<ogi::size_t>(next_rand() % 29u) + 1;
      if (model.size + count <= max_values) {
        auto pos = static_cast<ogi::size_t>(next_rand()) % (model.size + 1);
        bulk_insert(pos, count);
      }
    } else if (op == 3) {
      auto count = static_cast<ogi::size_t>(next_rand() % 37u) + 1;
      if (model.size + count <= max_values) bulk_insert(model.size, count);
    } else if (op == 4) {
      if (model.size + 1 <= max_values) {
        int value = next_value++;
        auto pos = static_cast<ogi::size_t>(next_rand()) % (model.size + 1);
        c.emplace(c.iter_at(pos), value);
        model.insert(pos, &value, 1);
        if (pos <= saved_idx) ++saved_idx;
      }
    } else if (op == 5) {
      if (model.size > 1) {
        auto pos = static_cast<ogi::size_t>(next_rand()) % (model.size - 1);
        if (pos >= saved_idx) ++pos;
        c.erase(chain_t::const_iterator{c.iter_at(pos)});
        model.erase(pos);
        if (pos < saved_idx) --saved_idx;
      }
    } else if (op == 6) {
      auto* before = saved_ptr;
      c.trim();
      CHECK(c.iter_at(saved_idx).stable_ptr() == before);
    } else if (op == 7) {
      auto* before = saved_ptr;
      c.consolidate();
      CHECK(c.iter_at(saved_idx).stable_ptr() == before);
    } else if (op == 8) {
      c.linearize();
      saved_ptr = c.iter_at(saved_idx).stable_ptr();
    } else {
      auto pos = static_cast<ogi::size_t>(next_rand()) % model.size;
      CHECK(c.at(pos) == model.values[pos]);
    }

    verify_saved();
    if ((step % 17) == 0) check_int_model(c, model);
    if ((step % 31) == 0) CHECK(env.ca.debug_validate_state());
  }

  check_int_model(c, model);
  CHECK(c.iter_at(saved_idx).stable_ptr() == saved_ptr);
  CHECK(env.ca.debug_validate_state());
  c.release_storage();
  CHECK(env.ca.debug_validate_state());
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);

  printf("  randomized bulk insert stress: ok\n");
}

}  // namespace

int main() {
  test_detached_contiguous_run_splits();
  test_detached_non_trivial_copy_destroy_balance();
  test_detached_sized_range_run();
  test_pointer_insert_end_bulk();
  test_const_span_insert_begin_preserves_stable_pointers();
  test_begin_insert_splices_multi_block_run();
  test_boundary_insert_splices_one_run_without_split();
  test_boundary_insert_extends_predecessor_when_it_fits();
  test_boundary_insert_exact_predecessor_capacity();
  test_boundary_insert_predecessor_capacity_plus_one();
  test_boundary_prefix_rolls_back_if_suffix_copy_throws();
  test_self_overlap_policy_traps();
  test_middle_insert_splits_destination_once();
  test_end_insert_keeps_tail_growth_optimization();
  test_split_node_block_does_not_become_tail_block();
  test_sized_non_contiguous_insert_bulk();
  test_mutable_sized_range_moves_move_only();
  test_const_sized_range_copies();
  test_copy_only_sized_iterator_bulk();
  test_sentinel_only_unsized_range_fallback();
  test_reference_sentinel_unsized_range_fallback();
  test_negative_sized_range_falls_back_scalar();
  test_empty_ranges_are_noops();
  test_middle_insert_exact_max_piece_elems();
  test_middle_insert_max_piece_plus_one_splits_run();
  test_multi_dense_insert_then_trim();
  test_multi_dense_insert_then_consolidate();
  test_multi_dense_insert_then_linearize();
  test_large_erase_holes_then_bulk_insert_destroy_clean();
  test_odd_sized_middle_insert_boundaries();
  test_asan_inserted_bytes_and_erase_poisoning();
  test_randomized_bulk_insert_stress();
  printf("  insert_range contiguous/sized bulk smoke: ok\n");
  return ::ogi::test::report("test_chain_insert_range");
}
