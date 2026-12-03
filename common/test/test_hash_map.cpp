#include <ogi/hash_map.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

// Small page allocator for testing: 4 GiB region, 16 KiB pages.
using alloc_t = ogi::page_allocator<32, 14>;

struct test_env {
  ogi::mapped_region<32> region;
  char metadata[alloc_t::metadata_size];
  alloc_t alloc;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        metadata{},
        alloc{metadata, region.as_span().data} {}
};

using constrained_alloc_t = ogi::page_allocator<18, 12>;

struct constrained_test_env {
  ogi::mapped_region<18> region;
  ogi::test::metadata_buffer<constrained_alloc_t> metadata;
  constrained_alloc_t alloc;

  constrained_test_env() noexcept
      : region{ogi::size_t{1} << 18},
        metadata{},
        alloc{metadata.data(), region.as_span().data} {}
};

struct operation_hash_key {
  ogi::uint64_t value{};
  friend bool operator==(operation_hash_key lhs,
                         operation_hash_key rhs) noexcept {
    return lhs.value == rhs.value;
  }
};

struct low_bit_hash_key {
  ogi::uint64_t value{};
  friend bool operator==(low_bit_hash_key lhs, low_bit_hash_key rhs) noexcept {
    return lhs.value == rhs.value;
  }
};

struct wrap_probe_key {
  ogi::uint64_t identity{};
  ogi::uint64_t raw_hash{};
  friend bool operator==(wrap_probe_key lhs, wrap_probe_key rhs) noexcept {
    return lhs.identity == rhs.identity;
  }
};

static ogi::size_t operation_hash_calls = 0;
static ogi::size_t watched_operation_hash_calls = 0;
static ogi::uint64_t watched_operation_hash_value = ~ogi::uint64_t{0};

namespace ogi {

template <>
struct hash<::operation_hash_key> {
  uint64_t operator()(::operation_hash_key key) const noexcept {
    ++::operation_hash_calls;
    if (key.value == ::watched_operation_hash_value)
      ++::watched_operation_hash_calls;
    return detail::splitmix64(key.value);
  }
};

template <>
struct hash_is_avalanching<::operation_hash_key> {
  static constexpr bool value = true;
};

template <>
struct hash<::low_bit_hash_key> {
  uint64_t operator()(::low_bit_hash_key key) const noexcept {
    return key.value << 32;
  }
};

template <>
struct hash<::wrap_probe_key> {
  uint64_t operator()(::wrap_probe_key key) const noexcept {
    return key.raw_hash;
  }
};

template <>
struct hash_is_avalanching<::wrap_probe_key> {
  static constexpr bool value = true;
};

}  // namespace ogi

static void reset_operation_hash_counts(ogi::uint64_t watched) noexcept {
  operation_hash_calls = 0;
  watched_operation_hash_calls = 0;
  watched_operation_hash_value = watched;
}

// ── hash trait ──────────────────────────────────────────────────────

static void test_hash_trait() {
  // Verify splitmix64 is a bijection: distinct inputs give distinct outputs.
  auto h = [](ogi::uint64_t k) { return ogi::hash<ogi::uint64_t>{}(k); };

  CHECK(h(0) != h(1));
  CHECK(h(0) != h(2));
  CHECK(h(1) != h(2));
  CHECK(h(0xFFFFFFFFFFFFFFFFULL) != h(0));

  // Different inputs near each other should still differ.
  CHECK(h(100) != h(101));
  CHECK(h(1000) != h(1001));

  // uint32 hash delegates to uint64 hash.
  auto h32 = ogi::hash<ogi::uint32_t>{}(42u);
  auto h64 = ogi::hash<ogi::uint64_t>{}(42ULL);
  CHECK(h32 == h64);

  printf("  hash_trait: ok\n");
}

// ── Hashable concept ────────────────────────────────────────────────

static_assert(ogi::Hashable<ogi::uint64_t>);
static_assert(ogi::Hashable<ogi::uint32_t>);
static_assert(ogi::Hashable<ogi::uint16_t>);
static_assert(ogi::Hashable<int*>);

// Set-mode iterator yields const references (keys are immutable).
static_assert(
    ogi::is_const_v<ogi::remove_reference_t<
        decltype(*ogi::declval<ogi::hash_map<ogi::uint32_t>::iterator&>())>>);

