#include <coroutine>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/coro/executor.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/atomic.hpp>
#include <ogi/thread_pool.hpp>
#include <ogi/type_traits.hpp>

static_assert(ogi::Executor<ogi::thread_pool<>>);

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

// ── coroutine types ──────────────────────────────────────────

struct pool_trait {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::shared_queue;
  static constexpr ogi::priority_t priority = 1;
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::none;
  static constexpr ogi::context_kind context = ogi::context_kind::tls_only;
  static constexpr ogi::error_kind error_mode = ogi::error_kind::fail_fast;
  using frame_provider = ogi::hosted_cache_aligned_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};
static_assert(ogi::validate_coro_trait_dag<pool_trait>());

// Kept deliberately: these tests exercise raw Executor::push/dispatch handles
// below task<> ownership; fire-and-forget roots use spawn_detached instead.
struct manual_task {
  struct promise_type {
    manual_task get_return_object() noexcept {
      return {std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
  };
  std::coroutine_handle<> handle;
};

struct counted_task {
  struct promise_type {
    m::size_t* destroyed = nullptr;

    counted_task get_return_object() noexcept {
      return {std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
    ~promise_type() noexcept {
      if (destroyed)
        m::atomic_fetch_add(destroyed, m::size_t{1}, m::memory_order::release);
    }
  };
  std::coroutine_handle<promise_type> handle;
};

static counted_task make_counted() { co_return; }

struct detached_counted_value {
  m::size_t* destroyed = nullptr;
  bool active = true;

