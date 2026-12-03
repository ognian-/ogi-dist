#include <coroutine>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ogi/coro/when_all.hpp>
#include <ogi/coro/when_any.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/optional.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/utility.hpp>

#include "coro_test_owner.hpp"

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

using ogi::cancel_kind;
using ogi::cancel_point;
using ogi::stop_callback;
using ogi::stop_source;
using ogi::stop_token;
using ogi::task;

// ── stop_callback race test helpers ─────────────────────────────

struct blocking_callback_ctx {
  stop_token tok;
  m::size_t registered = 0;
  m::size_t entered = 0;
  m::size_t release = 0;
  m::size_t dtor_started = 0;
  m::size_t dtor_done = 0;
  m::size_t fired = 0;
};

struct blocking_callback_fn {
  blocking_callback_ctx* ctx;

  void operator()() const noexcept {
    m::atomic_fetch_add(&ctx->fired, m::size_t{1}, m::memory_order::relaxed);
    m::atomic_store(&ctx->entered, m::size_t{1}, m::memory_order::release);
    while (!m::atomic_load(&ctx->release, m::memory_order::acquire))
      m::detail::cpu_relax();
  }
};

struct ordered_callback_ctx {
  m::size_t completed_fired = 0;
  m::size_t blocker_entered = 0;
  m::size_t blocker_release = 0;
  m::size_t completed_dtor_done = 0;
};

struct completed_callback_fn {
  ordered_callback_ctx* ctx;

  void operator()() const noexcept {
    m::atomic_store(&ctx->completed_fired, m::size_t{1},
                    m::memory_order::release);
  }
};

struct ordered_blocking_callback_fn {
  ordered_callback_ctx* ctx;

  void operator()() const noexcept {
    m::atomic_store(&ctx->blocker_entered, m::size_t{1},
                    m::memory_order::release);
    while (!m::atomic_load(&ctx->blocker_release, m::memory_order::acquire))
      m::detail::cpu_relax();
  }
};

struct counting_callback_fn {
  m::size_t* fired;

  void operator()() const noexcept {
    m::atomic_store(fired, m::size_t{1}, m::memory_order::release);
  }
};

struct stress_callback_ctx {
  stop_token tok;
  m::size_t* ready;
  m::size_t* go;
  m::size_t* fired;
  int index;
};

struct stress_callback_fn {
  stress_callback_ctx* ctx;

  void operator()() const noexcept {
    m::atomic_fetch_add(ctx->fired, m::size_t{1}, m::memory_order::relaxed);
    for (int spin = 0; spin < 128 + ctx->index; ++spin) m::detail::cpu_relax();
  }
};

struct stress_request_ctx {
  stop_source* src;
  m::size_t* go;
  m::size_t* stop_done;
};

// ── test trait with stop_token ──────────────────────────────────

struct test_cancel_trait {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::work_stealing;
  static constexpr ogi::priority_t priority = 1;
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::stop_token;
  static constexpr ogi::context_kind context = ogi::context_kind::io_env;
  static constexpr ogi::error_kind error_mode = ogi::error_kind::fail_fast;
  using frame_provider = ogi::hosted_cache_aligned_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};
static_assert(ogi::validate_coro_trait_dag<test_cancel_trait>());
static_assert(sizeof(ogi::promise_fields<test_cancel_trait>) >
              sizeof(ogi::promise_fields<ogi::cpu_trait>));

// ── helpers ─────────────────────────────────────────────────────

using cancel_task = task<int, test_cancel_trait>;
using cancel_void_task = task<void, test_cancel_trait>;

static long elapsed_ms_since(timespec start) noexcept {
  timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (now.tv_sec - start.tv_sec) * 1000 +
         (now.tv_nsec - start.tv_nsec) / 1000000;
}

static bool wait_until_size_at_least(m::size_t* counter, m::size_t target,
                                     char const* label) noexcept {
  timespec start;
  clock_gettime(CLOCK_MONOTONIC, &start);
#if defined(__SANITIZE_THREAD__)
  constexpr long timeout_ms = 30000;
#else
  constexpr long timeout_ms = 5000;
#endif

  for (;;) {
    auto value = m::atomic_load(counter, m::memory_order::acquire);
    if (value >= target) return true;
    if (elapsed_ms_since(start) > timeout_ms) {
      fprintf(stderr, "TIMEOUT [%s]: counter=%zu target=%zu\n", label, value,
              target);
      return false;
    }
    sched_yield();
  }
}

static bool wait_until_byte_set(m::uint8_t* flag, char const* label) noexcept {
  timespec start;
  clock_gettime(CLOCK_MONOTONIC, &start);
#if defined(__SANITIZE_THREAD__)
  constexpr long timeout_ms = 30000;
#else
  constexpr long timeout_ms = 5000;
#endif

  for (;;) {
    auto value = m::atomic_load(flag, m::memory_order::acquire);
    if (value != 0) return true;
    if (elapsed_ms_since(start) > timeout_ms) {
      fprintf(stderr, "TIMEOUT [%s]: flag=%u\n", label,
              static_cast<unsigned>(value));
      return false;
    }
    sched_yield();
  }
}

