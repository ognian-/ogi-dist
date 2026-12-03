#pragma once

#include <ogi/atomic.hpp>
#include <ogi/memory.hpp>
#include <ogi/string.hpp>
#include <ogi/unique_ptr.hpp>
#include <ogi/utility.hpp>

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef OGI_SRCROOT
#define OGI_SRCROOT "."
#endif

// ── ogi/test.hpp ───────────────────────────────────────────────────
//
// Shared test infrastructure.  Replaces per-file `failures`
// counters, `CHECK` macros, end-of-main reporting blocks, and ad hoc
// `file_buf` / `load_file` helpers that used to be duplicated across
// module test suites.
//
// Required dependencies are provided by `ogi::common`, so tests that link
// that target can include this header without additional setup.  The CMake
// test helper defines `OGI_SRCROOT="${PROJECT_SOURCE_DIR}"` for every CTest
// executable, so `data_path()` and `load_file()` work uniformly. Standalone
// consumers get `.` unless they provide their own source-data root.
//
// Usage:
//
//   #include <ogi/test.hpp>
//
//   static void test_xxx() {
//     CHECK(some_invariant);
//     // ...
//   }
//
//   int main() {
//     test_xxx();
//     test_yyy();
//     return ogi::test::report("test_thing");
//   }
//
// For tests that load data files:
//
//   auto buf = ogi::test::load_file("README.md");
//   if (!buf.empty()) {
//     // inspect buf.data.get(), buf.len
//   }

namespace ogi::test {

// Failure counter incremented by CHECK on each failed assertion.
// `inline` makes this a single shared definition across translation
// units in the same binary.  Updated via `ogi::atomic_fetch_add` in
// the CHECK macros so multi-threaded tests can increment safely;
// single-threaded tests pay a negligible `lock xadd` per failed check,
// fine at test scale.  Storage stays a plain `int` — the project's `atomic_*`
// free functions operate on `int*` directly, no `_Atomic` needed.
inline int failures = 0;

// Reports the test result.  Prints "PASS: <name>" and returns
// EXIT_SUCCESS if no CHECK has failed; otherwise prints a failure
// summary to stderr and returns EXIT_FAILURE.  Use as the last
// statement of main: `return ogi::test::report("test_xxx");`.
inline int report(char const* name) noexcept {
  int f = ogi::atomic_load(&failures, ogi::memory_order::relaxed);
  if (f > 0) {
    fprintf(stderr, "\nFAILED: %d check(s)\n", f);
    return EXIT_FAILURE;
  }
  printf("PASS: %s\n", name);
  return EXIT_SUCCESS;
}

// Joins OGI_SRCROOT and `rel` with a path separator.  Used by
// load_file() and by tests that need to construct a project-relative
// path for a function that takes a `char const*` directly.
inline ogi::string<512> data_path(char const* rel) noexcept {
  ogi::string<512> p{OGI_SRCROOT};
  p.push(rel);
  return p;
}

// Owning byte buffer holding the contents of a file loaded by
// `load_file`.  Move-only via `unique_ptr<byte, malloc_delete>`;
// freed at scope exit by `::free()` (no destructors run, the buffer
// holds raw bytes).  An empty buffer (`len == 0`, `data == nullptr`)
// signals load failure — `load_file` increments `failures` in that
// case so the test still reports the error.
struct file_buf {
  ogi::unique_ptr<ogi::byte, ogi::malloc_delete> data;
  ogi::size_t len{0};

  bool empty() const noexcept { return len == 0; }
};

// Loads the file at `<OGI_SRCROOT>/<rel>` into a malloc-backed
// `file_buf`.  On any error (open/stat/read failure or empty file),
// increments `failures`, prints a diagnostic to stderr, and returns
// an empty buffer.
inline file_buf load_file(char const* rel) noexcept {
  auto path = data_path(rel);
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    fprintf(stderr, "FAIL: cannot open %s\n", path.c_str());
    ogi::atomic_fetch_add(&failures, 1, ogi::memory_order::relaxed);
    return {};
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size == 0) {
    fprintf(stderr, "FAIL: cannot stat or empty %s\n", path.c_str());
    ogi::atomic_fetch_add(&failures, 1, ogi::memory_order::relaxed);
    close(fd);
    return {};
  }
  ogi::unique_ptr<ogi::byte, ogi::malloc_delete> buf{
      static_cast<ogi::byte*>(malloc(static_cast<size_t>(st.st_size)))};
  ssize_t n = read(fd, buf.get(), static_cast<size_t>(st.st_size));
  close(fd);
  if (n != st.st_size) {
    fprintf(stderr, "FAIL: short read %s\n", path.c_str());
    ogi::atomic_fetch_add(&failures, 1, ogi::memory_order::relaxed);
    return {};
  }
  return {ogi::move(buf), static_cast<ogi::size_t>(n)};
}

