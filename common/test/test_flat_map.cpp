#include <ogi/flat_map.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/test.hpp>

// Small page allocator for testing: 4 GiB region, 16 KiB pages.
using alloc_t = ogi::page_allocator<32, 14>;
using CA = ogi::chain_allocator<alloc_t>;

struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<CA> ca_meta;
  ogi::test::metadata_buffer<alloc_t> metadata;
  alloc_t alloc;
  CA ca;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        ca_meta{},
        metadata{},
        alloc{metadata.data(), region.as_span().data},
        ca{alloc, ca_meta.data()} {}
};

struct odd_key {
  ogi::uint8_t key;
  ogi::uint8_t pad[4];

  explicit odd_key(int v = 0) noexcept
      : key{static_cast<ogi::uint8_t>(v)}, pad{0, 0, 0, 0} {}

  friend bool operator==(odd_key a, odd_key b) noexcept {
    return a.key == b.key;
  }
  friend bool operator!=(odd_key a, odd_key b) noexcept { return !(a == b); }
  friend bool operator<(odd_key a, odd_key b) noexcept { return a.key < b.key; }
};

static_assert(sizeof(odd_key) == 5);

struct move_only_value {
  int value;
  bool moved_from;

  explicit move_only_value(int v = 0) noexcept : value{v}, moved_from{false} {}

  move_only_value(move_only_value const&) = delete;
  move_only_value& operator=(move_only_value const&) = delete;

  move_only_value(move_only_value&& o) noexcept
      : value{o.value}, moved_from{false} {
    o.moved_from = true;
  }

  move_only_value& operator=(move_only_value&&) = delete;
};

struct copy_move_value {
  static inline int copies{};
  static inline int moves{};

  int value;
  bool moved_from;

  explicit copy_move_value(int v = 0) noexcept : value{v}, moved_from{false} {}

  copy_move_value(copy_move_value const& o) noexcept
      : value{o.value}, moved_from{false} {
    ++copies;
  }

  copy_move_value(copy_move_value&& o) noexcept
      : value{o.value}, moved_from{false} {
    o.moved_from = true;
    ++moves;
  }

  copy_move_value& operator=(copy_move_value const&) = delete;
  copy_move_value& operator=(copy_move_value&&) = delete;

  static void reset() noexcept {
    copies = 0;
    moves = 0;
  }
};

struct nonassignable_key {
  int value;
  bool moved_from;

  explicit nonassignable_key(int v = 0) noexcept
      : value{v}, moved_from{false} {}

  nonassignable_key(nonassignable_key const& o) noexcept
      : value{o.value}, moved_from{false} {}
  nonassignable_key& operator=(nonassignable_key const&) = delete;

  nonassignable_key(nonassignable_key&& o) noexcept
      : value{o.value}, moved_from{false} {
    o.moved_from = true;
  }

  nonassignable_key& operator=(nonassignable_key&&) = delete;

  friend bool operator==(nonassignable_key const& a,
                         nonassignable_key const& b) noexcept {
    return a.value == b.value;
  }
  friend bool operator!=(nonassignable_key const& a,
                         nonassignable_key const& b) noexcept {
    return !(a == b);
  }
  friend bool operator<(nonassignable_key const& a,
                        nonassignable_key const& b) noexcept {
    return a.value < b.value;
  }
};

struct nonassignable_value {
  int value;
  bool moved_from;

  explicit nonassignable_value(int v = 0) noexcept
      : value{v}, moved_from{false} {}

  nonassignable_value(nonassignable_value const&) = delete;
  nonassignable_value& operator=(nonassignable_value const&) = delete;

  nonassignable_value(nonassignable_value&& o) noexcept
      : value{o.value}, moved_from{false} {
    o.moved_from = true;
  }

  nonassignable_value& operator=(nonassignable_value&&) = delete;
};

struct sentinel_int_iter {
  int* p;

  int& operator*() const noexcept { return *p; }
  sentinel_int_iter& operator++() noexcept {
    ++p;
    return *this;
  }
};

struct sentinel_int_end {
  int* p;
};

inline bool operator==(sentinel_int_iter it, sentinel_int_end last) noexcept {
  return it.p == last.p;
}

struct sentinel_int_range {
  int* first;
  int* last;

  sentinel_int_iter begin() noexcept { return {first}; }
  sentinel_int_end end() noexcept { return {last}; }
};

struct sized_int_iter {
  int* p;

  int& operator*() const noexcept { return *p; }
  sized_int_iter& operator++() noexcept {
    ++p;
    return *this;
  }
};

template <class Diff>
struct misleading_sized_int_end {
  int* p;
  Diff diff;
};

template <class Diff>
inline bool operator==(sized_int_iter it,
                       misleading_sized_int_end<Diff> last) noexcept {
  return it.p == last.p;
}

