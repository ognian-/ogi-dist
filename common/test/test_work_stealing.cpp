#include <coroutine>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ogi/coro/executor.hpp>
#include <ogi/coro/parallel_for.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/atomic.hpp>

namespace m = ogi;

static_assert(ogi::Executor<ogi::work_stealing_executor<>>);
static_assert(ogi::Executor<ogi::work_stealing_executor<ogi::compute_trait>>);

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

// ── coroutine types ──────────────────────────────────────────

// Kept deliberately: these tests exercise raw Executor::push/dispatch and
// targeted post_to handles below task<> ownership; fire-and-forget roots use
// spawn_detached instead.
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

static void spin_until(m::size_t* counter, m::size_t target,
                       const char* label = "?") {
  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  for (;;) {
    auto val = m::atomic_load(counter, m::memory_order::acquire);
    if (val >= target) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed_ms =
        (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
#if defined(__SANITIZE_THREAD__)
    constexpr long timeout_ms = 30000;
#else
    constexpr long timeout_ms = 5000;
#endif
    if (elapsed_ms > timeout_ms) {
      fprintf(stderr, "TIMEOUT [%s]: counter=%zu target=%zu (after %ldms)\n",
              label, val, target, elapsed_ms);
      _exit(99);
    }
  }
}

manual_task child_coro(m::size_t* counter);

struct wse_producer_args {
  ogi::work_stealing_executor<>* exec;
  m::size_t* counter;
  m::size_t* accepted;
  m::size_t* rejected;
  m::size_t count;
};

static void* wse_producer(void* p) {
  auto* args = static_cast<wse_producer_args*>(p);
  for (m::size_t i = 0; i < args->count; ++i) {
    auto c = child_coro(args->counter);
    if (args->exec->try_post(c.handle)) {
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

static void child_wse_post_after_stop() {
  ogi::work_stealing_executor<> exec{1};
  exec.stop();
  exec.post(std::noop_coroutine());
}

static void child_wse_tiny_shared_queue_capacity() {
  ogi::work_stealing_executor_options options{};
  options.shared_queue_capacity = 1;
  ogi::work_stealing_executor<> exec{1, options};
  (void)exec;
}

static void child_wse_oversize_shared_queue_capacity() {
  ogi::work_stealing_executor_options options{};
  options.shared_queue_capacity = ogi::detail::max_executor_queue_capacity + 1;
  ogi::work_stealing_executor<> exec{1, options};
  (void)exec;
}

struct stop_wse_args {
  ogi::work_stealing_executor<>* exec;
  m::size_t* started;
};

static void* stop_wse(void* p) {
  auto* args = static_cast<stop_wse_args*>(p);
  m::atomic_store(args->started, m::size_t{1}, m::memory_order::release);
  args->exec->stop();
  return nullptr;
}

// ── test coroutines ──────────────────────────────────────────

manual_task push_coro(m::size_t* flag) {
  m::atomic_store(flag, m::size_t{1}, m::memory_order::release);
  co_return;
}

ogi::task<void, ogi::cpu_trait> schedule_coro(
    ogi::work_stealing_executor<>& exec, m::size_t* counter) {
  co_await exec.schedule();
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

manual_task child_coro(m::size_t* counter) {
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_return;
}

ogi::task<void, ogi::cpu_trait> spawner_coro(
    ogi::work_stealing_executor<>& exec, m::size_t* counter,
    m::size_t num_children) {
  co_await exec.schedule();
  for (m::size_t i = 0; i < num_children; ++i) {
    auto c = child_coro(counter);
    exec.push(c.handle);
  }
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

struct int_range {
  int* first;
  int* last;
  int* begin() const noexcept { return first; }
  int* end() const noexcept { return last; }
};

ogi::task<void, ogi::cpu_trait> parallel_for_policy_coro(
    ogi::work_stealing_executor<>& exec, int* values, m::size_t count,
    m::size_t* done) {
  co_await exec.schedule();
  ogi::parallel_for_options options{};
  options.target_chunk_count = 4;
  co_await ogi::parallel_for<ogi::cpu_trait>(
      exec, int_range{values, values + count}, [](int& value) { ++value; },
      options);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

ogi::task<void, ogi::cpu_trait> rit_coro(ogi::work_stealing_executor<>& exec,
                                         m::size_t* result) {
  co_await exec.schedule();
  m::atomic_store(result,
                  exec.running_in_this_thread() ? m::size_t{1} : m::size_t{0},
                  m::memory_order::release);
}

ogi::task<void, ogi::cpu_trait> dispatch_inline_test(
    ogi::work_stealing_executor<>& exec, m::size_t* inline_flag,
    m::size_t* done) {
  co_await exec.schedule();
  m::size_t inner_done = 0;
  auto inner = push_coro(&inner_done);
  // Under the handle-return dispatch concept: when the caller runs
  // on ex, dispatch returns the inner handle for symmetric-transfer
  // semantics.  In this non-awaiter context we simulate the
  // transfer by resuming the returned handle explicitly; dispatch
  // itself never calls h.resume(), preserving the resumption
  // invariant.
  auto resumed = exec.dispatch(inner.handle);
  if (resumed != std::noop_coroutine()) resumed.resume();
  m::atomic_store(inline_flag,
                  m::atomic_load(&inner_done, m::memory_order::relaxed),
                  m::memory_order::relaxed);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

ogi::task<void, ogi::cpu_trait> inbox_coro(ogi::work_stealing_executor<>& exec,
                                           m::size_t target_worker,
                                           m::size_t* result) {
  auto inner = push_coro(result);
  exec.post_to(inner.handle, target_worker);
  co_return;
}

ogi::task<void, ogi::cpu_trait> steal_counter_coro(
    ogi::work_stealing_executor<>& exec, m::size_t* counter) {
  co_await exec.schedule();
  // Do enough work to be stealable.
  for (int i = 0; i < 100; ++i) {
    asm volatile("" : : : "memory");
  }
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

ogi::task<void, ogi::cpu_trait> enqueue_destroy_coro(
    ogi::work_stealing_executor<>& exec, m::size_t* destroyed,
    m::size_t* done) {
  co_await exec.schedule();
  auto t = make_counted();
  t.handle.promise().destroyed = destroyed;
  exec.enqueue_destroy(t.handle);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

ogi::task<detached_counted_value, ogi::cpu_trait> detached_counted_coro(
    ogi::work_stealing_executor<>& exec, m::size_t* ran, m::size_t* destroyed) {
  co_await exec.schedule();
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return detached_counted_value{destroyed};
}

manual_task blocking_coro(m::size_t* started, m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) {
  }
  co_return;
}

struct typed_local_admission_state {
  m::work_stealing_post_result local{};
  m::work_stealing_post_result fallback{};
  m::work_stealing_post_result exhausted{};
  m::resource_snapshot local_before_exhausted{};
  m::resource_snapshot shared_before_exhausted{};
  m::resource_snapshot local_snapshot{};
  m::resource_snapshot shared_snapshot{};
  m::size_t failures{};
  m::size_t done{};
};

manual_task exercise_typed_local_admission(
    ogi::work_stealing_executor<>& exec,
    typed_local_admission_state* state) {
  auto initial = exec.snapshot();
  auto const local_capacity = initial.local_deques.capacity;
  auto const shared_capacity = initial.shared_queue.capacity;
  for (m::size_t i = 0; i < local_capacity; ++i) {
    auto result = exec.try_post_result(std::noop_coroutine());
    if (i == 0) state->local = result;
    if (!result ||
        result.accepted_lane != m::work_stealing_post_lane::local_deque ||
        result.fallback_from != m::work_stealing_post_lane::none)
      ++state->failures;
  }
  for (m::size_t i = 0; i < shared_capacity; ++i) {
    auto result = exec.try_post_result(std::noop_coroutine());
    if (i == 0) state->fallback = result;
    if (!result ||
        result.accepted_lane != m::work_stealing_post_lane::shared_queue ||
        result.fallback_from != m::work_stealing_post_lane::local_deque)
      ++state->failures;
  }
  auto before_exhausted = exec.snapshot();
  state->local_before_exhausted = before_exhausted.local_deques;
  state->shared_before_exhausted = before_exhausted.shared_queue;
  state->exhausted = exec.try_post_result(std::noop_coroutine());
  if (state->exhausted ||
      state->exhausted.resource != m::resource_errc::capacity_exhausted ||
      state->exhausted.rejected_lane !=
          m::work_stealing_post_lane::shared_queue ||
      state->exhausted.fallback_from !=
          m::work_stealing_post_lane::local_deque)
    ++state->failures;
  auto full = exec.snapshot();
  state->local_snapshot = full.local_deques;
  state->shared_snapshot = full.shared_queue;
  m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
  co_return;
}

void spin_until_wse_empty(ogi::work_stealing_executor<>& exec,
                          char const* label) {
  timespec start{};
  clock_gettime(CLOCK_MONOTONIC, &start);
  for (;;) {
    auto snapshot = exec.snapshot();
    if (snapshot.shared_queue.current == 0 &&
        snapshot.local_deques.current == 0 && snapshot.inboxes.current == 0)
      return;
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    auto elapsed = (now.tv_sec - start.tv_sec) * 1000 +
                   (now.tv_nsec - start.tv_nsec) / 1'000'000;
#if defined(__SANITIZE_THREAD__)
    constexpr long timeout_ms = 30000;
#else
    constexpr long timeout_ms = 5000;
#endif
    if (elapsed > timeout_ms) {
      fprintf(stderr, "TIMEOUT [%s]: WSE queues did not drain\n", label);
      _exit(99);
    }
    ::sched_yield();
  }
}

ogi::task<detached_counted_value, ogi::cpu_trait>
foreign_finish_after_owner_stop_coro(ogi::work_stealing_executor<>& source,
                                     ogi::work_stealing_executor<>& target,
                                     m::size_t* on_target, m::size_t* finish,
                                     m::size_t* ran, m::size_t* destroyed) {
  co_await source.schedule();
  co_await target.schedule();
  m::atomic_store(on_target, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(finish, m::memory_order::acquire) == 0) {
  }
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return detached_counted_value{destroyed};
}

// Priority test coroutines.
using ws_compute = ogi::work_stealing_executor<ogi::compute_trait>;

ogi::task<void, ogi::compute_trait> prio_coro(ws_compute& exec,
                                              m::size_t* sequence,
                                              m::size_t* counter,
                                              ogi::priority_t prio) {
  // Suspend, then get posted with the given priority.
  struct prio_awaitable {
    ws_compute& exec;
    ogi::priority_t prio;
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) { exec.post(h, prio); }
    void await_resume() const noexcept {}
  };
  co_await exec.schedule();
  co_await prio_awaitable{exec, prio};
  auto seq =
      m::atomic_fetch_add(sequence, m::size_t{1}, m::memory_order::relaxed);
  (void)seq;
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

manual_task ordered_child_coro(m::size_t id, m::size_t* sequence,
                               m::size_t* order, m::size_t* counter) {
  auto pos =
      m::atomic_fetch_add(sequence, m::size_t{1}, m::memory_order::relaxed);
  m::atomic_store(&order[pos], id, m::memory_order::release);
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_return;
}

ogi::task<void, ogi::cpu_trait> post_ordered_local_batch(
    ogi::work_stealing_executor<>& exec, m::size_t count, m::size_t* sequence,
    m::size_t* order, m::size_t* counter) {
  co_await exec.schedule();
  for (m::size_t i = 0; i < count; ++i) {
    auto child = ordered_child_coro(i, sequence, order, counter);
    exec.post(child.handle);
  }
}

ogi::task<void, ogi::compute_trait> post_ordered_priority_growth_batch(
    ws_compute& exec, m::size_t per_priority, m::size_t* sequence,
    m::size_t* order, m::size_t* counter) {
  co_await exec.schedule();

  // Post low priority first, then high priority.  With one worker and growable
  // per-priority deques, execution after this coroutine returns is
  // high-priority LIFO followed by low-priority LIFO.  Any bounded spill would
  // append FIFO shared-queue work and violate that order.
  for (m::size_t i = 0; i < per_priority; ++i) {
    auto child = ordered_child_coro(100 + i, sequence, order, counter);
    exec.post(child.handle, 3);
  }
  for (m::size_t i = 0; i < per_priority; ++i) {
    auto child = ordered_child_coro(i, sequence, order, counter);
    exec.post(child.handle, 0);
  }
}

// ── main ─────────────────────────────────────────────────────

int main() {
  // 1. lifecycle — construct and destroy with no work
  {
    ogi::work_stealing_executor<> exec{2};
  }
  printf("PASS: lifecycle\n");

  // 2. shared queue capacity defaults and explicit legacy opt-in.
  {
    constexpr m::size_t expected_default = m::size_t{64} << 20;
    ogi::work_stealing_executor_options options{};
    CHECK(options.shared_queue_capacity == expected_default,
          "wse options default shared queue capacity");
    CHECK(ogi::work_stealing_executor<>::default_shared_queue_capacity ==
              expected_default,
          "wse default shared queue capacity constant");
    CHECK(ogi::work_stealing_executor<>::legacy_shared_queue_capacity ==
              (m::size_t{1} << 32),
          "wse legacy shared queue capacity constant");
    CHECK(ogi::detail::max_executor_queue_capacity ==
              ogi::work_stealing_executor<>::legacy_shared_queue_capacity,
          "wse max shared queue capacity constant");
    CHECK(options.local_deque_capacity == ogi::default_wse_local_deque_capacity,
          "wse options default local deque capacity");
    CHECK(ogi::work_stealing_executor<>::default_local_deque_capacity ==
              ogi::default_wse_local_deque_capacity,
          "wse default local deque capacity constant");
    CHECK(ogi::default_work_deque_capacity == 1024,
          "work deque default capacity constant");
    CHECK(ogi::legacy_work_deque_capacity == (m::size_t{1} << 16),
          "work deque legacy capacity constant");
    CHECK(
        ogi::legacy_wse_local_deque_capacity == ogi::legacy_work_deque_capacity,
        "wse legacy local deque capacity constant");
    CHECK(options.local_deque_max_capacity ==
              ogi::default_wse_local_deque_max_capacity,
          "wse options default local deque max capacity");
    CHECK(ogi::default_wse_local_deque_max_capacity ==
              ogi::legacy_work_deque_capacity,
          "wse default local deque max capacity constant");
    CHECK(options.spin_count == ogi::default_wse_spin_count,
          "wse options default spin count");
    CHECK(ogi::default_wse_spin_count == 64, "wse default spin count constant");
    CHECK(ogi::legacy_wse_spin_count == 128, "wse legacy spin count constant");
    CHECK(options.thread_inbox_capacity == ogi::thread_inbox::default_capacity,
          "wse options default thread inbox capacity");
    CHECK(ogi::thread_inbox::default_capacity == 1024,
          "thread inbox default capacity constant");
    CHECK(ogi::thread_inbox::legacy_capacity == 4096,
          "thread inbox legacy capacity constant");

    ogi::work_stealing_executor<> exec{1};
    CHECK(exec.shared_queue_capacity() ==
              ogi::work_stealing_executor<>::default_shared_queue_capacity,
          "wse default shared queue capacity accessor");
    CHECK(exec.configured_local_deque_capacity() ==
              ogi::work_stealing_executor<>::default_local_deque_capacity,
          "wse default local deque capacity accessor");
    CHECK(exec.configured_local_deque_max_capacity() ==
              ogi::work_stealing_executor<>::default_local_deque_max_capacity,
          "wse default local deque max capacity accessor");
    CHECK(
        exec.spin_count() == ogi::work_stealing_executor<>::default_spin_count,
        "wse default spin count accessor");
    CHECK(exec.thread_inbox_capacity() ==
              ogi::work_stealing_executor<>::default_thread_inbox_capacity,
          "wse default thread inbox capacity accessor");
  }
  {
    ogi::work_stealing_executor_options options{};
    options.shared_queue_capacity =
        ogi::work_stealing_executor<>::legacy_shared_queue_capacity;
    options.local_deque_capacity = ogi::legacy_wse_local_deque_capacity;
    options.spin_count = ogi::legacy_wse_spin_count;
    options.thread_inbox_capacity = ogi::thread_inbox::legacy_capacity;
    ogi::work_stealing_executor<> exec{1, options};
    CHECK(exec.shared_queue_capacity() ==
              ogi::work_stealing_executor<>::legacy_shared_queue_capacity,
          "wse legacy shared queue capacity option");
    CHECK(exec.configured_local_deque_capacity() ==
              ogi::legacy_wse_local_deque_capacity,
          "wse legacy local deque capacity option");
    CHECK(exec.spin_count() == ogi::legacy_wse_spin_count,
          "wse legacy spin count option");
    CHECK(exec.thread_inbox_capacity() == ogi::thread_inbox::legacy_capacity,
          "wse legacy thread inbox capacity option");
  }
  {
    ogi::owned_thread_inbox inbox{};
    CHECK(inbox.capacity() == ogi::thread_inbox::default_capacity,
          "thread inbox default capacity accessor");
    CHECK(inbox.snapshot().mappings == 1,
          "thread inbox owned adapter records mapping");
    ogi::owned_thread_inbox legacy_inbox{ogi::thread_inbox::legacy_capacity};
    CHECK(legacy_inbox.capacity() == ogi::thread_inbox::legacy_capacity,
          "thread inbox legacy capacity option");
  }
  {
    auto required = ogi::thread_inbox::requirements(8);
    CHECK(required, "thread inbox requirements");
    CHECK(required->slot_count == 8, "thread inbox requirement slots");
    alignas(64) unsigned char storage[1024];
    for (auto& byte : storage) byte = 0xa5;
    CHECK(required->backing_bytes <= sizeof(storage),
          "thread inbox test backing size");
    auto region = ogi::borrowed_region<ogi::thread_inbox_storage_tag>::try_make(
        storage, required->backing_bytes, required->alignment, {0x9191});
    CHECK(region, "thread inbox borrowed region");
    auto short_region = ogi::one_byte_short(*region);
    CHECK(short_region, "thread inbox one-byte-short region");
    auto short_prepare = ogi::thread_inbox::try_prepare(*short_region, 8);
    CHECK(!short_prepare, "thread inbox short prepare rejects");
    CHECK(short_prepare.error() == ogi::resource_errc::insufficient_bytes,
          "thread inbox short prepare error");
    CHECK(storage[0] == 0xa5 && storage[required->backing_bytes - 1] == 0xa5,
          "thread inbox short prepare does not mutate");
    auto prepared = ogi::thread_inbox::try_prepare(*region, 8);
    CHECK(prepared, "thread inbox exact prepare");
    ogi::thread_inbox inbox{*prepared};
    CHECK(inbox.provenance() == region->provenance(),
          "thread inbox provenance");
    for (m::size_t i = 0; i < 8; ++i)
      CHECK(inbox.try_push(std::noop_coroutine()),
            "thread inbox exact admission");
    auto pressure = inbox.try_push(std::noop_coroutine());
    CHECK(!pressure, "thread inbox pressure rejection");
    CHECK(pressure.error() == ogi::resource_errc::capacity_exhausted,
          "thread inbox typed pressure");
    auto snapshot = inbox.snapshot();
    CHECK(snapshot.current == 8, "thread inbox current telemetry");
    CHECK(snapshot.high_water == 8, "thread inbox high-water telemetry");
    CHECK(snapshot.rejections == 1, "thread inbox rejection telemetry");
    CHECK(snapshot.mappings == 0, "thread inbox borrowed mapping telemetry");
    std::coroutine_handle<> out;
    for (m::size_t i = 0; i < 8; ++i)
      CHECK(inbox.pop(out), "thread inbox exact drain");
    CHECK(inbox.snapshot().current == 0,
          "thread inbox current returns to zero");
  }
  printf("PASS: shared_queue_capacity_defaults_and_legacy\n");

  // 2a. configurable shared queue capacity — one-page virtual reservation.
  {
    ogi::work_stealing_executor_options options{};
    options.shared_queue_capacity =
        ogi::work_stealing_executor<>::minimum_shared_queue_capacity();
    m::size_t flag = 0;
    ogi::work_stealing_executor<> exec{1, options};
    CHECK(exec.shared_queue_capacity() == options.shared_queue_capacity,
          "wse shared queue capacity option");
    auto t = push_coro(&flag);
    exec.push(t.handle);
    spin_until(&flag, 1, "small shared queue push");
    CHECK(m::atomic_load(&flag, m::memory_order::acquire) == 1,
          "small shared queue push");
  }
  printf("PASS: configurable_shared_queue_capacity\n");

  // 2b. remaining policy knobs and growable local deque mode.  With one
  // worker, local-only posts run LIFO after the posting coroutine returns; a
  // shared-queue spill would append FIFO work and break this order.
  {
    ogi::work_stealing_executor_options options{};
    options.shared_queue_capacity =
        ogi::work_stealing_executor<>::minimum_shared_queue_capacity();
    options.local_deque_capacity = 4;
    options.local_deque_max_capacity = 16;
    options.thread_inbox_capacity = 2;
    options.spin_count = 0;
    constexpr m::size_t CHILDREN = 12;
    m::size_t sequence = 0;
    m::size_t order[CHILDREN]{};
    m::size_t counter = 0;
    ogi::work_stealing_executor<> exec{1, options};
    CHECK(
        exec.configured_local_deque_capacity() == options.local_deque_capacity,
        "wse local deque capacity option");
    CHECK(exec.configured_local_deque_max_capacity() ==
              options.local_deque_max_capacity,
          "wse local deque max capacity option");
    CHECK(exec.thread_inbox_capacity() == options.thread_inbox_capacity,
          "wse thread inbox capacity option");
    CHECK(exec.spin_count() == options.spin_count, "wse spin count option");
    ogi::spawn_detached(exec, [&] {
      return post_ordered_local_batch(exec, CHILDREN, &sequence, order,
                                      &counter);
    });
    spin_until(&counter, CHILDREN, "small local deque grow");
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == CHILDREN,
          "small local deque grow");
    CHECK(m::atomic_load(&sequence, m::memory_order::acquire) == CHILDREN,
          "small local deque grow sequence");
    for (m::size_t i = 0; i < CHILDREN; ++i) {
      CHECK(m::atomic_load(&order[i], m::memory_order::acquire) ==
                CHILDREN - 1 - i,
            "small local deque grow LIFO order");
    }
  }
  printf("PASS: configurable_worker_policy_grow\n");

  // 2c. bounded local deque compatibility mode.  Max == initial preserves the
  // old spill path: the initial-capacity prefix is popped LIFO from the local
  // deque, then the bounded-mode suffix runs FIFO from the shared queue.
  {
    ogi::work_stealing_executor_options options{};
    options.shared_queue_capacity =
        ogi::work_stealing_executor<>::minimum_shared_queue_capacity();
    options.local_deque_capacity = 4;
    options.local_deque_max_capacity = 4;
    constexpr m::size_t CHILDREN = 10;
    m::size_t sequence = 0;
    m::size_t order[CHILDREN]{};
    m::size_t counter = 0;
    ogi::work_stealing_executor<> exec{1, options};
    CHECK(
        exec.configured_local_deque_capacity() == options.local_deque_capacity,
        "bounded local deque capacity option");
    CHECK(exec.configured_local_deque_max_capacity() ==
              options.local_deque_max_capacity,
          "bounded local deque max capacity option");
    ogi::spawn_detached(exec, [&] {
      return post_ordered_local_batch(exec, CHILDREN, &sequence, order,
                                      &counter);
    });
    spin_until(&counter, CHILDREN, "bounded local deque spill");
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == CHILDREN,
          "bounded local deque spill");
    CHECK(m::atomic_load(&sequence, m::memory_order::acquire) == CHILDREN,
          "bounded local deque spill sequence");
    m::size_t expected[CHILDREN] = {3, 2, 1, 0, 4, 5, 6, 7, 8, 9};
    for (m::size_t i = 0; i < CHILDREN; ++i) {
      CHECK(m::atomic_load(&order[i], m::memory_order::acquire) == expected[i],
            "bounded local deque spill order");
    }
  }
  printf("PASS: bounded_local_deque_spill\n");

  // 2d. parallel_for options — configurable automatic target chunk count.
  {
    ogi::parallel_for_options default_options{};
    CHECK(default_options.target_chunk_count ==
              ogi::default_parallel_for_chunk_count,
          "parallel_for options default target chunk count");
    CHECK(ogi::default_parallel_for_chunk_count == 32,
          "parallel_for default target chunk count constant");
    CHECK(ogi::legacy_parallel_for_chunk_count == 16,
          "parallel_for legacy target chunk count constant");
    constexpr m::size_t N = 32;
    int values[N]{};
    m::size_t done = 0;
    ogi::work_stealing_executor<> exec{2};
    ogi::spawn_detached(
        exec, [&] { return parallel_for_policy_coro(exec, values, N, &done); });
    spin_until(&done, 1, "parallel_for options");
    int sum = 0;
    for (m::size_t i = 0; i < N; ++i) sum += values[i];
    CHECK(sum == static_cast<int>(N), "parallel_for options incremented all");
  }
  printf("PASS: parallel_for_options\n");

  // 3. submit_N — schedule tasks, verify all complete
  {
    constexpr m::size_t N = 200;
    m::size_t counter = 0;
    ogi::work_stealing_executor<> exec{4};
    for (m::size_t i = 0; i < N; ++i)
      ogi::spawn_detached(exec, [&] { return schedule_coro(exec, &counter); });
    spin_until(&counter, N, "submit_N");
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == N, "submit_N");
  }
  printf("PASS: submit_N\n");

  // 3. steal_verification — submit many tasks, verify work distributed
  {
    constexpr m::size_t N = 400;
    m::size_t counter = 0;
    ogi::work_stealing_executor<> exec{4};
    for (m::size_t i = 0; i < N; ++i)
      ogi::spawn_detached(exec,
                          [&] { return steal_counter_coro(exec, &counter); });
    spin_until(&counter, N, "steal_verification");
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == N,
          "steal_all_complete");
  }
  printf("PASS: steal_verification\n");

  // 4. inbox_path — post to specific worker's inbox
  {
    m::size_t flag = 0;
    ogi::work_stealing_executor<> exec{4};
    ogi::spawn_detached(exec, [&] { return inbox_coro(exec, 0, &flag); });
    spin_until(&flag, 1, "inbox_path");
    CHECK(m::atomic_load(&flag, m::memory_order::acquire) == 1, "inbox_path");
  }
  printf("PASS: inbox_path\n");

  // 5. priority — high-priority tasks tend to execute before low-priority
  {
    constexpr m::size_t HI = 50;
    constexpr m::size_t LO = 50;
    m::size_t sequence = 0;
    m::size_t counter = 0;
    ws_compute exec{4};

    // Submit low-priority first, then high-priority.
    for (m::size_t i = 0; i < LO; ++i)
      ogi::spawn_detached(
          exec, [&] { return prio_coro(exec, &sequence, &counter, 15); });
    for (m::size_t i = 0; i < HI; ++i)
      ogi::spawn_detached(
          exec, [&] { return prio_coro(exec, &sequence, &counter, 0); });

    spin_until(&counter, HI + LO, "priority");
    // All completed — that is the key assertion.
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == HI + LO,
          "priority_all_complete");
  }
  printf("PASS: priority\n");

  // 5b. priority deques grow independently.  Each priority receives more work
  // than the initial deque capacity, but each fits within the finite max.  If
  // priorities accidentally shared one bounded deque, the combined batch would
  // exceed that max and the later high-priority work would spill.
  {
    ogi::work_stealing_executor_options options{};
    options.local_deque_capacity = 2;
    options.local_deque_max_capacity = 4;
    constexpr m::size_t PER_PRIORITY = 4;
    constexpr m::size_t TOTAL = PER_PRIORITY * 2;
    m::size_t sequence = 0;
    m::size_t order[TOTAL]{};
    m::size_t counter = 0;
    ws_compute exec{1, options};
    CHECK(
        exec.configured_local_deque_capacity() == options.local_deque_capacity,
        "priority deque capacity option");
    CHECK(exec.configured_local_deque_max_capacity() ==
              options.local_deque_max_capacity,
          "priority deque max capacity option");
    ogi::spawn_detached(exec, [&] {
      return post_ordered_priority_growth_batch(exec, PER_PRIORITY, &sequence,
                                                order, &counter);
    });
    spin_until(&counter, TOTAL, "priority deque growth");
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == TOTAL,
          "priority deque growth");
    CHECK(m::atomic_load(&sequence, m::memory_order::acquire) == TOTAL,
          "priority deque growth sequence");

    m::size_t expected[TOTAL] = {3, 2, 1, 0, 103, 102, 101, 100};
    for (m::size_t i = 0; i < TOTAL; ++i) {
      CHECK(m::atomic_load(&order[i], m::memory_order::acquire) == expected[i],
            "priority deque growth order");
    }
  }
  printf("PASS: priority_deque_growth\n");

  // 6. fan-out — parent spawns many children
  {
    constexpr m::size_t CHILDREN = 20;
    m::size_t counter = 0;
    ogi::work_stealing_executor<> exec{4};
    ogi::spawn_detached(exec,
                        [&] { return spawner_coro(exec, &counter, CHILDREN); });
    spin_until(&counter, CHILDREN + 1, "fan_out");
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == CHILDREN + 1,
          "fan_out");
  }
  printf("PASS: fan_out\n");

  // 7. running_in_this_thread — false from main, true from worker
  {
    ogi::work_stealing_executor<> exec{2};
    CHECK(!exec.running_in_this_thread(), "rit_main_false");
    m::size_t rit_flag = 0;
    ogi::spawn_detached(exec, [&] { return rit_coro(exec, &rit_flag); });
    spin_until(&rit_flag, 1, "running_in_this_thread");
    CHECK(m::atomic_load(&rit_flag, m::memory_order::acquire) == 1,
          "rit_worker_true");
  }
  printf("PASS: running_in_this_thread\n");

  // 8. dispatch — defer from main, inline from worker
  {
    ogi::work_stealing_executor<> exec{2};

    // Defer from main: dispatch from a non-worker returns
    // noop_coroutine() and posts; the post is what drives flag=1.
    m::size_t flag = 0;
    auto t = push_coro(&flag);
    auto r_defer = exec.dispatch(t.handle);
    CHECK(r_defer == std::noop_coroutine(),
          "dispatch off-executor returns noop_coroutine");
    spin_until(&flag, 1, "dispatch_defer");
    CHECK(m::atomic_load(&flag, m::memory_order::acquire) == 1,
          "dispatch_defer");

    // Inline from worker: dispatch returns the inner handle; the
    // caller (here dispatch_inline_test) symmetric-transfers by
    // resuming it.
    m::size_t inline_flag = 0;
    m::size_t done = 0;
    ogi::spawn_detached(
        exec, [&] { return dispatch_inline_test(exec, &inline_flag, &done); });
    spin_until(&done, 1, "dispatch_inline");
    CHECK(m::atomic_load(&inline_flag, m::memory_order::acquire) == 1,
          "dispatch_inline");
  }
  printf("PASS: dispatch\n");

  // 9. producer-local destroy queue drains after worker resume.
  {
    ogi::work_stealing_executor<> exec{2};
    m::size_t destroyed = 0;
    m::size_t done = 0;
    ogi::spawn_detached(
        exec, [&] { return enqueue_destroy_coro(exec, &destroyed, &done); });
    spin_until(&done, 1, "destroy_after_resume_done");
    spin_until(&destroyed, 1, "destroy_after_resume_destroyed");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "destroy_after_resume");
  }
  printf("PASS: destroy_after_resume\n");

  // 10. foreign/waiter-lane enqueue wakes a parked worker and drains before
  //     the worker parks again.
  {
    ogi::work_stealing_executor<> exec{2};
    m::size_t destroyed = 0;
    usleep(10000);
    auto t = make_counted();
    t.handle.promise().destroyed = &destroyed;
    exec.enqueue_destroy(t.handle);
    spin_until(&destroyed, 1, "destroy_waiter_lane");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "destroy_waiter_lane");
  }
  printf("PASS: destroy_waiter_lane\n");

  // 11. destroy queues drain during executor destruction.
  {
    m::size_t destroyed = 0;
    {
      ogi::work_stealing_executor<> exec{2};
      auto t = make_counted();
      t.handle.promise().destroyed = &destroyed;
      exec.enqueue_destroy(t.handle);
    }
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "destroy_shutdown_drain");
  }
  printf("PASS: destroy_shutdown_drain\n");

  // 12. Detached task frames are also drained before executor destruction
  //     returns, covering completion-published destroy work.
  {
    constexpr m::size_t N = 32;
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    {
      ogi::work_stealing_executor<> exec{2};
      for (m::size_t i = 0; i < N; ++i)
        ogi::spawn_detached(exec, [&] {
          return detached_counted_coro(exec, &ran, &destroyed);
        });
      spin_until(&ran, N, "detached_shutdown_ran");
    }
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == N,
          "detached shutdown ran");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == N,
          "detached shutdown destroyed");
  }
  printf("PASS: detached_shutdown_drain\n");

  // 13. Producer quiescence before destruction: producer thread is joined and
  //     all accepted work completes before the executor leaves scope.
  {
    constexpr m::size_t N = 128;
    ogi::work_stealing_executor<> exec{2};
    m::size_t counter = 0;
    m::size_t accepted = 0;
    m::size_t rejected = 0;
    wse_producer_args args{&exec, &counter, &accepted, &rejected, N};
    pthread_t producer{};
    CHECK(pthread_create(&producer, nullptr, &wse_producer, &args) == 0,
          "wse producer create");
    CHECK(pthread_join(producer, nullptr) == 0, "wse producer join");
    CHECK(m::atomic_load(&accepted, m::memory_order::acquire) == N,
          "wse producer accepted all");
    CHECK(m::atomic_load(&rejected, m::memory_order::acquire) == 0,
          "wse producer rejected none");
    spin_until(&counter, N, "wse producer quiescent destruction");
  }
  printf("PASS: producer_quiescence_before_destruction\n");

  // 14. A source-owned detached task may finish on a foreign WSE worker while
  //     source.stop() is already in its drain window.  This is the internal
  //     final-suspend destroy path, not public enqueue_destroy().
  {
    ogi::work_stealing_executor<> source{1};
    ogi::work_stealing_executor<> target{1};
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
    spin_until(&on_target, 1, "wse foreign finish on target");

    auto blocker = blocking_coro(&blocker_started, &unblock);
    source.post(blocker.handle);
    spin_until(&blocker_started, 1, "wse stop blocker started");

    stop_wse_args stop_args{&source, &stop_started};
    pthread_t stopper{};
    CHECK(pthread_create(&stopper, nullptr, &stop_wse, &stop_args) == 0,
          "wse stop thread create");
    spin_until(&stop_started, 1, "wse stop thread started");

    m::atomic_store(&finish, m::size_t{1}, m::memory_order::release);
    spin_until(&ran, 1, "wse foreign finish ran");
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(stopper, nullptr) == 0, "wse stop thread join");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "wse foreign final-suspend destroy during stop");
  }
  printf("PASS: foreign_final_suspend_destroy_during_stop\n");

  // 15. Synchronized stop rejects later try_post/try_post_to, and stop drains
  //     already accepted shared/deque and targeted inbox work before returning.
  {
    constexpr m::size_t N = 128;
    constexpr m::size_t TargetN = 64;
    ogi::work_stealing_executor<> exec{2};
    m::size_t counter = 0;
    m::size_t target_counter = 0;
    m::size_t accepted = 0;
    m::size_t rejected = 0;
    wse_producer_args args{&exec, &counter, &accepted, &rejected, N};
    pthread_t producer{};
    CHECK(pthread_create(&producer, nullptr, &wse_producer, &args) == 0,
          "wse stop producer create");
    CHECK(pthread_join(producer, nullptr) == 0, "wse stop producer join");
    CHECK(m::atomic_load(&accepted, m::memory_order::acquire) == N,
          "wse stop producer accepted all");
    CHECK(m::atomic_load(&rejected, m::memory_order::acquire) == 0,
          "wse stop producer rejected none");
    for (m::size_t i = 0; i < TargetN; ++i) {
      auto c = child_coro(&target_counter);
      CHECK(exec.try_post_to(c.handle, i % exec.num_workers()),
            "wse stop target inbox post accepted");
    }
    exec.stop();
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == N,
          "wse stop drains accepted work");
    CHECK(m::atomic_load(&target_counter, m::memory_order::acquire) == TargetN,
          "wse stop drains accepted target inbox work");
    exec.stop();
    CHECK(!exec.try_post(std::noop_coroutine()),
          "wse try_post rejects after stop");
    CHECK(!exec.try_post_to(std::noop_coroutine(), 0),
          "wse try_post_to rejects after stop");
  }
  printf("PASS: synchronized_stop\n");

  // 16. Typed admission identifies the exact final budget while preserving
  // ownership and exposing bounded local/inbox fallback. Exhaustion leaves
  // occupancy unchanged, increments only the lanes actually attempted, and a
  // later admission succeeds after the worker drains one slot.
  {
    ogi::work_stealing_executor_options options{};
    options.shared_queue_capacity =
        ogi::work_stealing_executor<>::minimum_shared_queue_capacity();
    options.local_deque_capacity = 4;
    options.local_deque_max_capacity = 4;
    options.thread_inbox_capacity = 2;
    options.collect_metrics = true;
    ogi::work_stealing_executor<> exec{1, options};

    typed_local_admission_state local{};
    auto exercise = exercise_typed_local_admission(exec, &local);
    exec.post(exercise.handle);
    spin_until(&local.done, 1, "typed local admission");
    CHECK(local.failures == 0, "typed local routes exact");
    CHECK(local.local.accepted_lane ==
              m::work_stealing_post_lane::local_deque,
          "typed local accepted lane");
    CHECK(local.fallback.accepted_lane ==
                  m::work_stealing_post_lane::shared_queue &&
              local.fallback.fallback_from ==
                  m::work_stealing_post_lane::local_deque,
          "typed local fallback route");
    CHECK(local.local_before_exhausted.current ==
                  local.local_before_exhausted.capacity &&
              local.shared_before_exhausted.current ==
                  local.shared_before_exhausted.capacity,
          "typed local budgets full before excess");
    CHECK(local.local_snapshot.current ==
                  local.local_before_exhausted.current &&
              local.shared_snapshot.current ==
                  local.shared_before_exhausted.current,
          "typed local excess leaves occupancy unchanged");
    CHECK(local.local_snapshot.rejections ==
                  local.local_before_exhausted.rejections + 1 &&
              local.shared_snapshot.rejections ==
                  local.shared_before_exhausted.rejections + 1,
          "typed local excess attributes attempted lanes");
    spin_until_wse_empty(exec, "typed local recovery drain");
    auto recovered = exec.try_post_result(std::noop_coroutine());
    CHECK(recovered &&
              recovered.accepted_lane ==
                  m::work_stealing_post_lane::shared_queue &&
              recovered.fallback_from == m::work_stealing_post_lane::none,
          "typed shared admission recovers");
    exec.stop();
  }

  {
    ogi::work_stealing_executor_options options{};
    options.shared_queue_capacity =
        ogi::work_stealing_executor<>::minimum_shared_queue_capacity();
    options.local_deque_capacity = 4;
    options.local_deque_max_capacity = 4;
    options.thread_inbox_capacity = 2;
    ogi::work_stealing_executor<> exec{1, options};
    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    auto blocker = blocking_coro(&blocker_started, &unblock);
    exec.post(blocker.handle);
    spin_until(&blocker_started, 1, "typed inbox blocker");

    auto initial = exec.snapshot();
    m::work_stealing_post_result first_inbox{};
    for (m::size_t i = 0; i < initial.inboxes.capacity; ++i) {
      auto result = exec.try_post_to_result(std::noop_coroutine(), 0);
      if (i == 0) first_inbox = result;
      CHECK(result &&
                result.accepted_lane ==
                    m::work_stealing_post_lane::target_inbox,
            "typed inbox admission");
    }
    m::work_stealing_post_result first_fallback{};
    for (m::size_t i = 0; i < initial.shared_queue.capacity; ++i) {
      auto result = exec.try_post_to_result(std::noop_coroutine(), 0);
      if (i == 0) first_fallback = result;
      CHECK(result &&
                result.accepted_lane ==
                    m::work_stealing_post_lane::shared_queue &&
                result.fallback_from ==
                    m::work_stealing_post_lane::target_inbox,
            "typed inbox shared fallback");
    }
    auto before_excess = exec.snapshot();
    auto excess = exec.try_post_to_result(std::noop_coroutine(), 0);
    auto after_excess = exec.snapshot();
    CHECK(first_inbox.accepted_lane ==
              m::work_stealing_post_lane::target_inbox,
          "typed inbox first route");
    CHECK(first_fallback.fallback_from ==
              m::work_stealing_post_lane::target_inbox,
          "typed inbox fallback attribution");
    CHECK(!excess && excess.resource == m::resource_errc::capacity_exhausted &&
              excess.rejected_lane ==
                  m::work_stealing_post_lane::shared_queue &&
              excess.fallback_from ==
                  m::work_stealing_post_lane::target_inbox,
          "typed inbox final exhausted budget");
    CHECK(after_excess.inboxes.current == before_excess.inboxes.current &&
              after_excess.shared_queue.current ==
                  before_excess.shared_queue.current,
          "typed inbox excess leaves occupancy unchanged");
    CHECK(after_excess.inboxes.rejections ==
                  before_excess.inboxes.rejections + 1 &&
              after_excess.shared_queue.rejections ==
                  before_excess.shared_queue.rejections + 1,
          "typed inbox excess attributes attempted lanes");

    auto invalid =
        exec.try_post_to_result(std::noop_coroutine(), exec.num_workers());
    CHECK(!invalid && invalid.resource == m::resource_errc::insufficient_slots &&
              invalid.rejected_lane == m::work_stealing_post_lane::none &&
              invalid.fallback_from == m::work_stealing_post_lane::none,
          "typed invalid target distinct");
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    spin_until_wse_empty(exec, "typed inbox recovery drain");
    auto recovered =
        exec.try_post_to_result(std::noop_coroutine(), m::size_t{0});
    CHECK(recovered &&
              recovered.accepted_lane ==
                  m::work_stealing_post_lane::target_inbox,
          "typed inbox admission recovers");
    exec.stop();
    auto closed = exec.try_post_result(std::noop_coroutine());
    CHECK(!closed && closed.resource == m::resource_errc::closed &&
              closed.rejected_lane == m::work_stealing_post_lane::none,
          "typed closed gate distinct");
  }
  printf("PASS: typed_admission_results\n");

  // 17. Runtime snapshots aggregate every planned queue/deque lane without
  // allocation. Event-rate counters are explicit and retain exact accepted,
  // executed, targeted, wake, and rejected totals across stop.
  {
    constexpr m::size_t N = 32;
    ogi::work_stealing_executor_options options{};
    options.shared_queue_capacity =
        ogi::work_stealing_executor<>::minimum_shared_queue_capacity(64);
    options.local_deque_capacity = 8;
    options.local_deque_max_capacity = 8;
    options.thread_inbox_capacity = 8;
    options.collect_metrics = true;
    ogi::work_stealing_executor<> exec{2, options};
    usleep(10000);

    m::size_t ran = 0;
    for (m::size_t i = 0; i < N; ++i) {
      auto child = child_coro(&ran);
      CHECK(exec.try_post(child.handle), "observed WSE post accepted");
    }
    auto targeted = child_coro(&ran);
    CHECK(exec.try_post_to(targeted.handle, 0),
          "observed WSE targeted post accepted");
    auto invalid =
        exec.try_post_to_result(std::noop_coroutine(), exec.num_workers());
    CHECK(!invalid && invalid.resource == m::resource_errc::insufficient_slots,
          "observed WSE invalid target typed");
    spin_until(&ran, N + 1, "observed WSE executions");

    auto live = exec.snapshot();
    CHECK(live.metrics_enabled, "observed WSE metrics enabled");
    CHECK(live.workers == 2 && live.priorities == 1,
          "observed WSE topology exact");
    CHECK(live.worker_peak_bound ==
              m::resource_bound::conservative_upper_bound,
          "observed WSE aggregate peak bound explicit");
    CHECK(live.local_deques.capacity == 16,
          "observed WSE local deque capacity exact");
    CHECK(live.inboxes.capacity == 16,
          "observed WSE inbox capacity exact");
    CHECK(live.metrics.accepted_posts == N + 1,
          "observed WSE accepted posts exact");
    CHECK(live.metrics.targeted_posts == 1,
          "observed WSE targeted posts exact");
    CHECK(live.metrics.executed_tasks == N + 1,
          "observed WSE executed tasks exact");
    CHECK(live.metrics.post_rejections == 1,
          "observed WSE rejection exact");
    CHECK(live.metrics.wake_requests == N + 1,
          "observed WSE wake requests exact");
    CHECK(live.shared_queue.high_water <= live.shared_queue.capacity &&
              live.local_deques.high_water <= live.local_deques.capacity &&
              live.inboxes.high_water <= live.inboxes.capacity &&
              live.destroy_fast_lanes.high_water <=
                  live.destroy_fast_lanes.capacity &&
              live.destroy_waiter_lanes.high_water <=
                  live.destroy_waiter_lanes.capacity,
          "observed WSE peaks within plan");

    exec.stop();
    auto closed = exec.try_post_result(std::noop_coroutine());
    CHECK(!closed && closed.resource == m::resource_errc::closed,
          "observed WSE post-stop rejection typed");
    auto stopped = exec.snapshot();
    CHECK(stopped.metrics.post_rejections == 2,
          "observed WSE post-stop rejection exact");
    CHECK(stopped.metrics.wake_requests == N + 3,
          "observed WSE stop wake requests exact");
    CHECK(stopped.metrics.wake_syscalls >= 2,
          "observed WSE stop wake syscalls counted");
  }
  printf("PASS: runtime_snapshot\n");

  CHECK(child_exits_by_signal(&child_wse_tiny_shared_queue_capacity,
                              "wse tiny shared queue capacity"),
        "wse tiny shared queue capacity traps");
  CHECK(child_exits_by_signal(&child_wse_oversize_shared_queue_capacity,
                              "wse oversize shared queue capacity"),
        "wse oversize shared queue capacity traps");
  printf("PASS: shared_queue_capacity_death\n");

  CHECK(
      child_exits_by_signal(&child_wse_post_after_stop, "wse post after stop"),
      "wse post after stop traps");
  printf("PASS: after_stop_death\n");

  return EXIT_SUCCESS;
}
