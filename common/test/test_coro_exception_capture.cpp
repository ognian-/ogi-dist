#include <ogi/coro/task.hpp>
#include <ogi/coro/when_all.hpp>
#include <ogi/coro/when_any.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/utility.hpp>

#include <stdio.h>
#include <stdlib.h>

#include "coro_test_owner.hpp"

// The phase-25 scaffold could be compiled with these runtime checks disabled.
// Phase 26 enables them by default; downstream bisects may still opt out by
// defining OGI_ENABLE_EXCEPTION_CAPTURE_RUNTIME_TESTS=0.
#ifndef OGI_ENABLE_EXCEPTION_CAPTURE_RUNTIME_TESTS
#define OGI_ENABLE_EXCEPTION_CAPTURE_RUNTIME_TESTS 1
#endif

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

namespace {

struct exception_capture_inline_trait {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::inline_only;
  static constexpr ogi::priority_t priority = 1;
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::none;
  static constexpr ogi::context_kind context = ogi::context_kind::tls_only;
  static constexpr ogi::error_kind error_mode =
      ogi::error_kind::exception_capture;
  using frame_provider = ogi::hosted_cache_aligned_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};
static_assert(ogi::validate_coro_trait_dag<exception_capture_inline_trait>());

struct expected_exception {
  int code;
};

struct tracked_result {
  int value = 0;
  int* live = nullptr;

  tracked_result(int v, int* count) noexcept : value{v}, live{count} {
    ++*live;
  }
  tracked_result(tracked_result const&) = delete;
  tracked_result& operator=(tracked_result const&) = delete;
  tracked_result(tracked_result&& other) noexcept
      : value{other.value}, live{other.live} {
    if (live) ++*live;
  }
  ~tracked_result() noexcept {
    if (live) --*live;
  }
};

using capture_int_task = ogi::task<int, exception_capture_inline_trait>;
using capture_void_task = ogi::task<void, exception_capture_inline_trait>;
using capture_tracked_task =
    ogi::task<tracked_result, exception_capture_inline_trait>;
using capture_hybrid_executor = ogi::work_stealing_executor<ogi::hybrid_trait>;
using capture_hybrid_int_task = ogi::task<int, ogi::hybrid_trait>;
using capture_hybrid_void_task = ogi::task<void, ogi::hybrid_trait>;

[[maybe_unused]] capture_int_task capture_value_success() { co_return 42; }

[[maybe_unused]] capture_void_task capture_void_success() { co_return; }

[[maybe_unused]] capture_int_task capture_value_throws() {
  throw expected_exception{17};
  co_return 0;
}

[[maybe_unused]] capture_void_task capture_void_throws() {
  throw expected_exception{23};
  co_return;
}

[[maybe_unused]] capture_int_task catch_value_exception() {
  try {
    (void)co_await capture_value_throws();
  } catch (const expected_exception& e) {
    co_return e.code;
  }
  co_return -1;
}

[[maybe_unused]] capture_int_task catch_void_exception() {
  try {
    co_await capture_void_throws();
  } catch (const expected_exception& e) {
    co_return e.code;
  }
  co_return -1;
}

[[maybe_unused]] capture_int_task await_successful_value() {
  int value = co_await capture_value_success();
  co_return value;
}

[[maybe_unused]] capture_int_task await_successful_void() {
  co_await capture_void_success();
  co_return 1;
}

[[maybe_unused]] capture_int_task catch_when_all_value_exception() {
  try {
    auto results = co_await ogi::when_all<exception_capture_inline_trait>(
        capture_value_success(), capture_value_throws());
    (void)results;
  } catch (const expected_exception& e) {
    co_return e.code;
  }
  co_return -1;
}

[[maybe_unused]] capture_tracked_task capture_tracked_success(int* live) {
  co_return tracked_result{42, live};
}

[[maybe_unused]] capture_int_task catch_when_all_partial_result_exception(
    int* live) {
  try {
    auto results = co_await ogi::when_all<exception_capture_inline_trait>(
        capture_tracked_success(live), capture_value_throws());
    (void)results;
  } catch (const expected_exception& e) {
    co_return e.code;
  }
  co_return -1;
}

[[maybe_unused]] capture_int_task capture_value_throws_second() {
  throw expected_exception{29};
  co_return 0;
}

[[maybe_unused]] capture_int_task catch_when_any_default_exception() {
  try {
    auto result = co_await ogi::when_any<exception_capture_inline_trait>(
        capture_value_throws(), capture_value_success());
    (void)result;
  } catch (const expected_exception& e) {
    co_return e.code;
  }
  co_return -1;
}

[[maybe_unused]] capture_int_task when_any_winner_over_loser_exception() {
  ogi::fanout_options options{
      ogi::fanout_error_policy::winner_over_loser_error};
  auto result = co_await ogi::when_any<exception_capture_inline_trait>(
      options, capture_value_throws(), capture_value_success());
  if (result.index != 1) co_return -1;
  co_return result.value;
}

[[maybe_unused]] capture_int_task catch_when_any_all_failed() {
  ogi::fanout_options options{
      ogi::fanout_error_policy::winner_over_loser_error};
  try {
    auto result = co_await ogi::when_any<exception_capture_inline_trait>(
        options, capture_value_throws(), capture_value_throws_second());
    (void)result;
  } catch (const expected_exception& e) {
    co_return e.code;
  }
  co_return -1;
}

[[maybe_unused]] capture_int_task when_any_void_winner_over_loser_exception() {
  ogi::fanout_options options{
      ogi::fanout_error_policy::winner_over_loser_error};
  auto result = co_await ogi::when_any<exception_capture_inline_trait>(
      options, capture_void_throws(), capture_void_success());
  co_return result.index == 1 ? 1 : -1;
}

[[maybe_unused]] capture_hybrid_int_task hybrid_value_success(
    capture_hybrid_executor& exec) {
  co_await exec.schedule();
  co_return 42;
}

[[maybe_unused]] capture_hybrid_void_task hybrid_void_success(
    capture_hybrid_executor& exec) {
  co_await exec.schedule();
  co_return;
}

[[maybe_unused]] capture_hybrid_int_task hybrid_value_throws(
    capture_hybrid_executor& exec) {
  co_await exec.schedule();
  throw expected_exception{31};
  co_return 0;
}

[[maybe_unused]] capture_hybrid_void_task hybrid_void_throws(
    capture_hybrid_executor& exec) {
  co_await exec.schedule();
  throw expected_exception{37};
  co_return;
}

[[maybe_unused]] capture_hybrid_int_task catch_hybrid_value_exception(
    capture_hybrid_executor& exec) {
  try {
    (void)co_await hybrid_value_throws(exec);
  } catch (const expected_exception& e) {
    co_return e.code;
  }
  co_return -1;
}

[[maybe_unused]] capture_hybrid_int_task catch_hybrid_void_exception(
    capture_hybrid_executor& exec) {
  try {
    co_await hybrid_void_throws(exec);
  } catch (const expected_exception& e) {
    co_return e.code;
  }
  co_return -1;
}

[[maybe_unused]] capture_hybrid_int_task await_hybrid_successful_value(
    capture_hybrid_executor& exec) {
  int value = co_await hybrid_value_success(exec);
  co_return value;
}

[[maybe_unused]] capture_hybrid_int_task await_hybrid_successful_void(
    capture_hybrid_executor& exec) {
  co_await hybrid_void_success(exec);
  co_return 1;
}

}  // namespace

