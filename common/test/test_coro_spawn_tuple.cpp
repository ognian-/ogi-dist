// spawn_tuple — heterogeneous fan-out combinator.
//
// Tests cover:
//   1. all-non-void inline (same shape as when_all, different API)
//   2. all-void inline
//   3. mixed void + non-void inline (single non-void)
//   4. mixed void + non-void inline (multiple non-void)
//   5. leading void + trailing void (result pack in middle)
//   6. single-element non-void
//   7. single-element void
//   8. all-non-void on work-stealing pool
//   9. mixed void + non-void on pool (parallel)
//  10. stop_token trait compiles (hybrid_trait)
//  11. stop_token parent cancellation reaches spawn_tuple forks
//  12. same-executor bulk start with mixed void/non-void tasks
//  13. parent resumption waits for posted forks
//  14. off-executor bulk start fallback posts candidate and completes
//  15. promoted plain awaiter returning a value
//  16. promoted plain awaiter returning void
//  17. promoted awaitable with member operator co_await
//  18. promoted awaitable with ADL operator co_await
//  19. mixed task + raw value awaitable + raw void awaitable packing
//  20. moved temporary awaitable lifetime
//  21. move-only awaitable rvalue and explicitly moved lvalue
//  22. raw IoAwaitable receives io_env and effective stop token
//  23. parent cancellation reaches a promoted element
//  24. explicit-bool await_ready + typed coroutine_handle await_suspend
//  25. negative compile-time rejection checks
//  26. spawn_tuple_any all-void returns any_result<void>
//  27. spawn_tuple_any heterogeneous non-void winner
//  28. spawn_tuple_any mixed void/non-void with void winner
//  29. spawn_tuple_any mixed void/non-void with value winner
//  30. spawn_tuple_any duplicate value types remain index-distinct
//  31. spawn_tuple_any promoted raw awaitable participant
//  32. spawn_tuple_any winner cooperatively cancels a sibling
//  33. spawn_tuple_any exception_capture rethrows before winner
//  34. spawn_tuple_any cleanup waits for every fork

#include <coroutine>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include <ogi/coro/spawn_tuple.hpp>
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

using ogi::cancel_point;
using ogi::cpu_trait;
using ogi::hybrid_trait;
using ogi::inline_trait;
using ogi::stop_source;
using ogi::task;

// ── manual executor for spawn_tuple start-path regression tests ──

struct manual_spawn_executor {
  static constexpr m::size_t cap = 128;

  std::coroutine_handle<> q[cap]{};
  m::size_t head = 0;
  m::size_t tail = 0;

  std::coroutine_handle<> destroy_q[cap]{};
  m::size_t destroy_head = 0;
  m::size_t destroy_tail = 0;

  bool running = false;
  m::size_t post_count = 0;
  m::size_t dispatch_count = 0;
  m::size_t dispatch_inline_count = 0;

  void post(std::coroutine_handle<> h) noexcept {
    if (!h || tail >= cap) m::trap();
    q[tail++] = h;
    ++post_count;
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    ++dispatch_count;
    if (running_in_this_thread()) {
      ++dispatch_inline_count;
      return h;
    }
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept { return running; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (!h) return;
    if (destroy_tail >= cap) m::trap();
    destroy_q[destroy_tail++] = h;
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    enqueue_destroy(h);
  }

  m::size_t drain_destroy(m::size_t n) noexcept {
    m::size_t drained = 0;
    while (drained < n && destroy_head < destroy_tail) {
      auto h = destroy_q[destroy_head];
      destroy_q[destroy_head++] = {};
      ++drained;
      h.destroy();
    }
    return drained;
  }

  m::size_t drain_destroy_all() noexcept { return drain_destroy(cap); }

  m::size_t queued_count() const noexcept { return tail - head; }

  bool drain_one() noexcept {
    if (head == tail) return false;
    auto h = q[head];
    q[head++] = {};
    bool was_running = running;
    running = true;
    h.resume();
    running = was_running;
    return true;
  }

  m::size_t drain_ready() noexcept {
    m::size_t drained = 0;
    while (drain_one()) {
      if (++drained > cap) m::trap();
    }
    return drained;
  }
};

static bool completion_done(ogi::test::task_completion const& done) noexcept {
  return m::atomic_load(&done.done, m::memory_order::acquire) != 0;
}

// ── inline returners ─────────────────────────────────────────────

task<int, inline_trait> returns_10() { co_return 10; }
task<int, inline_trait> returns_20() { co_return 20; }
task<long, inline_trait> returns_300L() { co_return 300L; }
task<void, inline_trait> side_effect(m::size_t* c) {
  m::atomic_fetch_add(c, m::size_t{1}, m::memory_order::relaxed);
  co_return;
}

// ── promoted awaitable test fixtures ─────────────────────────────

struct plain_value_awaiter {
  int value;

  bool await_ready() noexcept { return false; }
  bool await_suspend(std::coroutine_handle<>) noexcept { return false; }
  int await_resume() noexcept { return value; }
};

struct plain_void_awaiter {
  m::size_t* counter;

  bool await_ready() noexcept { return false; }
  bool await_suspend(std::coroutine_handle<>) noexcept { return false; }
  void await_resume() noexcept {
    m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  }
};

struct member_value_awaitable {
  int value;