template <class Diff>
inline Diff operator-(misleading_sized_int_end<Diff> last,
                      sized_int_iter) noexcept {
  return last.diff;
}

template <class Diff>
struct misleading_sized_int_range {
  int* first;
  int* last;
  Diff diff;

  sized_int_iter begin() noexcept { return {first}; }
  misleading_sized_int_end<Diff> end() noexcept { return {last, diff}; }
};

// ── set mode (Key == Value) ─────────────────────────────────────────

static void test_empty() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  CHECK(s.empty());
  CHECK(s.size() == 0);
  CHECK(s.begin() == s.end());

  printf("  empty: ok\n");
}

static void test_insert_and_find() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  s.insert(42);
  s.insert(10);
  s.insert(99);

  CHECK(s.size() == 3);
  CHECK(s.contains(42));
  CHECK(s.contains(10));
  CHECK(s.contains(99));
  CHECK(!s.contains(0));
  CHECK(!s.contains(50));

  auto it = s.find(42);
  CHECK(it != s.end());
  CHECK(*it == 42);

  CHECK(s.find(50) == s.end());

  printf("  insert_and_find: ok\n");
}

static void test_sorted_order() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  s.insert(50);
  s.insert(10);
  s.insert(30);
  s.insert(20);
  s.insert(40);

  CHECK(s.size() == 5);

  int expected[] = {10, 20, 30, 40, 50};
  int i = 0;
  for (auto& v : s) {
    CHECK(v == expected[i]);
    ++i;
  }
  CHECK(i == 5);

  printf("  sorted_order: ok\n");
}

static void test_erase() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  s.insert(1);
  s.insert(2);
  s.insert(3);

  CHECK(s.erase(2));
  CHECK(s.size() == 2);
  CHECK(!s.contains(2));
  CHECK(s.contains(1));
  CHECK(s.contains(3));

  CHECK(!s.erase(2));
  CHECK(s.size() == 2);

  printf("  erase: ok\n");
}

static void test_contains() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  CHECK(!s.contains(1));

  s.insert(1);
  CHECK(s.contains(1));
  CHECK(!s.contains(2));

  s.erase(1);
  CHECK(!s.contains(1));

  printf("  contains: ok\n");
}

static void test_duplicate_key() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  s.insert(5);
  s.insert(5);
  s.insert(5);

  CHECK(s.size() == 1);
  CHECK(s.contains(5));

  printf("  duplicate_key: ok\n");
}

static void test_clear() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  for (int i = 0; i < 20; ++i) s.insert(i);
  CHECK(s.size() == 20);

  s.clear();
  CHECK(s.empty());
  CHECK(s.size() == 0);

  s.insert(42);
  CHECK(s.size() == 1);
  CHECK(s.contains(42));

  printf("  clear: ok\n");
}

static void test_lower_bound() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  s.insert(10);
  s.insert(20);
  s.insert(30);

  auto it = s.lower_bound(15);
  CHECK(it != s.end());
  CHECK(*it == 20);

  it = s.lower_bound(20);
  CHECK(it != s.end());
  CHECK(*it == 20);

  it = s.lower_bound(31);
  CHECK(it == s.end());

  printf("  lower_bound: ok\n");
}

static void test_front_back() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  s.insert(30);
  s.insert(10);
  s.insert(20);

  CHECK(s.front() == 10);
  CHECK(s.back() == 30);

  printf("  front_back: ok\n");
}

static void test_sorted_unique_set_build() {
  test_env env;
  int values[] = {1, 3, 5, 9};

  auto s = ogi::flat_set<int, CA>::from_sorted_unique(
      env.ca, ogi::span<const int>{values, 4});

  CHECK(s.size() == 4);
  CHECK(s.capacity() >= s.size());
  CHECK(s.contains(1));
  CHECK(s.contains(9));
  CHECK(!s.contains(4));

  int expected[] = {1, 3, 5, 9};
  int i = 0;
  for (auto v : s) {
    CHECK(v == expected[i]);
    ++i;
  }
  CHECK(i == 4);

  printf("  sorted_unique_set_build: ok\n");
}

static void test_sorted_build_empty_preserves_capacity() {
  test_env env;
  ogi::flat_set<int, CA> s{env.ca};
  int values[] = {2, 4, 6, 8};
  s.assign_sorted_unique(ogi::span<const int>{values, 4});
  auto cap = s.capacity();

  int dummy = 0;
  s.assign_sorted_unique(ogi::span<const int>{&dummy, 0});

  CHECK(s.empty());
  CHECK(s.capacity() == cap);

  printf("  sorted_build_empty_preserves_capacity: ok\n");
}