static bool child_exits_by_signal(void (*fn)() noexcept,
                                  char const* label) noexcept {
  pid_t pid = fork();
  if (pid < 0) {
    perror("fork");
    return false;
  }
  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  if (waitpid(pid, &status, 0) < 0) {
    perror("waitpid");
    return false;
  }
  if (WIFSIGNALED(status)) return true;

  if (WIFEXITED(status)) {
    fprintf(stderr, "FAIL: %s child exited normally with status %d\n", label,
            WEXITSTATUS(status));
  } else {
    fprintf(stderr, "FAIL: %s child did not terminate by signal\n", label);
  }
  return false;
}

// ── test coroutines ─────────────────────────────────────────────

cancel_task cancellable_returns_42() {
  if (co_await cancel_point{}) co_return -1;
  co_return 42;
}

cancel_task cancellable_returns_early() {
  // Parent stop will be bridged into the promise-local source before start.
  if (co_await cancel_point{}) co_return -1;
  co_return 42;
}

struct initial_parent_cancel_state {
  m::size_t cancel_seen = 0;
  m::size_t reached_after_first_check = 0;
};

cancel_task observes_parent_stop_before_body(
    initial_parent_cancel_state* state) {
  if (co_await cancel_point{}) {
    m::atomic_store(&state->cancel_seen, m::size_t{1},
                    m::memory_order::release);
    co_return -1;
  }
  m::atomic_store(&state->reached_after_first_check, m::size_t{1},
                  m::memory_order::release);
  co_return 42;
}

struct direct_parent_child_cancel_state {
  m::size_t child_started = 0;
  m::size_t child_pre_stop_checks = 0;
  m::size_t child_cancel_seen = 0;
  m::size_t child_release_without_cancel = 0;
};

struct destroy_request_cancel_state {
  m::size_t started = 0;
  m::size_t pre_stop_checks = 0;
  m::size_t cancel_seen = 0;
  m::size_t force_release = 0;
  m::size_t completed_without_cancel = 0;
  m::size_t destroy_entered = 0;
  m::size_t destroy_returned = 0;
};

cancel_task direct_parent_cancel_child(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    direct_parent_child_cancel_state* state) {
  co_await exec.schedule();
  m::atomic_store(&state->child_started, m::size_t{1},
                  m::memory_order::release);

  for (;;) {
    if (co_await cancel_point{}) {
      m::atomic_store(&state->child_cancel_seen, m::size_t{1},
                      m::memory_order::release);
      co_return -7;
    }
    m::atomic_fetch_add(&state->child_pre_stop_checks, m::size_t{1},
                        m::memory_order::release);
    if (m::atomic_load(&state->child_release_without_cancel,
                       m::memory_order::acquire))
      co_return 7;
    for (int spin = 0; spin < 128; ++spin) m::detail::cpu_relax();
  }
}

cancel_task direct_parent_cancel_parent(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    direct_parent_child_cancel_state* state) {
  int r = co_await direct_parent_cancel_child(exec, state);
  co_return r;
}

cancel_void_task destroy_request_cancel_loop(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    destroy_request_cancel_state* state) {
  co_await exec.schedule();
  m::atomic_store(&state->started, m::size_t{1}, m::memory_order::release);

  for (;;) {
    if (co_await cancel_point{}) {
      m::atomic_store(&state->cancel_seen, m::size_t{1},
                      m::memory_order::release);
      co_return;
    }
    m::atomic_fetch_add(&state->pre_stop_checks, m::size_t{1},
                        m::memory_order::release);
    if (m::atomic_load(&state->force_release, m::memory_order::acquire)) {
      m::atomic_store(&state->completed_without_cancel, m::size_t{1},
                      m::memory_order::release);
      co_return;
    }
    for (int spin = 0; spin < 128; ++spin) m::detail::cpu_relax();
  }
}

cancel_task pool_fast(ogi::work_stealing_executor<test_cancel_trait>& exec) {
  co_await exec.schedule();
  co_return 1;
}

cancel_task pool_slow(ogi::work_stealing_executor<test_cancel_trait>& exec) {
  co_await exec.schedule();
  for (int i = 0; i < 1000000; ++i) {
    if (co_await cancel_point{}) co_return -1;
    asm volatile("" : : : "memory");
  }
  co_return 2;
}

cancel_task test_when_any_cancel(
    ogi::work_stealing_executor<test_cancel_trait>& exec) {
  auto r = co_await ogi::when_any<test_cancel_trait>(pool_fast(exec),
                                                     pool_slow(exec));
  co_return r.value;
}

struct when_any_parent_cancel_state {
  m::size_t started = 0;
  m::size_t pre_stop_checks = 0;
  m::size_t cancel_seen = 0;
  m::size_t release_without_cancel = 0;
};

cancel_task when_any_parent_cancel_child(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    when_any_parent_cancel_state* state, int id) {
  co_await exec.schedule();
  m::atomic_fetch_add(&state->started, m::size_t{1}, m::memory_order::release);

  for (;;) {
    if (co_await cancel_point{}) {
      m::atomic_fetch_add(&state->cancel_seen, m::size_t{1},
                          m::memory_order::release);
      co_return -id;
    }
    m::atomic_fetch_add(&state->pre_stop_checks, m::size_t{1},
                        m::memory_order::release);
    if (m::atomic_load(&state->release_without_cancel,
                       m::memory_order::acquire))
      co_return id;
    for (int spin = 0; spin < 128; ++spin) m::detail::cpu_relax();
  }
}

