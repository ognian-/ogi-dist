#include <coroutine>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/coro/async_event.hpp>
#include <ogi/coro/async_mutex.hpp>
#include <ogi/coro/barrier.hpp>
#include <ogi/coro/channel.hpp>
#include <ogi/coro/detail/sync_wake.hpp>
#include <ogi/coro/latch.hpp>
#include <ogi/coro/semaphore.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/when_all.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/atomic.hpp>
#include <ogi/pthread/key.hpp>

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

// ── helpers ─────────────────────────────────────────────────────

static void spin_until(m::size_t* counter, m::size_t target) {
  while (m::atomic_load(counter, m::memory_order::acquire) < target) {
  }
}

static constexpr int sync_trap_exit_code = 101;

static void sync_trap_signal_handler(int) { ::_exit(sync_trap_exit_code); }

static bool runs_into_trap(void (*fn)()) {
  auto pid = ::fork();
  if (pid < 0) m::trap();
  if (pid == 0) {
    struct sigaction action{};
    action.sa_handler = sync_trap_signal_handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGILL, &action, nullptr);
    sigaction(SIGTRAP, &action, nullptr);
    sigaction(SIGABRT, &action, nullptr);
    fn();
    ::_exit(0);
  }

  int status = 0;
  for (;;) {
    if (::waitpid(pid, &status, 0) >= 0) break;
    if (errno != EINTR) m::trap();
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == sync_trap_exit_code;
}

static void capture_event_missing_owner_trap_case() {
  ogi::async_event evt{ogi::capture_current_executor};
  auto aw = evt.wait();
  if (aw.await_ready()) ::_exit(2);
  (void)aw.await_suspend(std::noop_coroutine());
  ::_exit(0);
}

static void capture_event_racing_set_missing_owner_trap_case() {
  ogi::async_event evt{ogi::capture_current_executor};
  auto aw = evt.wait();
  if (aw.await_ready()) ::_exit(2);
  evt.set();
  (void)aw.await_suspend(std::noop_coroutine());
  ::_exit(0);
}

static void capture_latch_missing_owner_trap_case() {
  ogi::async_latch lat{1, ogi::capture_current_executor};
  auto aw = lat.wait();
  if (aw.await_ready()) ::_exit(2);
  (void)aw.await_suspend(std::noop_coroutine());
  ::_exit(0);
}

static void capture_mutex_missing_owner_trap_case() {
  ogi::async_mutex mtx{ogi::capture_current_executor};
  auto owner = mtx.lock();
  if (!owner.await_ready()) ::_exit(2);
  owner.await_resume();

  auto aw = mtx.lock();
  if (aw.await_ready()) ::_exit(3);
  (void)aw.await_suspend(std::noop_coroutine());
  ::_exit(0);
}

static void capture_channel_receiver_missing_owner_trap_case() {
  ogi::owned_channel<int> ch{ogi::capture_current_executor};
  auto aw = ch.receive();
  if (aw.await_ready()) ::_exit(2);
  (void)aw.await_suspend(std::noop_coroutine());
  ::_exit(0);
}

static void capture_channel_sender_missing_owner_trap_case() {
  ogi::owned_channel<int> ch{1, ogi::capture_current_executor};
  auto fill = ch.send(1);
  if (fill.await_ready()) ::_exit(2);
  if (fill.await_suspend(std::noop_coroutine())) ::_exit(3);

  auto aw = ch.send(2);
  if (aw.await_ready()) ::_exit(4);
  (void)aw.await_suspend(std::noop_coroutine());
  ::_exit(0);
}

static void capture_channel_options_both_trap_case() {
  ogi::channel_options options{};
  options.post_executor = ogi::executor_ref{ogi::detail::inline_owner()};
  options.capture_waiter_executor = true;
  ogi::owned_channel<int> ch{options};
  (void)ch.capacity();
  ::_exit(0);
}

static void async_barrier_zero_default_trap_case() {
  ogi::async_barrier bar{0};
  (void)bar;
  ::_exit(0);
}

static void async_barrier_zero_bound_trap_case() {
  ogi::async_barrier bar{0, ogi::executor_ref{}};
  (void)bar;
  ::_exit(0);
}

static void async_barrier_zero_capture_trap_case() {
  ogi::async_barrier bar{0, ogi::capture_current_executor};
  (void)bar;
  ::_exit(0);
}

static void async_latch_over_count_trap_case() {
  ogi::async_latch lat{2};
  lat.count_down(3);
  ::_exit(0);
}

static void async_latch_ready_over_count_trap_case() {
  ogi::async_latch lat{0};
  lat.count_down();
  ::_exit(0);
}

// Deterministic single-thread executor used by sync wake-affinity/fairness
// tests.  post() only queues, drain_one()/drain_all() run queued handles under
// detail::current_owner_guard, and final-suspend destroy is drained explicitly.
class sync_manual_executor {
  struct handle_ring {
    static constexpr m::size_t capacity = 256;
    std::coroutine_handle<> items[capacity]{};
    m::size_t head = 0;
    m::size_t size = 0;

    bool empty() const noexcept { return size == 0; }
    m::size_t count() const noexcept { return size; }

    void push(std::coroutine_handle<> h) noexcept {
      if (!h || size == capacity) m::trap();
      auto idx = (head + size) % capacity;
      items[idx] = h;
      ++size;
    }

    std::coroutine_handle<> pop() noexcept {
      if (empty()) return {};
      auto idx = head;
      auto h = items[idx];
      items[idx] = {};
      head = (head + 1) % capacity;
      --size;
      return h;
    }
  };

  handle_ring ready_{};
  handle_ring destroy_{};
  m::size_t post_count_ = 0;
  m::size_t dispatch_count_ = 0;
  m::size_t drain_count_ = 0;
  m::size_t destroy_enqueue_count_ = 0;
  m::size_t final_destroy_enqueue_count_ = 0;
  m::size_t destroyed_count_ = 0;

  inline static ogi::thread_key<sync_manual_executor> running_executor_{
      ogi::thread_key<sync_manual_executor>::no_destroy};

  struct running_scope {
    sync_manual_executor& exec;
    sync_manual_executor* previous;
    ogi::detail::current_owner_guard owner_guard;

    explicit running_scope(sync_manual_executor& e) noexcept
        : exec{e},
          previous{running_executor_.get()},
          owner_guard{ogi::executor_ref{e}} {
      running_executor_.set(&exec);
    }

    running_scope(const running_scope&) = delete;
    running_scope& operator=(const running_scope&) = delete;

    ~running_scope() noexcept { running_executor_.set(previous); }
  };

 public:
  sync_manual_executor() noexcept = default;

  ~sync_manual_executor() noexcept {
    if (!ready_.empty() || !destroy_.empty()) m::trap();
  }

  sync_manual_executor(const sync_manual_executor&) = delete;
  sync_manual_executor& operator=(const sync_manual_executor&) = delete;
  sync_manual_executor(sync_manual_executor&&) = delete;
  sync_manual_executor& operator=(sync_manual_executor&&) = delete;

  void post(std::coroutine_handle<> h) noexcept {
    ready_.push(h);
    ++post_count_;
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    ++dispatch_count_;
    if (running_in_this_thread()) return h;
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept {
    return running_executor_.get() == this;
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    destroy_.push(h);
    ++destroy_enqueue_count_;
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    destroy_.push(h);
    ++final_destroy_enqueue_count_;
  }

  m::size_t drain_destroy(m::size_t n) noexcept {
    m::size_t drained = 0;
    while (drained < n) {
      auto h = destroy_.pop();
      if (!h) break;
      h.destroy();
      ++destroyed_count_;
      ++drained;
    }
    return drained;
  }

  bool drain_one() noexcept {
    auto h = ready_.pop();
    if (!h) return false;
    running_scope running{*this};
    ++drain_count_;
    h.resume();
    return true;
  }

  m::size_t drain_all() noexcept {
    m::size_t drained = 0;
    while (drain_one()) ++drained;
    return drained;
  }

  m::size_t drain_destroy_all() noexcept {
    return drain_destroy(~m::size_t{0});
  }

  struct schedule_awaitable {
    sync_manual_executor& exec;

    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept { exec.post(h); }
    void await_resume() const noexcept {}
  };

  schedule_awaitable schedule() noexcept { return {*this}; }

  struct dispatch_awaitable {
    sync_manual_executor& exec;

    bool await_ready() const noexcept { return false; }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> h) noexcept {
      return exec.dispatch(h);
    }
    void await_resume() const noexcept {}
  };

  dispatch_awaitable dispatch_point() noexcept { return {*this}; }

  m::size_t queued_count() const noexcept { return ready_.count(); }
  m::size_t destroy_queued_count() const noexcept { return destroy_.count(); }
  m::size_t post_count() const noexcept { return post_count_; }
  m::size_t dispatch_count() const noexcept { return dispatch_count_; }
  m::size_t drain_count() const noexcept { return drain_count_; }
  m::size_t destroy_enqueue_count() const noexcept {
    return destroy_enqueue_count_;
  }
  m::size_t final_destroy_enqueue_count() const noexcept {
    return final_destroy_enqueue_count_;
  }
  m::size_t destroyed_count() const noexcept { return destroyed_count_; }
};
static_assert(ogi::Executor<sync_manual_executor>);

struct sync_resume_record {
  m::size_t resumes = 0;
  bool saw_owner = false;
  bool on_expected_owner = false;
  bool running_on_expected = false;
  void const* owner_identity = nullptr;
  void const* owner_domain = nullptr;
};

static void record_sync_resume(sync_manual_executor& expected,
                               sync_resume_record* record) noexcept {
  auto owner = ogi::detail::current_owner();
  record->saw_owner = static_cast<bool>(owner);
  record->owner_identity = owner.identity_key();
  record->owner_domain = owner.identity_domain();
  record->on_expected_owner = owner && ogi::same_executor(owner, expected);
  record->running_on_expected = expected.running_in_this_thread();
  ++record->resumes;
}

static bool saw_expected_resume(sync_resume_record const& record) noexcept {
  return record.resumes == 1 && record.saw_owner && record.on_expected_owner &&
         record.running_on_expected;
}

[[maybe_unused]] task<void, cpu_trait> manual_record_once(
    sync_manual_executor& expected, sync_resume_record* record) {
  record_sync_resume(expected, record);
  co_return;
}

[[maybe_unused]] task<void, cpu_trait> manual_dispatch_probe(
    sync_manual_executor& expected, sync_resume_record* before,
    sync_resume_record* after) {
  record_sync_resume(expected, before);
  co_await expected.dispatch_point();
  record_sync_resume(expected, after);
}

[[maybe_unused]] task<void, cpu_trait> manual_event_waiter(
    sync_manual_executor& expected_after_resume, ogi::async_event& evt,
    sync_resume_record* record) {
  co_await evt.wait();
  record_sync_resume(expected_after_resume, record);
}