static void test_sorted_build_unsafe_sized_hints() {
  test_env env;
  int values[] = {1, 2, 3};

  ogi::flat_set<int, CA> fallback{env.ca};
  sentinel_int_range fallback_range{values, values + 3};
  fallback.assign_sorted_unique(fallback_range);
  auto fallback_capacity = fallback.capacity();

  ogi::flat_set<int, CA> negative{env.ca};
  misleading_sized_int_range<ogi::int64_t> neg_range{values, values + 3,
                                                     ogi::int64_t{-7}};
  negative.assign_sorted_unique(neg_range);
  CHECK(negative.size() == 3);
  CHECK(negative.capacity() == fallback_capacity);
  CHECK(negative.contains(1));
  CHECK(negative.contains(3));

  ogi::flat_set<int, CA> narrowing{env.ca};
  misleading_sized_int_range<ogi::uint64_t> narrow_range{
      values, values + 3, (ogi::uint64_t{1} << 32) + 1000};
  narrowing.assign_sorted_unique(narrow_range);
  CHECK(narrowing.size() == 3);
  CHECK(narrowing.capacity() == fallback_capacity);
  CHECK(narrowing.contains(2));

  ogi::flat_set<int, CA> byte_overflow{env.ca};
  constexpr auto too_many_ints = static_cast<ogi::uint32_t>(
      static_cast<ogi::uint32_t>(~ogi::uint32_t{0}) / sizeof(int) + 100);
  misleading_sized_int_range<ogi::uint32_t> byte_overflow_range{
      values, values + 3, too_many_ints};
  byte_overflow.assign_sorted_unique(byte_overflow_range);
  CHECK(byte_overflow.size() == 3);
  CHECK(byte_overflow.capacity() == fallback_capacity);
  CHECK(byte_overflow.contains(3));

  ogi::flat_set<int, CA> non_integral{env.ca};
  misleading_sized_int_range<double> double_range{values, values + 3, 3.5};
  non_integral.assign_sorted_unique(double_range);
  CHECK(non_integral.size() == 3);
  CHECK(non_integral.capacity() == fallback_capacity);
  CHECK(non_integral.contains(1));
  CHECK(non_integral.contains(2));
  CHECK(non_integral.contains(3));

  printf("  sorted_build_unsafe_sized_hints: ok\n");
}

static void test_sorted_build_sentinel_range() {
  test_env env;
  int values[] = {4, 6, 8};
  sentinel_int_range r{values, values + 3};

  auto s = ogi::flat_set<int, CA>::from_sorted_unique(env.ca, r);

  CHECK(s.size() == 3);
  CHECK(s.front() == 4);
  CHECK(s.back() == 8);
  CHECK(s.contains(6));

  printf("  sorted_build_sentinel_range: ok\n");
}

static void self_alias_pointer_range_child() {
  test_env env;
  ogi::flat_set<int, CA> s{env.ca};
  s.insert(1);
  s.insert(2);
  s.insert(3);

  auto r = ogi::range{s.begin(), s.end()};
  s.assign_sorted_unique(r);
  _exit(0);
}

static void test_sorted_build_rejects_self_pointer_range() {
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid < 0) return;
  if (pid == 0) self_alias_pointer_range_child();

  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0));

  printf("  sorted_build_rejects_self_pointer_range: ok\n");
}

static void test_unsorted_set_build() {
  test_env env;
  int values[] = {7, 1, 5, 3, 1, 9};

  auto s = ogi::flat_set<int, CA>::from_unsorted(
      env.ca, ogi::span<const int>{values, 6});

  CHECK(s.size() == 5);
  int expected[] = {1, 3, 5, 7, 9};
  int i = 0;
  for (auto v : s) {
    CHECK(v == expected[i]);
    ++i;
  }
  CHECK(i == 5);

  printf("  unsorted_set_build: ok\n");
}

static void test_unsorted_empty_preserves_capacity() {
  test_env env;
  ogi::flat_set<int, CA> s{env.ca};
  int values[] = {3, 1, 2};
  s.assign_unsorted(ogi::span<const int>{values, 3});
  auto cap = s.capacity();

  s.assign_unsorted(ogi::span<const int>{values, 0});

  CHECK(s.empty());
  CHECK(s.capacity() == cap);

  printf("  unsorted_empty_preserves_capacity: ok\n");
}

static void test_unsorted_set_descending_build() {
  test_env env;
  constexpr int n = 96;
  int values[n]{};
  for (int i = 0; i < n; ++i) values[i] = n - 1 - i;

  auto s = ogi::flat_set<int, CA>::from_unsorted(
      env.ca, ogi::span<const int>{values, n});

  CHECK(s.size() == static_cast<ogi::size_t>(n));
  int expected = 0;
  for (auto v : s) {
    CHECK(v == expected);
    ++expected;
  }
  CHECK(expected == n);

  printf("  unsorted_set_descending_build: ok\n");
}