cancel_void_task when_any_parent_cancel_void_child(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    when_any_parent_cancel_state* state) {
  co_await exec.schedule();
  m::atomic_fetch_add(&state->started, m::size_t{1}, m::memory_order::release);

  for (;;) {
    if (co_await cancel_point{}) {
      m::atomic_fetch_add(&state->cancel_seen, m::size_t{1},
                          m::memory_order::release);
      co_return;
    }
    m::atomic_fetch_add(&state->pre_stop_checks, m::size_t{1},
                        m::memory_order::release);
    if (m::atomic_load(&state->release_without_cancel,
                       m::memory_order::acquire))
      co_return;
    for (int spin = 0; spin < 128; ++spin) m::detail::cpu_relax();
  }
}

cancel_task test_when_any_parent_cancel_nonvoid(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    when_any_parent_cancel_state* state) {
  auto r = co_await ogi::when_any<test_cancel_trait>(
      when_any_parent_cancel_child(exec, state, 1),
      when_any_parent_cancel_child(exec, state, 2));
  co_return r.value;
}

cancel_task test_when_any_parent_cancel_void(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    when_any_parent_cancel_state* state) {
  co_await ogi::when_any<test_cancel_trait>(
      when_any_parent_cancel_void_child(exec, state),
      when_any_parent_cancel_void_child(exec, state));
  co_return static_cast<int>(
      m::atomic_load(&state->cancel_seen, m::memory_order::acquire));
}

cancel_task test_when_all_parent_cancel_nonvoid(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    when_any_parent_cancel_state* state) {
  auto [a, b] = co_await ogi::when_all<test_cancel_trait>(
      when_any_parent_cancel_child(exec, state, 1),
      when_any_parent_cancel_child(exec, state, 2));
  co_return a + b;
}

cancel_task test_when_all_parent_cancel_void(
    ogi::work_stealing_executor<test_cancel_trait>& exec,
    when_any_parent_cancel_state* state) {
  co_await ogi::when_all<test_cancel_trait>(
      when_any_parent_cancel_void_child(exec, state),
      when_any_parent_cancel_void_child(exec, state));
  co_return static_cast<int>(
      m::atomic_load(&state->cancel_seen, m::memory_order::acquire));
}

// when_all with cancel_point children
cancel_task pool_child_cancel(
    ogi::work_stealing_executor<test_cancel_trait>& exec, int val) {
  co_await exec.schedule();
  if (co_await cancel_point{}) co_return -1;
  co_return val;
}

cancel_task test_when_all_cancel(
    ogi::work_stealing_executor<test_cancel_trait>& exec) {
  auto [a, b] = co_await ogi::when_all<test_cancel_trait>(
      pool_child_cancel(exec, 10), pool_child_cancel(exec, 20));
  co_return a + b;
}