[[maybe_unused]] task<void, cpu_trait> manual_event_setter(
    sync_manual_executor& expected, ogi::async_event& evt,
    sync_resume_record* record) {
  evt.set();
  record_sync_resume(expected, record);
  co_return;
}

[[maybe_unused]] task<void, cpu_trait> manual_mutex_waiter(
    sync_manual_executor& expected_after_resume, ogi::async_mutex& mtx,
    sync_resume_record* record, bool unlock_after) {
  co_await mtx.lock();
  record_sync_resume(expected_after_resume, record);
  if (unlock_after) mtx.unlock();
}

[[maybe_unused]] task<void, cpu_trait> manual_mutex_order_waiter(
    sync_manual_executor& expected_after_resume, ogi::async_mutex& mtx, int id,
    int* acquisition_order, m::size_t* acquisition_count,
    sync_resume_record* records) {
  co_await mtx.lock();
  record_sync_resume(expected_after_resume, &records[id]);
  acquisition_order[*acquisition_count] = id;
  ++*acquisition_count;
  mtx.unlock();
}

[[maybe_unused]] task<void, cpu_trait> manual_mutex_handoff_waiter(
    ogi::async_mutex& mtx, int expected_value, int next_value,
    int* handoff_value, bool* ok) {
  co_await mtx.lock();
  if (*handoff_value != expected_value) *ok = false;
  *handoff_value = next_value;
  mtx.unlock();
}

[[maybe_unused]] task<void, cpu_trait> manual_semaphore_waiter(
    sync_manual_executor& expected_after_resume, ogi::async_semaphore& sem,
    sync_resume_record* record, bool release_after) {
  co_await sem.acquire();
  record_sync_resume(expected_after_resume, record);
  if (release_after) sem.release();
}

[[maybe_unused]] task<void, cpu_trait> manual_barrier_arriver(
    sync_manual_executor& expected_after_resume, ogi::async_barrier& bar,
    sync_resume_record* record) {
  co_await bar.arrive_and_wait();
  record_sync_resume(expected_after_resume, record);
}

[[maybe_unused]] task<void, cpu_trait> manual_latch_waiter(
    sync_manual_executor& expected_after_resume, ogi::async_latch& lat,
    sync_resume_record* record) {
  co_await lat.wait();
  record_sync_resume(expected_after_resume, record);
}

[[maybe_unused]] task<void, cpu_trait> manual_latch_counter(
    sync_manual_executor& expected, ogi::async_latch& lat,
    sync_resume_record* record) {
  lat.count_down();
  record_sync_resume(expected, record);
  co_return;
}

[[maybe_unused]] task<void, cpu_trait> manual_channel_receiver(
    sync_manual_executor& expected_after_resume, ogi::owned_channel<int>& ch,
    sync_resume_record* record, int* value, bool* closed) {
  auto result = co_await ch.receive();
  record_sync_resume(expected_after_resume, record);
  *closed = result.closed;
  if (!result.closed) *value = result.value;
}

[[maybe_unused]] task<void, cpu_trait> manual_channel_sender(
    sync_manual_executor& expected_after_resume, ogi::owned_channel<int>& ch,
    sync_resume_record* record, int value) {
  co_await ch.send(value);
  record_sync_resume(expected_after_resume, record);
}

[[maybe_unused]] task<void, cpu_trait> manual_mutex_unlocker(
    sync_manual_executor& expected, ogi::async_mutex& mtx,
    sync_resume_record* record) {
  mtx.unlock();
  record_sync_resume(expected, record);
  co_return;
}

[[maybe_unused]] task<void, cpu_trait> manual_semaphore_releaser(
    sync_manual_executor& expected, ogi::async_semaphore& sem, m::size_t count,
    sync_resume_record* record) {
  sem.release(count);
  record_sync_resume(expected, record);
  co_return;
}

[[maybe_unused]] task<void, cpu_trait> manual_channel_two_senders(
    sync_manual_executor& expected, ogi::owned_channel<int>& ch,
    sync_resume_record* record, int first, int second) {
  co_await ch.send(first);
  co_await ch.send(second);
  record_sync_resume(expected, record);
}

[[maybe_unused]] task<void, cpu_trait> manual_channel_three_receivers(
    sync_manual_executor& expected, ogi::owned_channel<int>& ch,
    sync_resume_record* record, int* values, bool* closed) {
  for (int i = 0; i < 3; ++i) {
    auto result = co_await ch.receive();
    closed[i] = result.closed;
    if (!result.closed) values[i] = result.value;
  }
  record_sync_resume(expected, record);
}

// ── async_mutex test coroutines ─────────────────────────────────

task<int, cpu_trait> mutex_incrementer(ogi::work_stealing_executor<>& exec,
                                       ogi::async_mutex& mtx,
                                       m::size_t* counter, int iters) {
  co_await exec.schedule();
  for (int i = 0; i < iters; ++i) {
    co_await mtx.lock();
    auto val = m::atomic_load(counter, m::memory_order::relaxed);
    m::atomic_store(counter, val + 1, m::memory_order::relaxed);
    mtx.unlock();
  }
  co_return iters;
}

task<int, cpu_trait> test_mutex_contention(
    ogi::work_stealing_executor<>& exec) {
  ogi::async_mutex mtx;
  m::size_t counter = 0;
  constexpr int iters = 5000;
  auto [a, b] = co_await ogi::when_all<cpu_trait>(
      mutex_incrementer(exec, mtx, &counter, iters),
      mutex_incrementer(exec, mtx, &counter, iters));
  co_return static_cast<int>(
      m::atomic_load(&counter, m::memory_order::acquire));
}

[[maybe_unused]] task<void, cpu_trait> mutex_progress_worker(
    ogi::work_stealing_executor<>& exec, ogi::async_mutex& mtx,
    m::size_t* protected_counter, m::size_t* progress, m::size_t* done_count,
    int id, int iters) {
  co_await exec.schedule();
  for (int i = 0; i < iters; ++i) {
    co_await mtx.lock();
    auto val = m::atomic_load(protected_counter, m::memory_order::relaxed);
    m::atomic_store(protected_counter, val + 1, m::memory_order::relaxed);
    mtx.unlock();
    m::atomic_fetch_add(&progress[id], m::size_t{1}, m::memory_order::relaxed);
  }
  m::atomic_fetch_add(done_count, m::size_t{1}, m::memory_order::release);
}

// ── S9 sync capture regression matrix ───────────────────────────

