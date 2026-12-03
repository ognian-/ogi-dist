#include <coroutine>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include <ogi/coro/when_all.hpp>
#include <ogi/coro/when_any.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/atomic.hpp>

#include "coro_test_owner.hpp"

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

using ogi::cpu_trait;
using ogi::inline_trait;
using ogi::task;

// ── helpers ──────────────────────────────────────────────────────

static void spin_until(m::size_t* counter, m::size_t target) {
  while (m::atomic_load(counter, m::memory_order::acquire) < target) {
  }
}

struct fork_destroy_executor {
  m::size_t enqueued = 0;
  m::size_t destroyed = 0;

  void post(std::coroutine_handle<>) noexcept {}
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return h;
  }
  bool running_in_this_thread() const noexcept { return true; }
  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    ++enqueued;
    if (h) {
      h.destroy();
      ++destroyed;
    }
  }
  m::size_t drain_destroy(m::size_t) noexcept { return 0; }
};

ogi::detail::fork_task<cpu_trait> fork_destroy_probe() { co_return; }

// ── test coroutines for when_all ─────────────────────────────────

task<int, inline_trait> returns_10() { co_return 10; }
task<int, inline_trait> returns_20() { co_return 20; }
task<int, inline_trait> returns_30() { co_return 30; }

task<int, inline_trait> test_when_all_2() {
  auto [a, b] =
      co_await ogi::when_all<inline_trait>(returns_10(), returns_20());
  co_return a + b;
}

task<int, inline_trait> test_when_all_3() {
  auto [a, b, c] = co_await ogi::when_all<inline_trait>(
      returns_10(), returns_20(), returns_30());
  co_return a + b + c;
}

// ── test coroutines for when_all void ────────────────────────────

task<void, inline_trait> returns_void() { co_return; }

task<void, inline_trait> test_when_all_void() {
  co_await ogi::when_all<inline_trait>(returns_void(), returns_void());
}

// ── test coroutines for when_any ─────────────────────────────────

task<int, inline_trait> test_when_any_inline() {
  auto [idx, val] =
      co_await ogi::when_any<inline_trait>(returns_10(), returns_20());
  // First task always wins with inline_trait (synchronous).
  co_return static_cast<int>(idx * 100) + val;
}

// ── executor-based test coroutines ───────────────────────────────

task<int, cpu_trait> pool_child(ogi::work_stealing_executor<>& exec,
                                int value) {
  co_await exec.schedule();
  co_return value;
}

task<int, cpu_trait> test_when_all_on_pool(
    ogi::work_stealing_executor<>& exec) {
  auto [a, b, c] = co_await ogi::when_all<cpu_trait>(
      pool_child(exec, 10), pool_child(exec, 20), pool_child(exec, 30));
  co_return a + b + c;
}

// when_any on pool: varying "duration" via spin.
task<int, cpu_trait> fast_child(ogi::work_stealing_executor<>& exec) {
  co_await exec.schedule();
  co_return 1;
}

task<int, cpu_trait> slow_child(ogi::work_stealing_executor<>& exec) {
  co_await exec.schedule();
  // Spin to simulate slow work.
  for (int i = 0; i < 100000; ++i) {
    asm volatile("" : : : "memory");
  }
  co_return 2;
}

task<int, cpu_trait> test_when_any_on_pool(
    ogi::work_stealing_executor<>& exec) {
  auto r =
      co_await ogi::when_any<cpu_trait>(fast_child(exec), slow_child(exec));
  co_return r.value;
}

// Stress test: when_all with 64 tasks on pool.
// Use a helper to create the 64 tasks via __integer_pack expansion.

task<int, cpu_trait> counter_child(ogi::work_stealing_executor<>& exec,
                                   m::size_t* counter) {
  co_await exec.schedule();
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::relaxed);
  co_return 1;
}

template <m::size_t... Is>
task<void, cpu_trait> test_when_all_stress_impl(
    ogi::work_stealing_executor<>& exec, m::size_t* counter,
    ogi::index_sequence<Is...>) {
  auto results = co_await ogi::when_all<cpu_trait>(
      ((void)Is, counter_child(exec, counter))...);
  // All 64 tasks completed — counter should be 64.
  (void)results;
}

task<void, cpu_trait> test_when_all_stress(ogi::work_stealing_executor<>& exec,
                                           m::size_t* counter) {
  co_await test_when_all_stress_impl(exec, counter,
                                     ogi::make_index_sequence<64>{});
}

task<void, cpu_trait> record_start_thread(pthread_t caller,
                                          m::size_t* caller_starts) {
  if (pthread_equal(pthread_self(), caller))
    m::atomic_fetch_add(caller_starts, m::size_t{1}, m::memory_order::release);
  co_return;
}

task<void, cpu_trait> test_explicit_inline_start(pthread_t caller,
                                                 m::size_t* caller_starts) {
  co_await ogi::when_all_inline<cpu_trait>(
      record_start_thread(caller, caller_starts),
      record_start_thread(caller, caller_starts));
}

task<void, cpu_trait> test_explicit_scheduled_start(pthread_t caller,
                                                    m::size_t* caller_starts) {
  co_await ogi::when_all_scheduled<cpu_trait>(
      record_start_thread(caller, caller_starts),
      record_start_thread(caller, caller_starts));
}