// Map-mode iterator yields pair<const Key, Value> (key is immutable).
static_assert(
    ogi::is_const_v<decltype(ogi::declval<ogi::hash_map<
                                 ogi::uint64_t, ogi::uint32_t>::iterator&>()
                                 ->first)>);

// ── set mode (Key == Value) ─────────────────────────────────────────

static void test_empty() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  CHECK(s.empty());
  CHECK(s.size() == 0);
  CHECK(s.capacity() == 0);
  CHECK(s.begin() == s.end());

  printf("  empty: ok\n");
}

static void test_insert_and_find() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  auto [it1, ins1] = s.insert(42);
  CHECK(ins1);
  CHECK(*it1 == 42);

  auto [it2, ins2] = s.insert(10);
  CHECK(ins2);

  auto [it3, ins3] = s.insert(99);
  CHECK(ins3);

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

static void test_duplicate_key() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  auto [it1, ins1] = s.insert(5);
  CHECK(ins1);

  auto [it2, ins2] = s.insert(5);
  CHECK(!ins2);
  CHECK(*it2 == 5);

  auto [it3, ins3] = s.insert(5);
  CHECK(!ins3);

  CHECK(s.size() == 1);

  printf("  duplicate_key: ok\n");
}

static void test_erase() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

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

static void test_erase_and_reinsert() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  s.insert(10);
  s.insert(20);
  s.insert(30);

  CHECK(s.erase(20));
  CHECK(!s.contains(20));

  // Reinsert into tombstone.
  auto [it, ins] = s.insert(20);
  CHECK(ins);
  CHECK(s.contains(20));
  CHECK(s.size() == 3);

  printf("  erase_and_reinsert: ok\n");
}

static void test_contains() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  CHECK(!s.contains(1));

  s.insert(1);
  CHECK(s.contains(1));
  CHECK(!s.contains(2));

  s.erase(1);
  CHECK(!s.contains(1));

  printf("  contains: ok\n");
}

static void test_clear() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  for (ogi::uint32_t i = 0; i < 50; ++i) s.insert(i);
  CHECK(s.size() == 50);

  auto cap_before = s.capacity();
  s.clear();
  CHECK(s.empty());
  CHECK(s.size() == 0);
  CHECK(s.capacity() == cap_before);  // capacity preserved

  // Can reuse after clear.
  s.insert(42);
  CHECK(s.size() == 1);
  CHECK(s.contains(42));

  printf("  clear: ok\n");
}

static void test_iteration() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  ogi::uint32_t vals[] = {10, 20, 30, 40, 50};
  for (auto v : vals) s.insert(v);

  // Count entries and verify all are present.
  ogi::size_t count = 0;
  bool found[5] = {};
  for (auto& v : s) {
    for (int i = 0; i < 5; ++i) {
      if (v == vals[i]) found[i] = true;
    }
    ++count;
  }

  CHECK(count == 5);
  for (int i = 0; i < 5; ++i) CHECK(found[i]);

  printf("  iteration: ok\n");
}

static void test_const_iteration() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  s.insert(1);
  s.insert(2);
  s.insert(3);

  const auto& cs = s;
  ogi::size_t count = 0;
  for (auto it = cs.cbegin(); it != cs.cend(); ++it) ++count;
  CHECK(count == 3);

  auto cit = cs.find(2);
  CHECK(cit != cs.end());
  CHECK(*cit == 2);

  printf("  const_iteration: ok\n");
}

// ── growth / rehash ─────────────────────────────────────────────────

static void test_growth() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  // Insert enough to trigger multiple rehashes (initial cap = 16).
  for (ogi::uint32_t i = 0; i < 200; ++i) s.insert(i);

  CHECK(s.size() == 200);
  CHECK(s.capacity() >= 200);

  // Verify all entries survived rehash.
  for (ogi::uint32_t i = 0; i < 200; ++i) CHECK(s.contains(i));

  printf("  growth: ok\n");
}

static void test_reserve() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  s.reserve(100);
  CHECK(s.capacity() >= 100);
  CHECK(s.empty());

  auto cap = s.capacity();

  // Insert 100 entries — should not trigger any rehash.
  for (ogi::uint32_t i = 0; i < 100; ++i) s.insert(i);
  CHECK(s.capacity() == cap);
  CHECK(s.size() == 100);

  for (ogi::uint32_t i = 0; i < 100; ++i) CHECK(s.contains(i));

  printf("  reserve: ok\n");
}