static void test_unsorted_build_sentinel_range() {
  test_env env;
  int values[] = {8, 4, 6};
  sentinel_int_range r{values, values + 3};

  auto s = ogi::flat_set<int, CA>::from_unsorted(env.ca, r);

  CHECK(s.size() == 3);
  CHECK(s.front() == 4);
  CHECK(s.back() == 8);
  CHECK(s.contains(6));

  printf("  unsorted_build_sentinel_range: ok\n");
}

// ── map mode (Key != Value) ─────────────────────────────────────────

static void test_map_mode() {
  test_env env;
  ogi::flat_map<int, int*> m{env.ca};

  int a = 1, b = 2, c = 3;
  m.insert(30, &c);
  m.insert(10, &a);
  m.insert(20, &b);

  CHECK(m.size() == 3);

  auto it = m.find(10);
  CHECK(it != m.end());
  CHECK((*it).first == 10);
  CHECK((*it).second == &a);

  it = m.find(20);
  CHECK((*it).second == &b);

  // Sorted by key.
  it = m.begin();
  CHECK((*it).first == 10);
  ++it;
  CHECK((*it).first == 20);
  ++it;
  CHECK((*it).first == 30);

  printf("  map_mode: ok\n");
}

static void test_sorted_unique_map_build() {
  test_env env;
  ogi::pair<int, const char*> entries[] = {
      {1, "one"}, {3, "three"}, {7, "seven"}};

  auto m = ogi::flat_map<int, const char*, CA>::from_sorted_unique(
      env.ca, ogi::span<const ogi::pair<int, const char*>>{entries, 3});

  ogi::flat_map<int, const char*, CA> repeated{env.ca};
  for (auto const& e : entries) repeated.insert(e.first, e.second);

  CHECK(m == repeated);
  CHECK(m.size() == 3);
  CHECK((*m.find(1)).second == entries[0].second);
  CHECK((*m.find(7)).second == entries[2].second);

  printf("  sorted_unique_map_build: ok\n");
}

static void test_sorted_map_duplicates_keep_first() {
  test_env env;
  ogi::pair<int, const char*> entries[] = {
      {1, "first"}, {1, "second"}, {2, "two"}, {4, "four"}, {4, "late"}};

  ogi::flat_map<int, const char*, CA> m{env.ca};
  m.assign_sorted(ogi::span<const ogi::pair<int, const char*>>{entries, 5});

  ogi::flat_map<int, const char*, CA> repeated{env.ca};
  for (auto const& e : entries) repeated.insert(e.first, e.second);

  CHECK(m == repeated);
  CHECK(m.size() == 3);
  CHECK((*m.find(1)).second == entries[0].second);
  CHECK((*m.find(4)).second == entries[3].second);

  printf("  sorted_map_duplicates_keep_first: ok\n");
}

static void test_sorted_map_move_only_rvalue_source() {
  test_env env;
  ogi::pair<const int, move_only_value> entries[] = {
      {1, move_only_value{10}},
      {2, move_only_value{20}},
      {3, move_only_value{30}},
  };
  auto r = ogi::span<ogi::pair<const int, move_only_value>>{entries, 3};

  auto m = ogi::flat_map<int, move_only_value, CA>::from_sorted_unique(
      env.ca, ogi::move(r));

  CHECK(m.size() == 3);
  CHECK((*m.find(1)).second.value == 10);
  CHECK((*m.find(2)).second.value == 20);
  CHECK((*m.find(3)).second.value == 30);
  CHECK(entries[0].first == 1);
  CHECK(entries[0].second.moved_from);
  CHECK(entries[1].second.moved_from);
  CHECK(entries[2].second.moved_from);

  printf("  sorted_map_move_only_rvalue_source: ok\n");
}

static void test_unsorted_map_build_duplicates_keep_first() {
  test_env env;
  ogi::pair<int, const char*> entries[] = {{4, "four first"},
                                           {2, "two first"},
                                           {4, "four late"},
                                           {1, "one"},
                                           {2, "two late"}};

  auto m = ogi::flat_map<int, const char*, CA>::from_unsorted(
      env.ca, ogi::span<const ogi::pair<int, const char*>>{entries, 5});

  CHECK(m.size() == 3);
  int expected[] = {1, 2, 4};
  int i = 0;
  for (auto const& e : m) {
    CHECK(e.first == expected[i]);
    ++i;
  }
  CHECK(i == 3);
  CHECK((*m.find(4)).second == entries[0].second);
  CHECK((*m.find(2)).second == entries[1].second);

  printf("  unsorted_map_build_duplicates_keep_first: ok\n");
}

