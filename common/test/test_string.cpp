#include <ogi/string.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/test.hpp>

using ogi::string;
using ogi::string_view;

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

// ── construction ────────────────────────────────────────────────────

static void test_default_construct() {
  string<64> s{};
  CHECK(s.empty());
  CHECK(s.size() == 0);
  CHECK(strcmp(s.c_str(), "") == 0);
  CHECK(s.capacity() == 64);

  printf("  default_construct: ok\n");
}

static void test_construct_cstr() {
  string<64> s{"hello"};
  CHECK(s.size() == 5);
  CHECK(strcmp(s.c_str(), "hello") == 0);

  printf("  construct_cstr: ok\n");
}

static void test_construct_ptr_len() {
  string<64> s{"hello world", 5};
  CHECK(s.size() == 5);
  CHECK(strcmp(s.c_str(), "hello") == 0);

  printf("  construct_ptr_len: ok\n");
}

static void test_construct_string_view() {
  string_view sv{"hello"};
  string<64> s{sv};
  CHECK(s.size() == 5);
  CHECK(strcmp(s.c_str(), "hello") == 0);

  printf("  construct_string_view: ok\n");
}

// ── observers ───────────────────────────────────────────────────────

static void test_observers() {
  string<64> s{"test"};
  CHECK(s.data() == s.c_str());
  CHECK(s.size() == 4);
  CHECK(s.capacity() == 64);
  CHECK(!s.empty());

  string<64> e{};
  CHECK(e.empty());

  printf("  observers: ok\n");
}

// ── element access ──────────────────────────────────────────────────

static void test_element_access() {
  string<64> s{"abc"};
  CHECK(s[0] == 'a');
  CHECK(s[1] == 'b');
  CHECK(s[2] == 'c');

  s[1] = 'x';
  CHECK(s[1] == 'x');
  CHECK(strcmp(s.c_str(), "axc") == 0);

  printf("  element_access: ok\n");
}

static void test_front_back() {
  string<64> s{"hello"};
  CHECK(s.front() == 'h');
  CHECK(s.back() == 'o');

  s.front() = 'H';
  s.back() = 'O';
  CHECK(strcmp(s.c_str(), "HellO") == 0);

  printf("  front_back: ok\n");
}

static void test_empty_front_back_contract() {
  expect_contract_death([] {
    string<4> s;
    (void)s.front();
  });
  expect_contract_death([] {
    string<4> const s;
    (void)s.front();
  });
  expect_contract_death([] {
    string<4> s;
    (void)s.back();
  });
  expect_contract_death([] {
    string<4> const s;
    (void)s.back();
  });
  expect_contract_death([] {
    char one = 'x';
    string<4> s;
    s.append(string_view{&one, ~ogi::size_t{0}});
  });
  expect_contract_death([] {
    char one = 'x';
    string<4> s;
    s.push(string_view{&one, ~ogi::size_t{0}});
  });
  printf("  empty_front_back_contract: ok\n");
}

// ── modifiers ───────────────────────────────────────────────────────

static void test_push_back() {
  string<64> s{};
  s.push_back('a');
  s.push_back('b');
  s.push_back('c');
  CHECK(s.size() == 3);
  CHECK(strcmp(s.c_str(), "abc") == 0);

  printf("  push_back: ok\n");
}

static void test_append() {
  string<64> s{"hello"};
  s.append(" world");
  CHECK(s.size() == 11);
  CHECK(strcmp(s.c_str(), "hello world") == 0);

  // Append empty.
  s.append("");
  CHECK(s.size() == 11);

  printf("  append: ok\n");
}

static void test_clear() {
  string<64> s{"hello"};
  s.clear();
  CHECK(s.empty());
  CHECK(s.size() == 0);
  CHECK(strcmp(s.c_str(), "") == 0);

  printf("  clear: ok\n");
}

// ── conversion ──────────────────────────────────────────────────────