  plain_value_awaiter operator co_await() && noexcept { return {value + 1}; }
};

namespace spawn_tuple_adl_test {

struct adl_value_awaitable {
  int value;
};

inline plain_value_awaiter operator co_await(adl_value_awaitable&& a) noexcept {
  return {a.value + 2};
}

}  // namespace spawn_tuple_adl_test

struct lifetime_state {
  m::size_t active = 0;
  m::size_t resumes = 0;
};

struct lifetime_awaitable {
  lifetime_state* state = nullptr;

  explicit lifetime_awaitable(lifetime_state* s) noexcept : state{s} {
    ++state->active;
  }

  lifetime_awaitable(lifetime_awaitable&& other) noexcept
      : state{m::exchange(other.state, nullptr)} {}

  lifetime_awaitable(const lifetime_awaitable&) = delete;
  lifetime_awaitable& operator=(const lifetime_awaitable&) = delete;
  lifetime_awaitable& operator=(lifetime_awaitable&&) = delete;

  ~lifetime_awaitable() {
    if (state) --state->active;
  }

  bool await_ready() noexcept { return false; }
  bool await_suspend(std::coroutine_handle<>) noexcept { return false; }
  int await_resume() noexcept {
    if (state && state->active == 1) {
      ++state->resumes;
      return 41;
    }
    return -1;
  }
};

struct move_only_value_awaitable {
  int value;

  explicit move_only_value_awaitable(int v) noexcept : value{v} {}
  move_only_value_awaitable(move_only_value_awaitable&& other) noexcept
      : value{m::exchange(other.value, -1)} {}
  move_only_value_awaitable(const move_only_value_awaitable&) = delete;
  move_only_value_awaitable& operator=(const move_only_value_awaitable&) =
      delete;
  move_only_value_awaitable& operator=(move_only_value_awaitable&&) = delete;

  bool await_ready() noexcept { return false; }
  bool await_suspend(std::coroutine_handle<>) noexcept { return false; }
  int await_resume() noexcept { return value; }
};

struct ref_result_awaiter {
  int value = 0;

  bool await_ready() noexcept { return false; }
  bool await_suspend(std::coroutine_handle<>) noexcept { return false; }
  int& await_resume() noexcept { return value; }
};

struct rref_result_awaiter {
  int value = 0;

  bool await_ready() noexcept { return false; }
  bool await_suspend(std::coroutine_handle<>) noexcept { return false; }
  int&& await_resume() noexcept { return ogi::move(value); }
};

struct invalid_suspend_result_awaiter {
  bool await_ready() noexcept { return false; }
  int await_suspend(std::coroutine_handle<>) noexcept { return 0; }
  int await_resume() noexcept { return 0; }
};

struct invalid_handle_ref_suspend_awaiter {
  std::coroutine_handle<> next = std::noop_coroutine();

  bool await_ready() noexcept { return false; }
  std::coroutine_handle<>& await_suspend(std::coroutine_handle<>) noexcept {
    return next;
  }
  int await_resume() noexcept { return 0; }
};

struct explicit_ready_bool {
  bool value;
  explicit operator bool() const noexcept { return value; }
};

struct typed_handle_value_awaiter {
  bool* saw_typed_handle;

  explicit_ready_bool await_ready() noexcept { return {false}; }

  bool await_suspend(
      std::coroutine_handle<task<int, inline_trait>::promise_type> h) noexcept {
    *saw_typed_handle = h.address() != nullptr;
    return false;
  }

  int await_resume() noexcept { return 64; }
};

struct raw_io_state {
  bool saw_env = false;
  bool token_stopped = false;
};

struct raw_io_awaitable {
  raw_io_state* state;

  bool await_ready() noexcept { return false; }
  bool await_suspend(std::coroutine_handle<>, ogi::io_env const* env) noexcept {
    state->saw_env = env != nullptr;
    state->token_stopped = env && env->token.stop_requested();
    return false;
  }
  int await_resume() noexcept { return 91; }
};

struct invalid_io_suspend_result_awaitable {
  bool await_ready() noexcept { return false; }
  int await_suspend(std::coroutine_handle<>, ogi::io_env const*) noexcept {
    return 0;
  }
  int await_resume() noexcept { return 0; }
};

struct token_probe_state {
  bool saw_stop = false;
};

struct token_probe_awaitable {
  token_probe_state* state;
  ogi::stop_token token;

  void set_parent_token(ogi::stop_token tok) noexcept { token = tok; }

