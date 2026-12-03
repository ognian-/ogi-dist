#include <ogi/capi/capi.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ogi/test.hpp>

// ── error.hpp tests ─────────────────────────────────────────────────

static int fake_open_ok(const char*) { return 3; }
static int fake_open_fail(const char*) {
  errno = 2;  // ENOENT
  return -1;
}
static void* fake_mmap_ok() { return reinterpret_cast<void*>(0x1000); }
static void* fake_mmap_fail() {
  errno = 12;  // ENOMEM
  return nullptr;
}

static void test_error() {
  using namespace ogi::capi;

  // expected_policy: success
  {
    auto r = wrap_errno<expected_policy>("open", fake_open_ok, "/tmp/x");
    CHECK(r.has_value());
    CHECK(*r == 3);
  }

  // expected_policy: failure
  {
    auto r = wrap_errno<expected_policy>("open", fake_open_fail, "/tmp/x");
    CHECK(!r.has_value());
    CHECK(r.error() == 2);
  }

  // ignore_policy: success
  {
    auto r = wrap_errno<ignore_policy>("open", fake_open_ok, "/tmp/x");
    CHECK(r == 3);
  }

  // ignore_policy: failure
  {
    auto r = wrap_errno<ignore_policy>("open", fake_open_fail, "/tmp/x");
    CHECK(r == 0);
  }

  // throw_policy: success
  {
    auto r = wrap_errno<throw_policy>("open", fake_open_ok, "/tmp/x");
    CHECK(r == 3);
  }

  // throw_policy: failure
  {
    bool caught = false;
    try {
      wrap_errno<throw_policy>("open", fake_open_fail, "/tmp/x");
    } catch (const capi_exception& e) {
      caught = true;
      CHECK(e.code() == 2);
      CHECK(strcmp(e.what(), "open") == 0);
    }
    CHECK(caught);
  }

  // pointer: expected_policy success
  {
    auto r = wrap_errno<expected_policy>("mmap", fake_mmap_ok);
    CHECK(r.has_value());
    CHECK(*r == reinterpret_cast<void*>(0x1000));
  }

  // pointer: expected_policy failure
  {
    auto r = wrap_errno<expected_policy>("mmap", fake_mmap_fail);
    CHECK(!r.has_value());
    CHECK(r.error() == 12);
  }

  // retcode_source
  {
    auto src = retcode_zero;
    auto ok = wrap_call<expected_policy>(src, "ret", []() { return 0; });
    CHECK(ok.has_value());

    auto fail = wrap_call<expected_policy>(src, "ret", []() { return 42; });
    CHECK(!fail.has_value());
    CHECK(fail.error() == 42);
  }

  printf("  error: ok\n");
}

// ── resource.hpp tests ──────────────────────────────────────────────

static int close_count = 0;
struct test_deleter {
  void operator()(int h) noexcept { ++close_count; }
};

static void test_resource() {
  using namespace ogi::capi;

  // basic lifecycle
  {
    close_count = 0;
    {
      c_resource<int, test_deleter, -1> r{42};
      CHECK(r.get() == 42);
      CHECK(static_cast<bool>(r));
    }
    CHECK(close_count == 1);
  }

  // move
  {
    close_count = 0;
    c_resource<int, test_deleter, -1> a{10};
    c_resource<int, test_deleter, -1> b{ogi::move(a)};
    CHECK(!a);
    CHECK(b.get() == 10);
    b.reset();
    CHECK(close_count == 1);
  }

  // release
  {
    close_count = 0;
    c_resource<int, test_deleter, -1> r{7};
    int h = r.release();
    CHECK(h == 7);
    CHECK(!r);
    // destructor should not call deleter
  }
  CHECK(close_count == 0);

  // swap
  {
    c_resource<int, test_deleter, -1> a{1};
    c_resource<int, test_deleter, -1> b{2};
    a.swap(b);
    CHECK(a.get() == 2);
    CHECK(b.get() == 1);
  }

  // c_ref
  {
    c_resource<int, test_deleter, -1> r{99};
    c_ref<int, -1> ref{r};
    CHECK(ref.get() == 99);
    CHECK(static_cast<bool>(ref));

    c_ref<int, -1> empty;
    CHECK(!empty);
    CHECK((empty == c_ref<int, -1>{}));
  }

  // null default
  {
    c_resource<int, test_deleter, -1> r;
    CHECK(r.get() == -1);
    CHECK(!r);
  }

  printf("  resource: ok\n");
}

// ── callback.hpp tests ──────────────────────────────────────────────