// Global opt-in flag for long-running test sections.  Set by
// `parse_args()` from argv.  Tests that wrap expensive bodies
// behind `if (ogi::test::slow())` run them only when `--slow` is
// passed on the command line.  Defaults to false so normal CTest runs
// stay fast by default; invoke a built test binary directly with
// `--slow` to exercise the full body.
inline bool slow_enabled = false;

// Parses argv for `--slow` and sets `slow_enabled` accordingly.
// Call as the first statement of main() for any test that has
// slow sections.  Unknown arguments are silently ignored so new
// flags can be added without breaking callers that don't know
// about them yet.  Tests without slow sections need not call
// this and can keep the argumentless main() signature.
//
// The string comparison is inlined as a small char-by-char loop
// to avoid pulling in `<string.h>` — `<string.h>` would drag in
// the libc `::memcpy` and collide with the project's own
// `ogi::magic::memcpy` at unqualified lookup sites.
inline void parse_args(int argc, char** argv) noexcept {
  for (int i = 1; i < argc; ++i) {
    char const* a = argv[i];
    char const* b = "--slow";
    while (*a && *a == *b) { ++a; ++b; }
    if (*a == 0 && *b == 0) {
      slow_enabled = true;
    }
  }
}

// Returns true if long-running test sections should execute.
// Use as `if (ogi::test::slow()) { /* expensive body */ }` inside
// a main() that has already called `parse_args(argc, argv)`.
inline bool slow() noexcept { return slow_enabled; }

// Dynamically allocated metadata storage for allocator tests.  New allocator
// metadata layouts may require alignment and size that are unsuitable for
// unaligned stack `char[]` fixtures.
template <class A>
class metadata_buffer {
  unique_ptr<char, malloc_delete> ptr_;

  static char* allocate() noexcept {
    void* p = nullptr;
    size_t alignment = A::metadata_alignment;
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    if (posix_memalign(&p, alignment, A::metadata_size) != 0) return nullptr;
    return static_cast<char*>(p);
  }

 public:
  metadata_buffer() noexcept : ptr_{allocate()} {
    detail::assert_that(ptr_.get() != nullptr);
  }

  metadata_buffer(metadata_buffer const&) = delete;
  metadata_buffer& operator=(metadata_buffer const&) = delete;

  char* data() const noexcept { return ptr_.get(); }
};

}  // namespace ogi::test

// CHECK(expr) — increments ogi::test::failures and prints a
// diagnostic to stderr if `expr` evaluates false.  Macro form (not a
// function) so __FILE__/__LINE__/#expr expand at the call site.
// Uses `ogi::atomic_fetch_add` so multi-threaded tests can increment
// safely; single-threaded tests pay a negligible `lock xadd`.
#define CHECK(expr)                                                    \
  do {                                                                 \
    if (!(expr)) {                                                     \
      fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
      ::ogi::atomic_fetch_add(&::ogi::test::failures, 1,               \
                              ::ogi::memory_order::relaxed);           \
    }                                                                  \
  } while (0)

// CHECK_NEAR(a, b, tol) — increments ogi::test::failures and prints
// a diagnostic to stderr if `|a - b| > tol`.  Operands are cast to
// double for the `%g` diagnostic format; the comparison itself uses
// the operand types.  Intended for numeric tests of floating-point
// values where strict equality is inappropriate.
#define CHECK_NEAR(a, b, tol)                                          \
  do {                                                                 \
    if (fabs((a) - (b)) > (tol)) {                                     \
      fprintf(stderr, "FAIL: %s:%d: |%g - %g| > %g\n", __FILE__,       \
              __LINE__, (double)(a), (double)(b), (double)(tol));      \
      ::ogi::atomic_fetch_add(&::ogi::test::failures, 1,               \
                              ::ogi::memory_order::relaxed);           \
    }                                                                  \
  } while (0)