task<int, cpu_trait> gated_race_child(ogi::work_stealing_executor<>& exec,
                                      m::size_t* ready, m::size_t* release,
                                      int value) {
  co_await exec.schedule();
  m::atomic_fetch_add(ready, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(release, m::memory_order::acquire) == 0) {
  }
  co_return value;
}

task<int, cpu_trait> scheduled_winner_race(ogi::work_stealing_executor<>& exec,
                                           m::size_t* ready,
                                           m::size_t* release) {
  auto winner = co_await ogi::when_any_scheduled<cpu_trait>(
      gated_race_child(exec, ready, release, 11),
      gated_race_child(exec, ready, release, 22));
  co_return winner.value;
}

// ── main ─────────────────────────────────────────────────────────

int main() {
  // 0. fork_task completed frames are transferred to the destroy owner.
  {
    fork_destroy_executor exec;
    ogi::test::with_owner_guard owner{exec};
    auto f = fork_destroy_probe();
    ogi::detail::done_count dc{1, std::noop_coroutine()};
    auto h = f.handle;
    f.handle = {};
    h.promise().dc = &dc;
    h.resume();
    CHECK(h.done(), "fork_destroy_probe done");
    ogi::detail::destroy_completed_fork<cpu_trait>(h);
    CHECK(exec.enqueued == 1, "fork destroy enqueued");
    CHECK(exec.destroyed == 1, "fork destroy drained");
  }
  printf("PASS: fork_destroy_owner_transfer\n");

  // 1. when_all with 2 tasks
  {
    auto t = test_when_all_2();
    t.handle().resume();
    CHECK(t.handle().done(), "when_all_2 done");
    CHECK(t.handle().promise().result() == 30, "when_all_2 value");
  }
  printf("PASS: when_all_2\n");

  // 2. when_all with 3 tasks, different values
  {
    auto t = test_when_all_3();
    t.handle().resume();
    CHECK(t.handle().done(), "when_all_3 done");
    CHECK(t.handle().promise().result() == 60, "when_all_3 value");
  }
  printf("PASS: when_all_3\n");

  // 3. when_all with void tasks
  {
    auto t = test_when_all_void();
    t.handle().resume();
    CHECK(t.handle().done(), "when_all_void done");
  }
  printf("PASS: when_all_void\n");

  // 4. when_any inline — first task always wins
  {
    auto t = test_when_any_inline();
    t.handle().resume();
    CHECK(t.handle().done(), "when_any_inline done");
    // idx=0, val=10 → 0*100+10=10
    CHECK(t.handle().promise().result() == 10, "when_any_inline value");
  }
  printf("PASS: when_any_inline\n");

  // 5. when_all on work-stealing pool
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = test_when_all_on_pool(exec);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 60, "when_all_pool value");
  }
  printf("PASS: when_all_pool\n");

  // 6. when_any on pool — at least one completes
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = test_when_any_on_pool(exec);
    ogi::test::resume_and_wait(t);
    int val = t.handle().promise().result();
    CHECK(val == 1 || val == 2, "when_any_pool value");
  }
  printf("PASS: when_any_pool\n");

  // 7. Stress: when_all with 64 tasks on 4-thread pool
  {
    m::size_t counter = 0;
    ogi::work_stealing_executor<> exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = test_when_all_stress(exec, &counter);
    ogi::test::resume_and_wait(t);
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == 64,
          "when_all_stress_64");
  }
  printf("PASS: when_all_stress_64\n");

  // 8. The names expose whether child bodies first run on the awaiting thread
  //    or are admitted through the scheduler.
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto caller = pthread_self();
    m::size_t inline_starts{};
    m::size_t scheduled_caller_starts{};
    auto inline_task = test_explicit_inline_start(caller, &inline_starts);
    ogi::test::resume_and_wait(inline_task);
    auto scheduled_task =
        test_explicit_scheduled_start(caller, &scheduled_caller_starts);
    ogi::test::resume_and_wait(scheduled_task);
    CHECK(m::atomic_load(&inline_starts, m::memory_order::acquire) == 2,
          "when_all_inline starts on caller");
    CHECK(
        m::atomic_load(&scheduled_caller_starts, m::memory_order::acquire) == 0,
        "when_all_scheduled starts on workers");
  }
  printf("PASS: explicit_start_policy\n");

  // 9. Repeated scheduled first-wins races release two already-running
  //    children together. Both forks always complete before the parent returns.
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::test::with_owner_guard owner{exec};
    for (m::size_t iteration = 0; iteration < 200; ++iteration) {
      m::size_t ready{};
      m::size_t release{};
      auto race = scheduled_winner_race(exec, &ready, &release);
      ogi::test::task_completion done;
      done.arm(race);
      race.handle().resume();
      spin_until(&ready, 2);
      m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
      done.wait();
      auto value = race.handle().promise().result();
      CHECK(value == 11 || value == 22, "scheduled winner value");
    }
  }
  printf("PASS: scheduled_repeated_winner_races\n");

  return EXIT_SUCCESS;
}