#define CHECK_MATRIX(expr, name)                                           \
  do {                                                                     \
    if (!(expr)) {                                                         \
      fprintf(stderr, "FAIL: sync_capture_matrix.%s (%s)\n", name, #expr); \
      return false;                                                        \
    }                                                                      \
  } while (0)

static bool matrix_pair_values_match(int a, int b, int first,
                                     int second) noexcept {
  return (a == first && b == second) || (a == second && b == first);
}

static int matrix_count_value(const int* values, int n, int target) noexcept {
  int count = 0;
  for (int i = 0; i < n; ++i) {
    if (values[i] == target) ++count;
  }
  return count;
}

static bool matrix_triple_values_match(const int* values, int first, int second,
                                       int third) noexcept {
  return matrix_count_value(values, 3, first) == 1 &&
         matrix_count_value(values, 3, second) == 1 &&
         matrix_count_value(values, 3, third) == 1;
}

static bool capture_matrix_event_case() {
  sync_manual_executor exec_a;
  sync_manual_executor exec_b;
  sync_manual_executor exec_c;
  ogi::async_event evt{ogi::capture_current_executor};
  sync_resume_record waiter_a{};
  sync_resume_record waiter_b{};
  sync_resume_record signaler{};

  ogi::spawn_detached(
      exec_a, [&] { return manual_event_waiter(exec_a, evt, &waiter_a); });
  ogi::spawn_detached(
      exec_b, [&] { return manual_event_waiter(exec_b, evt, &waiter_b); });
  CHECK_MATRIX(exec_a.drain_one(), "event.enqueue_a");
  CHECK_MATRIX(exec_b.drain_one(), "event.enqueue_b");
  CHECK_MATRIX(waiter_a.resumes == 0 && waiter_b.resumes == 0,
               "event.suspended");

  ogi::spawn_detached(
      exec_c, [&] { return manual_event_setter(exec_c, evt, &signaler); });
  CHECK_MATRIX(exec_c.drain_one(), "event.signal");
  CHECK_MATRIX(saw_expected_resume(signaler), "event.signaler_owner");
  CHECK_MATRIX(waiter_a.resumes == 0 && waiter_b.resumes == 0,
               "event.not_inline");
  CHECK_MATRIX(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
               "event.queued_captured");

  CHECK_MATRIX(exec_a.drain_one(), "event.drain_a");
  CHECK_MATRIX(exec_b.drain_one(), "event.drain_b");
  CHECK_MATRIX(saw_expected_resume(waiter_a), "event.owner_a");
  CHECK_MATRIX(saw_expected_resume(waiter_b), "event.owner_b");
  CHECK_MATRIX(exec_a.drain_destroy_all() == 1, "event.destroy_a");
  CHECK_MATRIX(exec_b.drain_destroy_all() == 1, "event.destroy_b");
  CHECK_MATRIX(exec_c.drain_destroy_all() == 1, "event.destroy_c");
  return true;
}

static bool capture_matrix_mutex_case() {
  sync_manual_executor exec_a;
  sync_manual_executor exec_b;
  sync_manual_executor exec_c;
  ogi::async_mutex mtx{ogi::capture_current_executor};
  int acquisition_order[2] = {-1, -1};
  m::size_t acquisition_count = 0;
  sync_resume_record waiters[2]{};
  sync_resume_record unlocker{};

  {
    auto owner = mtx.lock();
    CHECK_MATRIX(owner.await_ready(), "mutex.initial_lock");
    owner.await_resume();
  }

  ogi::spawn_detached(exec_a, [&] {
    return manual_mutex_order_waiter(exec_a, mtx, 0, acquisition_order,
                                     &acquisition_count, waiters);
  });
  ogi::spawn_detached(exec_b, [&] {
    return manual_mutex_order_waiter(exec_b, mtx, 1, acquisition_order,
                                     &acquisition_count, waiters);
  });
  CHECK_MATRIX(exec_a.drain_one(), "mutex.enqueue_a");
  CHECK_MATRIX(exec_b.drain_one(), "mutex.enqueue_b");
  CHECK_MATRIX(acquisition_count == 0, "mutex.suspended");

  ogi::spawn_detached(
      exec_c, [&] { return manual_mutex_unlocker(exec_c, mtx, &unlocker); });
  CHECK_MATRIX(exec_c.drain_one(), "mutex.unlock_from_c");
  CHECK_MATRIX(saw_expected_resume(unlocker), "mutex.unlocker_owner");
  CHECK_MATRIX(acquisition_count == 0, "mutex.winner_not_inline");
  CHECK_MATRIX(exec_a.queued_count() == 1 && exec_b.queued_count() == 0,
               "mutex.first_winner_queued");

  CHECK_MATRIX(exec_a.drain_one(), "mutex.drain_a");
  CHECK_MATRIX(acquisition_count == 1 && acquisition_order[0] == 0,
               "mutex.first_acquired");
  CHECK_MATRIX(exec_b.queued_count() == 1, "mutex.second_winner_queued");
  CHECK_MATRIX(exec_b.drain_one(), "mutex.drain_b");
  CHECK_MATRIX(acquisition_count == 2 && acquisition_order[1] == 1,
               "mutex.second_acquired");
  CHECK_MATRIX(saw_expected_resume(waiters[0]), "mutex.owner_a");
  CHECK_MATRIX(saw_expected_resume(waiters[1]), "mutex.owner_b");
  CHECK_MATRIX(exec_a.drain_destroy_all() == 1, "mutex.destroy_a");
  CHECK_MATRIX(exec_b.drain_destroy_all() == 1, "mutex.destroy_b");
  CHECK_MATRIX(exec_c.drain_destroy_all() == 1, "mutex.destroy_c");
  return true;
}

static bool capture_matrix_semaphore_case() {
  sync_manual_executor exec_a;
  sync_manual_executor exec_b;
  sync_manual_executor exec_c;
  ogi::async_semaphore sem{0, ogi::capture_current_executor};
  sync_resume_record waiter_a{};
  sync_resume_record waiter_b{};
  sync_resume_record signaler{};

  ogi::spawn_detached(exec_a, [&] {
    return manual_semaphore_waiter(exec_a, sem, &waiter_a, false);
  });
  ogi::spawn_detached(exec_b, [&] {
    return manual_semaphore_waiter(exec_b, sem, &waiter_b, false);
  });
  CHECK_MATRIX(exec_a.drain_one(), "semaphore.enqueue_a");
  CHECK_MATRIX(exec_b.drain_one(), "semaphore.enqueue_b");
  CHECK_MATRIX(waiter_a.resumes == 0 && waiter_b.resumes == 0,
               "semaphore.suspended");

  ogi::spawn_detached(exec_c, [&] {
    return manual_semaphore_releaser(exec_c, sem, 2, &signaler);
  });
  CHECK_MATRIX(exec_c.drain_one(), "semaphore.release_from_c");
  CHECK_MATRIX(saw_expected_resume(signaler), "semaphore.signaler_owner");
  CHECK_MATRIX(waiter_a.resumes == 0 && waiter_b.resumes == 0,
               "semaphore.not_inline");
  CHECK_MATRIX(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
               "semaphore.queued_captured");

  CHECK_MATRIX(exec_a.drain_one(), "semaphore.drain_a");
  CHECK_MATRIX(exec_b.drain_one(), "semaphore.drain_b");
  CHECK_MATRIX(saw_expected_resume(waiter_a), "semaphore.owner_a");
  CHECK_MATRIX(saw_expected_resume(waiter_b), "semaphore.owner_b");
  CHECK_MATRIX(exec_a.drain_destroy_all() == 1, "semaphore.destroy_a");
  CHECK_MATRIX(exec_b.drain_destroy_all() == 1, "semaphore.destroy_b");
  CHECK_MATRIX(exec_c.drain_destroy_all() == 1, "semaphore.destroy_c");
  return true;
}

static bool capture_matrix_barrier_case() {
  sync_manual_executor exec_a;
  sync_manual_executor exec_b;
  sync_manual_executor exec_c;
  ogi::async_barrier bar{3, ogi::capture_current_executor};
  sync_resume_record waiter_a{};
  sync_resume_record waiter_b{};
  sync_resume_record last{};

  ogi::spawn_detached(
      exec_a, [&] { return manual_barrier_arriver(exec_a, bar, &waiter_a); });
  ogi::spawn_detached(
      exec_b, [&] { return manual_barrier_arriver(exec_b, bar, &waiter_b); });
  CHECK_MATRIX(exec_a.drain_one(), "barrier.enqueue_a");
  CHECK_MATRIX(exec_b.drain_one(), "barrier.enqueue_b");
  CHECK_MATRIX(waiter_a.resumes == 0 && waiter_b.resumes == 0,
               "barrier.suspended");

  ogi::spawn_detached(
      exec_c, [&] { return manual_barrier_arriver(exec_c, bar, &last); });
  CHECK_MATRIX(exec_c.drain_one(), "barrier.last_from_c");
  CHECK_MATRIX(saw_expected_resume(last), "barrier.last_owner");
  CHECK_MATRIX(waiter_a.resumes == 0 && waiter_b.resumes == 0,
               "barrier.not_inline");
  CHECK_MATRIX(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
               "barrier.queued_captured");

  CHECK_MATRIX(exec_a.drain_one(), "barrier.drain_a");
  CHECK_MATRIX(exec_b.drain_one(), "barrier.drain_b");
  CHECK_MATRIX(saw_expected_resume(waiter_a), "barrier.owner_a");
  CHECK_MATRIX(saw_expected_resume(waiter_b), "barrier.owner_b");
  CHECK_MATRIX(exec_a.drain_destroy_all() == 1, "barrier.destroy_a");
  CHECK_MATRIX(exec_b.drain_destroy_all() == 1, "barrier.destroy_b");
  CHECK_MATRIX(exec_c.drain_destroy_all() == 1, "barrier.destroy_c");
  return true;
}

static bool capture_matrix_latch_case() {
  sync_manual_executor exec_a;
  sync_manual_executor exec_b;
  sync_manual_executor exec_c;
  ogi::async_latch lat{1, ogi::capture_current_executor};
  sync_resume_record waiter_a{};
  sync_resume_record waiter_b{};
  sync_resume_record signaler{};

  ogi::spawn_detached(
      exec_a, [&] { return manual_latch_waiter(exec_a, lat, &waiter_a); });
  ogi::spawn_detached(
      exec_b, [&] { return manual_latch_waiter(exec_b, lat, &waiter_b); });
  CHECK_MATRIX(exec_a.drain_one(), "latch.enqueue_a");
  CHECK_MATRIX(exec_b.drain_one(), "latch.enqueue_b");
  CHECK_MATRIX(waiter_a.resumes == 0 && waiter_b.resumes == 0,
               "latch.suspended");

  ogi::spawn_detached(
      exec_c, [&] { return manual_latch_counter(exec_c, lat, &signaler); });
  CHECK_MATRIX(exec_c.drain_one(), "latch.count_down_from_c");
  CHECK_MATRIX(saw_expected_resume(signaler), "latch.signaler_owner");
  CHECK_MATRIX(waiter_a.resumes == 0 && waiter_b.resumes == 0,
               "latch.not_inline");
  CHECK_MATRIX(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
               "latch.queued_captured");

  CHECK_MATRIX(exec_a.drain_one(), "latch.drain_a");
  CHECK_MATRIX(exec_b.drain_one(), "latch.drain_b");
  CHECK_MATRIX(saw_expected_resume(waiter_a), "latch.owner_a");
  CHECK_MATRIX(saw_expected_resume(waiter_b), "latch.owner_b");
  CHECK_MATRIX(exec_a.drain_destroy_all() == 1, "latch.destroy_a");
  CHECK_MATRIX(exec_b.drain_destroy_all() == 1, "latch.destroy_b");
  CHECK_MATRIX(exec_c.drain_destroy_all() == 1, "latch.destroy_c");
  return true;
}

static bool capture_matrix_channel_receivers_case() {
  sync_manual_executor exec_a;
  sync_manual_executor exec_b;
  sync_manual_executor exec_c;
  ogi::owned_channel<int> ch{ogi::capture_current_executor};
  sync_resume_record receiver_a{};
  sync_resume_record receiver_b{};
  sync_resume_record sender{};
  int value_a = -1;
  int value_b = -1;
  bool closed_a = true;
  bool closed_b = true;

  ogi::spawn_detached(exec_a, [&] {
    return manual_channel_receiver(exec_a, ch, &receiver_a, &value_a,
                                   &closed_a);
  });
  ogi::spawn_detached(exec_b, [&] {
    return manual_channel_receiver(exec_b, ch, &receiver_b, &value_b,
                                   &closed_b);
  });
  CHECK_MATRIX(exec_a.drain_one(), "channel_receivers.enqueue_a");
  CHECK_MATRIX(exec_b.drain_one(), "channel_receivers.enqueue_b");
  CHECK_MATRIX(receiver_a.resumes == 0 && receiver_b.resumes == 0,
               "channel_receivers.suspended");

  ogi::spawn_detached(exec_c, [&] {
    return manual_channel_two_senders(exec_c, ch, &sender, 41, 42);
  });
  CHECK_MATRIX(exec_c.drain_one(), "channel_receivers.send_from_c");
  CHECK_MATRIX(saw_expected_resume(sender), "channel_receivers.sender_owner");
  CHECK_MATRIX(receiver_a.resumes == 0 && receiver_b.resumes == 0,
               "channel_receivers.not_inline");
  CHECK_MATRIX(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
               "channel_receivers.queued_captured");

  CHECK_MATRIX(exec_a.drain_one(), "channel_receivers.drain_a");
  CHECK_MATRIX(exec_b.drain_one(), "channel_receivers.drain_b");
  CHECK_MATRIX(saw_expected_resume(receiver_a), "channel_receivers.owner_a");
  CHECK_MATRIX(saw_expected_resume(receiver_b), "channel_receivers.owner_b");
  CHECK_MATRIX(!closed_a && !closed_b, "channel_receivers.open_results");
  CHECK_MATRIX(matrix_pair_values_match(value_a, value_b, 41, 42),
               "channel_receivers.values");
  CHECK_MATRIX(exec_a.drain_destroy_all() == 1, "channel_receivers.destroy_a");
  CHECK_MATRIX(exec_b.drain_destroy_all() == 1, "channel_receivers.destroy_b");
  CHECK_MATRIX(exec_c.drain_destroy_all() == 1, "channel_receivers.destroy_c");
  return true;
}

static bool capture_matrix_channel_senders_case() {
  sync_manual_executor exec_a;
  sync_manual_executor exec_b;
  sync_manual_executor exec_c;
  ogi::owned_channel<int> ch{1, ogi::capture_current_executor};
  sync_resume_record sender_a{};
  sync_resume_record sender_b{};
  sync_resume_record receiver{};
  int values[3] = {-1, -1, -1};
  bool closed[3] = {true, true, true};

  {
    auto fill = ch.send(51);
    CHECK_MATRIX(!fill.await_ready(), "channel_senders.fill_ready");
    CHECK_MATRIX(!fill.await_suspend(std::noop_coroutine()),
                 "channel_senders.fill_sync");
    fill.await_resume();
  }

  ogi::spawn_detached(
      exec_a, [&] { return manual_channel_sender(exec_a, ch, &sender_a, 52); });
  ogi::spawn_detached(
      exec_b, [&] { return manual_channel_sender(exec_b, ch, &sender_b, 53); });
  CHECK_MATRIX(exec_a.drain_one(), "channel_senders.enqueue_a");
  CHECK_MATRIX(exec_b.drain_one(), "channel_senders.enqueue_b");
  CHECK_MATRIX(sender_a.resumes == 0 && sender_b.resumes == 0,
               "channel_senders.suspended");

  ogi::spawn_detached(exec_c, [&] {
    return manual_channel_three_receivers(exec_c, ch, &receiver, values,
                                          closed);
  });
  CHECK_MATRIX(exec_c.drain_one(), "channel_senders.receive_from_c");
  CHECK_MATRIX(saw_expected_resume(receiver), "channel_senders.receiver_owner");
  CHECK_MATRIX(!closed[0] && !closed[1] && !closed[2],
               "channel_senders.open_results");
  CHECK_MATRIX(matrix_triple_values_match(values, 51, 52, 53),
               "channel_senders.values");
  CHECK_MATRIX(sender_a.resumes == 0 && sender_b.resumes == 0,
               "channel_senders.not_inline");
  CHECK_MATRIX(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
               "channel_senders.queued_captured");

  CHECK_MATRIX(exec_a.drain_one(), "channel_senders.drain_a");
  CHECK_MATRIX(exec_b.drain_one(), "channel_senders.drain_b");
  CHECK_MATRIX(saw_expected_resume(sender_a), "channel_senders.owner_a");
  CHECK_MATRIX(saw_expected_resume(sender_b), "channel_senders.owner_b");
  CHECK_MATRIX(exec_a.drain_destroy_all() == 1, "channel_senders.destroy_a");
  CHECK_MATRIX(exec_b.drain_destroy_all() == 1, "channel_senders.destroy_b");
  CHECK_MATRIX(exec_c.drain_destroy_all() == 1, "channel_senders.destroy_c");
  return true;
}

struct sync_capture_matrix_case {
  const char* name;
  bool (*run)();
};

static bool run_sync_capture_regression_matrix() {
  static constexpr sync_capture_matrix_case cases[] = {
      {"async_event", capture_matrix_event_case},
      {"async_mutex", capture_matrix_mutex_case},
      {"async_semaphore", capture_matrix_semaphore_case},
      {"async_barrier", capture_matrix_barrier_case},
      {"async_latch", capture_matrix_latch_case},
      {"channel_receivers", capture_matrix_channel_receivers_case},
      {"channel_senders", capture_matrix_channel_senders_case},
  };

  for (auto const& test_case : cases) {
    if (!test_case.run()) {
      fprintf(stderr, "FAIL: sync_capture_matrix.%s\n", test_case.name);
      return false;
    }
    printf("PASS: sync_capture_matrix.%s\n", test_case.name);
  }
  return true;
}

#undef CHECK_MATRIX

// ── async_event test coroutines ─────────────────────────────────

task<void, cpu_trait> event_waiter(ogi::work_stealing_executor<>& exec,
                                   ogi::async_event& evt,
                                   m::size_t* done_count) {
  co_await exec.schedule();
  co_await evt.wait();
  m::atomic_fetch_add(done_count, m::size_t{1}, m::memory_order::relaxed);
}

task<void, cpu_trait> event_setter(ogi::work_stealing_executor<>& exec,
                                   ogi::async_event& evt) {
  co_await exec.schedule();
  // Brief spin to let waiters enqueue.
  for (int i = 0; i < 10000; ++i) asm volatile("" : : : "memory");
  evt.set();
}

// ── channel test coroutines ─────────────────────────────────────

task<void, cpu_trait> channel_producer(ogi::work_stealing_executor<>& exec,
                                       ogi::owned_channel<int>& ch, int count) {
  co_await exec.schedule();
  for (int i = 0; i < count; ++i) co_await ch.send(i);
}

task<int, cpu_trait> channel_consumer(ogi::work_stealing_executor<>& exec,
                                      ogi::owned_channel<int>& ch, int count) {
  co_await exec.schedule();
  int sum = 0;
  for (int i = 0; i < count; ++i) {
    auto r = co_await ch.receive();
    sum += r.value;
  }
  co_return sum;
}

task<bool, cpu_trait> channel_close_receiver(
    ogi::work_stealing_executor<>& exec, ogi::owned_channel<int>& ch) {
  co_await exec.schedule();
  auto r = co_await ch.receive();
  co_return r.closed;
}

// ── semaphore test coroutines ───────────────────────────────────

task<void, cpu_trait> sem_worker(ogi::work_stealing_executor<>& exec,
                                 ogi::async_semaphore& sem,
                                 m::size_t* max_concurrent, m::size_t* current,
                                 m::size_t* done_count) {
  co_await exec.schedule();
  co_await sem.acquire();
  auto c =
      m::atomic_fetch_add(current, m::size_t{1}, m::memory_order::acq_rel) + 1;
  // Track max concurrency.
  m::size_t old_max = m::atomic_load(max_concurrent, m::memory_order::relaxed);
  while (c > old_max) {
    if (m::atomic_compare_exchange_strong(max_concurrent, &old_max, c,
                                          m::memory_order::relaxed,
                                          m::memory_order::relaxed))
      break;
  }
  // Brief work.
  for (int i = 0; i < 1000; ++i) asm volatile("" : : : "memory");
  m::atomic_fetch_sub(current, m::size_t{1}, m::memory_order::relaxed);
  sem.release();
  m::atomic_fetch_add(done_count, m::size_t{1}, m::memory_order::relaxed);
}

// ── barrier test coroutines ─────────────────────────────────────

task<void, cpu_trait> barrier_arriver(ogi::work_stealing_executor<>& exec,
                                      ogi::async_barrier& bar,
                                      m::size_t* done_count) {
  co_await exec.schedule();
  co_await bar.arrive_and_wait();
  m::atomic_fetch_add(done_count, m::size_t{1}, m::memory_order::relaxed);
}

// ── latch test coroutines ───────────────────────────────────────

task<void, cpu_trait> latch_counter(ogi::work_stealing_executor<>& exec,
                                    ogi::async_latch& lat) {
  co_await exec.schedule();
  lat.count_down();
}

task<void, cpu_trait> latch_waiter(ogi::work_stealing_executor<>& exec,
                                   ogi::async_latch& lat,
                                   m::size_t* done_flag) {
  co_await exec.schedule();
  co_await lat.wait();
  m::atomic_store(done_flag, m::size_t{1}, m::memory_order::release);
}

// ── main ────────────────────────────────────────────────────────

int main() {
  // S2. manual executor helper — post queues, dispatch symmetric-transfers
  // while draining, and task frames are reclaimed through drain_destroy().
  {
    sync_manual_executor exec;
    sync_resume_record before{};
    sync_resume_record after{};

    ogi::spawn_detached(
        exec, [&] { return manual_dispatch_probe(exec, &before, &after); });
    CHECK(exec.post_count() == 1, "sync_manual post queued");
    CHECK(exec.queued_count() == 1, "sync_manual queued count");
    CHECK(before.resumes == 0 && after.resumes == 0,
          "sync_manual post not inline");

    CHECK(exec.drain_one(), "sync_manual drain_one ran");
    CHECK(saw_expected_resume(before), "sync_manual before owner");
    CHECK(saw_expected_resume(after), "sync_manual after owner");
    CHECK(exec.dispatch_count() == 1, "sync_manual dispatch counted");
    CHECK(exec.post_count() == 1, "sync_manual dispatch did not post");
    CHECK(exec.final_destroy_enqueue_count() == 1,
          "sync_manual final destroy enqueued");
    CHECK(exec.drain_destroy_all() == 1, "sync_manual destroy drained");
    CHECK(exec.destroyed_count() == 1, "sync_manual destroyed count");
  }
  printf("PASS: sync_manual_executor\n");

  // S3. common sync wake-target helper preserves inline/bound mode and
  // captures a usable current owner only when explicitly requested.
  {
    auto inline_target =
        ogi::detail::sync_waiter_executor(ogi::executor_ref{}, false);
    CHECK(!inline_target, "sync_waiter_executor inline target");

    sync_manual_executor bound;
    auto bound_ref = ogi::executor_ref{bound};
    auto bound_target = ogi::detail::sync_waiter_executor(bound_ref, false);
    CHECK(ogi::same_executor(bound_target, bound),
          "sync_waiter_executor bound target");

    {
      ogi::detail::current_owner_guard guard{ogi::executor_ref{bound}};
      auto captured =
          ogi::detail::sync_waiter_executor(ogi::executor_ref{}, true);
      CHECK(ogi::same_executor(captured, bound),
            "sync_waiter_executor captured target");
    }
  }
  printf("PASS: sync_waiter_executor_helper\n");

  // S2. default sync wake mode is deterministic with the manual executor:
  // signalling from executor C resumes event waiters inline under C's owner.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor exec_c;
    ogi::async_event evt;
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};
    sync_resume_record signaler{};

    ogi::spawn_detached(
        exec_a, [&] { return manual_event_waiter(exec_c, evt, &waiter_a); });
    ogi::spawn_detached(
        exec_b, [&] { return manual_event_waiter(exec_c, evt, &waiter_b); });
    CHECK(exec_a.drain_one(), "sync_manual_event waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_event waiter B queued");
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_event waiters suspended");

    ogi::spawn_detached(
        exec_c, [&] { return manual_event_setter(exec_c, evt, &signaler); });
    CHECK(exec_c.drain_one(), "sync_manual_event signaler ran");
    CHECK(saw_expected_resume(signaler), "sync_manual_event signaler owner");
    CHECK(saw_expected_resume(waiter_a), "sync_manual_event waiter A inline");
    CHECK(saw_expected_resume(waiter_b), "sync_manual_event waiter B inline");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_event waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_event waiter B destroyed");
    CHECK(exec_c.drain_destroy_all() == 1,
          "sync_manual_event signaler destroyed");
  }
  printf("PASS: sync_manual_event_inline\n");

  // S2. bound sync wake mode posts suspended waiters to the bound executor;
  // set() from the main thread only queues work, then the test drains it.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor bound;
    ogi::async_event evt{ogi::executor_ref{bound}};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};

    ogi::spawn_detached(
        exec_a, [&] { return manual_event_waiter(bound, evt, &waiter_a); });
    ogi::spawn_detached(
        exec_b, [&] { return manual_event_waiter(bound, evt, &waiter_b); });
    CHECK(exec_a.drain_one(), "sync_manual_event_bound waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_event_bound waiter B queued");

    evt.set();
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_event_bound not inline");
    CHECK(bound.queued_count() == 2, "sync_manual_event_bound queued bound");
    CHECK(bound.drain_all() == 2, "sync_manual_event_bound drained bound");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_event_bound waiter A owner");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_event_bound waiter B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_event_bound waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_event_bound waiter B destroyed");
    CHECK(bound.destroy_queued_count() == 0,
          "sync_manual_event_bound no bound destroys");
  }
  printf("PASS: sync_manual_event_bound\n");

  // S4. capture-mode async_event resumes each waiter on the executor that
  // attempted to enqueue it, even when signalled from a foreign executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor exec_c;
    ogi::async_event evt{ogi::capture_current_executor};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};
    sync_resume_record signaler{};

    ogi::spawn_detached(
        exec_a, [&] { return manual_event_waiter(exec_a, evt, &waiter_a); });
    ogi::spawn_detached(
        exec_b, [&] { return manual_event_waiter(exec_b, evt, &waiter_b); });
    CHECK(exec_a.drain_one(), "sync_manual_event_capture waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_event_capture waiter B queued");

    ogi::spawn_detached(
        exec_c, [&] { return manual_event_setter(exec_c, evt, &signaler); });
    CHECK(exec_c.drain_one(), "sync_manual_event_capture signaler ran");
    CHECK(saw_expected_resume(signaler),
          "sync_manual_event_capture signaler owner");
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_event_capture not inline");
    CHECK(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
          "sync_manual_event_capture queued captured executors");

    CHECK(exec_a.drain_one(), "sync_manual_event_capture drained A");
    CHECK(exec_b.drain_one(), "sync_manual_event_capture drained B");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_event_capture waiter A owner");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_event_capture waiter B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_event_capture waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_event_capture waiter B destroyed");
    CHECK(exec_c.drain_destroy_all() == 1,
          "sync_manual_event_capture signaler destroyed");
  }
  printf("PASS: sync_manual_event_capture\n");

  // S4. default async_latch resumes waiters inline from the counter's executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor exec_c;
    ogi::async_latch lat{1};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};
    sync_resume_record counter{};

    ogi::spawn_detached(
        exec_a, [&] { return manual_latch_waiter(exec_c, lat, &waiter_a); });
    ogi::spawn_detached(
        exec_b, [&] { return manual_latch_waiter(exec_c, lat, &waiter_b); });
    CHECK(exec_a.drain_one(), "sync_manual_latch_inline waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_latch_inline waiter B queued");

    ogi::spawn_detached(
        exec_c, [&] { return manual_latch_counter(exec_c, lat, &counter); });
    CHECK(exec_c.drain_one(), "sync_manual_latch_inline counter ran");
    CHECK(saw_expected_resume(counter), "sync_manual_latch_inline counter");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_latch_inline waiter A inline");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_latch_inline waiter B inline");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_latch_inline waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_latch_inline waiter B destroyed");
    CHECK(exec_c.drain_destroy_all() == 1,
          "sync_manual_latch_inline counter destroyed");
  }
  printf("PASS: sync_manual_latch_inline\n");

  // S4. bound async_latch posts all waiter wakeups to the bound executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor bound;
    ogi::async_latch lat{1, ogi::executor_ref{bound}};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};

    ogi::spawn_detached(
        exec_a, [&] { return manual_latch_waiter(bound, lat, &waiter_a); });
    ogi::spawn_detached(
        exec_b, [&] { return manual_latch_waiter(bound, lat, &waiter_b); });
    CHECK(exec_a.drain_one(), "sync_manual_latch_bound waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_latch_bound waiter B queued");

    lat.count_down();
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_latch_bound not inline");
    CHECK(bound.queued_count() == 2, "sync_manual_latch_bound queued bound");
    CHECK(bound.drain_all() == 2, "sync_manual_latch_bound drained bound");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_latch_bound waiter A owner");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_latch_bound waiter B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_latch_bound waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_latch_bound waiter B destroyed");
    CHECK(bound.destroy_queued_count() == 0,
          "sync_manual_latch_bound no bound destroys");
  }
  printf("PASS: sync_manual_latch_bound\n");

  // S4. capture-mode async_latch resumes each waiter on its own executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor exec_c;
    ogi::async_latch lat{1, ogi::capture_current_executor};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};
    sync_resume_record counter{};

    ogi::spawn_detached(
        exec_a, [&] { return manual_latch_waiter(exec_a, lat, &waiter_a); });
    ogi::spawn_detached(
        exec_b, [&] { return manual_latch_waiter(exec_b, lat, &waiter_b); });
    CHECK(exec_a.drain_one(), "sync_manual_latch_capture waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_latch_capture waiter B queued");

    ogi::spawn_detached(
        exec_c, [&] { return manual_latch_counter(exec_c, lat, &counter); });
    CHECK(exec_c.drain_one(), "sync_manual_latch_capture counter ran");
    CHECK(saw_expected_resume(counter), "sync_manual_latch_capture counter");
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_latch_capture not inline");
    CHECK(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
          "sync_manual_latch_capture queued captured executors");

    CHECK(exec_a.drain_one(), "sync_manual_latch_capture drained A");
    CHECK(exec_b.drain_one(), "sync_manual_latch_capture drained B");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_latch_capture waiter A owner");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_latch_capture waiter B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_latch_capture waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_latch_capture waiter B destroyed");
    CHECK(exec_c.drain_destroy_all() == 1,
          "sync_manual_latch_capture counter destroyed");
  }
  printf("PASS: sync_manual_latch_capture\n");

  // S4. capture ready paths do not consult current-owner TLS.
  {
    ogi::async_event evt{ogi::capture_current_executor};
    evt.set();
    auto event_wait = evt.wait();
    CHECK(event_wait.await_ready(), "event_capture_ready_no_owner");

    ogi::async_latch lat{0, ogi::capture_current_executor};
    auto latch_wait = lat.wait();
    CHECK(latch_wait.await_ready(), "latch_capture_ready_no_owner");
  }
  printf("PASS: sync_capture_ready_no_owner\n");

  // S4. capture enqueue paths fail fast without a usable current executor.
  CHECK(runs_into_trap(capture_event_missing_owner_trap_case),
        "event_capture_missing_owner_traps");
  CHECK(runs_into_trap(capture_event_racing_set_missing_owner_trap_case),
        "event_capture_racing_set_missing_owner_traps");
  CHECK(runs_into_trap(capture_latch_missing_owner_trap_case),
        "latch_capture_missing_owner_traps");
  printf("PASS: sync_capture_missing_owner_traps\n");

  // S5. capture-mode async_semaphore release(n) posts each suspended waiter
  // back to the executor that enqueued that waiter.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    ogi::async_semaphore sem{0, ogi::capture_current_executor};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};

    ogi::spawn_detached(exec_a, [&] {
      return manual_semaphore_waiter(exec_a, sem, &waiter_a, false);
    });
    ogi::spawn_detached(exec_b, [&] {
      return manual_semaphore_waiter(exec_b, sem, &waiter_b, false);
    });
    CHECK(exec_a.drain_one(), "sync_manual_semaphore_capture waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_semaphore_capture waiter B queued");
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_semaphore_capture waiters suspended");

    sem.release(2);
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_semaphore_capture not inline");
    CHECK(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
          "sync_manual_semaphore_capture queued captured executors");

    CHECK(exec_a.drain_one(), "sync_manual_semaphore_capture drained A");
    CHECK(exec_b.drain_one(), "sync_manual_semaphore_capture drained B");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_semaphore_capture waiter A owner");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_semaphore_capture waiter B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_semaphore_capture waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_semaphore_capture waiter B destroyed");
  }
  printf("PASS: sync_manual_semaphore_capture\n");

  // S5. capture-mode async_semaphore ready acquire is synchronous and does
  // not require current-owner TLS.
  {
    ogi::async_semaphore sem{1, ogi::capture_current_executor};
    auto acquire = sem.acquire();
    CHECK(acquire.await_ready(), "semaphore_capture_ready_no_owner");
  }
  printf("PASS: sync_manual_semaphore_capture_ready\n");

  // S5. bound async_semaphore continues to post all waiter wakeups to the one
  // primitive-wide bound executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor bound;
    ogi::async_semaphore sem{0, ogi::executor_ref{bound}};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};

    ogi::spawn_detached(exec_a, [&] {
      return manual_semaphore_waiter(bound, sem, &waiter_a, false);
    });
    ogi::spawn_detached(exec_b, [&] {
      return manual_semaphore_waiter(bound, sem, &waiter_b, false);
    });
    CHECK(exec_a.drain_one(), "sync_manual_semaphore_bound waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_semaphore_bound waiter B queued");

    sem.release(2);
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_semaphore_bound not inline");
    CHECK(bound.queued_count() == 2,
          "sync_manual_semaphore_bound queued bound");
    CHECK(bound.drain_all() == 2, "sync_manual_semaphore_bound drained bound");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_semaphore_bound waiter A owner");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_semaphore_bound waiter B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_semaphore_bound waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_semaphore_bound waiter B destroyed");
    CHECK(bound.destroy_queued_count() == 0,
          "sync_manual_semaphore_bound no bound destroys");
  }
  printf("PASS: sync_manual_semaphore_bound\n");

  // S5. capture-mode async_barrier posts prior arrivers back to their own
  // executors; the last arriver continues on its current executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor exec_c;
    ogi::async_barrier bar{3, ogi::capture_current_executor};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};
    sync_resume_record last{};

    ogi::spawn_detached(
        exec_a, [&] { return manual_barrier_arriver(exec_a, bar, &waiter_a); });
    ogi::spawn_detached(
        exec_b, [&] { return manual_barrier_arriver(exec_b, bar, &waiter_b); });
    CHECK(exec_a.drain_one(), "sync_manual_barrier_capture waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_barrier_capture waiter B queued");
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_barrier_capture waiters suspended");

    ogi::spawn_detached(
        exec_c, [&] { return manual_barrier_arriver(exec_c, bar, &last); });
    CHECK(exec_c.drain_one(), "sync_manual_barrier_capture last ran");
    CHECK(saw_expected_resume(last), "sync_manual_barrier_capture last owner");
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_barrier_capture not inline");
    CHECK(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
          "sync_manual_barrier_capture queued captured executors");

    CHECK(exec_a.drain_one(), "sync_manual_barrier_capture drained A");
    CHECK(exec_b.drain_one(), "sync_manual_barrier_capture drained B");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_barrier_capture waiter A owner");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_barrier_capture waiter B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_barrier_capture waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_barrier_capture waiter B destroyed");
    CHECK(exec_c.drain_destroy_all() == 1,
          "sync_manual_barrier_capture last destroyed");
  }
  printf("PASS: sync_manual_barrier_capture\n");

  // S5. bound async_barrier continues to post prior arrivers to the bound
  // executor while the last arriver is not posted anywhere.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor exec_c;
    sync_manual_executor bound;
    ogi::async_barrier bar{3, ogi::executor_ref{bound}};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};
    sync_resume_record last{};

    ogi::spawn_detached(
        exec_a, [&] { return manual_barrier_arriver(bound, bar, &waiter_a); });
    ogi::spawn_detached(
        exec_b, [&] { return manual_barrier_arriver(bound, bar, &waiter_b); });
    CHECK(exec_a.drain_one(), "sync_manual_barrier_bound waiter A queued");
    CHECK(exec_b.drain_one(), "sync_manual_barrier_bound waiter B queued");

    ogi::spawn_detached(
        exec_c, [&] { return manual_barrier_arriver(exec_c, bar, &last); });
    CHECK(exec_c.drain_one(), "sync_manual_barrier_bound last ran");
    CHECK(saw_expected_resume(last), "sync_manual_barrier_bound last owner");
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "sync_manual_barrier_bound not inline");
    CHECK(bound.queued_count() == 2, "sync_manual_barrier_bound queued bound");
    CHECK(bound.drain_all() == 2, "sync_manual_barrier_bound drained bound");
    CHECK(saw_expected_resume(waiter_a),
          "sync_manual_barrier_bound waiter A owner");
    CHECK(saw_expected_resume(waiter_b),
          "sync_manual_barrier_bound waiter B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_barrier_bound waiter A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_barrier_bound waiter B destroyed");
    CHECK(exec_c.drain_destroy_all() == 1,
          "sync_manual_barrier_bound last destroyed");
    CHECK(bound.destroy_queued_count() == 0,
          "sync_manual_barrier_bound no bound destroys");
  }
  printf("PASS: sync_manual_barrier_bound\n");

  // S6. default channel mode resumes a blocked receiver inline on the
  // sender's executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    ogi::owned_channel<int> ch;
    sync_resume_record receiver{};
    sync_resume_record sender{};
    int value = 0;
    bool closed = true;

    ogi::spawn_detached(exec_a, [&] {
      return manual_channel_receiver(exec_b, ch, &receiver, &value, &closed);
    });
    CHECK(exec_a.drain_one(), "sync_manual_channel_inline receiver queued");
    CHECK(receiver.resumes == 0,
          "sync_manual_channel_inline receiver suspended");

    ogi::spawn_detached(
        exec_b, [&] { return manual_channel_sender(exec_b, ch, &sender, 7); });
    CHECK(exec_b.drain_one(), "sync_manual_channel_inline sender ran");
    CHECK(saw_expected_resume(sender), "sync_manual_channel_inline sender");
    CHECK(saw_expected_resume(receiver),
          "sync_manual_channel_inline receiver inline");
    CHECK(!closed && value == 7, "sync_manual_channel_inline value");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_channel_inline receiver destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_channel_inline sender destroyed");
  }
  printf("PASS: sync_manual_channel_inline\n");

  // S6. bound channel mode posts blocked receiver wakeups to the one bound
  // executor instead of the sender's executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor bound;
    ogi::owned_channel<int> ch{ogi::executor_ref{bound}};
    sync_resume_record receiver{};
    sync_resume_record sender{};
    int value = 0;
    bool closed = true;

    ogi::spawn_detached(exec_a, [&] {
      return manual_channel_receiver(bound, ch, &receiver, &value, &closed);
    });
    CHECK(exec_a.drain_one(), "sync_manual_channel_bound receiver queued");

    ogi::spawn_detached(
        exec_b, [&] { return manual_channel_sender(exec_b, ch, &sender, 8); });
    CHECK(exec_b.drain_one(), "sync_manual_channel_bound sender ran");
    CHECK(saw_expected_resume(sender), "sync_manual_channel_bound sender");
    CHECK(receiver.resumes == 0, "sync_manual_channel_bound not inline");
    CHECK(bound.queued_count() == 1, "sync_manual_channel_bound queued bound");

    CHECK(bound.drain_one(), "sync_manual_channel_bound drained bound");
    CHECK(saw_expected_resume(receiver),
          "sync_manual_channel_bound receiver owner");
    CHECK(!closed && value == 8, "sync_manual_channel_bound value");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_channel_bound receiver destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_channel_bound sender destroyed");
    CHECK(bound.destroy_queued_count() == 0,
          "sync_manual_channel_bound no bound destroys");
  }
  printf("PASS: sync_manual_channel_bound\n");

  // S6. capture-mode channel receive waiters resume on the executor that
  // enqueued each receiver.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    ogi::owned_channel<int> ch{ogi::capture_current_executor};
    sync_resume_record receiver{};
    sync_resume_record sender{};
    int value = 0;
    bool closed = true;

    ogi::spawn_detached(exec_a, [&] {
      return manual_channel_receiver(exec_a, ch, &receiver, &value, &closed);
    });
    CHECK(exec_a.drain_one(), "sync_manual_channel_capture_recv queued");
    CHECK(receiver.resumes == 0, "sync_manual_channel_capture_recv suspended");

    ogi::spawn_detached(
        exec_b, [&] { return manual_channel_sender(exec_b, ch, &sender, 9); });
    CHECK(exec_b.drain_one(), "sync_manual_channel_capture_recv sender ran");
    CHECK(saw_expected_resume(sender),
          "sync_manual_channel_capture_recv sender");
    CHECK(receiver.resumes == 0, "sync_manual_channel_capture_recv not inline");
    CHECK(exec_a.queued_count() == 1,
          "sync_manual_channel_capture_recv queued captured executor");

    CHECK(exec_a.drain_one(), "sync_manual_channel_capture_recv drained A");
    CHECK(saw_expected_resume(receiver),
          "sync_manual_channel_capture_recv receiver owner");
    CHECK(!closed && value == 9, "sync_manual_channel_capture_recv value");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_channel_capture_recv receiver destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_channel_capture_recv sender destroyed");
  }
  printf("PASS: sync_manual_channel_capture_receive\n");

  // S6. capture-mode channel send waiters resume on the executor that
  // enqueued each blocked sender when a receiver admits it.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    ogi::owned_channel<int> ch{1, ogi::capture_current_executor};
    {
      auto fill = ch.send(11);
      CHECK(!fill.await_ready(), "sync_manual_channel_capture_send fill ready");
      CHECK(!fill.await_suspend(std::noop_coroutine()),
            "sync_manual_channel_capture_send fill sync");
      fill.await_resume();
    }

    sync_resume_record receiver{};
    sync_resume_record sender{};
    int value = 0;
    bool closed = true;

    ogi::spawn_detached(
        exec_b, [&] { return manual_channel_sender(exec_b, ch, &sender, 12); });
    CHECK(exec_b.drain_one(), "sync_manual_channel_capture_send queued");
    CHECK(sender.resumes == 0,
          "sync_manual_channel_capture_send sender suspended");

    ogi::spawn_detached(exec_a, [&] {
      return manual_channel_receiver(exec_a, ch, &receiver, &value, &closed);
    });
    CHECK(exec_a.drain_one(), "sync_manual_channel_capture_send receiver ran");
    CHECK(saw_expected_resume(receiver),
          "sync_manual_channel_capture_send receiver");
    CHECK(!closed && value == 11, "sync_manual_channel_capture_send value");
    CHECK(sender.resumes == 0, "sync_manual_channel_capture_send not inline");
    CHECK(exec_b.queued_count() == 1,
          "sync_manual_channel_capture_send queued captured executor");

    CHECK(exec_b.drain_one(), "sync_manual_channel_capture_send drained B");
    CHECK(saw_expected_resume(sender),
          "sync_manual_channel_capture_send sender owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_channel_capture_send receiver destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_channel_capture_send sender destroyed");
  }
  printf("PASS: sync_manual_channel_capture_send\n");

  // S6. close() wakes captured receivers on their own executors.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    ogi::owned_channel<int> ch{ogi::capture_current_executor};
    sync_resume_record receiver_a{};
    sync_resume_record receiver_b{};
    int value_a = 0;
    int value_b = 0;
    bool closed_a = false;
    bool closed_b = false;

    ogi::spawn_detached(exec_a, [&] {
      return manual_channel_receiver(exec_a, ch, &receiver_a, &value_a,
                                     &closed_a);
    });
    ogi::spawn_detached(exec_b, [&] {
      return manual_channel_receiver(exec_b, ch, &receiver_b, &value_b,
                                     &closed_b);
    });
    CHECK(exec_a.drain_one(),
          "sync_manual_channel_capture_close_recv A queued");
    CHECK(exec_b.drain_one(),
          "sync_manual_channel_capture_close_recv B queued");

    ch.close();
    CHECK(receiver_a.resumes == 0 && receiver_b.resumes == 0,
          "sync_manual_channel_capture_close_recv not inline");
    CHECK(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
          "sync_manual_channel_capture_close_recv queued captured executors");

    CHECK(exec_a.drain_one(),
          "sync_manual_channel_capture_close_recv drained A");
    CHECK(exec_b.drain_one(),
          "sync_manual_channel_capture_close_recv drained B");
    CHECK(saw_expected_resume(receiver_a),
          "sync_manual_channel_capture_close_recv receiver A owner");
    CHECK(saw_expected_resume(receiver_b),
          "sync_manual_channel_capture_close_recv receiver B owner");
    CHECK(closed_a && closed_b,
          "sync_manual_channel_capture_close_recv closed");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_channel_capture_close_recv receiver A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_channel_capture_close_recv receiver B destroyed");
  }
  printf("PASS: sync_manual_channel_capture_close_receivers\n");

  // S6. close() wakes captured senders on their own executors.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    ogi::owned_channel<int> ch{1, ogi::capture_current_executor};
    {
      auto fill = ch.send(21);
      CHECK(!fill.await_ready(),
            "sync_manual_channel_capture_close_send fill ready");
      CHECK(!fill.await_suspend(std::noop_coroutine()),
            "sync_manual_channel_capture_close_send fill sync");
      fill.await_resume();
    }

    sync_resume_record sender_a{};
    sync_resume_record sender_b{};
    ogi::spawn_detached(exec_a, [&] {
      return manual_channel_sender(exec_a, ch, &sender_a, 22);
    });
    ogi::spawn_detached(exec_b, [&] {
      return manual_channel_sender(exec_b, ch, &sender_b, 23);
    });
    CHECK(exec_a.drain_one(),
          "sync_manual_channel_capture_close_send A queued");
    CHECK(exec_b.drain_one(),
          "sync_manual_channel_capture_close_send B queued");

    ch.close();
    CHECK(sender_a.resumes == 0 && sender_b.resumes == 0,
          "sync_manual_channel_capture_close_send not inline");
    CHECK(exec_a.queued_count() == 1 && exec_b.queued_count() == 1,
          "sync_manual_channel_capture_close_send queued captured executors");

    CHECK(exec_a.drain_one(),
          "sync_manual_channel_capture_close_send drained A");
    CHECK(exec_b.drain_one(),
          "sync_manual_channel_capture_close_send drained B");
    CHECK(saw_expected_resume(sender_a),
          "sync_manual_channel_capture_close_send sender A owner");
    CHECK(saw_expected_resume(sender_b),
          "sync_manual_channel_capture_close_send sender B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "sync_manual_channel_capture_close_send sender A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "sync_manual_channel_capture_close_send sender B destroyed");
  }
  printf("PASS: sync_manual_channel_capture_close_senders\n");

  // S6. capture-mode channel paths that complete synchronously do not require
  // current-owner TLS; enqueue paths trap without a usable current owner.
  {
    ogi::owned_channel<int> ch{1, ogi::capture_current_executor};
    auto send = ch.send(31);
    CHECK(!send.await_ready(), "channel_capture_sync_send ready");
    CHECK(!send.await_suspend(std::noop_coroutine()),
          "channel_capture_sync_send completed");
    send.await_resume();

    auto recv = ch.receive();
    CHECK(!recv.await_ready(), "channel_capture_sync_receive ready");
    CHECK(!recv.await_suspend(std::noop_coroutine()),
          "channel_capture_sync_receive completed");
    auto result = recv.await_resume();
    CHECK(!result.closed && result.value == 31,
          "channel_capture_sync_receive value");
  }
  CHECK(runs_into_trap(capture_channel_receiver_missing_owner_trap_case),
        "channel_capture_receiver_missing_owner_traps");
  CHECK(runs_into_trap(capture_channel_sender_missing_owner_trap_case),
        "channel_capture_sender_missing_owner_traps");
  CHECK(runs_into_trap(capture_channel_options_both_trap_case),
        "channel_capture_options_both_traps");
  printf("PASS: sync_manual_channel_capture_traps\n");

  // S7. fair async_mutex does not let a new arrival overtake queued waiters
  // while the selected oldest waiter is posted but not yet resumed.
  {
    sync_manual_executor starter;
    sync_manual_executor bound;
    ogi::async_mutex mtx{ogi::executor_ref{bound}};
    int acquisition_order[4] = {-1, -1, -1, -1};
    m::size_t acquisition_count = 0;
    sync_resume_record records[4]{};

    {
      auto owner = mtx.lock();
      CHECK(owner.await_ready(), "mutex_fifo_no_overtake initial lock");
      owner.await_resume();
    }

    for (int id = 0; id < 3; ++id) {
      ogi::spawn_detached(starter, [&, id] {
        return manual_mutex_order_waiter(bound, mtx, id, acquisition_order,
                                         &acquisition_count, records);
      });
      CHECK(starter.drain_one(), "mutex_fifo_no_overtake queued waiter");
    }
    CHECK(acquisition_count == 0, "mutex_fifo_no_overtake suspended initial");

    mtx.unlock();
    CHECK(bound.queued_count() == 1, "mutex_fifo_no_overtake winner posted");

    ogi::spawn_detached(starter, [&] {
      return manual_mutex_order_waiter(bound, mtx, 3, acquisition_order,
                                       &acquisition_count, records);
    });
    CHECK(starter.drain_one(), "mutex_fifo_no_overtake queued late waiter");
    CHECK(acquisition_count == 0, "mutex_fifo_no_overtake late suspended");
    CHECK(bound.queued_count() == 1, "mutex_fifo_no_overtake no late post");

    CHECK(bound.drain_all() == 4, "mutex_fifo_no_overtake drained owners");
    CHECK(acquisition_count == 4, "mutex_fifo_no_overtake acquired count");
    for (int id = 0; id < 4; ++id) {
      CHECK(acquisition_order[id] == id, "mutex_fifo_no_overtake order");
      CHECK(saw_expected_resume(records[id]),
            "mutex_fifo_no_overtake bound owner");
    }
    CHECK(starter.drain_destroy_all() == 4,
          "mutex_fifo_no_overtake destroyed waiters");
  }
  printf("PASS: mutex_fifo_no_overtake\n");

  // S7. repeated FIFO handoff publishes each owner's write to the next owner
  // through the waiter handoff release/acquire edge.
  {
    sync_manual_executor starter;
    sync_manual_executor bound;
    ogi::async_mutex mtx{ogi::executor_ref{bound}};
    int handoff_value = 0;
    bool ok = true;
    constexpr int N = 8;

    {
      auto owner = mtx.lock();
      CHECK(owner.await_ready(), "mutex_handoff_edge initial lock");
      owner.await_resume();
    }

    for (int i = 0; i < N; ++i) {
      ogi::spawn_detached(starter, [&, i] {
        return manual_mutex_handoff_waiter(mtx, i, i + 1, &handoff_value, &ok);
      });
      CHECK(starter.drain_one(), "mutex_handoff_edge queued waiter");
    }

    mtx.unlock();
    CHECK(bound.drain_all() == N, "mutex_handoff_edge drained owners");
    CHECK(ok && handoff_value == N, "mutex_handoff_edge observed writes");
    CHECK(starter.drain_destroy_all() == N,
          "mutex_handoff_edge destroyed waiters");
  }
  printf("PASS: mutex_handoff_edge\n");

  // S7. multi-executor contention smoke test: every worker must make progress.
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::async_mutex mtx;
    constexpr int workers = 8;
    constexpr int iters = 1000;
    m::size_t protected_counter = 0;
    m::size_t progress[workers]{};
    m::size_t done = 0;

    for (int id = 0; id < workers; ++id) {
      ogi::spawn_detached(exec, [&, id] {
        return mutex_progress_worker(exec, mtx, &protected_counter, progress,
                                     &done, id, iters);
      });
    }

    spin_until(&done, workers);
    CHECK(m::atomic_load(&protected_counter, m::memory_order::acquire) ==
              m::size_t(workers * iters),
          "mutex_progress_stress protected counter");
    for (int id = 0; id < workers; ++id) {
      CHECK(m::atomic_load(&progress[id], m::memory_order::acquire) ==
                m::size_t(iters),
            "mutex_progress_stress per-worker progress");
    }
  }
  printf("PASS: mutex_progress_stress\n");

  // S8. capture-mode async_mutex resumes each queued owner on the executor
  // that enqueued that waiter.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    ogi::async_mutex mtx{ogi::capture_current_executor};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};

    {
      auto owner = mtx.lock();
      CHECK(owner.await_ready(), "mutex_capture_affinity initial lock");
      owner.await_resume();
    }

    ogi::spawn_detached(exec_a, [&] {
      return manual_mutex_waiter(exec_a, mtx, &waiter_a, true);
    });
    ogi::spawn_detached(exec_b, [&] {
      return manual_mutex_waiter(exec_b, mtx, &waiter_b, true);
    });
    CHECK(exec_a.drain_one(), "mutex_capture_affinity queued A");
    CHECK(exec_b.drain_one(), "mutex_capture_affinity queued B");
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "mutex_capture_affinity suspended");

    mtx.unlock();
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "mutex_capture_affinity not inline");
    CHECK(exec_a.queued_count() == 1 && exec_b.queued_count() == 0,
          "mutex_capture_affinity first queued A");

    CHECK(exec_a.drain_one(), "mutex_capture_affinity drained A");
    CHECK(saw_expected_resume(waiter_a), "mutex_capture_affinity A owner");
    CHECK(waiter_b.resumes == 0 && exec_b.queued_count() == 1,
          "mutex_capture_affinity second queued B");

    CHECK(exec_b.drain_one(), "mutex_capture_affinity drained B");
    CHECK(saw_expected_resume(waiter_b), "mutex_capture_affinity B owner");
    CHECK(exec_a.drain_destroy_all() == 1,
          "mutex_capture_affinity A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1,
          "mutex_capture_affinity B destroyed");
  }
  printf("PASS: mutex_capture_affinity\n");

  // S8. FIFO ownership is independent of wake target: a delayed captured
  // winner logically owns the mutex, so a later waiter from another executor
  // queues behind all already-queued waiters.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    ogi::async_mutex mtx{ogi::capture_current_executor};
    int acquisition_order[4] = {-1, -1, -1, -1};
    m::size_t acquisition_count = 0;
    sync_resume_record records[4]{};

    {
      auto owner = mtx.lock();
      CHECK(owner.await_ready(), "mutex_capture_no_overtake initial lock");
      owner.await_resume();
    }

    for (int id = 0; id < 3; ++id) {
      ogi::spawn_detached(exec_a, [&, id] {
        return manual_mutex_order_waiter(exec_a, mtx, id, acquisition_order,
                                         &acquisition_count, records);
      });
      CHECK(exec_a.drain_one(), "mutex_capture_no_overtake queued waiter");
    }
    CHECK(acquisition_count == 0,
          "mutex_capture_no_overtake suspended initial");

    mtx.unlock();
    CHECK(exec_a.queued_count() == 1,
          "mutex_capture_no_overtake winner posted");

    ogi::spawn_detached(exec_b, [&] {
      return manual_mutex_order_waiter(exec_b, mtx, 3, acquisition_order,
                                       &acquisition_count, records);
    });
    CHECK(exec_b.drain_one(), "mutex_capture_no_overtake queued late waiter");
    CHECK(acquisition_count == 0, "mutex_capture_no_overtake late suspended");
    CHECK(exec_a.queued_count() == 1 && exec_b.queued_count() == 0,
          "mutex_capture_no_overtake no late post");

    CHECK(exec_a.drain_all() == 3,
          "mutex_capture_no_overtake drained A owners");
    CHECK(exec_b.drain_one(), "mutex_capture_no_overtake drained B owner");
    CHECK(acquisition_count == 4, "mutex_capture_no_overtake acquired count");
    for (int id = 0; id < 4; ++id) {
      CHECK(acquisition_order[id] == id, "mutex_capture_no_overtake order");
    }
    for (int id = 0; id < 3; ++id) {
      CHECK(saw_expected_resume(records[id]),
            "mutex_capture_no_overtake A owner");
    }
    CHECK(saw_expected_resume(records[3]), "mutex_capture_no_overtake B owner");
    CHECK(exec_a.drain_destroy_all() == 3,
          "mutex_capture_no_overtake destroyed A waiters");
    CHECK(exec_b.drain_destroy_all() == 1,
          "mutex_capture_no_overtake destroyed B waiter");
  }
  printf("PASS: mutex_capture_no_overtake\n");

  // S8. bound async_mutex continues to post every queued owner to the one
  // primitive-wide bound executor.
  {
    sync_manual_executor exec_a;
    sync_manual_executor exec_b;
    sync_manual_executor bound;
    ogi::async_mutex mtx{ogi::executor_ref{bound}};
    sync_resume_record waiter_a{};
    sync_resume_record waiter_b{};

    {
      auto owner = mtx.lock();
      CHECK(owner.await_ready(), "mutex_bound_affinity initial lock");
      owner.await_resume();
    }

    ogi::spawn_detached(exec_a, [&] {
      return manual_mutex_waiter(bound, mtx, &waiter_a, true);
    });
    ogi::spawn_detached(exec_b, [&] {
      return manual_mutex_waiter(bound, mtx, &waiter_b, true);
    });
    CHECK(exec_a.drain_one(), "mutex_bound_affinity queued A");
    CHECK(exec_b.drain_one(), "mutex_bound_affinity queued B");

    mtx.unlock();
    CHECK(waiter_a.resumes == 0 && waiter_b.resumes == 0,
          "mutex_bound_affinity not inline");
    CHECK(bound.queued_count() == 1, "mutex_bound_affinity first queued");
    CHECK(bound.drain_all() == 2, "mutex_bound_affinity drained bound");
    CHECK(saw_expected_resume(waiter_a), "mutex_bound_affinity A owner");
    CHECK(saw_expected_resume(waiter_b), "mutex_bound_affinity B owner");
    CHECK(exec_a.drain_destroy_all() == 1, "mutex_bound_affinity A destroyed");
    CHECK(exec_b.drain_destroy_all() == 1, "mutex_bound_affinity B destroyed");
    CHECK(bound.destroy_queued_count() == 0,
          "mutex_bound_affinity no bound destroys");
  }
  printf("PASS: mutex_bound_affinity\n");

  // S8. capture-mode mutex ready acquisition is synchronous without owner TLS;
  // contended enqueue traps without a usable current executor.
  {
    ogi::async_mutex mtx{ogi::capture_current_executor};
    auto aw = mtx.lock();
    CHECK(aw.await_ready(), "mutex_capture_ready_no_owner");
    aw.await_resume();
    mtx.unlock();
  }
  CHECK(runs_into_trap(capture_mutex_missing_owner_trap_case),
        "mutex_capture_missing_owner_traps");
  printf("PASS: mutex_capture_traps\n");

  // S9. table-style capture regression matrix across all sync primitives.
  CHECK(run_sync_capture_regression_matrix(), "sync_capture_regression_matrix");
  printf("PASS: sync_capture_regression_matrix\n");

  // 1. mutex uncontended
  {
    ogi::async_mutex mtx;
    auto aw = mtx.lock();
    CHECK(aw.await_ready(), "mutex_uncontended lock");
    mtx.unlock();
  }
  printf("PASS: mutex_uncontended\n");

  // 2. mutex contention on pool
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::test::with_owner_guard owner{exec};
    auto t = test_mutex_contention(exec);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 10000, "mutex_contention value");
  }
  printf("PASS: mutex_contention\n");

  // 3. event already set
  {
    ogi::async_event evt;
    evt.set();
    auto aw = evt.wait();
    CHECK(aw.await_ready(), "event_already_set");
  }
  printf("PASS: event_already_set\n");

  // 4. event basic — two waiters on pool
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::async_event evt;
    m::size_t done = 0;

    ogi::spawn_detached(exec, [&] { return event_waiter(exec, evt, &done); });
    ogi::spawn_detached(exec, [&] { return event_waiter(exec, evt, &done); });
    ogi::spawn_detached(exec, [&] { return event_setter(exec, evt); });
    // Spin until both waiters have completed.
    spin_until(&done, 2);
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == 2,
          "event_basic both resumed");
  }
  printf("PASS: event_basic\n");

  // 5. event reset and reuse
  {
    ogi::async_event evt;
    evt.set();
    {
      auto aw = evt.wait();
      CHECK(aw.await_ready(), "event_reuse set phase");
    }
    evt.reset();
    {
      auto aw = evt.wait();
      CHECK(!aw.await_ready(), "event_reuse reset phase");
    }
    evt.set();
    {
      auto aw = evt.wait();
      CHECK(aw.await_ready(), "event_reuse re-set phase");
    }
  }
  printf("PASS: event_reset_reuse\n");

  // 6. channel producer/consumer — values in order
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::owned_channel<int> ch;
    constexpr int N = 100;
    // sum of 0..99 = 4950.  Launch producer as fire-and-forget.
    ogi::spawn_detached(exec, [&] { return channel_producer(exec, ch, N); });

    ogi::test::with_owner_guard owner{exec};
    auto t = channel_consumer(exec, ch, N);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 4950, "channel_order sum");
  }
  printf("PASS: channel_order\n");

  // 6a. channel default and legacy capacity constants/accessors.
  {
    ogi::channel_options default_options{};
    CHECK(default_options.capacity == ogi::default_channel_capacity,
          "channel options default capacity");
    CHECK(ogi::default_channel_capacity == 1024,
          "channel default capacity constant");
    CHECK(ogi::legacy_channel_capacity == 4096,
          "channel legacy capacity constant");
    ogi::owned_channel<int> default_ch;
    CHECK(default_ch.capacity() == ogi::owned_channel<int>::default_capacity,
          "channel default capacity accessor");
    ogi::owned_channel<int> legacy_ch{ogi::legacy_channel_capacity};
    CHECK(legacy_ch.capacity() == ogi::legacy_channel_capacity,
          "channel legacy capacity option");
  }
  printf("PASS: channel_capacity_defaults_and_legacy\n");

  // 6aa. canonical channel storage is caller-owned and reports typed bounded
  // pressure without mapping or moving the rejected value.
  {
    ogi::channel_options options{};
    options.capacity = 2;
    auto required = ogi::channel<int>::requirements(options);
    CHECK(required, "channel planned requirements");
    CHECK(required->slot_count == 2, "channel planned requirement slots");
    alignas(64) unsigned char storage[64];
    for (auto& byte : storage) byte = 0xa5;
    CHECK(required->backing_bytes <= sizeof(storage),
          "channel planned test backing");
    auto region = ogi::borrowed_region<ogi::channel_storage_tag<int>>::try_make(
        storage, required->backing_bytes, required->alignment, {0xc4a9});
    CHECK(region, "channel planned region");
    auto short_region = ogi::one_byte_short(*region);
    CHECK(short_region, "channel planned short region");
    auto short_prepare = ogi::channel<int>::try_prepare(*short_region, options);
    CHECK(!short_prepare, "channel planned short prepare rejects");
    CHECK(short_prepare.error() == ogi::resource_errc::insufficient_bytes,
          "channel planned short prepare error");
    CHECK(storage[0] == 0xa5 && storage[required->backing_bytes - 1] == 0xa5,
          "channel planned short prepare does not mutate");
    auto prepared = ogi::channel<int>::try_prepare(*region, options);
    CHECK(prepared, "channel planned exact prepare");
    ogi::channel<int> ch{*prepared};
    CHECK(ch.provenance() == region->provenance(),
          "channel planned provenance");

    int first = 11;
    int second = 22;
    int rejected = 33;
    CHECK(ch.try_send(first), "channel planned first admission");
    CHECK(ch.try_send(second), "channel planned second admission");
    auto pressure = ch.try_send(rejected);
    CHECK(!pressure, "channel planned pressure rejects");
    CHECK(pressure.error() == ogi::resource_errc::capacity_exhausted,
          "channel planned typed pressure");
    CHECK(rejected == 33, "channel planned rejected value preserved");
    auto full = ch.snapshot();
    CHECK(full.current == 2, "channel planned current telemetry");
    CHECK(full.high_water == 2, "channel planned high-water telemetry");
    CHECK(full.rejections == 1, "channel planned rejection telemetry");
    CHECK(full.mappings == 0, "channel planned no mappings");

    auto receive_first = ch.receive();
    CHECK(!receive_first.await_suspend(std::noop_coroutine()),
          "channel planned first receive synchronous");
    auto first_result = receive_first.await_resume();
    CHECK(!first_result.closed && first_result.value == 11,
          "channel planned first receive value");
    auto receive_second = ch.receive();
    CHECK(!receive_second.await_suspend(std::noop_coroutine()),
          "channel planned second receive synchronous");
    auto second_result = receive_second.await_resume();
    CHECK(!second_result.closed && second_result.value == 22,
          "channel planned second receive value");
    CHECK(ch.snapshot().current == 0,
          "channel planned current returns to zero");

    ogi::owned_channel<int> owned{2};
    CHECK(owned.snapshot().mappings == 1,
          "channel owned adapter records mapping");
  }
  printf("PASS: channel_planned_storage_and_pressure\n");

  // 6b. channel capacity option — force blocking/handoff with a tiny ring.
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::channel_options options{};
    options.capacity = 2;
    ogi::owned_channel<int> ch{options};
    CHECK(ch.capacity() == 2, "channel capacity option");
    constexpr int N = 16;
    ogi::spawn_detached(exec, [&] { return channel_producer(exec, ch, N); });

    ogi::test::with_owner_guard owner{exec};
    auto t = channel_consumer(exec, ch, N);
    ogi::test::resume_and_wait(t);
    CHECK(t.handle().promise().result() == 120, "channel_small_capacity sum");
  }
  printf("PASS: channel_capacity_option\n");

  // 7. channel close
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::owned_channel<int> ch;
    ogi::test::with_owner_guard owner{exec};
    auto t = channel_close_receiver(exec, ch);
    ogi::test::task_completion done;
    done.arm(t);
    t.handle().resume();
    // Let receiver suspend, then close.
    for (int i = 0; i < 100000; ++i) asm volatile("" : : : "memory");
    ch.close();
    done.wait();
    CHECK(t.handle().promise().result() == true, "channel_close received");
  }
  printf("PASS: channel_close\n");

  // 8. semaphore limits concurrency
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::async_semaphore sem{2};
    m::size_t max_concurrent = 0;
    m::size_t current = 0;
    m::size_t done = 0;
    constexpr int N = 8;
    // Launch N fire-and-forget tasks.
    for (int i = 0; i < N; ++i) {
      ogi::spawn_detached(exec, [&] {
        return sem_worker(exec, sem, &max_concurrent, &current, &done);
      });
    }
    spin_until(&done, N);
    CHECK(m::atomic_load(&max_concurrent, m::memory_order::acquire) <= 2,
          "semaphore_limit max_concurrent");
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == N,
          "semaphore_limit all done");
  }
  printf("PASS: semaphore_limit\n");

  // 9. barrier — all proceed after last arrives
  {
    ogi::work_stealing_executor<> exec{4};
    constexpr int N = 4;
    ogi::async_barrier bar{N};
    m::size_t done = 0;

    for (int i = 0; i < N; ++i) {
      ogi::spawn_detached(exec,
                          [&] { return barrier_arriver(exec, bar, &done); });
    }
    spin_until(&done, N);
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == N,
          "barrier_all_proceed");
  }
  printf("PASS: barrier_all_proceed\n");

  // 10. latch — count down, waiter resumes
  {
    ogi::work_stealing_executor<> exec{4};
    constexpr int N = 3;
    ogi::async_latch lat{N};
    m::size_t waiter_done = 0;

    // Launch waiter.
    ogi::spawn_detached(exec,
                        [&] { return latch_waiter(exec, lat, &waiter_done); });

    // Launch N counters.
    for (int i = 0; i < N; ++i) {
      ogi::spawn_detached(exec, [&] { return latch_counter(exec, lat); });
    }
    spin_until(&waiter_done, 1);
    CHECK(m::atomic_load(&waiter_done, m::memory_order::acquire) == 1,
          "latch_count_down waiter resumed");
  }
  printf("PASS: latch_count_down\n");

  // 11. Degenerate counts are contract violations, not silently wedged or
  // clamped states.  These checks must remain active in Release builds.
  CHECK(runs_into_trap(async_barrier_zero_default_trap_case),
        "async_barrier zero default traps");
  CHECK(runs_into_trap(async_barrier_zero_bound_trap_case),
        "async_barrier zero bound traps");
  CHECK(runs_into_trap(async_barrier_zero_capture_trap_case),
        "async_barrier zero capture traps");
  CHECK(runs_into_trap(async_latch_over_count_trap_case),
        "async_latch over-count traps");
  CHECK(runs_into_trap(async_latch_ready_over_count_trap_case),
        "async_latch ready over-count traps");
  printf("PASS: sync_degenerate_count_death_checks\n");

  return EXIT_SUCCESS;
}