static void test_unsorted_map_move_only_rvalue_source() {
  test_env env;
  ogi::pair<int, move_only_value> entries[] = {
      {3, move_only_value{30}},
      {1, move_only_value{10}},
      {2, move_only_value{20}},
  };
  auto r = ogi::span<ogi::pair<int, move_only_value>>{entries, 3};

  auto m = ogi::flat_map<int, move_only_value, CA>::from_unsorted(env.ca,
                                                                  ogi::move(r));

  CHECK(m.size() == 3);
  CHECK((*m.find(1)).second.value == 10);
  CHECK((*m.find(2)).second.value == 20);
  CHECK((*m.find(3)).second.value == 30);
  CHECK(entries[0].second.moved_from);
  CHECK(entries[1].second.moved_from);
  CHECK(entries[2].second.moved_from);

  printf("  unsorted_map_move_only_rvalue_source: ok\n");
}

static void test_unsorted_map_lvalue_sources_copy() {
  test_env env;
  ogi::pair<int, copy_move_value> entries[] = {
      {3, copy_move_value{30}},
      {1, copy_move_value{10}},
      {2, copy_move_value{20}},
  };
  auto r = ogi::span<ogi::pair<int, copy_move_value>>{entries, 3};

  copy_move_value::reset();
  auto m = ogi::flat_map<int, copy_move_value, CA>::from_unsorted(env.ca, r);

  CHECK(m.size() == 3);
  CHECK((*m.find(1)).second.value == 10);
  CHECK((*m.find(2)).second.value == 20);
  CHECK((*m.find(3)).second.value == 30);
  CHECK(copy_move_value::copies >= 3);
  CHECK(!entries[0].second.moved_from);
  CHECK(!entries[1].second.moved_from);
  CHECK(!entries[2].second.moved_from);

  auto cr = ogi::span<const ogi::pair<int, copy_move_value>>{entries, 3};
  copy_move_value::reset();
  auto cm = ogi::flat_map<int, copy_move_value, CA>::from_unsorted(env.ca, cr);

  CHECK(cm.size() == 3);
  CHECK((*cm.find(1)).second.value == 10);
  CHECK((*cm.find(2)).second.value == 20);
  CHECK((*cm.find(3)).second.value == 30);
  CHECK(copy_move_value::copies >= 3);
  CHECK(!entries[0].second.moved_from);
  CHECK(!entries[1].second.moved_from);
  CHECK(!entries[2].second.moved_from);

  printf("  unsorted_map_lvalue_sources_copy: ok\n");
}

static void test_unsorted_map_descending_moves_linear_payloads() {
  test_env env;
  constexpr int n = 64;
  ogi::pair<int, copy_move_value> entries[n];
  for (int i = 0; i < n; ++i) {
    entries[i].first = n - 1 - i;
    entries[i].second.value = i;
  }
  auto r = ogi::span<ogi::pair<int, copy_move_value>>{entries, n};

  copy_move_value::reset();
  auto m = ogi::flat_map<int, copy_move_value, CA>::from_unsorted(env.ca,
                                                                  ogi::move(r));

  CHECK(m.size() == static_cast<ogi::size_t>(n));
  for (int i = 0; i < n; ++i) {
    auto it = m.find(i);
    CHECK(it != m.end());
    CHECK((*it).second.value == n - 1 - i);
    CHECK(entries[i].second.moved_from);
  }
  CHECK(copy_move_value::moves < n * 10);

  printf("  unsorted_map_descending_moves_linear_payloads: ok\n");
}

static void test_unsorted_map_const_key_moves_value() {
  test_env env;
  ogi::pair<const int, move_only_value> entries[] = {
      {3, move_only_value{30}},
      {1, move_only_value{10}},
      {2, move_only_value{20}},
  };
  auto r = ogi::span<ogi::pair<const int, move_only_value>>{entries, 3};

  auto m = ogi::flat_map<int, move_only_value, CA>::from_unsorted(env.ca,
                                                                  ogi::move(r));

  CHECK(m.size() == 3);
  CHECK((*m.find(1)).second.value == 10);
  CHECK((*m.find(2)).second.value == 20);
  CHECK((*m.find(3)).second.value == 30);
  CHECK(entries[0].first == 3);
  CHECK(entries[1].first == 1);
  CHECK(entries[2].first == 2);
  CHECK(entries[0].second.moved_from);
  CHECK(entries[1].second.moved_from);
  CHECK(entries[2].second.moved_from);

  printf("  unsorted_map_const_key_moves_value: ok\n");
}