  explicit detached_counted_value(m::size_t* d = nullptr) noexcept
      : destroyed{d} {}
  detached_counted_value(const detached_counted_value&) = delete;
  detached_counted_value& operator=(const detached_counted_value&) = delete;
  detached_counted_value(detached_counted_value&& other) noexcept
      : destroyed{other.destroyed}, active{other.active} {
    other.active = false;
  }
  ~detached_counted_value() noexcept {
    if (active && destroyed)
      m::atomic_fetch_add(destroyed, m::size_t{1}, m::memory_order::release);
  }
};

// ── helpers ──────────────────────────────────────────────────

static void spin_until(m::size_t* counter, m::size_t target) {
  while (m::atomic_load(counter, m::memory_order::acquire) < target) {
  }
}

static void mark_size_t_done(void* object) noexcept {
  auto* done = static_cast<m::size_t*>(object);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

// ── test coroutines ──────────────────────────────────────────

manual_task push_coro(m::size_t* flag) {
  m::atomic_store(flag, m::size_t{1}, m::memory_order::release);
  co_return;
}

ogi::task<void, pool_trait> schedule_coro(ogi::thread_pool<>& pool,
                                          m::size_t* counter) {
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_await pool.schedule();
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

manual_task child_coro(m::size_t* counter) {
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_return;
}

struct thread_pool_producer_args {
  ogi::thread_pool<>* pool;
  m::size_t* counter;
  m::size_t* accepted;
  m::size_t* rejected;
  m::size_t count;
};

static void* thread_pool_producer(void* p) {
  auto* args = static_cast<thread_pool_producer_args*>(p);
  for (m::size_t i = 0; i < args->count; ++i) {
    auto c = child_coro(args->counter);
    if (args->pool->try_post(c.handle)) {
      m::atomic_fetch_add(args->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      c.handle.destroy();
      m::atomic_fetch_add(args->rejected, m::size_t{1},
                          m::memory_order::release);
    }
  }
  return nullptr;
}

static bool child_exits_by_signal(void (*fn)(), char const* label) {
  pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "FAIL: %s fork failed\n", label);
    return false;
  }
  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  pid_t got = waitpid(pid, &status, 0);
  if (got != pid) {
    fprintf(stderr, "FAIL: %s waitpid failed\n", label);
    return false;
  }
  if (WIFSIGNALED(status)) return true;
  fprintf(stderr, "FAIL: %s child did not die by signal (status=0x%x)\n", label,
          status);
  return false;
}

static void child_thread_pool_post_after_stop() {
  ogi::thread_pool<> pool{1};
  pool.stop();
  pool.post(std::noop_coroutine());
}

static void child_thread_pool_enqueue_destroy_after_stop() {
  ogi::thread_pool<> pool{1};
  pool.stop();
  auto t = make_counted();
  pool.enqueue_destroy(t.handle);
}

static void child_thread_pool_tiny_queue_capacity() {
  ogi::thread_pool_options options{};
  options.queue_capacity = 1;
  ogi::thread_pool<> pool{1, options};
  (void)pool;
}

static void child_thread_pool_oversize_queue_capacity() {
  ogi::thread_pool_options options{};
  options.queue_capacity = ogi::detail::max_executor_queue_capacity + 1;
  ogi::thread_pool<> pool{1, options};
  (void)pool;
}

ogi::task<void, pool_trait> spawner_coro(ogi::thread_pool<>& pool,
                                         m::size_t* counter,
                                         m::size_t num_children) {
  co_await pool.schedule();
  for (m::size_t i = 0; i < num_children; ++i) {
    auto c = child_coro(counter);
    pool.push(c.handle);
  }
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

ogi::task<void, pool_trait> barrier_coro(ogi::thread_pool<>& pool,
                                         m::size_t* arrived, m::size_t total,
                                         pthread_t* slot, m::size_t* done) {
  co_await pool.schedule();
  m::atomic_fetch_add(arrived, m::size_t{1}, m::memory_order::acq_rel);
  while (m::atomic_load(arrived, m::memory_order::acquire) < total) {
  }
  *slot = pthread_self();
  m::atomic_fetch_add(done, m::size_t{1}, m::memory_order::release);
}

ogi::task<void, pool_trait> rit_coro(ogi::thread_pool<>& pool,
                                     m::size_t* result) {
  co_await pool.schedule();
  m::atomic_store(result,
                  pool.running_in_this_thread() ? m::size_t{1} : m::size_t{0},
                  m::memory_order::release);
}

ogi::task<void, pool_trait> dispatch_inline_test(ogi::thread_pool<>& pool,
                                                 m::size_t* inline_flag,
                                                 m::size_t* done) {
  co_await pool.schedule();
  // We are on a pool worker.  Under the handle-return concept,
  // dispatch returns the inner handle so the caller can symmetric-
  // transfer; in this non-awaiter site we resume it explicitly.
  m::size_t inner_done = 0;
  auto inner = push_coro(&inner_done);
  auto resumed = pool.dispatch(inner.handle);
  if (resumed != std::noop_coroutine()) resumed.resume();
  // If inline, inner_done is already 1 at this point.
  m::atomic_store(inline_flag,
                  m::atomic_load(&inner_done, m::memory_order::relaxed),
                  m::memory_order::relaxed);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

ogi::task<void, pool_trait> schedule_on_coro(ogi::thread_pool<>& pool,
                                             m::size_t* counter) {
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_await ogi::schedule_on(pool);
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

ogi::task<void, pool_trait> enqueue_destroy_coro(ogi::thread_pool<>& pool,
                                                 m::size_t* destroyed,
                                                 m::size_t* done) {
  co_await pool.schedule();
  auto t = make_counted();
  t.handle.promise().destroyed = destroyed;
  pool.enqueue_destroy(t.handle);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

ogi::task<detached_counted_value, pool_trait> detached_counted_coro(
    ogi::thread_pool<>& pool, m::size_t* ran, m::size_t* destroyed) {
  co_await pool.schedule();
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return detached_counted_value{destroyed};
}

ogi::task<detached_counted_value, pool_trait> cross_pool_owner_destroy_coro(
    ogi::thread_pool<>& source, ogi::thread_pool<>& target, m::size_t* ran,
    m::size_t* destroyed) {
  co_await source.schedule();
  co_await ogi::dispatch_on(target);
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return detached_counted_value{destroyed};
}

manual_task blocking_coro(m::size_t* started, m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) {
  }
  co_return;
}

struct stop_thread_pool_args {
  ogi::thread_pool<>* pool;
  m::size_t* started;
};

static void* stop_thread_pool(void* p) {
  auto* args = static_cast<stop_thread_pool_args*>(p);
  m::atomic_store(args->started, m::size_t{1}, m::memory_order::release);
  args->pool->stop();
  return nullptr;
}

struct delayed_unblock_args {
  m::size_t* armed;
  m::size_t* unblock;
};

static void* delayed_unblock(void* p) {
  auto* args = static_cast<delayed_unblock_args*>(p);
  spin_until(args->armed, 1);
  usleep(10000);
  m::atomic_store(args->unblock, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

ogi::task<detached_counted_value, pool_trait>
foreign_finish_after_owner_stop_coro(ogi::thread_pool<>& source,
                                     ogi::thread_pool<>& target,
                                     m::size_t* on_target, m::size_t* finish,
                                     m::size_t* ran, m::size_t* destroyed) {
  co_await source.schedule();
  co_await ogi::dispatch_on(target);
  m::atomic_store(on_target, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(finish, m::memory_order::acquire) == 0) {
  }
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return detached_counted_value{destroyed};
}

// ── dispatch_on path coverage ─────────────────────────────────
//
// Enters via schedule_on(source), records tid, then awaits
// dispatch_on(target).  If source == target, the dispatch_on
// await_suspend returns the current handle (symmetric transfer)
// and tid_before/tid_after are equal.  If source != target, the
// dispatch_on posts onto target and the coroutine resumes on a
// target worker; tids differ.  Both paths are observed by
// writing the tids into atomic slots read by the test driver.

ogi::task<void, pool_trait> dispatch_on_inline_coro(ogi::thread_pool<>& pool,
                                                    m::uintptr_t* tid_before,
                                                    m::uintptr_t* tid_after,
                                                    m::size_t* done) {
  co_await pool.schedule();
  m::atomic_store(tid_before, reinterpret_cast<m::uintptr_t>(::pthread_self()),
                  m::memory_order::release);
  co_await ogi::dispatch_on(pool);
  m::atomic_store(tid_after, reinterpret_cast<m::uintptr_t>(::pthread_self()),
                  m::memory_order::release);
  co_await ogi::final_completion_awaiter{{done, &mark_size_t_done}};
}

ogi::task<void, pool_trait> dispatch_on_cross_coro(ogi::thread_pool<>& source,
                                                   ogi::thread_pool<>& target,
                                                   m::uintptr_t* tid_before,
                                                   m::uintptr_t* tid_after,
                                                   m::size_t* done) {
  co_await source.schedule();
  m::atomic_store(tid_before, reinterpret_cast<m::uintptr_t>(::pthread_self()),
                  m::memory_order::release);
  co_await ogi::dispatch_on(target);
  m::atomic_store(tid_after, reinterpret_cast<m::uintptr_t>(::pthread_self()),
                  m::memory_order::release);
  co_await ogi::final_completion_awaiter{{done, &mark_size_t_done}};
}

// ── main ─────────────────────────────────────────────────────

int main() {
  // 1. lifecycle — construct and destroy with no work
  {
    ogi::thread_pool<> pool{2};
  }
  printf("PASS: lifecycle\n");

  // 2. queue capacity defaults and explicit legacy opt-in.
  {
    constexpr m::size_t expected_default = m::size_t{64} << 20;
    ogi::thread_pool_options options{};
    CHECK(options.queue_capacity == expected_default,
          "thread_pool options default queue capacity");
    CHECK(ogi::thread_pool<>::default_queue_capacity == expected_default,
          "thread_pool default queue capacity constant");
    CHECK(ogi::thread_pool<>::legacy_queue_capacity == (m::size_t{1} << 32),
          "thread_pool legacy queue capacity constant");
    CHECK(ogi::detail::max_executor_queue_capacity ==
              ogi::thread_pool<>::legacy_queue_capacity,
          "thread_pool max queue capacity constant");

    ogi::thread_pool<> pool{1};
    CHECK(pool.queue_capacity() == ogi::thread_pool<>::default_queue_capacity,
          "thread_pool default queue capacity accessor");
  }
  {
    ogi::thread_pool_options options{};
    options.queue_capacity = ogi::thread_pool<>::legacy_queue_capacity;
    ogi::thread_pool<> pool{1, options};
    CHECK(pool.queue_capacity() == ogi::thread_pool<>::legacy_queue_capacity,
          "thread_pool legacy queue capacity option");
  }
  printf("PASS: queue_capacity_defaults_and_legacy\n");

  // 2a. configurable queue capacity — use a one-page virtual reservation.
  {
    ogi::thread_pool_options options{};
    options.queue_capacity = ogi::thread_pool<>::minimum_queue_capacity();
    m::size_t flag = 0;
    ogi::thread_pool<> pool{1, options};
    CHECK(pool.queue_capacity() == options.queue_capacity,
          "thread_pool queue capacity option");
    auto t = push_coro(&flag);
    pool.push(t.handle);
    spin_until(&flag, 1);
    CHECK(m::atomic_load(&flag, m::memory_order::acquire) == 1,
          "small-capacity push");
  }
  printf("PASS: configurable_queue_capacity\n");

  // 2b. normal posts leave one reserved stop-token slot per worker, so stop()
  //     can append poison even when the configured queue is otherwise full.
  {
    using executor_queue = ogi::queue<std::coroutine_handle<>, 14>;
    constexpr m::size_t workers = 1;
    ogi::thread_pool_options options{};
    options.queue_capacity = ogi::thread_pool<>::minimum_queue_capacity();
    auto const total_slots =
        executor_queue::slot_capacity_for_bytes(options.queue_capacity);
    auto const normal_slots = total_slots - workers;
    CHECK(normal_slots >= 8, "thread_pool normal slot reserve size");

    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    m::size_t ran = 0;
    ogi::thread_pool<> pool{workers, options};

    auto blocker = blocking_coro(&blocker_started, &unblock);
    if (!pool.try_post(blocker.handle)) {
      blocker.handle.destroy();
      CHECK(false, "thread_pool blocker accepted");
    }
    spin_until(&blocker_started, 1);

    for (m::size_t i = 0; i < normal_slots; ++i) {
      auto c = child_coro(&ran);
      if (!pool.try_post(c.handle)) {
        c.handle.destroy();
        m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
        CHECK(false, "thread_pool reserved normal slot accepted");
      }
    }

    auto extra = child_coro(&ran);
    if (pool.try_post(extra.handle)) {
      m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
      CHECK(false, "thread_pool try_post rejects before stop-token reserve");
    }
    extra.handle.destroy();

    m::size_t armed = 0;
    delayed_unblock_args unblock_args{&armed, &unblock};
    pthread_t unblocker{};
    if (pthread_create(&unblocker, nullptr, &delayed_unblock, &unblock_args) !=
        0) {
      m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
      CHECK(false, "thread_pool delayed unblock create");
    }
    m::atomic_store(&armed, m::size_t{1}, m::memory_order::release);
    pool.stop();
    CHECK(pthread_join(unblocker, nullptr) == 0,
          "thread_pool delayed unblock join");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == normal_slots,
          "thread_pool stop drains full reserved queue");
  }
  printf("PASS: reserved_stop_token_capacity\n");

  // 3. external push — manually push a coroutine handle
  {
    m::size_t flag = 0;
    ogi::thread_pool<> pool{2};
    auto t = push_coro(&flag);
    pool.push(t.handle);
    spin_until(&flag, 1);
    CHECK(m::atomic_load(&flag, m::memory_order::acquire) == 1, "push");
  }
  printf("PASS: push\n");

  // 3. co_await schedule() — reschedule onto pool mid-coroutine
  {
    constexpr m::size_t N = 100;
    m::size_t counter = 0;
    ogi::thread_pool<> pool{4};
    for (m::size_t i = 0; i < N; ++i)
      ogi::spawn_detached(pool, [&] { return schedule_coro(pool, &counter); });
    spin_until(&counter, 2 * N);
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == 2 * N,
          "schedule");
  }
  printf("PASS: schedule\n");

  // 4. MPMC fan-out — push handles from within a pool coroutine
  {
    constexpr m::size_t CHILDREN = 10;
    m::size_t counter = 0;
    ogi::thread_pool<> pool{4};
    ogi::spawn_detached(pool,
                        [&] { return spawner_coro(pool, &counter, CHILDREN); });
    spin_until(&counter, CHILDREN + 1);
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == CHILDREN + 1,
          "fan-out");
  }
  printf("PASS: fan-out\n");

  // 5. concurrency — barrier forces all workers to be active
  {
    constexpr m::size_t W = 4;
    pthread_t tids[W] = {};
    m::size_t arrived = 0;
    m::size_t done = 0;
    ogi::thread_pool<> pool{W};
    for (m::size_t i = 0; i < W; ++i)
      ogi::spawn_detached(pool, [&, i] {
        return barrier_coro(pool, &arrived, W, &tids[i], &done);
      });
    spin_until(&done, W);
    bool distinct = false;
    for (m::size_t i = 1; i < W; ++i) {
      if (!pthread_equal(tids[0], tids[i])) {
        distinct = true;
        break;
      }
    }
    CHECK(distinct, "concurrency");
  }
  printf("PASS: concurrency\n");

  // 6. running_in_this_thread — false from main, true from worker
  {
    ogi::thread_pool<> pool{2};
    CHECK(!pool.running_in_this_thread(), "rit_main_false");
    m::size_t rit_flag = 0;
    ogi::spawn_detached(pool, [&] { return rit_coro(pool, &rit_flag); });
    spin_until(&rit_flag, 1);
    CHECK(m::atomic_load(&rit_flag, m::memory_order::acquire) == 1,
          "rit_worker_true");
  }
  printf("PASS: running_in_this_thread\n");

  // 7. dispatch — defer from main, inline from worker
  {
    ogi::thread_pool<> pool{2};

    // defer from main: dispatch off-executor returns noop and
    // posts; post drives flag=1.
    m::size_t flag = 0;
    auto t = push_coro(&flag);
    auto r_defer = pool.dispatch(t.handle);
    CHECK(r_defer == std::noop_coroutine(),
          "dispatch off-executor returns noop_coroutine");
    spin_until(&flag, 1);
    CHECK(m::atomic_load(&flag, m::memory_order::acquire) == 1,
          "dispatch_defer");

    // inline from worker: dispatch returns the inner handle and
    // the caller symmetric-transfers by resuming it explicitly
    // (see dispatch_inline_test).
    m::size_t inline_flag = 0;
    m::size_t done = 0;
    ogi::spawn_detached(
        pool, [&] { return dispatch_inline_test(pool, &inline_flag, &done); });
    spin_until(&done, 1);
    CHECK(m::atomic_load(&inline_flag, m::memory_order::acquire) == 1,
          "dispatch_inline");
  }
  printf("PASS: dispatch\n");

  // 8. schedule_on — free function equivalent of pool.schedule()
  {
    constexpr m::size_t N = 100;
    m::size_t counter = 0;
    ogi::thread_pool<> pool{4};
    for (m::size_t i = 0; i < N; ++i)
      ogi::spawn_detached(pool,
                          [&] { return schedule_on_coro(pool, &counter); });
    spin_until(&counter, 2 * N);
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == 2 * N,
          "schedule_on");
  }
  printf("PASS: schedule_on\n");

  // 9. dispatch_on — concept-change coverage.  Exercises the
  //    handle-return dispatch contract through the awaitable.
  //    a) inline path: coroutine already running on the target
  //       executor; dispatch_on returns the handle from
  //       await_suspend, the compiler symmetric-transfers, same
  //       thread resumes immediately.
  //    b) cross-pool path: coroutine on pool A awaits dispatch_on
  //       for pool B; dispatch_on posts onto B and the coroutine
  //       resumes on a B-worker (different thread).
  {
    // a) inline: tid_before == tid_after.  Under symmetric
    //    transfer on the same executor, the worker thread doesn't
    //    change across the await.
    //    We force the pool to a single worker so both before/after
    //    tids are the same well-defined thread even if the
    //    scheduler decided to rotate through multiple workers.
    ogi::thread_pool<> pool{1};
    m::uintptr_t tid_before = 0;
    m::uintptr_t tid_after = 0;
    m::size_t done = 0;
    ogi::spawn_detached(pool, [&] {
      return dispatch_on_inline_coro(pool, &tid_before, &tid_after, &done);
    });
    spin_until(&done, 1);
    CHECK(tid_before != 0, "dispatch_on inline tid_before set");
    CHECK(tid_after != 0, "dispatch_on inline tid_after set");
    CHECK(tid_before == tid_after,
          "dispatch_on inline: symmetric transfer stays on same thread");
  }
  {
    // b) cross-pool: start on source, dispatch_on target posts and
    //    we resume on a target worker (different thread).  Each
    //    pool has 1 worker for determinism.
    ogi::thread_pool<> source{1};
    ogi::thread_pool<> target{1};
    m::uintptr_t tid_before = 0;
    m::uintptr_t tid_after = 0;
    m::size_t done = 0;
    ogi::spawn_detached(source, [&] {
      return dispatch_on_cross_coro(source, target, &tid_before, &tid_after,
                                    &done);
    });
    spin_until(&done, 1);
    CHECK(tid_before != 0, "dispatch_on cross tid_before set");
    CHECK(tid_after != 0, "dispatch_on cross tid_after set");
    CHECK(tid_before != tid_after,
          "dispatch_on cross: post moves coroutine to target worker");
  }
  printf("PASS: dispatch_on\n");

  // 10. destroy queue drains after worker resume.
  {
    ogi::thread_pool<> pool{2};
    m::size_t destroyed = 0;
    m::size_t done = 0;
    ogi::spawn_detached(
        pool, [&] { return enqueue_destroy_coro(pool, &destroyed, &done); });
    spin_until(&done, 1);
    spin_until(&destroyed, 1);
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "destroy after resume");
  }
  printf("PASS: destroy_after_resume\n");

  // 11. destroy queue drains during pool destruction even without more work.
  {
    m::size_t destroyed = 0;
    {
      ogi::thread_pool<> pool{2};
      auto t = make_counted();
      t.handle.promise().destroyed = &destroyed;
      pool.enqueue_destroy(t.handle);
    }
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "destroy during shutdown");
  }
  printf("PASS: destroy_shutdown_drain\n");

  // 12. Detached task frames are also drained before pool destruction returns.
  {
    constexpr m::size_t N = 32;
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    {
      ogi::thread_pool<> pool{2};
      for (m::size_t i = 0; i < N; ++i)
        ogi::spawn_detached(pool, [&] {
          return detached_counted_coro(pool, &ran, &destroyed);
        });
      spin_until(&ran, N);
    }
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == N,
          "detached shutdown ran");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == N,
          "detached shutdown destroyed");
  }
  printf("PASS: detached_shutdown_drain\n");