  bool await_ready() noexcept { return false; }
  bool await_suspend(std::coroutine_handle<>) noexcept { return false; }
  int await_resume() noexcept {
    state->saw_stop = token.stop_requested();
    return state->saw_stop ? 1 : 0;
  }
};

template <class Traits>
concept spawn_tuple_zero_args_available =
    requires { ogi::spawn_tuple<Traits>(); };

template <class Traits, class A>
concept spawn_tuple_one_arg_available =
    requires(A&& a) { ogi::spawn_tuple<Traits>(static_cast<A&&>(a)); };

template <class Traits, class A>
concept spawn_tuple_moved_arg_available =
    requires(A& a) { ogi::spawn_tuple<Traits>(ogi::move(a)); };

static_assert(!spawn_tuple_zero_args_available<inline_trait>);
static_assert(
    !spawn_tuple_one_arg_available<inline_trait, task<int, cpu_trait>>);
static_assert(!spawn_tuple_one_arg_available<inline_trait, ref_result_awaiter>);
static_assert(
    !spawn_tuple_one_arg_available<inline_trait, rref_result_awaiter>);
static_assert(!spawn_tuple_one_arg_available<inline_trait,
                                             invalid_suspend_result_awaiter>);
static_assert(!spawn_tuple_one_arg_available<
              inline_trait, invalid_handle_ref_suspend_awaiter>);
static_assert(!spawn_tuple_one_arg_available<
              hybrid_trait, invalid_io_suspend_result_awaitable>);
static_assert(
    spawn_tuple_one_arg_available<inline_trait, typed_handle_value_awaiter>);
static_assert(!spawn_tuple_one_arg_available<inline_trait, int>);
static_assert(
    !spawn_tuple_one_arg_available<inline_trait, move_only_value_awaitable&>);
static_assert(
    spawn_tuple_moved_arg_available<inline_trait, move_only_value_awaitable>);

template <class Traits>
concept spawn_tuple_any_zero_args_available =
    requires { ogi::spawn_tuple_any<Traits>(); };

template <class Traits, class A>
concept spawn_tuple_any_one_arg_available =
    requires(A&& a) { ogi::spawn_tuple_any<Traits>(static_cast<A&&>(a)); };

static_assert(!spawn_tuple_any_zero_args_available<inline_trait>);
static_assert(
    !spawn_tuple_any_one_arg_available<inline_trait, task<int, cpu_trait>>);
static_assert(
    !spawn_tuple_any_one_arg_available<inline_trait, ref_result_awaiter>);

// ── test harness coroutines ──────────────────────────────────────

// Test 1: all-non-void, 2 ints → result_pack<int, int>.
task<int, inline_trait> t_all_nonvoid_2() {
  auto [a, b] =
      co_await ogi::spawn_tuple<inline_trait>(returns_10(), returns_20());
  co_return a + b;
}

// Test 2: all-void, 3 side effects → void, counter = 3.
task<void, inline_trait> t_all_void_3(m::size_t* c) {
  co_await ogi::spawn_tuple<inline_trait>(side_effect(c), side_effect(c),
                                          side_effect(c));
}

// Test 3: mixed, 1 void between 1 non-void → result_pack<int>.
task<int, inline_trait> t_mixed_1_void_then_1_nonvoid(m::size_t* c) {
  auto [a] =
      co_await ogi::spawn_tuple<inline_trait>(side_effect(c), returns_10());
  co_return a;
}

// Test 4: mixed, [int, void, long] → result_pack<int, long>.
task<long, inline_trait> t_mixed_int_void_long(m::size_t* c) {
  auto [a, b] = co_await ogi::spawn_tuple<inline_trait>(
      returns_10(), side_effect(c), returns_300L());
  co_return static_cast<long>(a) + b;
}

// Test 5: leading + trailing void, middle non-void.
task<int, inline_trait> t_void_int_void(m::size_t* c) {
  auto [a] = co_await ogi::spawn_tuple<inline_trait>(
      side_effect(c), returns_20(), side_effect(c));
  co_return a;
}

// Test 6: single-element non-void.
task<int, inline_trait> t_single_nonvoid() {
  auto [a] = co_await ogi::spawn_tuple<inline_trait>(returns_10());
  co_return a;
}

// Test 7: single-element void.
task<void, inline_trait> t_single_void(m::size_t* c) {
  co_await ogi::spawn_tuple<inline_trait>(side_effect(c));
}

// Test 15: promoted plain awaiter returning a value (copyable lvalue).
task<int, inline_trait> t_promoted_plain_value() {
  plain_value_awaiter awaiter{31};
  auto group = ogi::spawn_tuple<inline_trait>(awaiter);
  awaiter.value = -1;
  auto [v] = co_await group;
  co_return v;
}

// Test 16: promoted plain awaiter returning void.
task<void, inline_trait> t_promoted_plain_void(m::size_t* c) {
  co_await ogi::spawn_tuple<inline_trait>(plain_void_awaiter{c});
}

// Test 17: promoted awaitable with member operator co_await.
task<int, inline_trait> t_promoted_member_co_await() {
  auto [v] =
      co_await ogi::spawn_tuple<inline_trait>(member_value_awaitable{40});
  co_return v;
}

// Test 18: promoted awaitable with ADL operator co_await.
task<int, inline_trait> t_promoted_adl_co_await() {
  auto [v] = co_await ogi::spawn_tuple<inline_trait>(
      spawn_tuple_adl_test::adl_value_awaitable{50});
  co_return v;
}

// Test 19: mixed task + raw value awaitable + raw void awaitable.
task<int, inline_trait> t_promoted_mixed_task_raw_void(m::size_t* c) {
  auto [a, b] = co_await ogi::spawn_tuple<inline_trait>(
      returns_10(), plain_value_awaiter{7}, plain_void_awaiter{c});
  co_return a + b;
}

// Test 20: temporary awaitable is moved into the trampoline frame.
task<int, inline_trait> t_promoted_temporary_lifetime(lifetime_state* state) {
  auto [v] = co_await ogi::spawn_tuple<inline_trait>(lifetime_awaitable{state});
  co_return v;
}

// Test 21a: move-only awaitable accepted as an rvalue.
task<int, inline_trait> t_promoted_move_only_rvalue() {
  auto [v] =
      co_await ogi::spawn_tuple<inline_trait>(move_only_value_awaitable{77});
  co_return v;
}

// Test 21b: move-only lvalue accepted when explicitly moved.
task<int, inline_trait> t_promoted_move_only_moved_lvalue() {
  move_only_value_awaitable a{88};
  auto [v] = co_await ogi::spawn_tuple<inline_trait>(ogi::move(a));
  co_return v;
}

// Test 22: raw IoAwaitable promotion receives io_env/effective token.
task<int, hybrid_trait> t_promoted_raw_io(raw_io_state* state) {
  auto [v] = co_await ogi::spawn_tuple<hybrid_trait>(raw_io_awaitable{state});
  co_return v;
}

// Test 23: parent cancellation reaches a promoted non-task element.
task<int, hybrid_trait> t_promoted_parent_cancel(token_probe_state* state) {
  auto [v] =
      co_await ogi::spawn_tuple<hybrid_trait>(token_probe_awaitable{state});
  co_return v;
}

// Test 24: standard direct co_await accepts contextual bool readiness
// and a typed coroutine_handle<task<int, inline_trait>::promise_type>.
task<int, inline_trait> t_promoted_explicit_ready_typed_handle(
    bool* saw_typed_handle) {
  auto [v] = co_await ogi::spawn_tuple<inline_trait>(
      typed_handle_value_awaiter{saw_typed_handle});
  co_return v;
}

// ── pool-backed children ─────────────────────────────────────────

task<int, cpu_trait> pool_int(ogi::work_stealing_executor<>& exec, int v) {
  co_await exec.schedule();
  co_return v;
}

task<void, cpu_trait> pool_side(ogi::work_stealing_executor<>& exec,
                                m::size_t* c) {
  co_await exec.schedule();
  m::atomic_fetch_add(c, m::size_t{1}, m::memory_order::relaxed);
  co_return;
}

// Test 8: all-non-void on pool.
task<int, cpu_trait> t_pool_all_nonvoid(ogi::work_stealing_executor<>& exec) {
  auto [a, b, c] = co_await ogi::spawn_tuple<cpu_trait>(
      pool_int(exec, 1), pool_int(exec, 2), pool_int(exec, 3));
  co_return a + b + c;
}

// Test 9: mixed on pool.
task<int, cpu_trait> t_pool_mixed(ogi::work_stealing_executor<>& exec,
                                  m::size_t* counter) {
  auto [a, b] = co_await ogi::spawn_tuple<cpu_trait>(
      pool_int(exec, 10), pool_side(exec, counter), pool_int(exec, 20),
      pool_side(exec, counter));
  co_return a + b;
}

// Test 10: stop_token trait compiles (hybrid_trait uses stop_token).
task<int, hybrid_trait> hybrid_returns(int v) { co_return v; }

task<int, hybrid_trait> t_hybrid_compile() {
  auto [a, b] = co_await ogi::spawn_tuple<hybrid_trait>(hybrid_returns(7),
                                                        hybrid_returns(5));
  co_return a* b;
}

struct hybrid_spawn_cancel_state {
  m::size_t void_cancel_seen = 0;
};

task<int, hybrid_trait> hybrid_cancel_value(int v) {
  if (co_await cancel_point{}) co_return -v;
  co_return v;
}

task<void, hybrid_trait> hybrid_cancel_void(hybrid_spawn_cancel_state* state) {
  if (co_await cancel_point{})
    m::atomic_fetch_add(&state->void_cancel_seen, m::size_t{1},
                        m::memory_order::release);
  co_return;
}

task<int, hybrid_trait> t_hybrid_spawn_tuple_parent_cancel(
    hybrid_spawn_cancel_state* state) {
  auto [a, b] = co_await ogi::spawn_tuple<hybrid_trait>(
      hybrid_cancel_value(7), hybrid_cancel_void(state),
      hybrid_cancel_value(5));
  co_return a + b;
}

// ── manual-executor children ─────────────────────────────────────

task<int, cpu_trait> manual_value(int v) { co_return v; }

task<void, cpu_trait> manual_void(m::size_t* counter) {
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_return;
}

task<int, cpu_trait> t_manual_bulk_mixed(m::size_t* counter) {
  auto [a, b] = co_await ogi::spawn_tuple<cpu_trait>(
      manual_value(4), manual_void(counter), manual_value(9));
  co_return a + b;
}

// ── spawn_tuple_any test coroutines ──────────────────────────────

task<int, inline_trait> t_any_all_void(m::size_t* counter) {
  auto r = co_await ogi::spawn_tuple_any<inline_trait>(side_effect(counter),
                                                       side_effect(counter));
  static_assert(m::is_same_v<decltype(r), ogi::any_result<void>>);
  co_return static_cast<int>(r.index);
}

task<int, inline_trait> t_any_hetero_nonvoid() {
  auto r =
      co_await ogi::spawn_tuple_any<inline_trait>(returns_10(), returns_300L());
  if (r.index != 0) co_return -1;
  auto* alt = r.value.template get_if<0>();
  if (!alt) co_return -2;
  co_return alt->value;
}

task<int, inline_trait> t_any_mixed_void_winner(m::size_t* counter) {
  auto r = co_await ogi::spawn_tuple_any<inline_trait>(side_effect(counter),
                                                       returns_20());
  if (r.index != 0) co_return -1;
  if (!r.value.template get_if<0>()) co_return -2;
  co_return 1;
}

task<int, inline_trait> t_any_mixed_value_winner(m::size_t* counter) {
  auto r = co_await ogi::spawn_tuple_any<inline_trait>(returns_20(),
                                                       side_effect(counter));
  if (r.index != 0) co_return -1;
  auto* alt = r.value.template get_if<0>();
  if (!alt) co_return -2;
  co_return alt->value;
}

task<int, inline_trait> t_any_promoted_raw() {
  auto r = co_await ogi::spawn_tuple_any<inline_trait>(plain_value_awaiter{23},
                                                       returns_10());
  if (r.index != 0) co_return -1;
  auto* alt = r.value.template get_if<0>();
  if (!alt) co_return -2;
  co_return alt->value;
}

task<int, cpu_trait> t_any_duplicate_second_wins() {
  auto r = co_await ogi::spawn_tuple_any<cpu_trait>(manual_value(1),
                                                    manual_value(2));
  if (r.index != 1) co_return -1;
  auto* alt = r.value.template get_if<1>();
  if (!alt) co_return -2;
  co_return alt->value;
}

struct any_cleanup_state {
  m::size_t live = 0;
  m::size_t completed = 0;
};

task<int, cpu_trait> any_live_child(any_cleanup_state* state, int v) {
  m::atomic_fetch_add(&state->live, m::size_t{1}, m::memory_order::release);
  m::atomic_fetch_sub(&state->live, m::size_t{1}, m::memory_order::release);
  m::atomic_fetch_add(&state->completed, m::size_t{1},
                      m::memory_order::release);
  co_return v;
}

task<int, cpu_trait> t_any_cleanup_waits(any_cleanup_state* state) {
  auto r = co_await ogi::spawn_tuple_any<cpu_trait>(any_live_child(state, 1),
                                                    any_live_child(state, 2));
  if (m::atomic_load(&state->live, m::memory_order::acquire) != 0) co_return -1;
  if (m::atomic_load(&state->completed, m::memory_order::acquire) != 2)
    co_return -2;
  co_return static_cast<int>(r.index);
}

struct any_cancel_state {
  m::size_t loser_cancel_seen = 0;
};

struct manual_yield_awaiter {
  manual_spawn_executor* exec;