static void test_unsorted_map_nonassignable_move_constructible() {
  test_env env;
  ogi::pair<nonassignable_key, nonassignable_value> entries[] = {
      {nonassignable_key{3}, nonassignable_value{30}},
      {nonassignable_key{1}, nonassignable_value{10}},
      {nonassignable_key{2}, nonassignable_value{20}},
      {nonassignable_key{2}, nonassignable_value{200}},
  };
  auto r =
      ogi::span<ogi::pair<nonassignable_key, nonassignable_value>>{entries, 4};

  auto m =
      ogi::flat_map<nonassignable_key, nonassignable_value, CA>::from_unsorted(
          env.ca, ogi::move(r));

  CHECK(m.size() == 3);
  auto one = m.find(nonassignable_key{1});
  auto two = m.find(nonassignable_key{2});
  auto three = m.find(nonassignable_key{3});
  CHECK(one != m.end());
  CHECK(two != m.end());
  CHECK(three != m.end());
  CHECK((*one).second.value == 10);
  CHECK((*two).second.value == 20);
  CHECK((*three).second.value == 30);
  CHECK(entries[0].first.moved_from);
  CHECK(entries[0].second.moved_from);
  CHECK(entries[1].first.moved_from);
  CHECK(entries[1].second.moved_from);
  CHECK(entries[2].first.moved_from);
  CHECK(entries[2].second.moved_from);
  CHECK(entries[3].first.moved_from);
  CHECK(entries[3].second.moved_from);

  printf("  unsorted_map_nonassignable_move_constructible: ok\n");
}

static void test_unsorted_scratch_storage_released() {
  test_env env;

  {
    ogi::pair<int, int> entries[160]{};
    for (int i = 0; i < 160; ++i) {
      entries[i].first = 159 - i;
      entries[i].second = i;
    }

    auto m = ogi::flat_map<int, int, CA>::from_unsorted(
        env.ca, ogi::span<const ogi::pair<int, int>>{entries, 160});
    CHECK(m.size() == 160);
    CHECK((*m.find(0)).second == 159);
    CHECK((*m.find(159)).second == 0);
  }

  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);

  printf("  unsorted_scratch_storage_released: ok\n");
}

// ── pointer keys (for incidence use) ────────────────────────────────

static void test_pointer_keys() {
  test_env env;
  ogi::flat_map<int*> s{env.ca};

  int vals[5] = {10, 20, 30, 40, 50};
  for (int i = 0; i < 5; ++i) s.insert(&vals[i]);

  CHECK(s.size() == 5);
  CHECK(s.contains(&vals[2]));
  CHECK(!s.contains(static_cast<int*>(nullptr)));

  s.erase(&vals[2]);
  CHECK(s.size() == 4);
  CHECK(!s.contains(&vals[2]));

  printf("  pointer_keys: ok\n");
}

// ── try_emplace ─────────────────────────────────────────────────────

static void test_try_emplace() {
  test_env env;
  ogi::flat_map<int, int*, CA> m{env.ca};

  int a = 10, b = 20;

  // First emplace creates entry.
  auto [it1, inserted1] = m.try_emplace(1, &a);
  CHECK(inserted1);
  CHECK((*it1).first == 1);
  CHECK((*it1).second == &a);
  CHECK(m.size() == 1);

  // Second emplace with same key returns existing, no overwrite.
  auto [it2, inserted2] = m.try_emplace(1, &b);
  CHECK(!inserted2);
  CHECK((*it2).second == &a);  // still points to a, not b
  CHECK(m.size() == 1);

  // Different key creates new entry.
  auto [it3, inserted3] = m.try_emplace(2, &b);
  CHECK(inserted3);
  CHECK((*it3).first == 2);
  CHECK((*it3).second == &b);
  CHECK(m.size() == 2);

  printf("  try_emplace: ok\n");
}

static void test_try_emplace_nested() {
  test_env env;

  // Nested flat_map: int → flat_set<int>.
  // This is the pattern used by the incidence indices.
  using inner_t = ogi::flat_set<int, CA>;
  using outer_t = ogi::flat_map<int, inner_t, CA>;

  outer_t outer{env.ca};

  // Insert key=1, constructing inner flat_map in-place.
  auto [it1, ins1] = outer.try_emplace(1, env.ca);
  CHECK(ins1);
  CHECK((*it1).first == 1);
  CHECK((*it1).second.empty());

  // Insert into the inner map.
  (*it1).second.insert(42);
  (*it1).second.insert(99);
  CHECK((*it1).second.size() == 2);
  CHECK((*it1).second.contains(42));

  // try_emplace same key returns existing inner map.
  auto [it2, ins2] = outer.try_emplace(1, env.ca);
  CHECK(!ins2);
  CHECK((*it2).second.size() == 2);
  CHECK((*it2).second.contains(42));

  // Different key creates new inner map.
  auto [it3, ins3] = outer.try_emplace(2, env.ca);
  CHECK(ins3);
  CHECK((*it3).second.empty());

  CHECK(outer.size() == 2);

  printf("  try_emplace_nested: ok\n");
}

