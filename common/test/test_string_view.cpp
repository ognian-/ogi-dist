#include <ogi/string_view.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

using ogi::string_view;

// ── construction ────────────────────────────────────────────────────

static void test_default_construct() {
  string_view sv{};
  CHECK(sv.data() == nullptr);
  CHECK(sv.size() == 0);
  CHECK(sv.empty());

  printf("  default_construct: ok\n");
}

static void test_construct_cstr() {
  string_view sv{"hello"};
  CHECK(sv.size() == 5);
  CHECK(!sv.empty());
  CHECK(sv.data()[0] == 'h');

  printf("  construct_cstr: ok\n");
}

static void test_construct_ptr_len() {
  char const* s = "hello world";
  string_view sv{s, 5};
  CHECK(sv.size() == 5);
  CHECK(sv.data() == s);

  printf("  construct_ptr_len: ok\n");
}

static void test_construct_nullptr() {
  // Single-arg: nullptr gives empty view.
  string_view sv1{static_cast<char const*>(nullptr)};
  CHECK(sv1.size() == 0);

  // Two-arg: nullptr with nonzero length gives empty view (guards UB).
  string_view sv2{static_cast<char const*>(nullptr), 5};
  CHECK(sv2.size() == 0);

  printf("  construct_nullptr: ok\n");
}

static void test_construct_byte() {
  ogi::byte data[] = {ogi::byte(0x41), ogi::byte(0x42)};
  string_view sv{data, 2};
  CHECK(sv.size() == 2);
  CHECK(sv.data()[0] == 'A');
  CHECK(sv.data()[1] == 'B');

  // Null byte pointer.
  string_view sv2{static_cast<ogi::byte const*>(nullptr), 3};
  CHECK(sv2.size() == 0);

  printf("  construct_byte: ok\n");
}

// ── element access ──────────────────────────────────────────────────

static void test_element_access() {
  string_view sv{"abc"};
  CHECK(sv[0] == 'a');
  CHECK(sv[1] == 'b');
  CHECK(sv[2] == 'c');

  printf("  element_access: ok\n");
}

// ── iterators ───────────────────────────────────────────────────────

static void test_iterators() {
  string_view sv{"xyz"};
  CHECK(sv.begin() == sv.data());
  CHECK(sv.end() == sv.data() + 3);

  int count = 0;
  for (auto c : sv) { (void)c; ++count; }
  CHECK(count == 3);

  printf("  iterators: ok\n");
}

// ── substr ──────────────────────────────────────────────────────────

static void test_substr_one_arg() {
  string_view sv{"abcdef"};

  auto sub = sv.substr(2);
  CHECK(sub.size() == 4);
  CHECK(sub == "cdef");

  // pos == size: returns empty view with valid data pointer.
  auto tail = sv.substr(6);
  CHECK(tail.size() == 0);
  CHECK(tail.data() == sv.data() + 6);

  printf("  substr_one_arg: ok\n");
}

static void test_substr_two_arg() {
  string_view sv{"abcdef"};

  auto sub = sv.substr(1, 3);
  CHECK(sub.size() == 3);
  CHECK(sub == "bcd");

  // n > remaining: clamps to available.
  auto sub2 = sv.substr(4, 100);
  CHECK(sub2.size() == 2);
  CHECK(sub2 == "ef");

  // rlen == 0: returns empty view with valid data pointer.
  auto sub3 = sv.substr(3, 0);
  CHECK(sub3.size() == 0);
  CHECK(sub3.data() == sv.data() + 3);

  printf("  substr_two_arg: ok\n");
}

// ── starts_with / ends_with ─────────────────────────────────────────

static void test_starts_with() {
  string_view sv{"hello world"};

  CHECK(sv.starts_with("hello"));
  CHECK(sv.starts_with(""));
  CHECK(sv.starts_with("hello world"));
  CHECK(!sv.starts_with("hello!"));
  CHECK(!sv.starts_with("world"));
  CHECK(!sv.starts_with("hello world and more"));

  printf("  starts_with: ok\n");
}

static void test_ends_with() {
  string_view sv{"hello world"};

  CHECK(sv.ends_with("world"));
  CHECK(sv.ends_with(""));
  CHECK(sv.ends_with("hello world"));
  CHECK(!sv.ends_with("world!"));
  CHECK(!sv.ends_with("hello"));
  CHECK(!sv.ends_with("the hello world"));

  printf("  ends_with: ok\n");
}

// ── comparison ──────────────────────────────────────────────────────

static void test_equality() {
  CHECK(string_view{"abc"} == string_view{"abc"});
  CHECK(string_view{"abc"} != string_view{"abd"});
  CHECK(string_view{"abc"} != string_view{"ab"});
  CHECK(string_view{""} == string_view{""});
  CHECK(string_view{} == string_view{""});

  printf("  equality: ok\n");
}

static void test_ordering() {
  CHECK(string_view{"abc"} < string_view{"abd"});
  CHECK(string_view{"ab"} < string_view{"abc"});
  CHECK(!(string_view{"abc"} < string_view{"abc"}));
  CHECK(string_view{"abc"} <= string_view{"abc"});
  CHECK(string_view{"abd"} > string_view{"abc"});
  CHECK(string_view{"abc"} >= string_view{"abc"});

  printf("  ordering: ok\n");
}

// ── find / contains ─────────────────────────────────────────────────

static void test_find_char() {
  string_view sv{"hello world"};

  CHECK(sv.find('h') == 0);
  CHECK(sv.find('o') == 4);
  CHECK(sv.find('o', 5) == 7);
  CHECK(sv.find('z') == string_view::npos);
  CHECK(sv.find('h', 1) == string_view::npos);

  // Empty view.
  CHECK(string_view{}.find('a') == string_view::npos);

  printf("  find_char: ok\n");
}

static void test_find_string_view() {
  string_view sv{"hello world"};

  CHECK(sv.find("hello") == 0);
  CHECK(sv.find("world") == 6);
  CHECK(sv.find("lo") == 3);
  CHECK(sv.find("xyz") == string_view::npos);
  CHECK(sv.find("") == 0);
  CHECK(sv.find("world", 7) == string_view::npos);

  printf("  find_string_view: ok\n");
}

static void test_contains() {
  string_view sv{"hello world"};

  CHECK(sv.contains('o'));
  CHECK(!sv.contains('z'));
  CHECK(sv.contains("world"));
  CHECK(!sv.contains("xyz"));

  printf("  contains: ok\n");
}

// ── empty / edge cases ──────────────────────────────────────────────

static void test_empty_operations() {
  string_view empty{};

  CHECK(empty.starts_with(""));
  CHECK(empty.ends_with(""));
  CHECK(!empty.starts_with("a"));
  CHECK(!empty.ends_with("a"));
  CHECK(empty.substr(0).empty());

  printf("  empty_operations: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  test_default_construct();
  test_construct_cstr();
  test_construct_ptr_len();
  test_construct_nullptr();
  test_construct_byte();
  test_element_access();
  test_iterators();
  test_substr_one_arg();
  test_substr_two_arg();
  test_starts_with();
  test_ends_with();
  test_equality();
  test_ordering();
  test_find_char();
  test_find_string_view();
  test_contains();
  test_empty_operations();

  return ::ogi::test::report("test_string_view");
}