  bool await_ready() noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) noexcept { exec->post(h); }
  void await_resume() noexcept {}
};

task<int, hybrid_trait> hybrid_any_cancel_loser(manual_spawn_executor* exec,
                                                any_cancel_state* state) {
  co_await manual_yield_awaiter{exec};
  if (co_await cancel_point{})
    m::atomic_fetch_add(&state->loser_cancel_seen, m::size_t{1},
                        m::memory_order::release);
  co_return -1;
}

task<int, hybrid_trait> hybrid_any_value(int v) { co_return v; }

task<int, hybrid_trait> t_any_cancels_sibling(manual_spawn_executor* exec,
                                              any_cancel_state* state) {
  auto r = co_await ogi::spawn_tuple_any<hybrid_trait>(
      hybrid_any_cancel_loser(exec, state), hybrid_any_value(9));
  if (r.index != 1) co_return -1;
  auto* alt = r.value.template get_if<1>();
  if (!alt) co_return -2;
  co_return alt->value;
}

struct spawn_any_test_exception {};

task<int, hybrid_trait> hybrid_any_throwing_loser() {
  throw spawn_any_test_exception{};
  co_return 0;
}

task<int, hybrid_trait> t_any_exception_rethrows() {
  try {
    auto r = co_await ogi::spawn_tuple_any<hybrid_trait>(
        hybrid_any_throwing_loser(), hybrid_any_value(5));
    (void)r;
    co_return -1;
  } catch (spawn_any_test_exception const&) {
    co_return 1;
  } catch (...) {
    co_return -2;
  }
}