static void test_tombstone_rehash() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  // Fill to just under threshold, then erase and reinsert many times
  // to accumulate tombstones that eventually trigger rehash.
  for (ogi::uint32_t i = 0; i < 10; ++i) s.insert(i);

  auto cap_before = s.capacity();

  // Repeatedly erase and insert new keys to build up tombstones.
  for (ogi::uint32_t round = 0; round < 20; ++round) {
    ogi::uint32_t base = 100 + round * 10;
    for (ogi::uint32_t i = 0; i < 10; ++i) {
      s.insert(base + i);
      CHECK(s.erase(base + i));
    }
  }

  // Original 10 entries should still be intact.
  CHECK(s.size() == 10);
  CHECK(s.capacity() == cap_before);
  for (ogi::uint32_t i = 0; i < 10; ++i) CHECK(s.contains(i));

  printf("  tombstone_rehash: ok\n");
}

static void test_one_prepared_hash_per_operation() {
  test_env env;
  ogi::hash_map<operation_hash_key> set{env.alloc};
  set.reserve(8);
  for (ogi::uint64_t i = 0; i < 8; ++i) set.insert({i});

  reset_operation_hash_counts(3);
  CHECK(set.contains({3}));
  CHECK(operation_hash_calls == 1 && watched_operation_hash_calls == 1);
  reset_operation_hash_counts(3);
  CHECK(set.find({3}) != set.end());
  CHECK(operation_hash_calls == 1 && watched_operation_hash_calls == 1);
  reset_operation_hash_counts(3);
  auto duplicate = set.try_insert({3});
  CHECK(duplicate.has_value() && !duplicate->second);
  CHECK(operation_hash_calls == 1 && watched_operation_hash_calls == 1);
  reset_operation_hash_counts(3);
  CHECK(set.erase({3}));
  CHECK(operation_hash_calls == 1 && watched_operation_hash_calls == 1);
  reset_operation_hash_counts(3);
  CHECK(!set.erase({3}));
  CHECK(operation_hash_calls == 1 && watched_operation_hash_calls == 1);

  ogi::hash_map<operation_hash_key> growing{env.alloc};
  for (ogi::uint64_t i = 0; i < 12; ++i) growing.insert({i});
  auto old_capacity = growing.capacity();
  reset_operation_hash_counts(1000);
  auto grown = growing.try_insert({1000});
  CHECK(grown.has_value() && grown->second);
  CHECK(growing.capacity() > old_capacity);
  CHECK(watched_operation_hash_calls == 1);

  ogi::hash_map<operation_hash_key> cleaning{env.alloc};
  cleaning.reserve(12);
  for (ogi::uint64_t i = 0; i < 12; ++i) cleaning.insert({i});
  for (ogi::uint64_t i = 0; i < 6; ++i) CHECK(cleaning.erase({i}));
  old_capacity = cleaning.capacity();
  reset_operation_hash_counts(2000);
  auto cleaned = cleaning.try_insert({2000});
  CHECK(cleaned.has_value() && cleaned->second);
  CHECK(cleaning.capacity() == old_capacity);
  CHECK(watched_operation_hash_calls == 1);
  printf("  one_prepared_hash_per_operation: ok\n");
}

static void test_low_bit_hash_scalar_finalization() {
  test_env env;
  constexpr ogi::size_t count = 2048;
  CHECK(ogi::hash<low_bit_hash_key>{}({7}) == (ogi::uint64_t{7} << 32));
  ogi::hash_map<low_bit_hash_key> set{env.alloc};
  set.reserve(count);
  set.debug_reset_probe_step_count();
  for (ogi::size_t i = 0; i < count; ++i) set.insert({i});
  CHECK(set.size() == count);
  CHECK(set.debug_probe_step_count() <= count * 8);
  for (ogi::size_t i = 0; i < count; ++i) CHECK(set.contains({i}));
  printf("  low_bit_hash_scalar_finalization: ok\n");
}