// ── comparison operators ────────────────────────────────────────────

static void test_set_equality() {
  test_env env;
  ogi::flat_map<int> a{env.ca};
  ogi::flat_map<int> b{env.ca};

  // Empty sets are equal.
  CHECK(a == b);
  CHECK(!(a < b));

  a.insert(1);
  a.insert(2);
  a.insert(3);

  b.insert(1);
  b.insert(2);
  b.insert(3);

  CHECK(a == b);
  CHECK(!(a < b));
  CHECK(!(b < a));

  // Different size.
  b.insert(4);
  CHECK(!(a == b));
  CHECK(a < b);  // a is a prefix of b, so a < b

  printf("  set_equality: ok\n");
}

static void test_set_ordering() {
  test_env env;
  ogi::flat_map<int> a{env.ca};
  ogi::flat_map<int> b{env.ca};

  a.insert(1);
  a.insert(3);

  b.insert(1);
  b.insert(2);

  // {1, 3} vs {1, 2}: differs at second element, 2 < 3 so b < a.
  CHECK(!(a == b));
  CHECK(b < a);
  CHECK(!(a < b));

  printf("  set_ordering: ok\n");
}

// ── move semantics ──────────────────────────────────────────────────

static void test_move_construct() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  s.insert(1);
  s.insert(2);
  s.insert(3);

  auto s2 = ogi::move(s);

  CHECK(s2.size() == 3);
  CHECK(s2.contains(1));
  CHECK(s2.contains(2));
  CHECK(s2.contains(3));

  CHECK(s.empty());

  printf("  move_construct: ok\n");
}

static void test_move_assign() {
  test_env env;
  ogi::flat_map<int> s1{env.ca};
  ogi::flat_map<int> s2{env.ca};

  s1.insert(10);
  s1.insert(20);

  s2.insert(99);

  s2 = ogi::move(s1);

  CHECK(s2.size() == 2);
  CHECK(s2.contains(10));
  CHECK(s2.contains(20));
  CHECK(!s2.contains(99));

  CHECK(s1.empty());

  printf("  move_assign: ok\n");
}

// ── const iteration ─────────────────────────────────────────────────

static void test_const_iteration() {
  test_env env;
  ogi::flat_map<int> s{env.ca};

  s.insert(3);
  s.insert(1);
  s.insert(2);

  const auto& cs = s;
  ogi::size_t count = 0;
  int prev = 0;
  for (auto it = cs.cbegin(); it != cs.cend(); ++it) {
    CHECK(*it > prev);  // sorted order
    prev = *it;
    ++count;
  }
  CHECK(count == 3);

  printf("  const_iteration: ok\n");
}

static void test_class_sized_surplus_destruction() {
  test_env env;
  CHECK(CA::debug_slab_enabled());
  constexpr ogi::size_t slot = CA::debug_slab_class_size(0);

  {
    ogi::flat_set<odd_key, CA> s{env.ca};
    s.insert(odd_key{3});
    s.insert(odd_key{1});
    s.insert(odd_key{2});
    CHECK(s.size() == 3);
    CHECK(s.front() == odd_key{1});
    CHECK(s.back() == odd_key{3});
    CHECK(env.ca.debug_current_live_actual_bytes() == slot);
  }

  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  printf("  class_sized_surplus_destruction: ok\n");
}