static int run_direct_parent_child_cancel() {
  ogi::work_stealing_executor<test_cancel_trait> exec{2};
  ogi::test::with_owner_guard owner{exec};
  direct_parent_child_cancel_state state;
  stop_source src;
  auto t = direct_parent_cancel_parent(exec, &state);
  t.set_parent_token(src.get_token());

  ogi::test::task_completion done;
  done.arm(t);
  t.handle().resume();

  bool started =
      wait_until_size_at_least(&state.child_started, m::size_t{1},
                               "direct_parent_child_cancel_child_started");
  if (!started) {
    m::atomic_store(&state.child_release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done, "direct_parent_child_cancel_start_cleanup");
  }
  CHECK(started, "direct parent/child cancellation child started");

  bool checked_before_stop =
      wait_until_size_at_least(&state.child_pre_stop_checks, m::size_t{1},
                               "direct_parent_child_cancel_pre_stop_check");
  if (!checked_before_stop) {
    m::atomic_store(&state.child_release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done, "direct_parent_child_cancel_check_cleanup");
  }
  CHECK(checked_before_stop,
        "direct parent/child not cancelled before parent stop");

  bool pending_before_stop =
      m::atomic_load(&done.done, m::memory_order::acquire) == 0;
  bool clean_before_stop =
      m::atomic_load(&state.child_cancel_seen, m::memory_order::acquire) == 0;
  if (!pending_before_stop || !clean_before_stop) {
    m::atomic_store(&state.child_release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "direct_parent_child_cancel_prereq_cleanup");
  }
  CHECK(pending_before_stop, "direct parent/child pending before parent stop");
  CHECK(clean_before_stop,
        "direct parent/child no child cancel before parent stop");

  src.request_stop();

  bool completed =
      wait_until_byte_set(&done.done, "direct_parent_child_cancel_completed");
  if (!completed) {
    m::atomic_store(&state.child_release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    wait_until_byte_set(&done.done, "direct_parent_child_cancel_cleanup");
  }

  CHECK(completed, "direct parent/child cancellation completes");
  CHECK(t.handle().promise().result() == -7,
        "direct parent/child returns cancelled child value");
  CHECK(m::atomic_load(&state.child_cancel_seen, m::memory_order::acquire) == 1,
        "direct parent/child child observes transitive cancellation");
  return EXIT_SUCCESS;
}

static int run_destroy_requests_cancel() {
  ogi::work_stealing_executor<test_cancel_trait> exec{2};
  ogi::test::with_owner_guard owner{exec};
  destroy_request_cancel_state state;

  auto* tp = new ogi::joining_task<void, test_cancel_trait>{
      destroy_request_cancel_loop(exec, &state)};
  tp->get().handle().resume();

  bool started = wait_until_size_at_least(&state.started, m::size_t{1},
                                          "destroy_request_cancel_started");
  if (!started) {
    (void)tp->get().request_cancel();
    m::atomic_store(&state.force_release, m::size_t{1},
                    m::memory_order::release);
    delete tp;
  }
  CHECK(started, "destroy-time cancellation task started");

  bool checked_before_destroy =
      wait_until_size_at_least(&state.pre_stop_checks, m::size_t{1},
                               "destroy_request_cancel_pre_stop_check");
  if (!checked_before_destroy) {
    (void)tp->get().request_cancel();
    m::atomic_store(&state.force_release, m::size_t{1},
                    m::memory_order::release);
    delete tp;
  }
  CHECK(checked_before_destroy,
        "destroy-time cancellation not cancelled before destruction");

  ogi::thread destroyer{[tp, statep = &state] {
    m::atomic_store(&statep->destroy_entered, m::size_t{1},
                    m::memory_order::release);
    delete tp;
    m::atomic_store(&statep->destroy_returned, m::size_t{1},
                    m::memory_order::release);
  }};

  bool destroy_entered =
      wait_until_size_at_least(&state.destroy_entered, m::size_t{1},
                               "destroy_request_cancel_destroy_entered");
  bool cancel_seen = wait_until_size_at_least(&state.cancel_seen, m::size_t{1},
                                              "destroy_request_cancel_seen");
  bool destroy_returned = false;
  if (cancel_seen) {
    destroy_returned =
        wait_until_size_at_least(&state.destroy_returned, m::size_t{1},
                                 "destroy_request_cancel_destroy_returned");
  }
  if (!cancel_seen || !destroy_returned) {
    m::atomic_store(&state.force_release, m::size_t{1},
                    m::memory_order::release);
  }
  destroyer.join();

  CHECK(destroy_entered, "destroy-time cancellation destroyer started");
  CHECK(cancel_seen, "joining_task destructor requested cancellation");
  CHECK(destroy_returned,
        "joining_task destructor returned after cancellation-driven final "
        "suspend");
  CHECK(m::atomic_load(&state.completed_without_cancel,
                       m::memory_order::acquire) == 0,
        "destroy-time cancellation did not use out-of-band release");
  return EXIT_SUCCESS;
}

static int run_when_any_parent_cancel_nonvoid() {
  ogi::work_stealing_executor<test_cancel_trait> exec{4};
  ogi::test::with_owner_guard owner{exec};
  when_any_parent_cancel_state state;
  stop_source src;
  auto t = test_when_any_parent_cancel_nonvoid(exec, &state);
  t.set_parent_token(src.get_token());

  ogi::test::task_completion done;
  done.arm(t);
  t.handle().resume();

  bool started = wait_until_size_at_least(
      &state.started, m::size_t{2}, "when_any_parent_cancel_nonvoid_started");
  if (!started) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_any_parent_cancel_nonvoid_start_cleanup");
  }
  CHECK(started, "when_any parent cancel nonvoid children started");

  bool checked_before_stop = wait_until_size_at_least(
      &state.pre_stop_checks, m::size_t{2},
      "when_any_parent_cancel_nonvoid_pre_stop_checks");
  if (!checked_before_stop) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_any_parent_cancel_nonvoid_check_cleanup");
  }
  CHECK(checked_before_stop,
        "when_any parent cancel nonvoid children not cancelled before "
        "parent stop");

  bool pending_before_stop =
      m::atomic_load(&done.done, m::memory_order::acquire) == 0;
  bool clean_before_stop =
      m::atomic_load(&state.cancel_seen, m::memory_order::acquire) == 0;
  if (!pending_before_stop || !clean_before_stop) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_any_parent_cancel_nonvoid_prereq_cleanup");
  }
  CHECK(pending_before_stop,
        "when_any parent cancel nonvoid pending before parent stop");
  CHECK(clean_before_stop,
        "when_any parent cancel nonvoid no child cancel before parent stop");

  src.request_stop();

  bool completed = wait_until_byte_set(
      &done.done, "when_any_parent_cancel_nonvoid_completed");
  if (!completed) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    wait_until_byte_set(&done.done, "when_any_parent_cancel_nonvoid_cleanup");
  }

  CHECK(completed, "when_any parent cancel nonvoid completes");
  CHECK(t.handle().promise().result() < 0,
        "when_any parent cancel nonvoid cancelled winner");
  CHECK(m::atomic_load(&state.cancel_seen, m::memory_order::acquire) == 2,
        "when_any parent cancel nonvoid all children cancelled");
  return EXIT_SUCCESS;
}