task<int, hybrid_trait> t_any_winner_over_loser_exception() {
  ogi::fanout_options options{
      ogi::fanout_error_policy::winner_over_loser_error};
  auto r = co_await ogi::spawn_tuple_any<hybrid_trait>(
      options, hybrid_any_throwing_loser(), hybrid_any_value(5));
  if (r.index != 1) co_return -1;
  auto* alt = r.value.template get_if<1>();
  if (!alt) co_return -2;
  co_return alt->value;
}

int main() {
  // 1. all-non-void inline
  {
    auto t = t_all_nonvoid_2();
    t.handle().resume();
    CHECK(t.handle().done(), "all_nonvoid_2 done");
    CHECK(t.handle().promise().result() == 30, "all_nonvoid_2 value");
  }
  printf("PASS: all_nonvoid_2\n");

  // 2. all-void inline
  {
    m::size_t c = 0;
    auto t = t_all_void_3(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "all_void_3 done");
    CHECK(c == 3, "all_void_3 counter");
  }
  printf("PASS: all_void_3\n");

  // 3. mixed: void then non-void (single non-void in pack)
  {
    m::size_t c = 0;
    auto t = t_mixed_1_void_then_1_nonvoid(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "mixed_void_then_nonvoid done");
    CHECK(t.handle().promise().result() == 10, "mixed_void_then_nonvoid value");
    CHECK(c == 1, "mixed_void_then_nonvoid counter");
  }
  printf("PASS: mixed_void_then_nonvoid\n");

  // 4. mixed: int, void, long
  {
    m::size_t c = 0;
    auto t = t_mixed_int_void_long(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "mixed_int_void_long done");
    CHECK(t.handle().promise().result() == 310L, "mixed_int_void_long value");
    CHECK(c == 1, "mixed_int_void_long counter");
  }
  printf("PASS: mixed_int_void_long\n");

  // 5. void, int, void
  {
    m::size_t c = 0;
    auto t = t_void_int_void(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "void_int_void done");
    CHECK(t.handle().promise().result() == 20, "void_int_void value");
    CHECK(c == 2, "void_int_void counter");
  }
  printf("PASS: void_int_void\n");

  // 6. single non-void
  {
    auto t = t_single_nonvoid();
    t.handle().resume();
    CHECK(t.handle().done(), "single_nonvoid done");
    CHECK(t.handle().promise().result() == 10, "single_nonvoid value");
  }
  printf("PASS: single_nonvoid\n");

  // 7. single void
  {
    m::size_t c = 0;
    auto t = t_single_void(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "single_void done");
    CHECK(c == 1, "single_void counter");
  }
  printf("PASS: single_void\n");

  // 8. all-non-void on pool
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = t_pool_all_nonvoid(exec);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 6, "pool_all_nonvoid value");
  }
  printf("PASS: pool_all_nonvoid\n");

  // 9. mixed on pool (parallel execution)
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::test::with_owner_guard owner{exec};
    m::size_t counter = 0;
    auto t = t_pool_mixed(exec, &counter);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 30, "pool_mixed value");
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == 2,
          "pool_mixed counter");
  }
  printf("PASS: pool_mixed\n");

  // 10. hybrid_trait compiles (stop_token path; trait-homogeneity check)
  {
    ogi::work_stealing_executor<hybrid_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    auto t = t_hybrid_compile();
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 35, "hybrid_compile value");
  }
  printf("PASS: hybrid_compile\n");

  // 11. A stopped parent token reaches mixed spawn_tuple value/void forks.
  {
    ogi::work_stealing_executor<hybrid_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    hybrid_spawn_cancel_state state;
    stop_source src;
    src.request_stop();
    auto t = t_hybrid_spawn_tuple_parent_cancel(&state);
    t.set_parent_token(src.get_token());
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == -12,
          "hybrid_spawn_tuple_parent_cancel value");
    CHECK(
        m::atomic_load(&state.void_cancel_seen, m::memory_order::acquire) == 1,
        "hybrid_spawn_tuple_parent_cancel void child");
  }
  printf("PASS: hybrid_spawn_tuple_parent_cancel\n");

  m::size_t same_executor_post_count = 0;

  // 12/13. Same-executor bulk start runs one candidate by symmetric
  // transfer, posts the siblings, and does not resume the parent until
  // the posted siblings have also completed.
  {
    manual_spawn_executor exec;
    ogi::test::with_owner_guard owner{exec};
    m::size_t counter = 0;
    {
      auto t = t_manual_bulk_mixed(&counter);
      ogi::test::task_completion done;
      done.arm(t);

      exec.running = true;
      t.handle().resume();
      exec.running = false;

      CHECK(exec.dispatch_count == 1, "manual_same dispatch count");
      CHECK(exec.dispatch_inline_count == 1, "manual_same dispatch inline");
      CHECK(!completion_done(done), "manual_same not done after start");
      CHECK(exec.queued_count() > 0, "manual_same queued siblings");

      CHECK(exec.drain_one(), "manual_same drain first sibling start");
      CHECK(!completion_done(done), "manual_same waits after one drain");
      CHECK(exec.drain_one(), "manual_same drain second sibling start");
      CHECK(!completion_done(done), "manual_same waits for completions");

      exec.drain_ready();
      CHECK(completion_done(done), "manual_same completed");
      CHECK(t.handle().promise().result() == 13, "manual_same value");
      CHECK(m::atomic_load(&counter, m::memory_order::acquire) == 1,
            "manual_same void child");
      same_executor_post_count = exec.post_count;
    }
    CHECK(exec.drain_destroy_all() == 7, "manual_same destroy drain");
  }
  printf("PASS: manual_same_executor_bulk_start\n");

  // 14. Off-executor dispatch posts the candidate instead of returning it;
  // completion is still delivered after the queued forks finish.  Compared
  // with the same-executor run above, this costs exactly one extra post.
  {
    manual_spawn_executor exec;
    ogi::test::with_owner_guard owner{exec};
    m::size_t counter = 0;
    {
      auto t = t_manual_bulk_mixed(&counter);
      ogi::test::task_completion done;
      done.arm(t);

      exec.running = false;
      t.handle().resume();

      CHECK(exec.dispatch_count == 1, "manual_off dispatch count");
      CHECK(exec.dispatch_inline_count == 0, "manual_off dispatch posted");
      CHECK(exec.post_count == 3, "manual_off initial fork posts");
      CHECK(!completion_done(done), "manual_off not done after start");

      exec.drain_ready();
      CHECK(completion_done(done), "manual_off completed");
      CHECK(t.handle().promise().result() == 13, "manual_off value");
      CHECK(m::atomic_load(&counter, m::memory_order::acquire) == 1,
            "manual_off void child");
      CHECK(exec.post_count == same_executor_post_count + 1,
            "manual_off one extra post");
    }
    CHECK(exec.drain_destroy_all() == 7, "manual_off destroy drain");
  }
  printf("PASS: manual_off_executor_bulk_start\n");

  // 15. Promoted plain awaiter returning a value.
  {
    auto t = t_promoted_plain_value();
    t.handle().resume();
    CHECK(t.handle().done(), "promoted_plain_value done");
    CHECK(t.handle().promise().result() == 31, "promoted_plain_value value");
  }
  printf("PASS: promoted_plain_value\n");

  // 16. Promoted plain awaiter returning void.
  {
    m::size_t c = 0;
    auto t = t_promoted_plain_void(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "promoted_plain_void done");
    CHECK(m::atomic_load(&c, m::memory_order::acquire) == 1,
          "promoted_plain_void counter");
  }
  printf("PASS: promoted_plain_void\n");

  // 17. Promoted awaitable with member operator co_await.
  {
    auto t = t_promoted_member_co_await();
    t.handle().resume();
    CHECK(t.handle().done(), "promoted_member done");
    CHECK(t.handle().promise().result() == 41, "promoted_member value");
  }
  printf("PASS: promoted_member_co_await\n");

  // 18. Promoted awaitable with ADL operator co_await.
  {
    auto t = t_promoted_adl_co_await();
    t.handle().resume();
    CHECK(t.handle().done(), "promoted_adl done");
    CHECK(t.handle().promise().result() == 52, "promoted_adl value");
  }
  printf("PASS: promoted_adl_co_await\n");

  // 19. Mixed task + raw value awaitable + raw void awaitable.
  {
    m::size_t c = 0;
    auto t = t_promoted_mixed_task_raw_void(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "promoted_mixed done");
    CHECK(t.handle().promise().result() == 17, "promoted_mixed value");
    CHECK(m::atomic_load(&c, m::memory_order::acquire) == 1,
          "promoted_mixed void child");
  }
  printf("PASS: promoted_mixed_task_raw_void\n");

  // 20. Moved temporary awaitable lifetime.
  {
    lifetime_state state;
    {
      auto t = t_promoted_temporary_lifetime(&state);
      t.handle().resume();
      CHECK(t.handle().done(), "promoted_lifetime done");
      CHECK(t.handle().promise().result() == 41, "promoted_lifetime value");
      CHECK(state.resumes == 1, "promoted_lifetime resumed");
    }
    CHECK(state.active == 0, "promoted_lifetime destroyed");
  }
  printf("PASS: promoted_temporary_lifetime\n");

  // 21. Move-only awaitable rvalue and explicitly moved lvalue.
  {
    auto t = t_promoted_move_only_rvalue();
    t.handle().resume();
    CHECK(t.handle().done(), "promoted_move_only_rvalue done");
    CHECK(t.handle().promise().result() == 77,
          "promoted_move_only_rvalue value");
  }
  {
    auto t = t_promoted_move_only_moved_lvalue();
    t.handle().resume();
    CHECK(t.handle().done(), "promoted_move_only_moved done");
    CHECK(t.handle().promise().result() == 88,
          "promoted_move_only_moved value");
  }
  printf("PASS: promoted_move_only\n");

  // 22. Raw IoAwaitable receives io_env and the effective stopped token.
  {
    ogi::work_stealing_executor<hybrid_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    raw_io_state state;
    stop_source src;
    src.request_stop();
    ogi::io_env env =
        ogi::make_io_env(ogi::executor_ref{exec}, ogi::executor_ref{exec});
    {
      ogi::scoped_io_env scoped{env};
      auto t = t_promoted_raw_io(&state);
      t.set_parent_token(src.get_token());
      ogi::test::resume_and_wait(t);
      CHECK(t.handle().promise().result() == 91, "promoted_raw_io value");
    }
    CHECK(state.saw_env, "promoted_raw_io saw env");
    CHECK(state.token_stopped, "promoted_raw_io effective token");
  }
  printf("PASS: promoted_raw_io\n");

  // 23. Parent cancellation reaches a promoted non-task element.
  {
    ogi::work_stealing_executor<hybrid_trait> exec{1};
    ogi::test::with_owner_guard owner{exec};
    token_probe_state state;
    stop_source src;
    src.request_stop();
    auto t = t_promoted_parent_cancel(&state);
    t.set_parent_token(src.get_token());
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 1, "promoted_parent_cancel value");
    CHECK(state.saw_stop, "promoted_parent_cancel token");
  }
  printf("PASS: promoted_parent_cancel\n");

  // 24. Explicit-bool await_ready and typed coroutine_handle await_suspend
  // are valid for no-await_transform traits such as inline_trait.
  {
    bool saw_typed_handle = false;
    auto t = t_promoted_explicit_ready_typed_handle(&saw_typed_handle);
    t.handle().resume();
    CHECK(t.handle().done(), "promoted_typed_handle done");
    CHECK(t.handle().promise().result() == 64, "promoted_typed_handle value");
    CHECK(saw_typed_handle, "promoted_typed_handle saw handle");
  }
  printf("PASS: promoted_explicit_ready_typed_handle\n");

  // 26. spawn_tuple_any all-void returns any_result<void> and index.
  {
    m::size_t c = 0;
    auto t = t_any_all_void(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "any_all_void done");
    CHECK(t.handle().promise().result() == 0, "any_all_void index");
    CHECK(m::atomic_load(&c, m::memory_order::acquire) == 2,
          "any_all_void completed both");
  }
  printf("PASS: spawn_tuple_any_all_void\n");

  // 27. Heterogeneous all-non-void result uses indexed alternatives.
  {
    auto t = t_any_hetero_nonvoid();
    t.handle().resume();
    CHECK(t.handle().done(), "any_hetero done");
    CHECK(t.handle().promise().result() == 10, "any_hetero value");
  }
  printf("PASS: spawn_tuple_any_hetero_nonvoid\n");

  // 28. Mixed void/non-void with a void winner.
  {
    m::size_t c = 0;
    auto t = t_any_mixed_void_winner(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "any_void_winner done");
    CHECK(t.handle().promise().result() == 1, "any_void_winner value");
    CHECK(m::atomic_load(&c, m::memory_order::acquire) == 1,
          "any_void_winner side effect");
  }
  printf("PASS: spawn_tuple_any_mixed_void_winner\n");

  // 29. Mixed void/non-void with a value winner.
  {
    m::size_t c = 0;
    auto t = t_any_mixed_value_winner(&c);
    t.handle().resume();
    CHECK(t.handle().done(), "any_value_winner done");
    CHECK(t.handle().promise().result() == 20, "any_value_winner value");
    CHECK(m::atomic_load(&c, m::memory_order::acquire) == 1,
          "any_value_winner side effect");
  }
  printf("PASS: spawn_tuple_any_mixed_value_winner\n");

  // 30. Duplicate value types remain distinct by original index.
  {
    manual_spawn_executor exec;
    ogi::test::with_owner_guard owner{exec};
    {
      auto t = t_any_duplicate_second_wins();
      ogi::test::task_completion done;
      done.arm(t);
      exec.running = true;
      t.handle().resume();
      exec.running = false;
      CHECK(!completion_done(done), "any_duplicate waits for sibling");
      exec.drain_ready();
      CHECK(completion_done(done), "any_duplicate completed");
      CHECK(t.handle().promise().result() == 2, "any_duplicate value");
    }
    CHECK(exec.drain_destroy_all() == 5, "any_duplicate destroy drain");
  }
  printf("PASS: spawn_tuple_any_duplicate_value_types\n");

  // 31. Promoted raw awaitables participate directly.
  {
    auto t = t_any_promoted_raw();
    t.handle().resume();
    CHECK(t.handle().done(), "any_promoted_raw done");
    CHECK(t.handle().promise().result() == 23, "any_promoted_raw value");
  }
  printf("PASS: spawn_tuple_any_promoted_raw\n");

  // 32. Winner requests stop on the awaitable-local source so a sibling
  // observes cooperative cancellation at its next cancel_point.
  {
    manual_spawn_executor exec;
    ogi::test::with_owner_guard owner{exec};
    any_cancel_state state;
    {
      auto t = t_any_cancels_sibling(&exec, &state);
      ogi::test::task_completion done;
      done.arm(t);
      exec.running = true;
      t.handle().resume();
      exec.running = false;
      CHECK(!completion_done(done), "any_cancel waits initially");
      exec.drain_ready();
      CHECK(completion_done(done), "any_cancel completed");
      CHECK(t.handle().promise().result() == 9, "any_cancel value");
      CHECK(m::atomic_load(&state.loser_cancel_seen,
                           m::memory_order::acquire) == 1,
            "any_cancel sibling saw stop");
    }
    CHECK(exec.drain_destroy_all() == 5, "any_cancel destroy drain");
  }
  printf("PASS: spawn_tuple_any_sibling_cancel\n");

  // 33. exception_capture traits rethrow a captured fork exception before
  // returning a winner.
  {
    manual_spawn_executor exec;
    ogi::test::with_owner_guard owner{exec};
    {
      auto t = t_any_exception_rethrows();
      ogi::test::task_completion done;
      done.arm(t);
      exec.running = true;
      t.handle().resume();
      exec.running = false;
      exec.drain_ready();
      CHECK(completion_done(done), "any_exception completed");
      CHECK(t.handle().promise().result() == 1,
            "any_exception caught expected");
    }
    CHECK(exec.drain_destroy_all() == 5, "any_exception destroy drain");
  }
  printf("PASS: spawn_tuple_any_exception_capture\n");

  // The explicit first-wins policy returns a committed successful winner
  // after loser cleanup instead of allowing a loser exception to dominate.
  {
    manual_spawn_executor exec;
    ogi::test::with_owner_guard owner{exec};
    {
      auto t = t_any_winner_over_loser_exception();
      ogi::test::task_completion done;
      done.arm(t);
      exec.running = true;
      t.handle().resume();
      exec.running = false;
      exec.drain_ready();
      CHECK(completion_done(done), "any winner policy completed");
      CHECK(t.handle().promise().result() == 5,
            "any winner policy returned successful winner");
    }
    CHECK(exec.drain_destroy_all() == 5, "any winner policy destroy drain");
  }
  printf("PASS: spawn_tuple_any_winner_error_policy\n");

  // 34. await_resume happens only after every fork/child has completed.
  {
    manual_spawn_executor exec;
    ogi::test::with_owner_guard owner{exec};
    any_cleanup_state state;
    {
      auto t = t_any_cleanup_waits(&state);
      ogi::test::task_completion done;
      done.arm(t);
      exec.running = true;
      t.handle().resume();
      exec.running = false;
      CHECK(!completion_done(done), "any_cleanup waits initially");
      exec.drain_ready();
      CHECK(completion_done(done), "any_cleanup completed");
      CHECK(t.handle().promise().result() == 1, "any_cleanup winner");
      CHECK(m::atomic_load(&state.live, m::memory_order::acquire) == 0,
            "any_cleanup no live child");
      CHECK(m::atomic_load(&state.completed, m::memory_order::acquire) == 2,
            "any_cleanup completed children");
    }
    CHECK(exec.drain_destroy_all() == 5, "any_cleanup destroy drain");
  }
  printf("PASS: spawn_tuple_any_cleanup_waits\n");

  return EXIT_SUCCESS;
}