static void test_long_growth_series() {
  test_env env;
  ogi::hash_map<ogi::uint64_t> set{env.alloc};
  constexpr ogi::size_t count = 65536;
  ogi::size_t previous_capacity = 0;
  for (ogi::size_t i = 0; i < count; ++i) {
    set.insert(static_cast<ogi::uint64_t>(i));
    auto capacity = set.capacity();
    CHECK(capacity >= previous_capacity);
    CHECK((capacity & (capacity - 1)) == 0);
    if (previous_capacity != 0 && capacity != previous_capacity)
      CHECK(capacity == previous_capacity * 2);
    previous_capacity = capacity;
  }
  CHECK(set.size() == count);
  for (ogi::size_t i = 0; i < count; i += 97)
    CHECK(set.contains(static_cast<ogi::uint64_t>(i)));
  printf("  long_growth_series: ok\n");
}

static void test_probe_wrap_order() {
  test_env env;
  ogi::hash_map<wrap_probe_key> set{env.alloc};
  set.reserve(700);
  CHECK(set.capacity() == 1024);
  constexpr ogi::uint64_t home = 1020;
  for (ogi::uint64_t i = 0; i < 20; ++i) set.insert({i, home});

  for (ogi::uint64_t i = 0; i < 20; ++i) CHECK(set.contains({i, home}));
  set.debug_reset_probe_step_count();
  CHECK(set.contains({10, home}));
  CHECK(set.debug_probe_step_count() == 11);
  CHECK(set.erase({3, home}));
  set.debug_reset_probe_step_count();
  CHECK(set.contains({10, home}));
  CHECK(set.debug_probe_step_count() == 11);
  set.debug_reset_probe_step_count();
  CHECK(!set.contains({99, home}));
  CHECK(set.debug_probe_step_count() == 21);
  printf("  probe_wrap_order: ok\n");
}

// ── map mode (Key != Value) ─────────────────────────────────────────

static void test_map_insert() {
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  auto [it1, ins1] = m.insert(100ULL, 1u);
  CHECK(ins1);
  CHECK((*it1).first == 100ULL);
  CHECK((*it1).second == 1u);

  auto [it2, ins2] = m.insert(200ULL, 2u);
  CHECK(ins2);

  auto [it3, ins3] = m.insert(300ULL, 3u);
  CHECK(ins3);

  CHECK(m.size() == 3);

  // Duplicate key does not overwrite.
  auto [it4, ins4] = m.insert(100ULL, 99u);
  CHECK(!ins4);
  CHECK((*it4).second == 1u);
  CHECK(m.size() == 3);

  printf("  map_insert: ok\n");
}

static void test_map_find() {
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  m.insert(10ULL, 100u);
  m.insert(20ULL, 200u);
  m.insert(30ULL, 300u);

  auto it = m.find(20ULL);
  CHECK(it != m.end());
  CHECK((*it).first == 20ULL);
  CHECK((*it).second == 200u);

  CHECK(m.find(99ULL) == m.end());
  CHECK(m.contains(10ULL));
  CHECK(!m.contains(99ULL));

  printf("  map_find: ok\n");
}

static void test_map_erase() {
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  m.insert(1ULL, 10u);
  m.insert(2ULL, 20u);
  m.insert(3ULL, 30u);

  CHECK(m.erase(2ULL));
  CHECK(m.size() == 2);
  CHECK(!m.contains(2ULL));
  CHECK(m.contains(1ULL));
  CHECK(m.contains(3ULL));

  printf("  map_erase: ok\n");
}

static void test_try_emplace() {
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  auto first = m.try_emplace(1ULL, 10u);
  CHECK(first);
  auto [it1, ins1] = *first;
  CHECK(ins1);
  CHECK((*it1).first == 1ULL);
  CHECK((*it1).second == 10u);

  // Same key: no overwrite.
  auto duplicate = m.try_emplace(1ULL, 99u);
  CHECK(duplicate);
  auto [it2, ins2] = *duplicate;
  CHECK(!ins2);
  CHECK((*it2).second == 10u);
  CHECK(m.size() == 1);

  // Different key.
  auto second = m.try_emplace(2ULL, 20u);
  CHECK(second);
  auto [it3, ins3] = *second;
  CHECK(ins3);
  CHECK(m.size() == 2);

  printf("  try_emplace: ok\n");
}

static void test_map_iteration() {
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  m.insert(10ULL, 1u);
  m.insert(20ULL, 2u);
  m.insert(30ULL, 3u);

  ogi::size_t count = 0;
  ogi::uint64_t key_sum = 0;
  ogi::uint32_t val_sum = 0;
  for (auto& e : m) {
    key_sum += e.first;
    val_sum += e.second;
    ++count;
  }

  CHECK(count == 3);
  CHECK(key_sum == 60ULL);
  CHECK(val_sum == 6u);

  printf("  map_iteration: ok\n");
}