static int run_when_any_parent_cancel_void() {
  ogi::work_stealing_executor<test_cancel_trait> exec{4};
  ogi::test::with_owner_guard owner{exec};
  when_any_parent_cancel_state state;
  stop_source src;
  auto t = test_when_any_parent_cancel_void(exec, &state);
  t.set_parent_token(src.get_token());

  ogi::test::task_completion done;
  done.arm(t);
  t.handle().resume();

  bool started = wait_until_size_at_least(
      &state.started, m::size_t{2}, "when_any_parent_cancel_void_started");
  if (!started) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_any_parent_cancel_void_start_cleanup");
  }
  CHECK(started, "when_any parent cancel void children started");

  bool checked_before_stop =
      wait_until_size_at_least(&state.pre_stop_checks, m::size_t{2},
                               "when_any_parent_cancel_void_pre_stop_checks");
  if (!checked_before_stop) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_any_parent_cancel_void_check_cleanup");
  }
  CHECK(checked_before_stop,
        "when_any parent cancel void children not cancelled before parent "
        "stop");

  bool pending_before_stop =
      m::atomic_load(&done.done, m::memory_order::acquire) == 0;
  bool clean_before_stop =
      m::atomic_load(&state.cancel_seen, m::memory_order::acquire) == 0;
  if (!pending_before_stop || !clean_before_stop) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_any_parent_cancel_void_prereq_cleanup");
  }
  CHECK(pending_before_stop,
        "when_any parent cancel void pending before parent stop");
  CHECK(clean_before_stop,
        "when_any parent cancel void no child cancel before parent stop");

  src.request_stop();

  bool completed =
      wait_until_byte_set(&done.done, "when_any_parent_cancel_void_completed");
  if (!completed) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    wait_until_byte_set(&done.done, "when_any_parent_cancel_void_cleanup");
  }

  CHECK(completed, "when_any parent cancel void completes");
  CHECK(t.handle().promise().result() == 2,
        "when_any parent cancel void all children cancelled");
  return EXIT_SUCCESS;
}

static int run_when_all_parent_cancel_nonvoid() {
  ogi::work_stealing_executor<test_cancel_trait> exec{4};
  ogi::test::with_owner_guard owner{exec};
  when_any_parent_cancel_state state;
  stop_source src;
  auto t = test_when_all_parent_cancel_nonvoid(exec, &state);
  t.set_parent_token(src.get_token());

  ogi::test::task_completion done;
  done.arm(t);
  t.handle().resume();

  bool started = wait_until_size_at_least(
      &state.started, m::size_t{2}, "when_all_parent_cancel_nonvoid_started");
  if (!started) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_all_parent_cancel_nonvoid_start_cleanup");
  }
  CHECK(started, "when_all parent cancel nonvoid children started");

  bool checked_before_stop = wait_until_size_at_least(
      &state.pre_stop_checks, m::size_t{2},
      "when_all_parent_cancel_nonvoid_pre_stop_checks");
  if (!checked_before_stop) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_all_parent_cancel_nonvoid_check_cleanup");
  }
  CHECK(checked_before_stop,
        "when_all parent cancel nonvoid children not cancelled before "
        "parent stop");

  bool pending_before_stop =
      m::atomic_load(&done.done, m::memory_order::acquire) == 0;
  bool clean_before_stop =
      m::atomic_load(&state.cancel_seen, m::memory_order::acquire) == 0;
  if (!pending_before_stop || !clean_before_stop) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_all_parent_cancel_nonvoid_prereq_cleanup");
  }
  CHECK(pending_before_stop,
        "when_all parent cancel nonvoid pending before parent stop");
  CHECK(clean_before_stop,
        "when_all parent cancel nonvoid no child cancel before parent stop");

  src.request_stop();

  bool completed = wait_until_byte_set(
      &done.done, "when_all_parent_cancel_nonvoid_completed");
  if (!completed) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    wait_until_byte_set(&done.done, "when_all_parent_cancel_nonvoid_cleanup");
  }

  CHECK(completed, "when_all parent cancel nonvoid completes");
  CHECK(t.handle().promise().result() == -3,
        "when_all parent cancel nonvoid all children cancelled");
  CHECK(m::atomic_load(&state.cancel_seen, m::memory_order::acquire) == 2,
        "when_all parent cancel nonvoid cancel count");
  return EXIT_SUCCESS;
}

static int run_when_all_parent_cancel_void() {
  ogi::work_stealing_executor<test_cancel_trait> exec{4};
  ogi::test::with_owner_guard owner{exec};
  when_any_parent_cancel_state state;
  stop_source src;
  auto t = test_when_all_parent_cancel_void(exec, &state);
  t.set_parent_token(src.get_token());

  ogi::test::task_completion done;
  done.arm(t);
  t.handle().resume();

  bool started = wait_until_size_at_least(
      &state.started, m::size_t{2}, "when_all_parent_cancel_void_started");
  if (!started) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_all_parent_cancel_void_start_cleanup");
  }
  CHECK(started, "when_all parent cancel void children started");

  bool checked_before_stop =
      wait_until_size_at_least(&state.pre_stop_checks, m::size_t{2},
                               "when_all_parent_cancel_void_pre_stop_checks");
  if (!checked_before_stop) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_all_parent_cancel_void_check_cleanup");
  }
  CHECK(checked_before_stop,
        "when_all parent cancel void children not cancelled before parent "
        "stop");

  bool pending_before_stop =
      m::atomic_load(&done.done, m::memory_order::acquire) == 0;
  bool clean_before_stop =
      m::atomic_load(&state.cancel_seen, m::memory_order::acquire) == 0;
  if (!pending_before_stop || !clean_before_stop) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    src.request_stop();
    wait_until_byte_set(&done.done,
                        "when_all_parent_cancel_void_prereq_cleanup");
  }
  CHECK(pending_before_stop,
        "when_all parent cancel void pending before parent stop");
  CHECK(clean_before_stop,
        "when_all parent cancel void no child cancel before parent stop");

  src.request_stop();

  bool completed =
      wait_until_byte_set(&done.done, "when_all_parent_cancel_void_completed");
  if (!completed) {
    m::atomic_store(&state.release_without_cancel, m::size_t{1},
                    m::memory_order::release);
    wait_until_byte_set(&done.done, "when_all_parent_cancel_void_cleanup");
  }

  CHECK(completed, "when_all parent cancel void completes");
  CHECK(t.handle().promise().result() == 2,
        "when_all parent cancel void all children cancelled");
  return EXIT_SUCCESS;
}