static void test_callback() {
  using namespace ogi::capi;

  // c_callback with lambda
  {
    int captured = 42;
    c_callback<int(int)> cb{[captured](int x) { return captured + x; }};
    CHECK(static_cast<bool>(cb));

    // invoke via trampoline
    auto fn = cb.fn_ptr();
    auto ctx = cb.context();
    CHECK(fn(ctx, 8) == 50);
  }

  // c_callback move
  {
    c_callback<int()> a{[]() { return 7; }};
    c_callback<int()> b{ogi::move(a)};
    CHECK(!a);
    CHECK(static_cast<bool>(b));
    CHECK(b.fn_ptr()(b.context()) == 7);
  }

  // c_callback_ref
  {
    auto fn = [](int x) -> int { return x * 3; };
    c_callback_ref<int(int)> ref{fn};
    CHECK(static_cast<bool>(ref));

    auto tramp = ref.fn_ptr();
    auto ctx = ref.context();
    CHECK(tramp(ctx, 5) == 15);
  }

  // c_callback with context_pos::last
  {
    c_callback<int(int), context_pos::last> cb{[](int x) { return x + 1; }};
    auto fn = cb.fn_ptr();
    auto ctx = cb.context();
    CHECK(fn(10, ctx) == 11);
  }

  // c_callback_ref with context_pos::last
  {
    auto fn = [](int x) -> int { return x * 2; };
    c_callback_ref<int(int), context_pos::last> ref{fn};
    auto tramp = ref.fn_ptr();
    auto ctx = ref.context();
    CHECK(tramp(3, ctx) == 6);
  }

  // register_with
  {
    using fn_t = int (*)(void*, int);
    fn_t saved_fn = nullptr;
    void* saved_ctx = nullptr;

    c_callback<int(int)> cb{[](int x) { return x; }};
    cb.register_with([&](fn_t f, void* c) {
      saved_fn = f;
      saved_ctx = c;
    });
    CHECK(saved_fn != nullptr);
    CHECK(saved_ctx != nullptr);
    CHECK(saved_fn(saved_ctx, 99) == 99);
  }

  // SBO size static_assert -- this should compile
  static_assert(sizeof(c_callback<int()>) > 0);

  printf("  callback: ok\n");
}

// ── enum.hpp tests ──────────────────────────────────────────────────

enum c_color_e { C_RED = 1, C_GREEN = 2, C_BLUE = 4 };

CAPI_ENUM(c_color_e, color, int, (red, C_RED), (green, C_GREEN), (blue, C_BLUE))

template <>
struct ogi::capi::enum_traits<color> {
  static ogi::optional<color> enum_cast(int value) noexcept {
    if (value == 1) return color::red;
    if (value == 2) return color::green;
    if (value == 4) return color::blue;
    return ogi::nullopt;
  }

  static ogi::optional<std::string_view> enum_name(color value) noexcept {
    if (value == color::red) return std::string_view{"red"};
    if (value == color::green) return std::string_view{"green"};
    if (value == color::blue) return std::string_view{"blue"};
    return ogi::nullopt;
  }
};

enum c_dir_e { UP = 0, DOWN = 1, LEFT = 2, RIGHT = 3 };

CAPI_ENUM_ALIAS(c_dir_e, direction, int, UP, DOWN, LEFT, RIGHT)

static void test_enum() {
  using namespace ogi::capi;

  // CAPI_ENUM roundtrip
  CHECK(to_cpp(C_RED) == color::red);
  CHECK(to_cpp(C_GREEN) == color::green);
  CHECK(to_c(color::blue) == C_BLUE);
  CHECK(to_underlying(color::red) == 1);
  static_assert(
      ogi::SameAs<decltype(enum_cast<color>(1)), ogi::optional<color>>);
  static_assert(ogi::SameAs<decltype(enum_name(color::red)),
                            ogi::optional<std::string_view>>);
  CHECK(enum_cast<color>(2).value() == color::green);
  CHECK(!enum_cast<color>(3));
  CHECK(enum_name(color::blue)->size() == 4);

  // CAPI_ENUM_ALIAS roundtrip
  CHECK(to_cpp(static_cast<c_dir_e>(UP)) == direction::UP);
  CHECK(to_c(direction::DOWN) == DOWN);
  CHECK(to_underlying(direction::LEFT) == 2);

  // enum_set
  {
    enum_set<color> s{color::red, color::blue};
    CHECK(s.test(color::red));
    CHECK(!s.test(color::green));
    CHECK(s.test(color::blue));
    CHECK(s.popcount() == 2);

    s.set(color::green);
    CHECK(s.test(color::green));
    CHECK(s.popcount() == 3);

    s.clear(color::red);
    CHECK(!s.test(color::red));
    CHECK(s.popcount() == 2);
  }

  // enum_set algebra
  {
    enum_set<color> a{color::red, color::green};
    enum_set<color> b{color::green, color::blue};

    auto u = a | b;
    CHECK(u.test(color::red));
    CHECK(u.test(color::green));
    CHECK(u.test(color::blue));

    auto i = a & b;
    CHECK(!i.test(color::red));
    CHECK(i.test(color::green));
    CHECK(!i.test(color::blue));
  }

  // enum_set iteration
  {
    enum_set<color> s{color::red, color::blue};
    int count = 0;
    for (auto e : s) {
      CHECK(e == color::red || e == color::blue);
      ++count;
    }
    CHECK(count == 2);
  }

  printf("  enum: ok\n");
}