static void test_conversion() {
  string<64> s{"hello"};

  string_view sv = s;
  CHECK(sv.size() == 5);
  CHECK(sv == "hello");

  string_view sv2 = s.view();
  CHECK(sv2 == sv);

  printf("  conversion: ok\n");
}

// ── path operations ─────────────────────────────────────────────────

static void test_path_push() {
  string<256> p{"/usr"};
  p.push("local");
  CHECK(strcmp(p.c_str(), "/usr/local") == 0);

  p.push("bin");
  CHECK(strcmp(p.c_str(), "/usr/local/bin") == 0);

  // Push onto trailing slash.
  string<256> q{"/usr/"};
  q.push("local");
  CHECK(strcmp(q.c_str(), "/usr/local") == 0);

  // Push onto empty.
  string<256> r{};
  r.push("usr");
  CHECK(strcmp(r.c_str(), "usr") == 0);

  printf("  path_push: ok\n");
}

static void test_path_pop() {
  string<256> p{"/usr/local/bin"};

  p.pop();
  CHECK(strcmp(p.c_str(), "/usr/local") == 0);

  p.pop();
  CHECK(strcmp(p.c_str(), "/usr") == 0);

  p.pop();
  CHECK(strcmp(p.c_str(), "/") == 0);

  // Pop root stays at root.
  p.pop();
  CHECK(strcmp(p.c_str(), "/") == 0);

  // Pop single component.
  string<256> q{"foo"};
  q.pop();
  CHECK(q.empty());

  printf("  path_pop: ok\n");
}

static void test_path_filename() {
  string<256> path{"/usr/local/bin"};
  string<256> root{"/"};
  string<256> empty{};
  string<256> single{"foo"};

  CHECK(string_view{path.filename()} == "bin");
  CHECK(string_view{root.filename()} == "");
  CHECK(string_view{empty.filename()} == "");
  CHECK(string_view{single.filename()} == "foo");

  printf("  path_filename: ok\n");
}

static void test_path_parent() {
  string<256> p{"/usr/local/bin"};
  auto par = p.parent();
  CHECK(strcmp(par.c_str(), "/usr/local") == 0);
  CHECK(strcmp(p.c_str(), "/usr/local/bin") == 0);  // original unmodified

  auto foo_parent = string<256>{"/foo"}.parent();
  auto root_parent = string<256>{"/"}.parent();
  CHECK(foo_parent.view() == "/");
  CHECK(root_parent.view() == "/");

  printf("  path_parent: ok\n");
}

// ── iterators ───────────────────────────────────────────────────────

static void test_iterators() {
  string<64> s{"abc"};
  CHECK(s.begin() == s.data());
  CHECK(s.end() == s.data() + 3);

  int count = 0;
  for (auto c : s) { (void)c; ++count; }
  CHECK(count == 3);

  printf("  iterators: ok\n");
}

// ── comparison via string_view ──────────────────────────────────────

static void test_comparison() {
  string<64> a{"hello"};
  string<64> b{"hello"};
  string<64> c{"world"};

  CHECK(a.view() == b.view());
  CHECK(a.view() != c.view());
  CHECK(a.view() == "hello");
  string<64> alpha{"alpha"};
  string<64> beta{"beta"};
  string<64> alpha_long{"alphabet"};
  CHECK(alpha < beta);
  CHECK(alpha < alpha_long);
  CHECK(!(beta < alpha));
  CHECK(!(a < b));

  printf("  comparison: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  test_default_construct();
  test_construct_cstr();
  test_construct_ptr_len();
  test_construct_string_view();
  test_observers();
  test_element_access();
  test_front_back();
  test_empty_front_back_contract();
  test_push_back();
  test_append();
  test_clear();
  test_conversion();
  test_path_push();
  test_path_pop();
  test_path_filename();
  test_path_parent();
  test_iterators();
  test_comparison();

  return ::ogi::test::report("test_string");
}