static void child_set_parent_token_after_start_traps() noexcept {
  ogi::work_stealing_executor<test_cancel_trait> exec{1};
  ogi::test::with_owner_guard owner{exec};
  auto t = cancellable_returns_42();
  ogi::test::task_completion done;
  done.arm(t);
  t.handle().resume();
  done.wait();

  stop_source src;
  t.set_parent_token(src.get_token());
}

// ── main ────────────────────────────────────────────────────────

int main() {
  // 1. stop_source / stop_token basic
  {
    stop_source src;
    CHECK(!src.stop_requested(), "src not stopped initially");
    auto tok = src.get_token();
    CHECK(!tok.stop_requested(), "tok not stopped initially");
    CHECK(tok.stop_possible(), "tok stop_possible");

    src.request_stop();
    CHECK(src.stop_requested(), "src stopped after request");
    CHECK(tok.stop_requested(), "tok stopped after request");
  }
  printf("PASS: stop_source_token_basic\n");

  // 2. Default stop_token
  {
    stop_token tok;
    CHECK(!tok.stop_requested(), "default not stopped");
    CHECK(!tok.stop_possible(), "default not possible");
  }
  printf("PASS: default_stop_token\n");

  // 3. stop_callback fires after registration
  {
    stop_source src;
    auto tok = src.get_token();
    bool fired = false;
    stop_callback cb{tok, [&] { fired = true; }};
    CHECK(!fired, "cb not fired before request");
    src.request_stop();
    CHECK(fired, "cb fired after request");
  }
  printf("PASS: stop_callback_fires\n");

  // 4. stop_callback fires immediately if already stopped
  {
    stop_source src;
    src.request_stop();
    auto tok = src.get_token();
    bool fired = false;
    stop_callback cb{tok, [&] { fired = true; }};
    CHECK(fired, "cb fired immediately when already stopped");
  }
  printf("PASS: stop_callback_immediate\n");

  // 5. stop_callback destructor deregisters
  {
    stop_source src;
    auto tok = src.get_token();
    bool fired = false;
    {
      stop_callback cb{tok, [&] { fired = true; }};
      // cb goes out of scope — deregisters
    }
    src.request_stop();
    CHECK(!fired, "cb did not fire after deregistration");
  }
  printf("PASS: stop_callback_deregister\n");

  // 6. stop_callback destructor waits while request_stop() invokes it.
  {
    stop_source src;
    blocking_callback_ctx ctx;
    ctx.tok = src.get_token();

    ogi::thread worker{[ctxp = &ctx] {
      {
        stop_callback cb{ctxp->tok, blocking_callback_fn{ctxp}};
        m::atomic_store(&ctxp->registered, m::size_t{1},
                        m::memory_order::release);
        while (!m::atomic_load(&ctxp->entered, m::memory_order::acquire))
          m::detail::cpu_relax();
        m::atomic_store(&ctxp->dtor_started, m::size_t{1},
                        m::memory_order::release);
      }
      m::atomic_store(&ctxp->dtor_done, m::size_t{1}, m::memory_order::release);
    }};

    while (!m::atomic_load(&ctx.registered, m::memory_order::acquire))
      m::detail::cpu_relax();
    ogi::thread requester{[srcp = &src] { srcp->request_stop(); }};
    while (!m::atomic_load(&ctx.dtor_started, m::memory_order::acquire))
      m::detail::cpu_relax();

    for (int i = 0; i < 10000; ++i) m::detail::cpu_relax();
    CHECK(m::atomic_load(&ctx.dtor_done, m::memory_order::acquire) == 0,
          "cb destructor waits during invocation");

    m::atomic_store(&ctx.release, m::size_t{1}, m::memory_order::release);
    requester.join();
    worker.join();

    CHECK(m::atomic_load(&ctx.fired, m::memory_order::acquire) == 1,
          "cb fired exactly once");
    CHECK(m::atomic_load(&ctx.dtor_done, m::memory_order::acquire) == 1,
          "cb destructor completed after invocation");
  }
  printf("PASS: stop_callback_destructor_waits\n");

  // 7. A completed callback destructor does not wait for an unrelated running
  // callback.  Because registration is LIFO, register the blocker first and
  // the completed callback second so request_stop() invokes completed first,
  // then parks in the blocker.
  {
    stop_source src;
    auto tok = src.get_token();
    ordered_callback_ctx ctx;
    m::optional<stop_callback<ordered_blocking_callback_fn>> blocker;
    m::optional<stop_callback<completed_callback_fn>> completed;

    blocker.emplace(tok, ordered_blocking_callback_fn{&ctx});
    completed.emplace(tok, completed_callback_fn{&ctx});

    ogi::thread requester{[srcp = &src] { srcp->request_stop(); }};

    bool completed_fired = wait_until_size_at_least(
        &ctx.completed_fired, m::size_t{1},
        "stop_callback_completed_before_blocker_fired");
    bool blocker_entered = wait_until_size_at_least(
        &ctx.blocker_entered, m::size_t{1},
        "stop_callback_completed_before_blocker_blocked");

    ogi::thread destroyer;
    bool completed_dtor_returned = false;
    if (completed_fired && blocker_entered) {
      destroyer = ogi::thread{[completedp = &completed, ctxp = &ctx] {
        completedp->reset();
        m::atomic_store(&ctxp->completed_dtor_done, m::size_t{1},
                        m::memory_order::release);
      }};
      completed_dtor_returned = wait_until_size_at_least(
          &ctx.completed_dtor_done, m::size_t{1},
          "stop_callback_completed_dtor_while_other_running");
    }

    m::atomic_store(&ctx.blocker_release, m::size_t{1},
                    m::memory_order::release);
    if (destroyer.joinable()) destroyer.join();
    requester.join();
    completed.reset();
    blocker.reset();

    CHECK(completed_fired, "completed callback fired before blocker");
    CHECK(blocker_entered, "blocking callback entered");
    CHECK(completed_dtor_returned,
          "completed callback destructor ignores unrelated running callback");
  }
  printf("PASS: stop_callback_completed_dtor_ignores_unrelated_running\n");

  // A committed callback that has not yet been reached by request_stop() is a
  // different case: its own node is not done, so its destructor may wait behind
  // earlier callbacks in the sequential invocation order.

  // 8. A callback whose node is done may outlive its stop_source; its
  // destructor must not dereference the drained source state.
  {
    m::optional<stop_callback<counting_callback_fn>> cb;
    m::size_t fired = 0;
    {
      stop_source src;
      cb.emplace(src.get_token(), counting_callback_fn{&fired});
      src.request_stop();
      CHECK(m::atomic_load(&fired, m::memory_order::acquire) == 1,
            "outliving callback fired");
    }
    cb.reset();
    CHECK(m::atomic_load(&fired, m::memory_order::acquire) == 1,
          "done callback destructor after source destruction");
  }
  printf("PASS: stop_callback_done_node_outlives_source\n");

  // 9. stop_callback deregistration stress racing with request_stop().
  {
    constexpr int threads = 8;
    constexpr int rounds = 64;

    for (int round = 0; round < rounds; ++round) {
      stop_source src;
      auto tok = src.get_token();
      m::size_t ready = 0;
      m::size_t go = 0;
      m::size_t stop_done = 0;
      m::size_t fired = 0;
      ogi::thread workers[threads];
      stress_callback_ctx callback_ctxs[threads];

      for (int i = 0; i < threads; ++i) {
        callback_ctxs[i] = {tok, &ready, &go, &fired, i};
        workers[i] = ogi::thread{[ctxp = &callback_ctxs[i]] {
          stop_callback cb{ctxp->tok, stress_callback_fn{ctxp}};
          m::atomic_fetch_add(ctxp->ready, m::size_t{1},
                              m::memory_order::release);
          while (!m::atomic_load(ctxp->go, m::memory_order::acquire))
            m::detail::cpu_relax();
          for (int spin = 0; spin < ctxp->index * 17; ++spin)
            m::detail::cpu_relax();
        }};
      }

      while (m::atomic_load(&ready, m::memory_order::acquire) <
             static_cast<m::size_t>(threads))
        m::detail::cpu_relax();

      stress_request_ctx request_ctx{&src, &go, &stop_done};
      ogi::thread requester{[ctxp = &request_ctx] {
        while (!m::atomic_load(ctxp->go, m::memory_order::acquire))
          m::detail::cpu_relax();
        ctxp->src->request_stop();
        m::atomic_store(ctxp->stop_done, m::size_t{1},
                        m::memory_order::release);
      }};

      m::atomic_store(&go, m::size_t{1}, m::memory_order::release);

      for (int i = 0; i < threads; ++i) workers[i].join();
      requester.join();

      CHECK(src.stop_requested(), "stress source stopped");
      CHECK(m::atomic_load(&stop_done, m::memory_order::acquire) == 1,
            "stress requester completed");
      CHECK(m::atomic_load(&fired, m::memory_order::acquire) <=
                static_cast<m::size_t>(threads),
            "stress fired at most once per callback");
    }
  }
  printf("PASS: stop_callback_concurrent_deregister_stress\n");

  // 10. cancel_point in task — promise-local source not cancelled
  {
    ogi::work_stealing_executor<test_cancel_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    auto t = cancellable_returns_42();
    CHECK(t.handle().promise().effective_stop_token().stop_possible(),
          "cancellable promise has local stop token");
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().done(), "cancellable done");
    CHECK(t.handle().promise().result() == 42,
          "cancellable returns 42 when not cancelled");
  }
  printf("PASS: cancel_point_not_cancelled\n");

  // 11. cancel_point in task — already-stopped parent bridged before start
  {
    ogi::work_stealing_executor<test_cancel_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    auto t = cancellable_returns_early();
    stop_source src;
    src.request_stop();
    t.set_parent_token(src.get_token());
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().done(), "cancelled task done");
    CHECK(t.handle().promise().result() == -1, "cancelled task returns -1");
  }
  printf("PASS: cancel_point_cancelled\n");

  // 11b. A root linked to an already-stopped parent observes cancellation at
  //      the first cancel_point after initial suspend.
  {
    ogi::work_stealing_executor<test_cancel_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    initial_parent_cancel_state state;
    stop_source src;
    src.request_stop();
    auto t = observes_parent_stop_before_body(&state);
    t.set_parent_token(src.get_token());
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == -1,
          "already-stopped parent cancels root before body work");
    CHECK(m::atomic_load(&state.cancel_seen, m::memory_order::acquire) == 1,
          "already-stopped parent seen at first cancel_point");
    CHECK(m::atomic_load(&state.reached_after_first_check,
                         m::memory_order::acquire) == 0,
          "already-stopped parent prevents post-check body work");
  }
  printf("PASS: parent_stop_before_initial_body\n");

  // 11c. Direct co_await links external -> parent-local -> child-local stop.
  {
    int rc = run_direct_parent_child_cancel();
    if (rc != EXIT_SUCCESS) return rc;
  }
  printf("PASS: direct_parent_child_cancel\n");

  // 11d. task::request_cancel() may be called before start and reports
  //      whether this call made the first local stop request.
  {
    ogi::work_stealing_executor<test_cancel_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    auto t = cancellable_returns_42();
    CHECK(t.request_cancel(), "request_cancel first request before start");
    CHECK(!t.request_cancel(), "request_cancel second request false");
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == -1,
          "request_cancel before start observed by cancel_point");
  }
  printf("PASS: task_request_cancel_before_start\n");

  // 11e. Moved-from tasks report false; a parent that already requested stop
  //      does not become a second local request.
  {
    ogi::work_stealing_executor<test_cancel_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    auto t = cancellable_returns_42();
    auto moved = ogi::move(t);
    CHECK(!t.request_cancel(), "request_cancel moved-from false");
    CHECK(moved.request_cancel(), "request_cancel moved-to first request");
  }
  {
    ogi::work_stealing_executor<test_cancel_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    stop_source src;
    src.request_stop();
    auto t = cancellable_returns_42();
    t.set_parent_token(src.get_token());
    CHECK(!t.request_cancel(),
          "request_cancel after already-stopped parent is not first");
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == -1,
          "already-stopped parent cancellation still observed");
  }
  printf("PASS: task_request_cancel_idempotent\n");

  // 11f. Destroying a started unfinished cancellation-enabled task requests
  //      its local source before joining final_suspend.
  {
    int rc = run_destroy_requests_cancel();
    if (rc != EXIT_SUCCESS) return rc;
  }
  printf("PASS: task_destroy_requests_cancel\n");

  // 12. when_any cancels siblings on pool
  {
    ogi::work_stealing_executor<test_cancel_trait> exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = test_when_any_cancel(exec);
    ogi::test::resume_and_wait(t);
    int val = t.handle().promise().result();
    // Fast child returns 1, slow child returns 2 or -1 (cancelled).
    // when_any returns whichever completes first.
    CHECK(val == 1 || val == 2, "when_any_cancel value");
  }
  printf("PASS: when_any_cancel\n");

  // 12b. when_any parent-token cancellation bridging.
  {
    int rc = run_when_any_parent_cancel_nonvoid();
    if (rc != EXIT_SUCCESS) return rc;
  }
  printf("PASS: when_any_parent_cancel_nonvoid\n");
  {
    int rc = run_when_any_parent_cancel_void();
    if (rc != EXIT_SUCCESS) return rc;
  }
  printf("PASS: when_any_parent_cancel_void\n");

  // 12c. when_all parent-token cancellation bridging.
  {
    int rc = run_when_all_parent_cancel_nonvoid();
    if (rc != EXIT_SUCCESS) return rc;
  }
  printf("PASS: when_all_parent_cancel_nonvoid\n");
  {
    int rc = run_when_all_parent_cancel_void();
    if (rc != EXIT_SUCCESS) return rc;
  }
  printf("PASS: when_all_parent_cancel_void\n");

  // 12d. set_parent_token() is a pre-start wiring API.
  CHECK(child_exits_by_signal(&child_set_parent_token_after_start_traps,
                              "set_parent_token after start"),
        "set_parent_token after start traps");
  printf("PASS: set_parent_token_after_start_traps\n");

  // 13. when_all with cancellation trait on pool
  {
    ogi::work_stealing_executor<test_cancel_trait> exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = test_when_all_cancel(exec);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 30, "when_all_cancel value");
  }
  printf("PASS: when_all_cancel\n");

  // 14. CAS race building block
  {
    m::uint8_t state = 0;
    m::size_t winner_a = 0;
    m::size_t winner_b = 0;

    ogi::thread ta{[&] {
      for (m::size_t i = 0; i < 10000; ++i) {
        m::uint8_t s = 0;
        m::atomic_store(&s, m::uint8_t{0}, m::memory_order::relaxed);
        // Simulate race on shared state.
      }
      if (ogi::detail::race_claim(&state, ogi::detail::race_state::completed))
        m::atomic_store(&winner_a, m::size_t{1}, m::memory_order::release);
    }};

    ogi::thread tb{[&] {
      for (m::size_t i = 0; i < 10000; ++i) {
        asm volatile("" : : : "memory");
      }
      if (ogi::detail::race_claim(&state, ogi::detail::race_state::cancelled))
        m::atomic_store(&winner_b, m::size_t{1}, m::memory_order::release);
    }};

    ta.join();
    tb.join();

    m::size_t a = m::atomic_load(&winner_a, m::memory_order::acquire);
    m::size_t b = m::atomic_load(&winner_b, m::memory_order::acquire);
    CHECK(a + b == 1, "exactly one CAS winner");
  }
  printf("PASS: cas_race\n");

  // 15. cpu_trait promise carries Cluster-A owner/R6 fields
  {
    static_assert(sizeof(ogi::promise_fields<ogi::cpu_trait>) >=
                  4 * sizeof(std::coroutine_handle<>));
  }
  printf("PASS: cpu_trait_cluster_a_fields\n");

  return EXIT_SUCCESS;
}