  // 13. A task owned by one pool may finish after dispatching to another.
  //     Its final suspend enqueues destruction back to the source owner from
  //     a foreign worker; the parked source pool must wake and drain before
  //     shutdown is needed as a backstop.
  {
    ogi::thread_pool<> source{1};
    ogi::thread_pool<> target{1};
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    ogi::spawn_detached(source, [&] {
      return cross_pool_owner_destroy_coro(source, target, &ran, &destroyed);
    });
    spin_until(&ran, 1);
    spin_until(&destroyed, 1);
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "cross-pool owner destroy wake");
  }
  printf("PASS: cross_pool_owner_destroy_wake\n");

  // 14. A source-owned detached task may finish on a foreign executor while
  //     source.stop() is already in its drain window.  This is an executor-
  //     internal final-suspend destroy enqueue, not a public after-stop
  //     enqueue_destroy().
  {
    ogi::thread_pool<> source{1};
    ogi::thread_pool<> target{1};
    m::size_t on_target = 0;
    m::size_t finish = 0;
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    m::size_t stop_started = 0;

    ogi::spawn_detached(source, [&] {
      return foreign_finish_after_owner_stop_coro(source, target, &on_target,
                                                  &finish, &ran, &destroyed);
    });
    spin_until(&on_target, 1);

    auto blocker = blocking_coro(&blocker_started, &unblock);
    source.post(blocker.handle);
    spin_until(&blocker_started, 1);

    stop_thread_pool_args stop_args{&source, &stop_started};
    pthread_t stopper{};
    CHECK(pthread_create(&stopper, nullptr, &stop_thread_pool, &stop_args) == 0,
          "thread_pool stop thread create");
    spin_until(&stop_started, 1);

    m::atomic_store(&finish, m::size_t{1}, m::memory_order::release);
    spin_until(&ran, 1);
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(stopper, nullptr) == 0, "thread_pool stop thread join");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "thread_pool foreign final-suspend destroy during stop");
  }
  printf("PASS: foreign_final_suspend_destroy_during_stop\n");

  // 15. Synchronized stop: producers are joined before stop(), already
  //     accepted handles drain before poison, and after-stop posts reject.
  {
    constexpr m::size_t N = 128;
    ogi::thread_pool<> pool{2};
    m::size_t counter = 0;
    m::size_t accepted = 0;
    m::size_t rejected = 0;
    thread_pool_producer_args args{&pool, &counter, &accepted, &rejected, N};
    pthread_t producer{};
    CHECK(pthread_create(&producer, nullptr, &thread_pool_producer, &args) == 0,
          "thread_pool producer create");
    CHECK(pthread_join(producer, nullptr) == 0, "thread_pool producer join");
    CHECK(m::atomic_load(&accepted, m::memory_order::acquire) == N,
          "thread_pool producer accepted all");
    CHECK(m::atomic_load(&rejected, m::memory_order::acquire) == 0,
          "thread_pool producer rejected none");
    pool.stop();
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == N,
          "thread_pool stop drains accepted work");
    pool.stop();
    CHECK(!pool.try_post(std::noop_coroutine()),
          "thread_pool try_post rejects after stop");
  }
  printf("PASS: synchronized_stop\n");

  CHECK(child_exits_by_signal(&child_thread_pool_tiny_queue_capacity,
                              "thread_pool tiny queue capacity"),
        "thread_pool tiny queue capacity traps");
  CHECK(child_exits_by_signal(&child_thread_pool_oversize_queue_capacity,
                              "thread_pool oversize queue capacity"),
        "thread_pool oversize queue capacity traps");
  printf("PASS: queue_capacity_death\n");

  CHECK(child_exits_by_signal(&child_thread_pool_post_after_stop,
                              "thread_pool post after stop"),
        "thread_pool post after stop traps");
  CHECK(child_exits_by_signal(&child_thread_pool_enqueue_destroy_after_stop,
                              "thread_pool enqueue_destroy after stop"),
        "thread_pool enqueue_destroy after stop traps");
  printf("PASS: after_stop_death\n");

  return EXIT_SUCCESS;
}