static void test_map_growth() {
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  for (ogi::uint32_t i = 0; i < 500; ++i)
    m.insert(static_cast<ogi::uint64_t>(i), i);

  CHECK(m.size() == 500);

  for (ogi::uint32_t i = 0; i < 500; ++i) {
    auto it = m.find(static_cast<ogi::uint64_t>(i));
    CHECK(it != m.end());
    CHECK((*it).second == i);
  }

  printf("  map_growth: ok\n");
}

// ── incidence use case ──────────────────────────────────────────────

static void test_incidence_pattern() {
  // Simulates the SimplexTable hash index: hash_map<uint64_t, uint32_t>
  // mapping hash(sorted vertex tuple) -> local index.
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  // Simulate inserting 1000 simplices with pre-hashed tuple keys.
  m.reserve(1000);
  auto cap = m.capacity();

  for (ogi::uint32_t i = 0; i < 1000; ++i) {
    // Simulate a tuple hash (just use a simple function here).
    ogi::uint64_t tuple_hash =
        static_cast<ogi::uint64_t>(i) * 0x9E3779B97F4A7C15ULL;
    m.insert(tuple_hash, i);
  }

  CHECK(m.size() == 1000);
  CHECK(m.capacity() == cap);  // no rehash — we reserved

  // Verify all lookups.
  for (ogi::uint32_t i = 0; i < 1000; ++i) {
    ogi::uint64_t tuple_hash =
        static_cast<ogi::uint64_t>(i) * 0x9E3779B97F4A7C15ULL;
    auto it = m.find(tuple_hash);
    CHECK(it != m.end());
    CHECK((*it).second == i);
  }

  // Non-existent key.
  CHECK(!m.contains(0xDEADBEEFCAFEBABEULL));

  printf("  incidence_pattern: ok\n");
}

// ── move semantics ──────────────────────────────────────────────────

static void test_move_construct() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  s.insert(1);
  s.insert(2);
  s.insert(3);

  auto s2 = ogi::move(s);

  CHECK(s2.size() == 3);
  CHECK(s2.contains(1));
  CHECK(s2.contains(2));
  CHECK(s2.contains(3));

  // Source is empty after move.
  CHECK(s.empty());
  CHECK(s.capacity() == 0);

  printf("  move_construct: ok\n");
}

static void test_move_assign() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s1{env.alloc};
  ogi::hash_map<ogi::uint32_t> s2{env.alloc};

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

// ── edge cases ──────────────────────────────────────────────────────

static void test_zero_key() {
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  // Zero is a valid key (no sentinel).
  m.insert(0ULL, 42u);
  CHECK(m.size() == 1);
  CHECK(m.contains(0ULL));

  auto it = m.find(0ULL);
  CHECK(it != m.end());
  CHECK((*it).second == 42u);

  CHECK(m.erase(0ULL));
  CHECK(!m.contains(0ULL));

  printf("  zero_key: ok\n");
}

static void test_max_key() {
  test_env env;
  ogi::hash_map<ogi::uint64_t> s{env.alloc};

  s.insert(0xFFFFFFFFFFFFFFFFULL);
  CHECK(s.contains(0xFFFFFFFFFFFFFFFFULL));
  CHECK(s.size() == 1);

  printf("  max_key: ok\n");
}

static void test_single_element() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  s.insert(42);
  CHECK(s.size() == 1);
  CHECK(*s.begin() == 42);

  auto it = s.begin();
  ++it;
  CHECK(it == s.end());

  printf("  single_element: ok\n");
}

static void test_erase_all() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  for (ogi::uint32_t i = 0; i < 20; ++i) s.insert(i);
  for (ogi::uint32_t i = 0; i < 20; ++i) CHECK(s.erase(i));

  CHECK(s.empty());
  CHECK(s.size() == 0);

  // Table still allocated (tombstones present), insert triggers rehash.
  s.insert(99);
  CHECK(s.size() == 1);
  CHECK(s.contains(99));

  printf("  erase_all: ok\n");
}