static void test_planned_no_grow_and_unsorted_workspace() {
  test_env env;
  using set_t = ogi::flat_set<int, CA>;

  set_t full{env.ca};
  auto reserved = full.try_reserve(3);
  CHECK(reserved.has_value());
  auto fixed_capacity = full.capacity();
  for (ogi::size_t i = 0; i < fixed_capacity; ++i) {
    auto inserted = full.try_insert_no_grow(static_cast<int>(i));
    CHECK(inserted.has_value());
    CHECK(inserted->second);
  }
  auto* fixed_data = full.begin();
  auto rejected = full.try_insert_no_grow(-1);
  CHECK(!rejected.has_value());
  CHECK(rejected.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(full.size() == fixed_capacity);
  CHECK(full.capacity() == fixed_capacity);
  CHECK(full.begin() == fixed_data);
  auto duplicate = full.try_insert_no_grow(0);
  CHECK(duplicate.has_value());
  CHECK(!duplicate->second);

  set_t canonical{env.ca};
  CHECK(canonical.try_reserve(5).has_value());
  int source[]{4, 1, 3, 1, 2};
  auto required = set_t::unsorted_workspace_requirements(5);
  CHECK(required.has_value());
  alignas(64) ogi::byte scratch[256]{};
  CHECK(required->backing_bytes <= sizeof(scratch));
  auto workspace =
      ogi::borrowed_region<typename set_t::unsorted_workspace_tag>::try_make(
          scratch, required->backing_bytes, required->alignment);
  CHECK(workspace.has_value());
  auto built = canonical.try_assign_unsorted_no_grow(source, 5, *workspace);
  CHECK(built.has_value());
  CHECK(canonical.size() == 4);
  int expected[]{1, 2, 3, 4};
  ogi::size_t index = 0;
  for (auto value : canonical) CHECK(value == expected[index++]);

  auto old_capacity = canonical.capacity();
  int old_values[]{1, 2, 3, 4};
  int replacement[]{9, 8, 7, 6, 5};
  auto short_workspace =
      ogi::borrowed_region<typename set_t::unsorted_workspace_tag>::try_make(
          scratch, required->backing_bytes - 1, required->alignment);
  CHECK(short_workspace.has_value());
  auto short_result =
      canonical.try_assign_unsorted_no_grow(replacement, 5, *short_workspace);
  CHECK(!short_result.has_value());
  CHECK(short_result.error() == ogi::resource_errc::insufficient_bytes);
  CHECK(canonical.size() == 4);
  CHECK(canonical.capacity() == old_capacity);
  index = 0;
  for (auto value : canonical) CHECK(value == old_values[index++]);

  auto overlap_required = set_t::unsorted_workspace_requirements(1);
  CHECK(overlap_required.has_value());
  CHECK(overlap_required->backing_bytes <= canonical.capacity() * sizeof(int));
  auto overlapping_workspace =
      ogi::borrowed_region<typename set_t::unsorted_workspace_tag>::try_make(
          reinterpret_cast<ogi::byte*>(const_cast<int*>(canonical.begin())),
          overlap_required->backing_bytes, overlap_required->alignment);
  CHECK(overlapping_workspace.has_value());
  int one_value = 12;
  auto overlap = canonical.try_assign_unsorted_no_grow(&one_value, 1,
                                                       *overlapping_workspace);
  CHECK(!overlap.has_value());
  CHECK(overlap.error() == ogi::resource_errc::region_overlap);
  CHECK(canonical.size() == 4);
  index = 0;
  for (auto value : canonical) CHECK(value == old_values[index++]);

  int invalid_sorted[]{10, 8};
  auto invalid = canonical.try_assign_sorted_unique_no_grow(invalid_sorted, 2);
  CHECK(!invalid.has_value());
  CHECK(invalid.error() == ogi::resource_errc::policy_mismatch);
  CHECK(canonical.size() == 4);
  index = 0;
  for (auto value : canonical) CHECK(value == old_values[index++]);

  ogi::flat_map<int, int, CA> map{env.ca};
  CHECK(map.try_reserve(1).has_value());
  auto first = map.try_emplace_no_grow(7, 70);
  CHECK(first.has_value());
  CHECK(first->second);
  auto same = map.try_emplace_no_grow(7, 99);
  CHECK(same.has_value());
  CHECK(!same->second);
  CHECK((*same->first).second == 70);

  printf("  planned_no_grow_and_unsorted_workspace: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  printf("flat_map:\n");

  test_empty();
  test_insert_and_find();
  test_sorted_order();
  test_erase();
  test_contains();
  test_duplicate_key();
  test_clear();
  test_lower_bound();
  test_front_back();
  test_sorted_unique_set_build();
  test_sorted_build_empty_preserves_capacity();
  test_sorted_build_unsafe_sized_hints();
  test_sorted_build_sentinel_range();
  test_sorted_build_rejects_self_pointer_range();
  test_unsorted_set_build();
  test_unsorted_empty_preserves_capacity();
  test_unsorted_set_descending_build();
  test_unsorted_build_sentinel_range();
  test_map_mode();
  test_sorted_unique_map_build();
  test_sorted_map_duplicates_keep_first();
  test_sorted_map_move_only_rvalue_source();
  test_unsorted_map_build_duplicates_keep_first();
  test_unsorted_map_move_only_rvalue_source();
  test_unsorted_map_lvalue_sources_copy();
  test_unsorted_map_descending_moves_linear_payloads();
  test_unsorted_map_const_key_moves_value();
  test_unsorted_map_nonassignable_move_constructible();
  test_unsorted_scratch_storage_released();
  test_pointer_keys();
  test_try_emplace();
  test_try_emplace_nested();
  test_set_equality();
  test_set_ordering();
  test_move_construct();
  test_move_assign();
  test_const_iteration();
  test_class_sized_surplus_destruction();
  test_planned_no_grow_and_unsorted_workspace();

  return ::ogi::test::report("test_flat_map");
}