// ── varargs.hpp tests ───────────────────────────────────────────────

static void test_varargs() {
  using namespace ogi::capi;

  // c_varargs_fn wrapping snprintf
  {
    c_varargs_fn vfn{::snprintf};
    char buf[64];
    vfn(buf, sizeof(buf), "%d + %d = %d", 1, 2, 3);
    CHECK(strcmp(buf, "1 + 2 = 3") == 0);
  }

  printf("  varargs: ok\n");
}

// ── convert.hpp tests ───────────────────────────────────────────────

static void test_convert() {
  using namespace ogi::capi;

  static_assert(
      ogi::SameAs<decltype(to_sv(nullptr)), ogi::optional<std::string_view>>);

  // to_sv
  {
    auto s = to_sv("hello");
    CHECK(s.has_value());
    CHECK(s->size() == 5);

    auto n = to_sv(nullptr);
    CHECK(!n.has_value());
  }

  // to_sv_or
  {
    auto s = to_sv_or("world");
    CHECK(s.size() == 5);

    auto d = to_sv_or(nullptr, "fallback");
    CHECK(d.size() == 8);
  }

  // to_span
  {
    int arr[] = {1, 2, 3};
    auto sp = to_span(arr, 3);
    CHECK(sp.size() == 3);
    CHECK(sp[0] == 1);
    CHECK(sp[2] == 3);
  }

  // c_string
  {
    char* p = static_cast<char*>(::malloc(6));
    memcpy(p, "hello", 6);
    c_string s{p};
    CHECK(static_cast<bool>(s));
    CHECK(strcmp(s.c_str(), "hello") == 0);
    CHECK(s.view().size() == 5);
  }
  // p is freed when s goes out of scope

  // c_string move
  {
    char* p = static_cast<char*>(::malloc(4));
    memcpy(p, "abc", 4);
    c_string a{p};
    c_string b{ogi::move(a)};
    CHECK(!a);
    CHECK(static_cast<bool>(b));
    CHECK(strcmp(b.c_str(), "abc") == 0);
  }

  // c_string empty
  {
    c_string empty;
    CHECK(!empty);
    CHECK(empty.view().empty());
  }

  printf("  convert: ok\n");
}

// ── static assertions ───────────────────────────────────────────────

// type_traits basics
static_assert(ogi::is_pointer_v<int*>);
static_assert(!ogi::is_pointer_v<int>);
static_assert(ogi::is_same_v<int, int>);
static_assert(!ogi::is_same_v<int, long>);
static_assert(ogi::is_signed_v<int>);
static_assert(!ogi::is_signed_v<unsigned>);
static_assert(ogi::is_void_v<void>);
static_assert(!ogi::is_void_v<int>);

// conditional_t
static_assert(ogi::is_same_v<ogi::conditional_t<true, int, float>, int>);
static_assert(ogi::is_same_v<ogi::conditional_t<false, int, float>, float>);

// make_unsigned_t
static_assert(ogi::is_same_v<ogi::make_unsigned_t<int>, unsigned int>);

// expected basics
static_assert(sizeof(ogi::expected<int, int>) > 0);

// callback SBO size
static_assert(sizeof(ogi::capi::c_callback<int()>) ==
              3 * sizeof(void*) +      // buffer
                  3 * sizeof(void*));  // fn pointers

// ── main ────────────────────────────────────────────────────────────

int main() {
  test_error();
  test_resource();
  test_callback();
  test_enum();
  test_varargs();
  test_convert();

  return ::ogi::test::report("test_capi");
}