static void test_find_after_erase() {
  // Ensure find works correctly when tombstones sit between
  // the natural slot and the actual slot.
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  // Insert keys that might cluster.
  for (ogi::uint32_t i = 0; i < 30; ++i) s.insert(i);

  // Erase every other key to create tombstones.
  for (ogi::uint32_t i = 0; i < 30; i += 2) s.erase(i);

  // Remaining keys must still be findable.
  for (ogi::uint32_t i = 1; i < 30; i += 2) {
    CHECK(s.contains(i));
  }

  // Erased keys must not be found.
  for (ogi::uint32_t i = 0; i < 30; i += 2) {
    CHECK(!s.contains(i));
  }

  printf("  find_after_erase: ok\n");
}

// ── self-move-assignment ─────────────────────────────────────────────

static void test_self_move_assign() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  s.insert(1);
  s.insert(2);
  s.insert(3);

  // Self-move-assignment must not corrupt or leak.
  s = ogi::move(s);

  CHECK(s.size() == 3);
  CHECK(s.contains(1));
  CHECK(s.contains(2));
  CHECK(s.contains(3));

  printf("  self_move_assign: ok\n");
}

// ── multi-arg try_emplace ───────────────────────────────────────────

struct point {
  ogi::uint32_t x;
  ogi::uint32_t y;

  point(ogi::uint32_t x_, ogi::uint32_t y_) noexcept : x{x_}, y{y_} {}

  bool operator==(const point& o) const noexcept {
    return x == o.x && y == o.y;
  }
  bool operator!=(const point& o) const noexcept { return !(*this == o); }
};

static void test_try_emplace_multi_arg() {
  test_env env;
  ogi::hash_map<ogi::uint32_t, point> m{env.alloc};

  // Two-argument construction.
  auto first = m.try_emplace(1u, 10u, 20u);
  CHECK(first);
  auto [it1, ins1] = *first;
  CHECK(ins1);
  CHECK((*it1).first == 1u);
  CHECK((*it1).second.x == 10u);
  CHECK((*it1).second.y == 20u);

  // Same key: value not overwritten.
  auto duplicate = m.try_emplace(1u, 99u, 99u);
  CHECK(duplicate);
  auto [it2, ins2] = *duplicate;
  CHECK(!ins2);
  CHECK((*it2).second.x == 10u);
  CHECK((*it2).second.y == 20u);

  // Different key.
  auto second = m.try_emplace(2u, 30u, 40u);
  CHECK(second);
  auto [it3, ins3] = *second;
  CHECK(ins3);
  CHECK((*it3).second.x == 30u);
  CHECK((*it3).second.y == 40u);
  CHECK(m.size() == 2);

  printf("  try_emplace_multi_arg: ok\n");
}

// ── reserve on non-empty table ──────────────────────────────────────

static void test_reserve_non_empty() {
  test_env env;
  ogi::hash_map<ogi::uint32_t> s{env.alloc};

  for (ogi::uint32_t i = 0; i < 10; ++i) s.insert(i);
  CHECK(s.size() == 10);

  // Reserve larger — existing entries must survive rehash.
  s.reserve(500);
  CHECK(s.size() == 10);
  CHECK(s.capacity() >= 500);
  for (ogi::uint32_t i = 0; i < 10; ++i) CHECK(s.contains(i));

  // Reserve smaller than current capacity — no-op.
  auto cap = s.capacity();
  s.reserve(10);
  CHECK(s.capacity() == cap);

  printf("  reserve_non_empty: ok\n");
}

// ── pointer keys ────────────────────────────────────────────────────