#if OGI_ENABLE_EXCEPTION_CAPTURE_RUNTIME_TESTS

static_assert(!noexcept(
    ogi::declval<capture_int_task&&>().operator co_await().await_resume()));
static_assert(!noexcept(
    ogi::declval<capture_void_task&&>().operator co_await().await_resume()));
static_assert(!noexcept(ogi::declval<capture_hybrid_int_task&&>()
                            .operator co_await()
                            .await_resume()));
static_assert(!noexcept(ogi::declval<capture_hybrid_void_task&&>()
                            .operator co_await()
                            .await_resume()));
static_assert(noexcept(ogi::declval<ogi::task<int, ogi::inline_trait>&&>()
                           .operator co_await()
                           .await_resume()));
static_assert(noexcept(ogi::declval<ogi::task<int, ogi::cpu_trait>&&>()
                           .operator co_await()
                           .await_resume()));

int main() {
  // Enabled in phase 26: exception_capture tasks should capture exceptions in
  // promise_type::unhandled_exception() and rethrow them from await_resume(),
  // where the awaiting coroutine body can catch them normally.
  {
    auto t = catch_value_exception();
    t.handle().resume();
    CHECK(t.handle().done(), "value exception parent done");
    CHECK(t.handle().promise().result() == 17,
          "value task exception rethrown from await_resume");
  }
  printf("PASS: exception_capture_value\n");

  {
    auto t = catch_void_exception();
    t.handle().resume();
    CHECK(t.handle().done(), "void exception parent done");
    CHECK(t.handle().promise().result() == 23,
          "void task exception rethrown from await_resume");
  }
  printf("PASS: exception_capture_void\n");

  // Non-inline exception_capture uses the regular async await path.  Use
  // hybrid_trait because it is the built-in non-inline exception_capture trait.
  {
    capture_hybrid_executor exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = catch_hybrid_value_exception(exec);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 31,
          "hybrid value task exception rethrown from await_resume");
  }
  printf("PASS: exception_capture_hybrid_value\n");

  {
    capture_hybrid_executor exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = catch_hybrid_void_exception(exec);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 37,
          "hybrid void task exception rethrown from await_resume");
  }
  printf("PASS: exception_capture_hybrid_void\n");

  // Fork-task based combinators should not swallow child exceptions.
  {
    auto t = catch_when_all_value_exception();
    t.handle().resume();
    CHECK(t.handle().done(), "when_all exception parent done");
    CHECK(t.handle().promise().result() == 17,
          "when_all child exception rethrown from await_resume");
  }
  printf("PASS: exception_capture_when_all\n");

  // A successful sibling may construct its slot before another sibling
  // throws.  Rethrow cleanup destroys the active slot and never touches the
  // inactive one.
  {
    int live = 0;
    auto t = catch_when_all_partial_result_exception(&live);
    t.handle().resume();
    CHECK(t.handle().done(), "when_all partial result parent done");
    CHECK(t.handle().promise().result() == 17,
          "when_all partial result exception rethrown");
    CHECK(live == 0, "when_all partial result active lifetimes balanced");
  }
  printf("PASS: exception_capture_when_all_partial_result_lifetime\n");

  // First-wins fanout keeps the conservative historical rule by default, but
  // callers may explicitly prefer a successfully committed winner over an
  // exception from a loser. If no child succeeds, the first exception in
  // argument order remains deterministic.
  {
    auto t = catch_when_any_default_exception();
    t.handle().resume();
    CHECK(t.handle().done(), "when_any default exception parent done");
    CHECK(t.handle().promise().result() == 17,
          "when_any default loser exception dominates");
  }
  printf("PASS: exception_capture_when_any_default_error_policy\n");

  {
    auto t = when_any_winner_over_loser_exception();
    t.handle().resume();
    CHECK(t.handle().done(), "when_any winner policy parent done");
    CHECK(t.handle().promise().result() == 42,
          "when_any winner dominates loser exception");
  }
  printf("PASS: exception_capture_when_any_winner_error_policy\n");

  {
    auto t = catch_when_any_all_failed();
    t.handle().resume();
    CHECK(t.handle().done(), "when_any all failed parent done");
    CHECK(t.handle().promise().result() == 17,
          "when_any all failed rethrows first argument exception");
  }
  printf("PASS: exception_capture_when_any_all_failed\n");

  {
    auto t = when_any_void_winner_over_loser_exception();
    t.handle().resume();
    CHECK(t.handle().done(), "when_any void winner policy parent done");
    CHECK(t.handle().promise().result() == 1,
          "when_any void winner dominates loser exception");
  }
  printf("PASS: exception_capture_when_any_void_winner_error_policy\n");

  // Successful tasks with exception_capture should continue to return values
  // normally; fail_fast traits remain covered by existing tests and must still
  // trap on unhandled exceptions rather than capturing them.
  {
    auto t = await_successful_value();
    t.handle().resume();
    CHECK(t.handle().done(), "successful value parent done");
    CHECK(t.handle().promise().result() == 42,
          "successful value still returned");
  }
  printf("PASS: exception_capture_success_value\n");

  {
    auto t = await_successful_void();
    t.handle().resume();
    CHECK(t.handle().done(), "successful void parent done");
    CHECK(t.handle().promise().result() == 1, "successful void await resumed");
  }
  printf("PASS: exception_capture_success_void\n");

  {
    capture_hybrid_executor exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = await_hybrid_successful_value(exec);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 42,
          "hybrid successful value still returned");
  }
  printf("PASS: exception_capture_hybrid_success_value\n");

  {
    capture_hybrid_executor exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = await_hybrid_successful_void(exec);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 1,
          "hybrid successful void await resumed");
  }
  printf("PASS: exception_capture_hybrid_success_void\n");

  return EXIT_SUCCESS;
}

#else

int main() {
  printf(
      "PASS: exception_capture_scaffold (runtime checks disabled by "
      "macro)\n");
  return EXIT_SUCCESS;
}

#endif