static void test_pointer_keys() {
  test_env env;
  ogi::hash_map<int*> s{env.alloc};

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

// ── same-type map (Key == Value) ────────────────────────────────────

static void test_same_type_map() {
  test_env env;
  ogi::hash_map<ogi::uint32_t, ogi::uint32_t> m{env.alloc};

  auto [it1, ins1] = m.insert(1u, 100u);
  CHECK(ins1);
  CHECK((*it1).first == 1u);
  CHECK((*it1).second == 100u);

  // Same key: no overwrite.
  auto [it2, ins2] = m.insert(1u, 200u);
  CHECK(!ins2);
  CHECK((*it2).second == 100u);

  // Different key, same value.
  auto [it3, ins3] = m.insert(2u, 100u);
  CHECK(ins3);
  CHECK(m.size() == 2);

  // try_emplace.
  auto third = m.try_emplace(3u, 300u);
  CHECK(third);
  auto [it4, ins4] = *third;
  CHECK(ins4);
  CHECK((*it4).second == 300u);

  CHECK(m.contains(1u));
  CHECK(m.contains(2u));
  CHECK(m.contains(3u));
  CHECK(!m.contains(99u));

  CHECK(m.erase(2u));
  CHECK(m.size() == 2);
  CHECK(!m.contains(2u));

  printf("  same_type_map: ok\n");
}

// ── map value mutation through iterator ─────────────────────────────

static void test_map_value_mutation() {
  test_env env;
  ogi::hash_map<ogi::uint64_t, ogi::uint32_t> m{env.alloc};

  m.insert(1ULL, 10u);
  auto it = m.find(1ULL);
  CHECK(it != m.end());

  // Value is mutable through iterator.
  (*it).second = 99u;
  CHECK((*it).second == 99u);

  // Verify via fresh lookup.
  auto it2 = m.find(1ULL);
  CHECK((*it2).second == 99u);

  printf("  map_value_mutation: ok\n");
}

// ── ASan slot lifecycle ─────────────────────────────────────────────

static void test_asan_erase_poison() {
  test_env env;
  ogi::hash_map<ogi::uint64_t> s{env.alloc};

  s.insert(1ULL);
  s.insert(2ULL);
  s.insert(3ULL);

  auto it = s.find(2ULL);
  CHECK(it != s.end());
  auto* erased = &*it;
  CHECK(!ogi::sanitizer::address_is_poisoned(erased));

  CHECK(s.erase(2ULL));
#if defined(OGI_ASAN)
  CHECK(ogi::sanitizer::address_is_poisoned(erased));
#endif

  auto [it2, inserted] = s.insert(2ULL);
  CHECK(inserted);
  CHECK(!ogi::sanitizer::address_is_poisoned(&*it2));

  printf("  asan_erase_poison: ok\n");
}

static void test_fixed_capacity_and_same_capacity_rebuild() {
  test_env env;
  using set_t = ogi::hash_map<ogi::uint32_t>;
  auto required = set_t::requirements_for_entries(12);
  CHECK(required.has_value());
  CHECK(required->slot_count == 12);
  CHECK(required->backing_bytes == alloc_t::page_size);
  CHECK(required->alignment == alloc_t::page_size);

  auto made = set_t::try_fixed(env.alloc, 12);
  CHECK(made.has_value());
  auto& set = *made;
  CHECK(!set.growth_allowed());
  auto fixed_capacity = set.capacity();
  for (ogi::uint32_t i = 0; i < 12; ++i) {
    auto inserted = set.try_insert_no_grow(i);
    CHECK(inserted.has_value());
    CHECK(inserted->second);
  }
  auto rejected = set.try_insert_no_grow(100);
  CHECK(!rejected.has_value());
  CHECK(rejected.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(set.size() == 12);
  CHECK(set.capacity() == fixed_capacity);
  for (ogi::uint32_t i = 0; i < 12; ++i) CHECK(set.contains(i));

  auto duplicate = set.try_insert_no_grow(3);
  CHECK(duplicate.has_value());
  CHECK(!duplicate->second);
  CHECK(set.size() == 12);

  for (ogi::uint32_t i = 0; i < 6; ++i) CHECK(set.erase(i));
  CHECK(set.tombstone_count() == 6);
  set.rebuild_tombstones_same_capacity();
  CHECK(set.tombstone_count() == 0);
  CHECK(set.capacity() == fixed_capacity);
  for (ogi::uint32_t i = 6; i < 12; ++i) CHECK(set.contains(i));
  for (ogi::uint32_t i = 20; i < 26; ++i) {
    auto inserted = set.try_insert_no_grow(i);
    CHECK(inserted.has_value());
    CHECK(inserted->second);
  }
  CHECK(set.size() == 12);
  CHECK(set.capacity() == fixed_capacity);

  auto overflow = set_t::requirements_for_entries(~ogi::size_t{0});
  CHECK(!overflow.has_value());
  CHECK(overflow.error() == ogi::resource_errc::arithmetic_overflow);

  printf("  fixed_capacity_and_same_capacity_rebuild: ok\n");
}

static void test_fixed_capacity_randomized_rebuild_model() {
  test_env env;
  using set_t = ogi::hash_map<ogi::uint32_t>;
  auto made = set_t::try_fixed(env.alloc, 48);
  CHECK(made.has_value());
  if (!made) ogi::trap();
  auto& set = *made;
  auto fixed_capacity = set.capacity();
  bool present[64]{};
  ogi::size_t model_size = 0;
  ogi::uint32_t state = 0x7f4a7c15u;

  for (ogi::size_t step = 0; step < 5000; ++step) {
    state = state * 1664525u + 1013904223u;
    auto key = static_cast<ogi::uint32_t>((state >> 8) & 63u);
    if ((state & 3u) == 0) {
      auto erased = set.erase(key);
      CHECK(erased == present[key]);
      if (present[key]) {
        present[key] = false;
        --model_size;
      }
    } else {
      auto old_size = set.size();
      auto old_capacity = set.capacity();
      auto inserted = set.try_insert_no_grow(key);
      if (present[key]) {
        CHECK(inserted.has_value());
        CHECK(!inserted->second);
      } else if (inserted) {
        CHECK(inserted->second);
        present[key] = true;
        ++model_size;
      } else {
        CHECK(inserted.error() == ogi::resource_errc::capacity_exhausted);
        CHECK(set.size() == old_size);
        CHECK(set.capacity() == old_capacity);
      }
    }

    if (step % 17 == 0) set.rebuild_tombstones_same_capacity();
    CHECK(set.size() == model_size);
    CHECK(set.capacity() == fixed_capacity);
    ogi::size_t observed = 0;
    for (ogi::uint32_t key_index = 0; key_index < 64; ++key_index) {
      CHECK(set.contains(key_index) == present[key_index]);
      if (present[key_index]) ++observed;
    }
    CHECK(observed == model_size);
  }

  set.rebuild_tombstones_same_capacity();
  CHECK(set.tombstone_count() == 0);
  CHECK(!set.growth_allowed());
  printf("  fixed_capacity_randomized_rebuild_model: ok\n");
}

static void test_failed_rehash_preserves_table() {
  constrained_test_env env;
  using map_t =
      ogi::hash_map<ogi::uint32_t, ogi::uint32_t, constrained_alloc_t>;
  map_t map{env.alloc};
  CHECK(map.try_reserve(4).has_value());
  CHECK(map.try_insert_no_grow(1, 10).has_value());
  CHECK(map.try_insert_no_grow(2, 20).has_value());
  auto old_capacity = map.capacity();
  auto old_size = map.size();

  auto held = env.alloc.allocate(static_cast<constrained_alloc_t::page_t>(63));
  CHECK(held != constrained_alloc_t::nil_page);
  auto failed = map.try_reserve(2000);
  CHECK(!failed.has_value());
  CHECK(failed.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(map.capacity() == old_capacity);
  CHECK(map.size() == old_size);
  CHECK(map.contains(1));
  CHECK(map.contains(2));
  CHECK(map.find(1)->second == 10);
  CHECK(map.find(2)->second == 20);
  env.alloc.deallocate(held, static_cast<constrained_alloc_t::page_t>(63));

  printf("  failed_rehash_preserves_table: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  printf("hash_map:\n");

  test_hash_trait();
  test_empty();
  test_insert_and_find();
  test_duplicate_key();
  test_erase();
  test_erase_and_reinsert();
  test_contains();
  test_clear();
  test_iteration();
  test_const_iteration();
  test_growth();
  test_reserve();
  test_tombstone_rehash();
  test_one_prepared_hash_per_operation();
  test_low_bit_hash_scalar_finalization();
  test_long_growth_series();
  test_probe_wrap_order();
  test_map_insert();
  test_map_find();
  test_map_erase();
  test_try_emplace();
  test_map_iteration();
  test_map_growth();
  test_incidence_pattern();
  test_move_construct();
  test_move_assign();
  test_zero_key();
  test_max_key();
  test_single_element();
  test_erase_all();
  test_find_after_erase();
  test_self_move_assign();
  test_try_emplace_multi_arg();
  test_reserve_non_empty();
  test_pointer_keys();
  test_same_type_map();
  test_map_value_mutation();
  test_asan_erase_poison();
  test_fixed_capacity_and_same_capacity_rebuild();
  test_fixed_capacity_randomized_rebuild_model();
  test_failed_rehash_preserves_table();

  return ::ogi::test::report("test_hash_map");
}
