#define OGI_TEST_WORK_STEALING_EXECUTOR_HOOKS 1

#include <coroutine>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/async_event.hpp>
#include <ogi/coro/async_mutex.hpp>
#include <ogi/coro/barrier.hpp>
#include <ogi/coro/channel.hpp>
#include <ogi/coro/detail/chase_lev_deque.hpp>
#include <ogi/coro/io_thread.hpp>
#include <ogi/coro/latch.hpp>
#include <ogi/coro/semaphore.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/test.hpp>
#include <ogi/thread_pool.hpp>
#include <ogi/type_traits.hpp>

namespace m = ogi;

// ── traits ────────────────────────────────────────────────────────

struct stress_pool_trait {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::shared_queue;
  static constexpr ogi::priority_t priority = 1;
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::none;
  static constexpr ogi::context_kind context = ogi::context_kind::tls_only;
  static constexpr ogi::error_kind error_mode = ogi::error_kind::fail_fast;
  using frame_provider = ogi::hosted_cache_aligned_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};

static_assert(ogi::validate_coro_trait_dag<stress_pool_trait>());

// ── reusable stress-test helpers ──────────────────────────────────

static long elapsed_ms_since(timespec start) noexcept {
  timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (now.tv_sec - start.tv_sec) * 1000 +
         (now.tv_nsec - start.tv_nsec) / 1000000;
}

static bool wait_until_at_least(m::size_t* counter, m::size_t target,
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

struct atomic_counter {
  m::size_t value = 0;

  void reset() noexcept {
    m::atomic_store(&value, m::size_t{0}, m::memory_order::release);
  }

  m::size_t increment(m::size_t by = 1) noexcept {
    return m::atomic_fetch_add(&value, by, m::memory_order::release) + by;
  }

  m::size_t load(
      m::memory_order order = m::memory_order::acquire) const noexcept {
    return m::atomic_load(&value, order);
  }

  bool wait_for(m::size_t target, char const* label) noexcept {
    return wait_until_at_least(&value, target, label);
  }
};

static m::uintptr_t current_thread_id() noexcept {
  auto self = ::pthread_self();
  m::uintptr_t id = 0;
  constexpr m::size_t n = sizeof(self) < sizeof(id) ? sizeof(self) : sizeof(id);
  m::memcpy(&id, &self, n);
  return id;
}

struct resume_record {
  m::size_t resumes = 0;
  m::size_t running_on_executor = 0;
  m::uintptr_t thread_id = 0;

  void record(bool on_executor) noexcept {
    m::atomic_store(&thread_id, current_thread_id(), m::memory_order::release);
    m::atomic_store(&running_on_executor,
                    on_executor ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_fetch_add(&resumes, m::size_t{1}, m::memory_order::release);
  }

  bool wait_for_resume(char const* label) noexcept {
    return wait_until_at_least(&resumes, m::size_t{1}, label);
  }
};

struct sync_affinity_record {
  m::size_t starts = 0;
  m::size_t started_on_origin = 0;
  m::uintptr_t start_thread_id = 0;

  m::size_t resumes = 0;
  m::size_t resumed_on_origin = 0;
  m::size_t resumed_on_bound = 0;
  m::uintptr_t resume_thread_id = 0;

  void record_start(bool on_origin) noexcept {
    m::atomic_store(&start_thread_id, current_thread_id(),
                    m::memory_order::release);
    m::atomic_store(&started_on_origin, on_origin ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_fetch_add(&starts, m::size_t{1}, m::memory_order::release);
  }

  void record_resume(bool on_origin, bool on_bound) noexcept {
    m::atomic_store(&resume_thread_id, current_thread_id(),
                    m::memory_order::release);
    m::atomic_store(&resumed_on_origin, on_origin ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&resumed_on_bound, on_bound ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_fetch_add(&resumes, m::size_t{1}, m::memory_order::release);
  }

  bool wait_for_resume(char const* label) noexcept {
    return wait_until_at_least(&resumes, m::size_t{1}, label);
  }
};

struct sync_affinity_probe_task {
  struct promise_type {
    sync_affinity_probe_task get_return_object() noexcept {
      return sync_affinity_probe_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { ogi::trap(); }
  };

  std::coroutine_handle<promise_type> handle{};

  explicit sync_affinity_probe_task(
      std::coroutine_handle<promise_type> h) noexcept
      : handle{h} {}
  sync_affinity_probe_task(sync_affinity_probe_task&& other) noexcept
      : handle{other.handle} {
    other.handle = {};
  }
  sync_affinity_probe_task& operator=(sync_affinity_probe_task&&) = delete;
  ~sync_affinity_probe_task() {
    if (handle) handle.destroy();
  }

  sync_affinity_probe_task(const sync_affinity_probe_task&) = delete;
  sync_affinity_probe_task& operator=(const sync_affinity_probe_task&) = delete;
};

struct sync_affinity_record_suspend {
  sync_affinity_record* record;
  bool on_origin;
  bool on_bound;

  bool await_ready() noexcept { return false; }
  void await_suspend(std::coroutine_handle<>) noexcept {
    record->record_resume(on_origin, on_bound);
  }
  void await_resume() noexcept {}
};

struct observed_event_wait {
  ogi::async_event::wait_awaiter inner;
  atomic_counter* suspended;

  bool await_ready() noexcept { return inner.await_ready(); }

  bool await_suspend(std::coroutine_handle<> h) noexcept {
    bool did_suspend = inner.await_suspend(h);
    if (did_suspend) suspended->increment();
    return did_suspend;
  }

  void await_resume() noexcept { inner.await_resume(); }
};

struct foreign_event_set_args {
  ogi::async_event* event;
  m::uintptr_t* setter_thread_id;
};

static void* foreign_event_set(void* p) {
  auto* args = static_cast<foreign_event_set_args*>(p);
  m::atomic_store(args->setter_thread_id, current_thread_id(),
                  m::memory_order::release);
  args->event->set();
  return nullptr;
}

struct observed_mutex_lock {
  ogi::async_mutex::lock_awaiter inner;
  atomic_counter* suspended;

  bool await_ready() noexcept { return inner.await_ready(); }

  bool await_suspend(std::coroutine_handle<> h) noexcept {
    bool did_suspend = inner.await_suspend(h);
    if (did_suspend) suspended->increment();
    return did_suspend;
  }

  void await_resume() noexcept { inner.await_resume(); }
};

struct foreign_mutex_unlock_args {
  ogi::async_mutex* mutex;
  m::uintptr_t* unlock_thread_id;
};

static void* foreign_mutex_unlock(void* p) {
  auto* args = static_cast<foreign_mutex_unlock_args*>(p);
  m::atomic_store(args->unlock_thread_id, current_thread_id(),
                  m::memory_order::release);
  args->mutex->unlock();
  return nullptr;
}

struct observed_semaphore_acquire {
  ogi::async_semaphore::acquire_awaiter inner;
  atomic_counter* suspended;

  bool await_ready() noexcept { return inner.await_ready(); }

  bool await_suspend(std::coroutine_handle<> h) noexcept {
    bool did_suspend = inner.await_suspend(h);
    if (did_suspend) suspended->increment();
    return did_suspend;
  }

  void await_resume() noexcept { inner.await_resume(); }
};

struct foreign_semaphore_release_args {
  ogi::async_semaphore* semaphore;
  m::uintptr_t* release_thread_id;
};

static void* foreign_semaphore_release(void* p) {
  auto* args = static_cast<foreign_semaphore_release_args*>(p);
  m::atomic_store(args->release_thread_id, current_thread_id(),
                  m::memory_order::release);
  args->semaphore->release();
  return nullptr;
}

struct observed_barrier_wait {
  ogi::async_barrier::arrive_and_wait_awaiter inner;
  atomic_counter* suspended;

  bool await_ready() noexcept { return inner.await_ready(); }

  bool await_suspend(std::coroutine_handle<> h) noexcept {
    bool did_suspend = inner.await_suspend(h);
    if (did_suspend) suspended->increment();
    return did_suspend;
  }

  void await_resume() noexcept { inner.await_resume(); }
};

struct foreign_barrier_arrive_args {
  ogi::async_barrier* barrier;
  m::uintptr_t* arrive_thread_id;
};

static void* foreign_barrier_arrive(void* p) {
  auto* args = static_cast<foreign_barrier_arrive_args*>(p);
  m::atomic_store(args->arrive_thread_id, current_thread_id(),
                  m::memory_order::release);
  auto aw = args->barrier->arrive_and_wait();
  bool did_suspend = aw.await_suspend(std::noop_coroutine());
  CHECK(!did_suspend);
  return nullptr;
}

struct observed_latch_wait {
  ogi::async_latch::wait_awaiter inner;
  atomic_counter* suspended;

  bool await_ready() noexcept { return inner.await_ready(); }

  bool await_suspend(std::coroutine_handle<> h) noexcept {
    bool did_suspend = inner.await_suspend(h);
    if (did_suspend) suspended->increment();
    return did_suspend;
  }

  void await_resume() noexcept { inner.await_resume(); }
};

struct foreign_latch_count_down_args {
  ogi::async_latch* latch;
  m::uintptr_t* count_down_thread_id;
};

static void* foreign_latch_count_down(void* p) {
  auto* args = static_cast<foreign_latch_count_down_args*>(p);
  m::atomic_store(args->count_down_thread_id, current_thread_id(),
                  m::memory_order::release);
  args->latch->count_down();
  return nullptr;
}

struct observed_channel_receive {
  ogi::owned_channel<int>::receive_awaiter inner;
  atomic_counter* suspended;

  observed_channel_receive(ogi::owned_channel<int>& channel,
                           atomic_counter* suspended) noexcept
      : inner{channel}, suspended{suspended} {}

  bool await_ready() noexcept { return inner.await_ready(); }

  bool await_suspend(std::coroutine_handle<> h) noexcept {
    bool did_suspend = inner.await_suspend(h);
    if (did_suspend) suspended->increment();
    return did_suspend;
  }

  ogi::channel_result<int> await_resume() noexcept {
    return inner.await_resume();
  }
};

struct observed_channel_send {
  ogi::owned_channel<int>::send_awaiter inner;
  atomic_counter* suspended;

  observed_channel_send(ogi::owned_channel<int>& channel, int value,
                        atomic_counter* suspended) noexcept
      : inner{channel.send(value)}, suspended{suspended} {}

  bool await_ready() noexcept { return inner.await_ready(); }

  bool await_suspend(std::coroutine_handle<> h) noexcept {
    bool did_suspend = inner.await_suspend(h);
    if (did_suspend) suspended->increment();
    return did_suspend;
  }

  void await_resume() noexcept { inner.await_resume(); }
};

struct foreign_channel_send_args {
  ogi::owned_channel<int>* channel;
  int value;
  m::uintptr_t* send_thread_id;
};

static void* foreign_channel_send(void* p) {
  auto* args = static_cast<foreign_channel_send_args*>(p);
  m::atomic_store(args->send_thread_id, current_thread_id(),
                  m::memory_order::release);
  auto aw = args->channel->send(args->value);
  bool did_suspend = aw.await_suspend(std::noop_coroutine());
  CHECK(!did_suspend);
  return nullptr;
}

struct foreign_channel_receive_args {
  ogi::owned_channel<int>* channel;
  int* value;
  m::size_t* closed;
  m::uintptr_t* receive_thread_id;
};

static void* foreign_channel_receive(void* p) {
  auto* args = static_cast<foreign_channel_receive_args*>(p);
  m::atomic_store(args->receive_thread_id, current_thread_id(),
                  m::memory_order::release);
  auto aw = args->channel->receive();
  bool did_suspend = aw.await_suspend(std::noop_coroutine());
  CHECK(!did_suspend);
  if (!did_suspend) {
    auto result = aw.await_resume();
    m::atomic_store(args->closed, result.closed ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    if (!result.closed) *args->value = result.value;
  }
  return nullptr;
}

struct foreign_channel_close_args {
  ogi::owned_channel<int>* channel;
  m::uintptr_t* close_thread_id;
};

static void* foreign_channel_close(void* p) {
  auto* args = static_cast<foreign_channel_close_args*>(p);
  m::atomic_store(args->close_thread_id, current_thread_id(),
                  m::memory_order::release);
  args->channel->close();
  return nullptr;
}

// Tiny coroutine used by later stress cases: after a scheduler hop, record
// the thread that resumed us and whether the executor believes this is one of
// its workers.
template <ogi::CoroTraits Traits, class Executor>
ogi::task<void, Traits> record_executor_resume(Executor& exec,
                                               resume_record* record) {
  co_await exec.schedule();
  record->record(exec.running_in_this_thread());
}

template <ogi::CoroTraits Traits, class Executor>
ogi::task<void, Traits> count_executor_resume(Executor& exec,
                                              atomic_counter* counter) {
  co_await exec.schedule();
  counter->increment();
}

template <ogi::CoroTraits Traits, class Executor>
ogi::task<void, Traits> wait_on_bound_event(Executor& exec,
                                            ogi::async_event& event,
                                            atomic_counter* suspended,
                                            resume_record* record) {
  co_await exec.schedule();
  co_await observed_event_wait{event.wait(), suspended};
  record->record(exec.running_in_this_thread());
}

template <ogi::CoroTraits Traits, class Executor>
ogi::task<void, Traits> wait_on_bound_mutex(Executor& exec,
                                            ogi::async_mutex& mutex,
                                            atomic_counter* suspended,
                                            resume_record* record) {
  co_await exec.schedule();
  co_await observed_mutex_lock{mutex.lock(), suspended};
  mutex.unlock();
  record->record(exec.running_in_this_thread());
}

template <ogi::CoroTraits Traits, class Executor>
ogi::task<void, Traits> wait_on_bound_semaphore(Executor& exec,
                                                ogi::async_semaphore& semaphore,
                                                atomic_counter* suspended,
                                                resume_record* record) {
  co_await exec.schedule();
  co_await observed_semaphore_acquire{semaphore.acquire(), suspended};
  record->record(exec.running_in_this_thread());
}

template <ogi::CoroTraits Traits, class Executor>
ogi::task<void, Traits> wait_on_bound_barrier(Executor& exec,
                                              ogi::async_barrier& barrier,
                                              atomic_counter* suspended,
                                              resume_record* record) {
  co_await exec.schedule();
  co_await observed_barrier_wait{barrier.arrive_and_wait(), suspended};
  record->record(exec.running_in_this_thread());
}

template <ogi::CoroTraits Traits, class Executor>
ogi::task<void, Traits> receive_on_bound_channel(
    Executor& exec, ogi::owned_channel<int>& channel, atomic_counter* suspended,
    resume_record* record, int* value, m::size_t* closed) {
  co_await exec.schedule();
  auto result = co_await observed_channel_receive{channel, suspended};
  m::atomic_store(closed, result.closed ? m::size_t{1} : m::size_t{0},
                  m::memory_order::release);
  if (!result.closed) *value = result.value;
  record->record(exec.running_in_this_thread());
}

template <ogi::CoroTraits Traits, class Executor>
ogi::task<void, Traits> send_on_bound_channel(Executor& exec,
                                              ogi::owned_channel<int>& channel,
                                              int value,
                                              atomic_counter* suspended,
                                              resume_record* record) {
  co_await exec.schedule();
  co_await observed_channel_send{channel, value, suspended};
  record->record(exec.running_in_this_thread());
}

// ── sync-affinity matrix helpers ─────────────────────────────────

static sync_affinity_probe_task probe_event_affinity(
    ogi::work_stealing_executor<>& origin, ogi::work_stealing_executor<>* bound,
    ogi::async_event& event, atomic_counter* suspended,
    sync_affinity_record* record) {
  record->record_start(origin.running_in_this_thread());
  co_await observed_event_wait{event.wait(), suspended};
  co_await sync_affinity_record_suspend{
      record, origin.running_in_this_thread(),
      bound ? bound->running_in_this_thread() : false};
}

static sync_affinity_probe_task probe_mutex_affinity(
    ogi::work_stealing_executor<>& origin, ogi::work_stealing_executor<>* bound,
    ogi::async_mutex& mutex, atomic_counter* suspended,
    sync_affinity_record* record) {
  record->record_start(origin.running_in_this_thread());
  co_await observed_mutex_lock{mutex.lock(), suspended};
  mutex.unlock();
  co_await sync_affinity_record_suspend{
      record, origin.running_in_this_thread(),
      bound ? bound->running_in_this_thread() : false};
}

static sync_affinity_probe_task probe_semaphore_affinity(
    ogi::work_stealing_executor<>& origin, ogi::work_stealing_executor<>* bound,
    ogi::async_semaphore& semaphore, atomic_counter* suspended,
    sync_affinity_record* record) {
  record->record_start(origin.running_in_this_thread());
  co_await observed_semaphore_acquire{semaphore.acquire(), suspended};
  co_await sync_affinity_record_suspend{
      record, origin.running_in_this_thread(),
      bound ? bound->running_in_this_thread() : false};
}

static sync_affinity_probe_task probe_barrier_affinity(
    ogi::work_stealing_executor<>& origin, ogi::work_stealing_executor<>* bound,
    ogi::async_barrier& barrier, atomic_counter* suspended,
    sync_affinity_record* record) {
  record->record_start(origin.running_in_this_thread());
  co_await observed_barrier_wait{barrier.arrive_and_wait(), suspended};
  co_await sync_affinity_record_suspend{
      record, origin.running_in_this_thread(),
      bound ? bound->running_in_this_thread() : false};
}

static sync_affinity_probe_task probe_latch_affinity(
    ogi::work_stealing_executor<>& origin, ogi::work_stealing_executor<>* bound,
    ogi::async_latch& latch, atomic_counter* suspended,
    sync_affinity_record* record) {
  record->record_start(origin.running_in_this_thread());
  co_await observed_latch_wait{latch.wait(), suspended};
  co_await sync_affinity_record_suspend{
      record, origin.running_in_this_thread(),
      bound ? bound->running_in_this_thread() : false};
}

static sync_affinity_probe_task probe_channel_receive_affinity(
    ogi::work_stealing_executor<>& origin, ogi::work_stealing_executor<>* bound,
    ogi::owned_channel<int>& channel, atomic_counter* suspended,
    sync_affinity_record* record, int* value, m::size_t* closed) {
  record->record_start(origin.running_in_this_thread());
  auto result = co_await observed_channel_receive{channel, suspended};
  m::atomic_store(closed, result.closed ? m::size_t{1} : m::size_t{0},
                  m::memory_order::release);
  if (!result.closed) *value = result.value;
  co_await sync_affinity_record_suspend{
      record, origin.running_in_this_thread(),
      bound ? bound->running_in_this_thread() : false};
}

// ── raw deque regression helpers ──────────────────────────────────

struct deque_manual_task {
  struct promise_type {
    deque_manual_task get_return_object() noexcept {
      return deque_manual_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { ogi::trap(); }
  };

  std::coroutine_handle<promise_type> handle{};

  explicit deque_manual_task(std::coroutine_handle<promise_type> h) noexcept
      : handle{h} {}
  deque_manual_task(deque_manual_task&& other) noexcept : handle{other.handle} {
    other.handle = {};
  }
  deque_manual_task& operator=(deque_manual_task&&) = delete;
  ~deque_manual_task() {
    if (handle) handle.destroy();
  }

  deque_manual_task(const deque_manual_task&) = delete;
  deque_manual_task& operator=(const deque_manual_task&) = delete;

  std::coroutine_handle<> raw() const noexcept { return handle; }
};

static deque_manual_task make_deque_manual_task() { co_return; }

struct posted_once_task {
  struct promise_type {
    posted_once_task get_return_object() noexcept {
      return posted_once_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { ogi::trap(); }
  };

  std::coroutine_handle<promise_type> handle{};

  explicit posted_once_task(std::coroutine_handle<promise_type> h) noexcept
      : handle{h} {}
  posted_once_task(const posted_once_task&) = delete;
  posted_once_task& operator=(const posted_once_task&) = delete;
};

struct thread_observation_set {
  static constexpr m::size_t capacity = 16;
  m::uintptr_t slots[capacity]{};
  m::size_t distinct = 0;

  void observe() noexcept {
    auto id = current_thread_id();
    if (id == 0) id = 1;

    for (m::size_t i = 0; i < capacity; ++i) {
      auto seen = m::atomic_load(&slots[i], m::memory_order::acquire);
      if (seen == id) return;
      if (seen == 0) {
        m::uintptr_t expected = 0;
        if (m::atomic_compare_exchange_strong(&slots[i], &expected, id,
                                              m::memory_order::acq_rel,
                                              m::memory_order::acquire)) {
          m::atomic_fetch_add(&distinct, m::size_t{1},
                              m::memory_order::release);
          return;
        }
        if (expected == id) return;
      }
    }
  }

  m::size_t count() const noexcept {
    return m::atomic_load(&distinct, m::memory_order::acquire);
  }
};

struct wse_hook_scope {
  ogi::detail::work_stealing_executor_test_hooks hooks;

  wse_hook_scope(void (*local_deque_spill)(void*) noexcept,
                 void (*after_empty_work_scan)(void*) noexcept, void* context,
                 void (*after_work_publication)(void*) noexcept = nullptr,
                 void (*after_park_announcement)(void*, m::size_t) noexcept =
                     nullptr) noexcept {
    hooks.local_deque_spill = local_deque_spill;
    hooks.after_empty_work_scan = after_empty_work_scan;
    hooks.after_work_publication = after_work_publication;
    hooks.after_park_announcement = after_park_announcement;
    hooks.context = context;
    m::atomic_store(&ogi::detail::work_stealing_executor_active_test_hooks,
                    &hooks, m::memory_order::release);
  }

  ~wse_hook_scope() noexcept {
    auto* none =
        static_cast<ogi::detail::work_stealing_executor_test_hooks*>(nullptr);
    m::atomic_store(&ogi::detail::work_stealing_executor_active_test_hooks,
                    none, m::memory_order::release);
  }

  wse_hook_scope(const wse_hook_scope&) = delete;
  wse_hook_scope& operator=(const wse_hook_scope&) = delete;
};

static void count_wse_local_deque_spill(void* p) noexcept {
  auto* counter = static_cast<m::size_t*>(p);
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

struct fresh_empty_scan_context {
  atomic_counter paused;
  m::size_t armed = 0;
  m::size_t release = 0;
};

static void pause_once_after_empty_work_scan(void* p) noexcept {
  auto* ctx = static_cast<fresh_empty_scan_context*>(p);
  m::size_t expected = 0;
  if (!m::atomic_compare_exchange_strong(&ctx->armed, &expected, m::size_t{1},
                                         m::memory_order::acq_rel,
                                         m::memory_order::acquire)) {
    return;
  }

  ctx->paused.increment();
  while (m::atomic_load(&ctx->release, m::memory_order::acquire) == 0) {
    sched_yield();
  }
}

struct publish_park_boundary_context {
  m::size_t park_target{};
  m::size_t park_armed{};
  m::size_t park_entered{};
  m::size_t publish_armed{};
  m::size_t publish_entered{};
  m::size_t publish_enabled{1};
  m::size_t release{};
};

static void pause_once_after_park_announcement(void* p,
                                               m::size_t worker) noexcept {
  auto* ctx = static_cast<publish_park_boundary_context*>(p);
  if (worker != ctx->park_target) return;
  m::size_t expected = 0;
  if (!m::atomic_compare_exchange_strong(&ctx->park_armed, &expected,
                                         m::size_t{1}, m::memory_order::acq_rel,
                                         m::memory_order::acquire))
    return;
  m::atomic_store(&ctx->park_entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&ctx->release, m::memory_order::acquire) == 0)
    sched_yield();
}

static void pause_once_after_work_publication(void* p) noexcept {
  auto* ctx = static_cast<publish_park_boundary_context*>(p);
  if (m::atomic_load(&ctx->publish_enabled, m::memory_order::acquire) == 0)
    return;
  m::size_t expected = 0;
  if (!m::atomic_compare_exchange_strong(&ctx->publish_armed, &expected,
                                         m::size_t{1}, m::memory_order::acq_rel,
                                         m::memory_order::acquire))
    return;
  m::atomic_store(&ctx->publish_entered, m::size_t{1},
                  m::memory_order::release);
  while (m::atomic_load(&ctx->release, m::memory_order::acquire) == 0)
    sched_yield();
}

static posted_once_task mark_slot_once(m::size_t* slots, m::size_t idx,
                                       atomic_counter* ran) {
  m::atomic_fetch_add(&slots[idx], m::size_t{1}, m::memory_order::release);
  ran->increment();
  co_return;
}

static posted_once_task publish_local_then_block(
    ogi::work_stealing_executor<>* exec, std::coroutine_handle<> child,
    publish_park_boundary_context* boundary, m::size_t* accepted,
    m::size_t* blocked, m::size_t* release) {
  m::atomic_store(&boundary->publish_enabled, m::size_t{1},
                  m::memory_order::release);
  auto const ok = exec->try_post(child);
  m::atomic_store(accepted, ok ? m::size_t{1} : m::size_t{2},
                  m::memory_order::release);
  m::atomic_store(blocked, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(release, m::memory_order::acquire) == 0) sched_yield();
  co_return;
}

static posted_once_task mark_slot_once_ordered(m::size_t* slots, m::size_t idx,
                                               atomic_counter* ran,
                                               m::size_t* sequence,
                                               m::size_t* order) {
  auto pos =
      m::atomic_fetch_add(sequence, m::size_t{1}, m::memory_order::relaxed);
  m::atomic_store(&order[pos], idx, m::memory_order::release);
  m::atomic_fetch_add(&slots[idx], m::size_t{1}, m::memory_order::release);
  ran->increment();
  co_return;
}

static posted_once_task shutdown_counter_child(atomic_counter* ran) {
  ran->increment();
  co_return;
}

static posted_once_task shutdown_gated_child(atomic_counter* started,
                                             atomic_counter* ran,
                                             m::size_t* release) {
  started->increment();
  while (m::atomic_load(release, m::memory_order::acquire) == 0) {
    sched_yield();
  }
  ran->increment();
  co_return;
}

template <class Executor>
struct shutdown_producer_args {
  Executor* exec;
  atomic_counter* ran;
  atomic_counter* accepted;
  atomic_counter* rejected;
  m::size_t count;
};

template <class Executor>
static void* shutdown_quiescent_producer(void* p) {
  auto* args = static_cast<shutdown_producer_args<Executor>*>(p);
  for (m::size_t i = 0; i < args->count; ++i) {
    auto child = shutdown_counter_child(args->ran);
    if (args->exec->try_post(child.handle)) {
      args->accepted->increment();
    } else {
      child.handle.destroy();
      args->rejected->increment();
    }
  }
  return nullptr;
}

template <class Executor>
struct shutdown_stop_args {
  Executor* exec;
  atomic_counter* started;
  atomic_counter* returned;
  atomic_counter* ran;
  m::size_t expected;
};

template <class Executor>
static void* shutdown_stop_thread(void* p) {
  auto* args = static_cast<shutdown_stop_args<Executor>*>(p);
  args->started->increment();
  args->exec->stop();
  // Immediate postcondition of stop(): all work accepted before the
  // synchronized stopped transition has completed before stop() returns.
  CHECK(args->ran->load() == args->expected);
  args->returned->increment();
  return nullptr;
}

struct shutdown_release_args {
  m::size_t* release;
};

static void* shutdown_release_thread(void* p) {
  auto* args = static_cast<shutdown_release_args*>(p);
  m::atomic_store(args->release, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

template <class Executor>
static void exercise_synchronized_shutdown_quiescence(Executor& exec,
                                                      char const* label) {
  m::size_t const count = ogi::test::slow() ? m::size_t{1024} : m::size_t{128};
  atomic_counter gate_started;
  atomic_counter ran;
  atomic_counter accepted;
  atomic_counter rejected;
  m::size_t release = 0;

  // With a single-worker executor, this accepted handle remains in-flight and
  // keeps all later accepted handles queued when stop() begins.
  auto gate = shutdown_gated_child(&gate_started, &ran, &release);
  if (!exec.try_post(gate.handle)) {
    gate.handle.destroy();
    CHECK(false);
    return;
  }
  CHECK(gate_started.wait_for(1, label));
  CHECK(ran.load() == 0);

  shutdown_producer_args<Executor> args{&exec, &ran, &accepted, &rejected,
                                        count - 1};
  pthread_t producer{};
  int rc = pthread_create(&producer, nullptr,
                          &shutdown_quiescent_producer<Executor>, &args);
  CHECK(rc == 0);
  if (rc != 0) {
    m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
    return;
  }
  CHECK(pthread_join(producer, nullptr) == 0);

  CHECK(accepted.load() == count - 1);
  CHECK(rejected.load() == 0);
  CHECK(ran.load() == 0);

  // Phase-35 shutdown scenario: external producers are quiesced before stop(),
  // but accepted work is deliberately still in-flight/queued.  stop() runs on a
  // separate thread and must not return until a foreign releaser opens the gate
  // and every accepted handle has run.
  atomic_counter stop_started;
  atomic_counter stop_returned;
  shutdown_stop_args<Executor> stop_args{&exec, &stop_started, &stop_returned,
                                         &ran, count};
  pthread_t stopper{};
  rc = pthread_create(&stopper, nullptr, &shutdown_stop_thread<Executor>,
                      &stop_args);
  CHECK(rc == 0);
  if (rc != 0) {
    m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
    return;
  }
  CHECK(stop_started.wait_for(1, label));
#if defined(__SANITIZE_THREAD__)
  usleep(50000);
#else
  usleep(10000);
#endif
  CHECK(stop_returned.load() == 0);

  shutdown_release_args release_args{&release};
  pthread_t releaser{};
  rc = pthread_create(&releaser, nullptr, &shutdown_release_thread,
                      &release_args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(releaser, nullptr) == 0);
  } else {
    m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
  }

  CHECK(pthread_join(stopper, nullptr) == 0);
  CHECK(stop_returned.load() == 1);
  CHECK(ran.load() == count);
  exec.stop();
  CHECK(!exec.try_post(std::noop_coroutine()));
}

static ogi::task<void, ogi::cpu_trait> post_local_growth_batch(
    ogi::work_stealing_executor<>& exec, m::size_t* slots, m::size_t count,
    atomic_counter* ran, atomic_counter* spawned, m::size_t* sequence,
    m::size_t* order) {
  co_await exec.schedule();
  CHECK(exec.running_in_this_thread());
  for (m::size_t i = 0; i < count; ++i) {
    auto child = mark_slot_once_ordered(slots, i, ran, sequence, order);
    exec.post(child.handle);
  }
  spawned->increment();
}

static posted_once_task skew_blocking_child(thread_observation_set* observed,
                                            atomic_counter* blockers_started,
                                            atomic_counter* ran,
                                            m::size_t* release) {
  observed->observe();
  blockers_started->increment();
  while (m::atomic_load(release, m::memory_order::acquire) == 0) {
    sched_yield();
  }
  ran->increment();
  co_return;
}

static posted_once_task skew_counter_child(thread_observation_set* observed,
                                           atomic_counter* ran) {
  observed->observe();
  ran->increment();
  co_return;
}

static ogi::task<void, ogi::cpu_trait> post_skewed_steal_batch(
    ogi::work_stealing_executor<>& exec, thread_observation_set* observed,
    atomic_counter* blockers_started, atomic_counter* ran,
    atomic_counter* spawned, m::size_t* release, m::size_t blockers,
    m::size_t count) {
  co_await exec.schedule();
  CHECK(exec.running_in_this_thread());
  observed->observe();

  // The owner posts all work to its local deque and then stays occupied.  The
  // blocker tasks are oldest in the deque, so thieves see them first and must
  // spread across workers before the batch can complete.
  for (m::size_t i = 0; i < blockers; ++i) {
    auto child = skew_blocking_child(observed, blockers_started, ran, release);
    exec.post(child.handle);
  }
  for (m::size_t i = 0; i < count; ++i) {
    auto child = skew_counter_child(observed, ran);
    exec.post(child.handle);
  }
  spawned->increment();

  while (m::atomic_load(release, m::memory_order::acquire) == 0) {
    sched_yield();
  }
}

static posted_once_task targeted_growth_spawner(
    ogi::work_stealing_executor<>& exec, m::size_t worker_idx,
    m::size_t per_worker, m::size_t* slots, atomic_counter* ran,
    atomic_counter* started, atomic_counter* posted, m::size_t* start_posting,
    m::size_t* release) {
  CHECK(exec.running_in_this_thread());
  started->increment();

  // Hold every worker inside its targeted spawner before any child is posted.
  // Once all spawners are parked here, no worker is available to steal while
  // the owner-only push loops below force each tiny local deque to grow.
  while (m::atomic_load(start_posting, m::memory_order::acquire) == 0) {
    sched_yield();
  }

  auto const base = worker_idx * per_worker;
  for (m::size_t i = 0; i < per_worker; ++i) {
    auto child = mark_slot_once(slots, base + i, ran);
    if (!exec.try_post(child.handle)) {
      child.handle.destroy();
      break;
    }
  }
  posted->increment();

  // Let the main thread start stop() after all grown local-deque work is
  // resident.  Releasing this gate under state_stopping verifies workers do a
  // post-stop scan and drain their grown local deques before exiting.
  while (m::atomic_load(release, m::memory_order::acquire) == 0) {
    sched_yield();
  }
  co_return;
}

static posted_once_task mark_priority_slot_once(m::size_t* slots, m::size_t idx,
                                                m::size_t* priority_counts,
                                                m::size_t priority_idx,
                                                atomic_counter* ran) {
  m::atomic_fetch_add(&slots[idx], m::size_t{1}, m::memory_order::release);
  m::atomic_fetch_add(&priority_counts[priority_idx], m::size_t{1},
                      m::memory_order::release);
  ran->increment();
  co_return;
}

using stress_priority_executor =
    ogi::work_stealing_executor<ogi::compute_trait>;

static ogi::task<void, ogi::compute_trait> post_priority_stress_batch(
    stress_priority_executor& exec, m::size_t per_priority, m::size_t* slots,
    m::size_t* priority_counts, atomic_counter* ran, atomic_counter* spawned) {
  co_await exec.schedule();
  CHECK(exec.running_in_this_thread());

  // Exercise priority-aware local posting with a tiny initial capacity.  The
  // exact cross-worker execution order is intentionally not asserted here; the
  // stress assertion is once-only delivery for every priority lane.
  constexpr ogi::priority_t priorities[] = {15, 7, 0};
  for (m::size_t p = 0; p < 3; ++p) {
    auto const base = p * per_priority;
    for (m::size_t i = 0; i < per_priority; ++i) {
      auto child =
          mark_priority_slot_once(slots, base + i, priority_counts, p, ran);
      exec.post(child.handle, priorities[p]);
    }
  }
  spawned->increment();
}

enum class sync_affinity_mode { default_inline, executor_bound };

static bool run_foreign_thread(void* (*fn)(void*), void* args) {
  pthread_t thread{};
  int rc = pthread_create(&thread, nullptr, fn, args);
  CHECK(rc == 0);
  if (rc != 0) return false;
  CHECK(pthread_join(thread, nullptr) == 0);
  return true;
}

static void verify_sync_affinity(sync_affinity_record& record,
                                 sync_affinity_mode mode,
                                 m::uintptr_t signal_thread_id,
                                 char const* label) {
  CHECK(record.wait_for_resume(label));
  CHECK(m::atomic_load(&record.starts, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.started_on_origin, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&record.start_thread_id, m::memory_order::acquire) != 0);
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.resume_thread_id, m::memory_order::acquire) !=
        0);
  CHECK(signal_thread_id != 0);

  if (mode == sync_affinity_mode::default_inline) {
    // The unbound/default primitives intentionally preserve legacy inline
    // wakeups: a foreign signalling thread may run the waiter immediately.
    CHECK(m::atomic_load(&record.resumed_on_origin, m::memory_order::acquire) ==
          0);
    CHECK(m::atomic_load(&record.resumed_on_bound, m::memory_order::acquire) ==
          0);
    CHECK(m::atomic_load(&record.resume_thread_id, m::memory_order::acquire) ==
          signal_thread_id);
  } else {
    // Bound primitives post to their configured executor, even though this
    // waiter was initially run by the separate origin executor.
    CHECK(m::atomic_load(&record.resumed_on_origin, m::memory_order::acquire) ==
          0);
    CHECK(m::atomic_load(&record.resumed_on_bound, m::memory_order::acquire) ==
          1);
    CHECK(m::atomic_load(&record.resume_thread_id, m::memory_order::acquire) !=
          signal_thread_id);
  }
}

static void run_sync_affinity_event(sync_affinity_mode mode,
                                    char const* label) {
  ogi::work_stealing_executor<> origin{1};
  auto exercise = [&](ogi::async_event& event,
                      ogi::work_stealing_executor<>* bound) {
    atomic_counter suspended;
    sync_affinity_record record;
    auto task = probe_event_affinity(origin, bound, event, &suspended, &record);
    origin.post(task.handle);
    CHECK(suspended.wait_for(1, label));

    m::uintptr_t signal_thread_id = 0;
    foreign_event_set_args args{&event, &signal_thread_id};
    if (!run_foreign_thread(&foreign_event_set, &args)) {
      m::atomic_store(&signal_thread_id, current_thread_id(),
                      m::memory_order::release);
      event.set();
    }
    verify_sync_affinity(
        record, mode,
        m::atomic_load(&signal_thread_id, m::memory_order::acquire), label);
  };

  if (mode == sync_affinity_mode::executor_bound) {
    ogi::work_stealing_executor<> bound{1};
    ogi::async_event event{bound};
    exercise(event, &bound);
  } else {
    ogi::async_event event;
    exercise(event, nullptr);
  }
}

static void run_sync_affinity_mutex(sync_affinity_mode mode,
                                    char const* label) {
  ogi::work_stealing_executor<> origin{1};
  auto exercise = [&](ogi::async_mutex& mutex,
                      ogi::work_stealing_executor<>* bound) {
    auto initial_lock = mutex.lock();
    CHECK(initial_lock.await_ready());

    atomic_counter suspended;
    sync_affinity_record record;
    auto task = probe_mutex_affinity(origin, bound, mutex, &suspended, &record);
    origin.post(task.handle);
    CHECK(suspended.wait_for(1, label));

    m::uintptr_t signal_thread_id = 0;
    foreign_mutex_unlock_args args{&mutex, &signal_thread_id};
    if (!run_foreign_thread(&foreign_mutex_unlock, &args)) {
      m::atomic_store(&signal_thread_id, current_thread_id(),
                      m::memory_order::release);
      mutex.unlock();
    }
    verify_sync_affinity(
        record, mode,
        m::atomic_load(&signal_thread_id, m::memory_order::acquire), label);
  };

  if (mode == sync_affinity_mode::executor_bound) {
    ogi::work_stealing_executor<> bound{1};
    ogi::async_mutex mutex{bound};
    exercise(mutex, &bound);
  } else {
    ogi::async_mutex mutex;
    exercise(mutex, nullptr);
  }
}

static void run_sync_affinity_semaphore(sync_affinity_mode mode,
                                        char const* label) {
  ogi::work_stealing_executor<> origin{1};
  auto exercise = [&](ogi::async_semaphore& semaphore,
                      ogi::work_stealing_executor<>* bound) {
    atomic_counter suspended;
    sync_affinity_record record;
    auto task =
        probe_semaphore_affinity(origin, bound, semaphore, &suspended, &record);
    origin.post(task.handle);
    CHECK(suspended.wait_for(1, label));

    m::uintptr_t signal_thread_id = 0;
    foreign_semaphore_release_args args{&semaphore, &signal_thread_id};
    if (!run_foreign_thread(&foreign_semaphore_release, &args)) {
      m::atomic_store(&signal_thread_id, current_thread_id(),
                      m::memory_order::release);
      semaphore.release();
    }
    verify_sync_affinity(
        record, mode,
        m::atomic_load(&signal_thread_id, m::memory_order::acquire), label);
  };

  if (mode == sync_affinity_mode::executor_bound) {
    ogi::work_stealing_executor<> bound{1};
    ogi::async_semaphore semaphore{0, bound};
    exercise(semaphore, &bound);
  } else {
    ogi::async_semaphore semaphore{0};
    exercise(semaphore, nullptr);
  }
}

static void run_sync_affinity_barrier(sync_affinity_mode mode,
                                      char const* label) {
  ogi::work_stealing_executor<> origin{1};
  auto exercise = [&](ogi::async_barrier& barrier,
                      ogi::work_stealing_executor<>* bound) {
    atomic_counter suspended;
    sync_affinity_record record;
    auto task =
        probe_barrier_affinity(origin, bound, barrier, &suspended, &record);
    origin.post(task.handle);
    CHECK(suspended.wait_for(1, label));

    m::uintptr_t signal_thread_id = 0;
    foreign_barrier_arrive_args args{&barrier, &signal_thread_id};
    if (!run_foreign_thread(&foreign_barrier_arrive, &args)) {
      m::atomic_store(&signal_thread_id, current_thread_id(),
                      m::memory_order::release);
      auto aw = barrier.arrive_and_wait();
      CHECK(!aw.await_suspend(std::noop_coroutine()));
    }
    verify_sync_affinity(
        record, mode,
        m::atomic_load(&signal_thread_id, m::memory_order::acquire), label);
  };

  if (mode == sync_affinity_mode::executor_bound) {
    ogi::work_stealing_executor<> bound{1};
    ogi::async_barrier barrier{2, bound};
    exercise(barrier, &bound);
  } else {
    ogi::async_barrier barrier{2};
    exercise(barrier, nullptr);
  }
}

static void run_sync_affinity_latch(sync_affinity_mode mode,
                                    char const* label) {
  ogi::work_stealing_executor<> origin{1};
  auto exercise = [&](ogi::async_latch& latch,
                      ogi::work_stealing_executor<>* bound) {
    atomic_counter suspended;
    sync_affinity_record record;
    auto task = probe_latch_affinity(origin, bound, latch, &suspended, &record);
    origin.post(task.handle);
    CHECK(suspended.wait_for(1, label));

    m::uintptr_t signal_thread_id = 0;
    foreign_latch_count_down_args args{&latch, &signal_thread_id};
    if (!run_foreign_thread(&foreign_latch_count_down, &args)) {
      m::atomic_store(&signal_thread_id, current_thread_id(),
                      m::memory_order::release);
      latch.count_down();
    }
    verify_sync_affinity(
        record, mode,
        m::atomic_load(&signal_thread_id, m::memory_order::acquire), label);
  };

  if (mode == sync_affinity_mode::executor_bound) {
    ogi::work_stealing_executor<> bound{1};
    ogi::async_latch latch{1, bound};
    exercise(latch, &bound);
  } else {
    ogi::async_latch latch{1};
    exercise(latch, nullptr);
  }
}

static void run_sync_affinity_channel(sync_affinity_mode mode,
                                      char const* label) {
  ogi::work_stealing_executor<> origin{1};
  auto exercise = [&](ogi::owned_channel<int>& channel,
                      ogi::work_stealing_executor<>* bound) {
    atomic_counter suspended;
    sync_affinity_record record;
    int received_value = -1;
    m::size_t closed = 99;
    auto task = probe_channel_receive_affinity(
        origin, bound, channel, &suspended, &record, &received_value, &closed);
    origin.post(task.handle);
    CHECK(suspended.wait_for(1, label));

    m::uintptr_t signal_thread_id = 0;
    foreign_channel_send_args args{&channel, 321, &signal_thread_id};
    if (!run_foreign_thread(&foreign_channel_send, &args)) {
      m::atomic_store(&signal_thread_id, current_thread_id(),
                      m::memory_order::release);
      auto aw = channel.send(321);
      CHECK(!aw.await_suspend(std::noop_coroutine()));
    }
    verify_sync_affinity(
        record, mode,
        m::atomic_load(&signal_thread_id, m::memory_order::acquire), label);
    CHECK(m::atomic_load(&closed, m::memory_order::acquire) == 0);
    CHECK(received_value == 321);
  };

  if (mode == sync_affinity_mode::executor_bound) {
    ogi::work_stealing_executor<> bound{1};
    ogi::owned_channel<int> channel{bound};
    exercise(channel, &bound);
  } else {
    ogi::owned_channel<int> channel;
    exercise(channel, nullptr);
  }
}

static void test_sync_affinity_matrix() {
  struct sync_affinity_case {
    char const* name;
    void (*run)(sync_affinity_mode, char const*);
  };

  sync_affinity_case const cases[] = {
      {"sync_affinity_event", &run_sync_affinity_event},
      {"sync_affinity_mutex", &run_sync_affinity_mutex},
      {"sync_affinity_semaphore", &run_sync_affinity_semaphore},
      {"sync_affinity_barrier", &run_sync_affinity_barrier},
      {"sync_affinity_latch", &run_sync_affinity_latch},
      {"sync_affinity_channel", &run_sync_affinity_channel},
  };

  for (auto const& c : cases) {
    c.run(sync_affinity_mode::default_inline, c.name);
    c.run(sync_affinity_mode::executor_bound, c.name);
  }
}

// ── destruction-contract death tests ──────────────────────────────

static bool child_exits_by_signal(void (*fn)(), char const* label) {
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid < 0) return false;

  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  pid_t got = waitpid(pid, &status, 0);
  CHECK(got == pid);
  if (got != pid) return false;

  if (WIFSIGNALED(status)) return true;
  if (WIFEXITED(status)) {
    fprintf(stderr, "FAIL: %s child exited %d, expected signal\n", label,
            WEXITSTATUS(status));
  } else {
    fprintf(stderr, "FAIL: %s child status 0x%x, expected signal\n", label,
            status);
  }
  return false;
}

static void child_destroy_event_with_waiter() {
  auto* event = new ogi::async_event;
  auto aw = event->wait();
  if (aw.await_ready()) _exit(10);
  if (!aw.await_suspend(std::noop_coroutine())) _exit(11);
  delete event;
}

static void child_destroy_locked_mutex() {
  auto* mutex = new ogi::async_mutex;
  auto owner = mutex->lock();
  if (!owner.await_ready()) _exit(10);
  delete mutex;
}

static void child_destroy_mutex_with_waiter() {
  auto* mutex = new ogi::async_mutex;
  auto owner = mutex->lock();
  if (!owner.await_ready()) _exit(10);
  auto waiter = mutex->lock();
  if (waiter.await_ready()) _exit(11);
  if (!waiter.await_suspend(std::noop_coroutine())) _exit(12);
  delete mutex;
}

static void child_destroy_semaphore_with_waiter() {
  auto* semaphore = new ogi::async_semaphore{0};
  auto aw = semaphore->acquire();
  if (aw.await_ready()) _exit(10);
  if (!aw.await_suspend(std::noop_coroutine())) _exit(11);
  delete semaphore;
}

static void child_destroy_barrier_with_waiter() {
  auto* barrier = new ogi::async_barrier{2};
  auto aw = barrier->arrive_and_wait();
  if (aw.await_ready()) _exit(10);
  if (!aw.await_suspend(std::noop_coroutine())) _exit(11);
  delete barrier;
}

static void child_destroy_latch_with_waiter() {
  auto* latch = new ogi::async_latch{1};
  auto aw = latch->wait();
  if (aw.await_ready()) _exit(10);
  if (!aw.await_suspend(std::noop_coroutine())) _exit(11);
  delete latch;
}

static void test_sync_primitive_destructor_contract_death_tests() {
  struct death_case {
    char const* name;
    void (*run)();
  };

  death_case const cases[] = {
      {"destroy_event_with_waiter", &child_destroy_event_with_waiter},
      {"destroy_locked_mutex", &child_destroy_locked_mutex},
      {"destroy_mutex_with_waiter", &child_destroy_mutex_with_waiter},
      {"destroy_semaphore_with_waiter", &child_destroy_semaphore_with_waiter},
      {"destroy_barrier_with_waiter", &child_destroy_barrier_with_waiter},
      {"destroy_latch_with_waiter", &child_destroy_latch_with_waiter},
  };

  for (auto const& c : cases) CHECK(child_exits_by_signal(c.run, c.name));
}

// ── smoke tests ───────────────────────────────────────────────────

static void test_deque_bounded_full_rejects_without_overwrite() {
  ogi::owned_chase_lev_deque deque{4, 4};
  auto t0 = make_deque_manual_task();
  auto t1 = make_deque_manual_task();
  auto t2 = make_deque_manual_task();
  auto t3 = make_deque_manual_task();
  auto rejected = make_deque_manual_task();

  CHECK(deque.capacity() == 4);
  CHECK(deque.initial_capacity() == 4);
  CHECK(deque.max_capacity() == 4);
  CHECK(deque.try_push(t0.raw()));
  CHECK(deque.try_push(t1.raw()));
  CHECK(deque.try_push(t2.raw()));
  CHECK(deque.try_push(t3.raw()));
  CHECK(!deque.try_push(rejected.raw()));

  CHECK(deque.pop() == t3.raw());
  CHECK(deque.steal() == t0.raw());
  CHECK(deque.steal() == t1.raw());
  CHECK(deque.steal() == t2.raw());
  CHECK(!deque.pop());
  CHECK(!deque.steal());
}

static void test_synchronized_shutdown_producer_quiescence_contract() {
  {
    ogi::work_stealing_executor<> exec{1};
    exercise_synchronized_shutdown_quiescence(exec, "wse_quiescent_stop");
  }
  {
    ogi::thread_pool<> pool{1};
    exercise_synchronized_shutdown_quiescence(pool,
                                              "thread_pool_quiescent_stop");
  }
  {
    ogi::io_thread iot{1};
    exercise_synchronized_shutdown_quiescence(iot, "io_thread_quiescent_stop");
  }
}

static void test_wse_default_local_deque_grows_for_large_local_batch() {
  using exec_type = ogi::work_stealing_executor<>;
  constexpr m::size_t count = exec_type::default_local_deque_capacity + 257;

  auto* slots = static_cast<m::size_t*>(::calloc(count, sizeof(m::size_t)));
  auto* order = static_cast<m::size_t*>(::calloc(count, sizeof(m::size_t)));
  CHECK(slots != nullptr);
  CHECK(order != nullptr);
  if (!slots || !order) {
    ::free(slots);
    ::free(order);
    return;
  }

  atomic_counter ran;
  atomic_counter spawned;
  m::size_t sequence = 0;
  {
    exec_type exec{1};
    CHECK(exec.configured_local_deque_max_capacity() ==
          exec_type::default_local_deque_max_capacity);
    ogi::spawn_detached(exec, [&] {
      return post_local_growth_batch(exec, slots, count, &ran, &spawned,
                                     &sequence, order);
    });

    CHECK(spawned.wait_for(1, "wse_local_growth_spawner"));
    CHECK(ran.wait_for(count, "wse_local_growth_children"));
    CHECK(spawned.load() == 1);
    CHECK(ran.load() == count);
    CHECK(m::atomic_load(&sequence, m::memory_order::acquire) == count);
  }

  m::size_t bad_slots = 0;
  m::size_t bad_order = 0;
  for (m::size_t i = 0; i < count; ++i) {
    auto value = m::atomic_load(&slots[i], m::memory_order::acquire);
    if (value != 1) ++bad_slots;
    auto observed = m::atomic_load(&order[i], m::memory_order::acquire);
    if (observed != count - 1 - i) ++bad_order;
  }
  CHECK(bad_slots == 0);
  CHECK(bad_order == 0);
  ::free(order);
  ::free(slots);
}

static void test_wse_priority_posting_stress() {
  constexpr m::size_t priority_count = 3;
  m::size_t const per_priority =
      ogi::test::slow() ? m::size_t{1024} : m::size_t{96};
  m::size_t const total = per_priority * priority_count;

  auto* slots = static_cast<m::size_t*>(::calloc(total, sizeof(m::size_t)));
  m::size_t priority_counts[priority_count]{};
  CHECK(slots != nullptr);
  if (!slots) return;

  ogi::work_stealing_executor_options options{};
  options.local_deque_capacity = 2;
  options.local_deque_max_capacity =
      stress_priority_executor::default_local_deque_max_capacity;

  atomic_counter ran;
  atomic_counter spawned;
  m::size_t local_spills = 0;
  {
    wse_hook_scope hooks{count_wse_local_deque_spill, nullptr, &local_spills};
    stress_priority_executor exec{4, options};
    ogi::spawn_detached(exec, [&] {
      return post_priority_stress_batch(exec, per_priority, slots,
                                        priority_counts, &ran, &spawned);
    });

    CHECK(spawned.wait_for(1, "wse_priority_stress_spawner"));
    CHECK(ran.wait_for(total, "wse_priority_stress_children"));
    CHECK(spawned.load() == 1);
    CHECK(ran.load() == total);
  }

  CHECK(m::atomic_load(&local_spills, m::memory_order::acquire) == 0);

  m::size_t bad_slots = 0;
  for (m::size_t i = 0; i < total; ++i) {
    if (m::atomic_load(&slots[i], m::memory_order::acquire) != 1) ++bad_slots;
  }
  CHECK(bad_slots == 0);
  for (m::size_t p = 0; p < priority_count; ++p) {
    CHECK(m::atomic_load(&priority_counts[p], m::memory_order::acquire) ==
          per_priority);
  }
  ::free(slots);
}

static void test_wse_tiny_deques_grow_on_every_worker_and_stop_drains() {
  using exec_type = ogi::work_stealing_executor<>;
  using shared_queue_type = ogi::queue<std::coroutine_handle<>, 14>;
  constexpr m::size_t workers = 4;
  m::size_t const minimum_shared_queue_slots =
      exec_type::minimum_shared_queue_capacity() /
      shared_queue_type::slot_bytes;
  m::size_t const base_per_worker = minimum_shared_queue_slots / workers + 8;
  m::size_t const per_worker =
      ogi::test::slow() ? base_per_worker * 4 : base_per_worker;
  m::size_t const total = workers * per_worker;

  auto* slots = static_cast<m::size_t*>(::calloc(total, sizeof(m::size_t)));
  CHECK(slots != nullptr);
  if (!slots) return;

  ogi::work_stealing_executor_options options{};
  options.shared_queue_capacity = exec_type::minimum_shared_queue_capacity();
  options.local_deque_capacity = 2;
  options.local_deque_max_capacity =
      exec_type::default_local_deque_max_capacity;

  atomic_counter ran;
  atomic_counter started;
  atomic_counter posted;
  atomic_counter stop_started;
  atomic_counter stop_returned;
  m::size_t start_posting = 0;
  m::size_t release = 0;
  m::size_t local_spills = 0;

  {
    wse_hook_scope hooks{count_wse_local_deque_spill, nullptr, &local_spills};
    exec_type exec{workers, options};
    for (m::size_t worker = 0; worker < workers; ++worker) {
      auto spawner =
          targeted_growth_spawner(exec, worker, per_worker, slots, &ran,
                                  &started, &posted, &start_posting, &release);
      if (!exec.try_post_to(spawner.handle, worker)) {
        spawner.handle.destroy();
        CHECK(false);
        m::atomic_store(&start_posting, m::size_t{1}, m::memory_order::release);
        m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
        return;
      }
    }

    bool const all_started =
        started.wait_for(workers, "wse_tiny_growth_spawners_started");
    CHECK(all_started);
    if (!all_started) {
      m::atomic_store(&start_posting, m::size_t{1}, m::memory_order::release);
      m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
      return;
    }

    m::atomic_store(&start_posting, m::size_t{1}, m::memory_order::release);
    bool const all_posted =
        posted.wait_for(workers, "wse_tiny_growth_spawners_posted");
    CHECK(all_posted);
    if (!all_posted) {
      m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
      return;
    }
    CHECK(ran.load() == 0);

    shutdown_stop_args<exec_type> stop_args{&exec, &stop_started,
                                            &stop_returned, &ran, total};
    pthread_t stopper{};
    int rc = pthread_create(&stopper, nullptr, &shutdown_stop_thread<exec_type>,
                            &stop_args);
    CHECK(rc == 0);
    if (rc != 0) {
      m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
      return;
    }

    CHECK(stop_started.wait_for(1, "wse_tiny_growth_stop_started"));
#if defined(__SANITIZE_THREAD__)
    usleep(50000);
#else
    usleep(10000);
#endif
    CHECK(stop_returned.load() == 0);

    m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(stopper, nullptr) == 0);
    CHECK(stop_returned.load() == 1);
    CHECK(ran.load() == total);
    CHECK(!exec.try_post(std::noop_coroutine()));
    CHECK(!exec.try_post_to(std::noop_coroutine(), 0));
  }

  CHECK(m::atomic_load(&local_spills, m::memory_order::acquire) == 0);

  m::size_t bad_slots = 0;
  for (m::size_t i = 0; i < total; ++i) {
    if (m::atomic_load(&slots[i], m::memory_order::acquire) != 1) ++bad_slots;
  }
  CHECK(bad_slots == 0);
  ::free(slots);
}

static void test_wse_post_stop_fresh_empty_scan_drains_late_accepted_work() {
  using exec_type = ogi::work_stealing_executor<>;

  fresh_empty_scan_context scan;
  atomic_counter ran;
  atomic_counter accepted;
  atomic_counter rejected;
  atomic_counter stop_started;
  atomic_counter stop_returned;

  {
    wse_hook_scope hooks{nullptr, pause_once_after_empty_work_scan, &scan};
    exec_type exec{1};

    bool const paused = scan.paused.wait_for(1, "wse_fresh_empty_scan_paused");
    CHECK(paused);
    if (!paused) {
      m::atomic_store(&scan.release, m::size_t{1}, m::memory_order::release);
      return;
    }

    shutdown_producer_args<exec_type> producer_args{&exec, &ran, &accepted,
                                                    &rejected, 1};
    pthread_t producer{};
    int rc =
        pthread_create(&producer, nullptr,
                       &shutdown_quiescent_producer<exec_type>, &producer_args);
    CHECK(rc == 0);
    if (rc != 0) {
      m::atomic_store(&scan.release, m::size_t{1}, m::memory_order::release);
      return;
    }
    CHECK(pthread_join(producer, nullptr) == 0);
    CHECK(accepted.load() == 1);
    CHECK(rejected.load() == 0);
    CHECK(ran.load() == 0);

    shutdown_stop_args<exec_type> stop_args{&exec, &stop_started,
                                            &stop_returned, &ran, 1};
    pthread_t stopper{};
    rc = pthread_create(&stopper, nullptr, &shutdown_stop_thread<exec_type>,
                        &stop_args);
    CHECK(rc == 0);
    if (rc != 0) {
      m::atomic_store(&scan.release, m::size_t{1}, m::memory_order::release);
      return;
    }

    CHECK(stop_started.wait_for(1, "wse_fresh_empty_scan_stop_started"));
#if defined(__SANITIZE_THREAD__)
    usleep(50000);
#else
    usleep(10000);
#endif
    CHECK(stop_returned.load() == 0);

    m::atomic_store(&scan.release, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(stopper, nullptr) == 0);
    CHECK(stop_returned.load() == 1);
    CHECK(ran.load() == 1);
    CHECK(!exec.try_post(std::noop_coroutine()));
  }
}

static void test_wse_external_publish_park_boundary() {
  using exec_type = ogi::work_stealing_executor<>;
  publish_park_boundary_context boundary{};
  boundary.park_target = 0;
  atomic_counter ran;
  m::size_t slot = 0;
  m::size_t accepted = 0;

  wse_hook_scope hooks{nullptr, nullptr, &boundary,
                       &pause_once_after_work_publication,
                       &pause_once_after_park_announcement};
  ogi::work_stealing_executor_options options{};
  options.spin_count = 1;
  exec_type exec{1, options};
  bool const parked = wait_until_at_least(&boundary.park_entered, 1,
                                          "wse_publish_park_worker_announced");
  CHECK(parked);
  if (!parked) {
    m::atomic_store(&boundary.release, m::size_t{1}, m::memory_order::release);
    return;
  }

  auto child = mark_slot_once(&slot, 0, &ran);
  m::thread publisher{[&] {
    auto const ok = exec.try_post(child.handle);
    m::atomic_store(&accepted, ok ? m::size_t{1} : m::size_t{2},
                    m::memory_order::release);
  }};
  bool const published = wait_until_at_least(&boundary.publish_entered, 1,
                                             "wse_publish_park_work_published");
  CHECK(published);
  m::atomic_store(&boundary.release, m::size_t{1}, m::memory_order::release);
  publisher.join();
  CHECK(m::atomic_load(&accepted, m::memory_order::acquire) == 1);
  CHECK(ran.wait_for(1, "wse_publish_park_external_work_ran"));
  CHECK(m::atomic_load(&slot, m::memory_order::acquire) == 1);
}

static void test_wse_worker_self_publish_park_boundary() {
  using exec_type = ogi::work_stealing_executor<>;
  publish_park_boundary_context boundary{};
  boundary.park_target = 1;
  boundary.publish_enabled = 0;
  atomic_counter ran;
  m::size_t slot = 0;
  m::size_t accepted = 0;
  m::size_t producer_blocked = 0;
  m::size_t producer_release = 0;

  wse_hook_scope hooks{nullptr, nullptr, &boundary,
                       &pause_once_after_work_publication,
                       &pause_once_after_park_announcement};
  ogi::work_stealing_executor_options options{};
  options.spin_count = 1;
  exec_type exec{2, options};
  bool const parked = wait_until_at_least(&boundary.park_entered, 1,
                                          "wse_self_publish_worker_announced");
  CHECK(parked);
  if (!parked) {
    m::atomic_store(&boundary.release, m::size_t{1}, m::memory_order::release);
    return;
  }

  auto child = mark_slot_once(&slot, 0, &ran);
  auto producer =
      publish_local_then_block(&exec, child.handle, &boundary, &accepted,
                               &producer_blocked, &producer_release);
  auto const producer_posted = exec.try_post_to(producer.handle, 0);
  CHECK(producer_posted);
  if (!producer_posted) {
    producer.handle.destroy();
    child.handle.destroy();
    m::atomic_store(&boundary.release, m::size_t{1}, m::memory_order::release);
    return;
  }

  bool const published = wait_until_at_least(&boundary.publish_entered, 1,
                                             "wse_self_publish_work_published");
  CHECK(published);
  m::atomic_store(&boundary.release, m::size_t{1}, m::memory_order::release);
  CHECK(wait_until_at_least(&producer_blocked, 1,
                            "wse_self_publish_producer_blocked"));
  auto const child_ran = ran.wait_for(1, "wse_self_publish_child_stolen");
  CHECK(child_ran);
  m::atomic_store(&producer_release, m::size_t{1}, m::memory_order::release);
  CHECK(m::atomic_load(&accepted, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&slot, m::memory_order::acquire) == 1);
}

static void test_work_stealing_record_helper() {
  ogi::work_stealing_executor<> exec{2};
  resume_record record;

  ogi::spawn_detached(exec, [&] {
    return record_executor_resume<ogi::cpu_trait>(exec, &record);
  });

  CHECK(record.wait_for_resume("wse_record_helper"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&record.thread_id, m::memory_order::acquire) != 0);
}

static void test_thread_pool_record_helper() {
  ogi::thread_pool<> pool{2};
  resume_record record;

  ogi::spawn_detached(pool, [&] {
    return record_executor_resume<stress_pool_trait>(pool, &record);
  });

  CHECK(record.wait_for_resume("thread_pool_record_helper"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&record.thread_id, m::memory_order::acquire) != 0);
}

static void test_async_event_bound_wakeup_posts_to_wse() {
  ogi::work_stealing_executor<> exec{2};
  ogi::async_event event{exec};
  atomic_counter suspended;
  resume_record record;

  ogi::spawn_detached(exec, [&] {
    return wait_on_bound_event<ogi::cpu_trait>(exec, event, &suspended,
                                               &record);
  });

  CHECK(suspended.wait_for(1, "async_event_bound_suspended"));

  m::uintptr_t setter_thread_id = 0;
  foreign_event_set_args args{&event, &setter_thread_id};
  pthread_t setter{};
  int rc = pthread_create(&setter, nullptr, &foreign_event_set, &args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(setter, nullptr) == 0);
  } else {
    // Keep cleanup safe if the platform cannot create the foreign thread.
    event.set();
  }

  CHECK(record.wait_for_resume("async_event_bound_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&record.thread_id, m::memory_order::acquire) != 0);
  CHECK(m::atomic_load(&setter_thread_id, m::memory_order::acquire) != 0);
}

static void test_async_mutex_bound_wakeup_posts_to_wse() {
  ogi::work_stealing_executor<> exec{2};
  ogi::async_mutex mutex{exec};
  auto initial_lock = mutex.lock();
  CHECK(initial_lock.await_ready());

  atomic_counter suspended;
  resume_record record;

  ogi::spawn_detached(exec, [&] {
    return wait_on_bound_mutex<ogi::cpu_trait>(exec, mutex, &suspended,
                                               &record);
  });

  CHECK(suspended.wait_for(1, "async_mutex_bound_suspended"));

  m::uintptr_t unlock_thread_id = 0;
  foreign_mutex_unlock_args args{&mutex, &unlock_thread_id};
  pthread_t unlocker{};
  int rc = pthread_create(&unlocker, nullptr, &foreign_mutex_unlock, &args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(unlocker, nullptr) == 0);
  } else {
    // Keep cleanup safe if the platform cannot create the foreign thread.
    mutex.unlock();
  }

  CHECK(record.wait_for_resume("async_mutex_bound_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&record.thread_id, m::memory_order::acquire) != 0);
  CHECK(m::atomic_load(&unlock_thread_id, m::memory_order::acquire) != 0);
}

static void test_async_semaphore_bound_wakeup_posts_to_wse() {
  ogi::work_stealing_executor<> exec{2};
  ogi::async_semaphore semaphore{0, exec};
  atomic_counter suspended;
  resume_record record;

  ogi::spawn_detached(exec, [&] {
    return wait_on_bound_semaphore<ogi::cpu_trait>(exec, semaphore, &suspended,
                                                   &record);
  });

  CHECK(suspended.wait_for(1, "async_semaphore_bound_suspended"));

  m::uintptr_t release_thread_id = 0;
  foreign_semaphore_release_args args{&semaphore, &release_thread_id};
  pthread_t releaser{};
  int rc =
      pthread_create(&releaser, nullptr, &foreign_semaphore_release, &args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(releaser, nullptr) == 0);
  } else {
    // Keep cleanup safe if the platform cannot create the foreign thread.
    semaphore.release();
  }

  CHECK(record.wait_for_resume("async_semaphore_bound_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&record.thread_id, m::memory_order::acquire) != 0);
  CHECK(m::atomic_load(&release_thread_id, m::memory_order::acquire) != 0);
}

static void test_async_barrier_bound_wakeup_posts_to_wse() {
  ogi::work_stealing_executor<> exec{2};
  ogi::async_barrier barrier{2, exec};
  atomic_counter suspended;
  resume_record record;

  ogi::spawn_detached(exec, [&] {
    return wait_on_bound_barrier<ogi::cpu_trait>(exec, barrier, &suspended,
                                                 &record);
  });

  CHECK(suspended.wait_for(1, "async_barrier_bound_suspended"));

  m::uintptr_t arrive_thread_id = 0;
  foreign_barrier_arrive_args args{&barrier, &arrive_thread_id};
  pthread_t arriver{};
  int rc = pthread_create(&arriver, nullptr, &foreign_barrier_arrive, &args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(arriver, nullptr) == 0);
  } else {
    // Keep cleanup safe if the platform cannot create the foreign thread.
    auto aw = barrier.arrive_and_wait();
    CHECK(!aw.await_suspend(std::noop_coroutine()));
  }

  CHECK(record.wait_for_resume("async_barrier_bound_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&record.thread_id, m::memory_order::acquire) != 0);
  CHECK(m::atomic_load(&arrive_thread_id, m::memory_order::acquire) != 0);
}

static void fill_channel_buffer(ogi::owned_channel<int>& channel) {
  for (m::size_t i = 0; i < channel.capacity(); ++i) {
    auto aw = channel.send(static_cast<int>(i));
    bool did_suspend = aw.await_suspend(std::noop_coroutine());
    CHECK(!did_suspend);
  }
}

static void test_channel_bound_foreign_send_posts_receiver_to_wse() {
  ogi::work_stealing_executor<> exec{2};
  ogi::owned_channel<int> channel{exec};
  atomic_counter suspended;
  resume_record record;
  int received_value = -1;
  m::size_t closed = 99;

  ogi::spawn_detached(exec, [&] {
    return receive_on_bound_channel<ogi::cpu_trait>(
        exec, channel, &suspended, &record, &received_value, &closed);
  });

  CHECK(suspended.wait_for(1, "channel_bound_receive_suspended"));

  m::uintptr_t send_thread_id = 0;
  foreign_channel_send_args args{&channel, 123, &send_thread_id};
  pthread_t sender{};
  int rc = pthread_create(&sender, nullptr, &foreign_channel_send, &args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(sender, nullptr) == 0);
  } else {
    auto aw = channel.send(123);
    CHECK(!aw.await_suspend(std::noop_coroutine()));
  }

  CHECK(record.wait_for_resume("channel_bound_foreign_send_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&closed, m::memory_order::acquire) == 0);
  CHECK(received_value == 123);
  CHECK(m::atomic_load(&send_thread_id, m::memory_order::acquire) != 0);
}

static void test_channel_bound_foreign_receive_posts_sender_to_wse() {
  ogi::work_stealing_executor<> exec{2};
  ogi::owned_channel<int> channel{exec};
  fill_channel_buffer(channel);

  atomic_counter suspended;
  resume_record record;

  ogi::spawn_detached(exec, [&] {
    return send_on_bound_channel<ogi::cpu_trait>(exec, channel, 777, &suspended,
                                                 &record);
  });

  CHECK(suspended.wait_for(1, "channel_bound_send_suspended"));

  int received_value = -1;
  m::size_t closed = 99;
  m::uintptr_t receive_thread_id = 0;
  foreign_channel_receive_args args{&channel, &received_value, &closed,
                                    &receive_thread_id};
  pthread_t receiver{};
  int rc = pthread_create(&receiver, nullptr, &foreign_channel_receive, &args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(receiver, nullptr) == 0);
  } else {
    auto aw = channel.receive();
    bool did_suspend = aw.await_suspend(std::noop_coroutine());
    CHECK(!did_suspend);
    if (!did_suspend) {
      auto result = aw.await_resume();
      m::atomic_store(&closed, result.closed ? m::size_t{1} : m::size_t{0},
                      m::memory_order::release);
      if (!result.closed) received_value = result.value;
    }
  }

  CHECK(record.wait_for_resume("channel_bound_foreign_receive_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&closed, m::memory_order::acquire) == 0);
  CHECK(received_value == 0);
  CHECK(m::atomic_load(&receive_thread_id, m::memory_order::acquire) != 0);
}

static void test_channel_bound_close_posts_receiver_to_wse() {
  ogi::work_stealing_executor<> exec{2};
  ogi::owned_channel<int> channel{exec};
  atomic_counter suspended;
  resume_record record;
  int received_value = -1;
  m::size_t closed = 0;

  ogi::spawn_detached(exec, [&] {
    return receive_on_bound_channel<ogi::cpu_trait>(
        exec, channel, &suspended, &record, &received_value, &closed);
  });

  CHECK(suspended.wait_for(1, "channel_bound_close_receive_suspended"));

  m::uintptr_t close_thread_id = 0;
  foreign_channel_close_args args{&channel, &close_thread_id};
  pthread_t closer{};
  int rc = pthread_create(&closer, nullptr, &foreign_channel_close, &args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(closer, nullptr) == 0);
  } else {
    channel.close();
  }

  CHECK(record.wait_for_resume("channel_bound_close_receiver_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&closed, m::memory_order::acquire) == 1);
  CHECK(received_value == -1);
  CHECK(m::atomic_load(&close_thread_id, m::memory_order::acquire) != 0);
}

static void test_channel_bound_close_posts_sender_to_wse() {
  ogi::work_stealing_executor<> exec{2};
  ogi::owned_channel<int> channel{exec};
  fill_channel_buffer(channel);

  atomic_counter suspended;
  resume_record record;

  ogi::spawn_detached(exec, [&] {
    return send_on_bound_channel<ogi::cpu_trait>(exec, channel, 888, &suspended,
                                                 &record);
  });

  CHECK(suspended.wait_for(1, "channel_bound_close_send_suspended"));

  m::uintptr_t close_thread_id = 0;
  foreign_channel_close_args args{&channel, &close_thread_id};
  pthread_t closer{};
  int rc = pthread_create(&closer, nullptr, &foreign_channel_close, &args);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(pthread_join(closer, nullptr) == 0);
  } else {
    channel.close();
  }

  CHECK(record.wait_for_resume("channel_bound_close_sender_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&close_thread_id, m::memory_order::acquire) != 0);
}

static void test_channel_destructor_closes_waiting_receiver() {
  ogi::work_stealing_executor<> exec{2};
  atomic_counter suspended;
  resume_record record;
  int received_value = -1;
  m::size_t closed = 0;

  {
    ogi::owned_channel<int> channel{exec};
    ogi::spawn_detached(exec, [&] {
      return receive_on_bound_channel<ogi::cpu_trait>(
          exec, channel, &suspended, &record, &received_value, &closed);
    });
    CHECK(suspended.wait_for(1, "channel_destructor_receive_suspended"));
  }

  CHECK(record.wait_for_resume("channel_destructor_receiver_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
  CHECK(m::atomic_load(&closed, m::memory_order::acquire) == 1);
  CHECK(received_value == -1);
}

static void test_channel_destructor_closes_waiting_sender() {
  ogi::work_stealing_executor<> exec{2};
  atomic_counter suspended;
  resume_record record;

  {
    ogi::owned_channel<int> channel{exec};
    fill_channel_buffer(channel);
    ogi::spawn_detached(exec, [&] {
      return send_on_bound_channel<ogi::cpu_trait>(exec, channel, 999,
                                                   &suspended, &record);
    });
    CHECK(suspended.wait_for(1, "channel_destructor_send_suspended"));
  }

  CHECK(record.wait_for_resume("channel_destructor_sender_resume"));
  CHECK(m::atomic_load(&record.resumes, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&record.running_on_executor, m::memory_order::acquire) ==
        1);
}

static void test_wse_randomized_steal_skew_stress() {
  constexpr m::size_t workers = 4;
  constexpr m::size_t blockers = workers - 1;
  m::size_t const count = ogi::test::slow() ? m::size_t{4096} : m::size_t{512};

  ogi::work_stealing_executor<> exec{workers};
  thread_observation_set observed;
  atomic_counter blockers_started;
  atomic_counter ran;
  atomic_counter spawned;
  m::size_t release = 0;

  ogi::spawn_detached(exec, [&] {
    return post_skewed_steal_batch(exec, &observed, &blockers_started, &ran,
                                   &spawned, &release, blockers, count);
  });

  CHECK(spawned.wait_for(1, "wse_skew_spawner"));
  CHECK(blockers_started.wait_for(blockers, "wse_skew_blockers"));
  CHECK(observed.count() >= workers);

  m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
  CHECK(ran.wait_for(blockers + count, "wse_skew_all_work"));
  CHECK(ran.load() == blockers + count);
  CHECK(observed.count() >= workers);
}

static void test_wse_parked_bitmap_wake_fairness() {
  constexpr m::size_t workers = 4;
  ogi::work_stealing_executor<> exec{workers};
  thread_observation_set observed;
  atomic_counter blockers_started;
  atomic_counter ran;
  m::size_t release = 0;

  // Let the freshly-created idle workers reach the futex park path so the
  // posts below exercise the parked-worker bitmap rather than spin polling.
#if defined(__SANITIZE_THREAD__)
  usleep(100000);
#else
  usleep(20000);
#endif

  for (m::size_t i = 0; i < workers; ++i) {
    auto child =
        skew_blocking_child(&observed, &blockers_started, &ran, &release);
    exec.post(child.handle);
  }

  bool const all_started =
      blockers_started.wait_for(workers, "wse_parked_bitmap_blockers");
  auto const distinct_before_release = observed.count();
  CHECK(all_started);
  CHECK(distinct_before_release >= workers);

  m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
  CHECK(ran.wait_for(workers, "wse_parked_bitmap_release"));
  CHECK(ran.load() == workers);
}

static void test_work_stealing_counter_batch() {
  m::size_t const count = ogi::test::slow() ? m::size_t{2048} : m::size_t{64};
  ogi::work_stealing_executor<> exec{4};
  atomic_counter resumes;

  for (m::size_t i = 0; i < count; ++i) {
    ogi::spawn_detached(exec, [&] {
      return count_executor_resume<ogi::cpu_trait>(exec, &resumes);
    });
  }

  CHECK(resumes.wait_for(count, "wse_counter_batch"));
  CHECK(resumes.load() == count);
}

// ── S11 slow capture/fairness stress ─────────────────────────────

static constexpr m::size_t s11_slow_waiters = 256;
static constexpr m::size_t s11_slow_mutex_tasks = 48;
static constexpr m::size_t s11_slow_mutex_iters = 1024;

static m::size_t triangular_sum(m::size_t n) noexcept {
  return n * (n + 1) / 2;
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_mutex_worker(
    Executor& exec, ogi::async_mutex& mutex, m::size_t* protected_counter,
    m::size_t* progress, m::size_t id, atomic_counter* done) {
  co_await exec.schedule();
  CHECK(exec.running_in_this_thread());

  for (m::size_t i = 0; i < s11_slow_mutex_iters; ++i) {
    co_await mutex.lock();
    CHECK(exec.running_in_this_thread());

    auto value = m::atomic_load(protected_counter, m::memory_order::relaxed);
    m::atomic_store(protected_counter, value + 1, m::memory_order::relaxed);
    for (int spin = 0; spin < 32; ++spin) asm volatile("" : : : "memory");
    mutex.unlock();

    m::atomic_fetch_add(&progress[id], m::size_t{1}, m::memory_order::release);
    if ((i & m::size_t{63}) == 63) co_await exec.schedule();
  }

  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_event_waiter(
    Executor& exec, ogi::async_event& event, atomic_counter* suspended,
    atomic_counter* done) {
  co_await exec.schedule();
  co_await observed_event_wait{event.wait(), suspended};
  CHECK(exec.running_in_this_thread());
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_event_setter(
    Executor& exec, ogi::async_event& event, atomic_counter* done) {
  co_await exec.schedule();
  event.set();
  CHECK(exec.running_in_this_thread());
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_semaphore_waiter(
    Executor& exec, ogi::async_semaphore& semaphore, atomic_counter* suspended,
    atomic_counter* done) {
  co_await exec.schedule();
  co_await observed_semaphore_acquire{semaphore.acquire(), suspended};
  CHECK(exec.running_in_this_thread());
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_semaphore_releaser(
    Executor& exec, ogi::async_semaphore& semaphore, m::size_t count,
    atomic_counter* done) {
  co_await exec.schedule();
  semaphore.release(count);
  CHECK(exec.running_in_this_thread());
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_latch_waiter(
    Executor& exec, ogi::async_latch& latch, atomic_counter* suspended,
    atomic_counter* done) {
  co_await exec.schedule();
  co_await observed_latch_wait{latch.wait(), suspended};
  CHECK(exec.running_in_this_thread());
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_latch_counter(
    Executor& exec, ogi::async_latch& latch, atomic_counter* done) {
  co_await exec.schedule();
  latch.count_down();
  CHECK(exec.running_in_this_thread());
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_channel_receiver(
    Executor& exec, ogi::owned_channel<int>& channel, atomic_counter* suspended,
    atomic_counter* done, m::size_t* sum) {
  co_await exec.schedule();
  auto result = co_await observed_channel_receive{channel, suspended};
  CHECK(exec.running_in_this_thread());
  CHECK(!result.closed);
  if (!result.closed) {
    m::atomic_fetch_add(sum, static_cast<m::size_t>(result.value),
                        m::memory_order::release);
  }
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_channel_sender(
    Executor& exec, ogi::owned_channel<int>& channel, int value,
    atomic_counter* suspended, atomic_counter* done) {
  co_await exec.schedule();
  co_await observed_channel_send{channel, value, suspended};
  CHECK(exec.running_in_this_thread());
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_channel_send_batch(
    Executor& exec, ogi::owned_channel<int>& channel, m::size_t count,
    atomic_counter* done) {
  co_await exec.schedule();
  for (m::size_t i = 0; i < count; ++i) {
    co_await channel.send(static_cast<int>(i + 1));
    CHECK(exec.running_in_this_thread());
  }
  done->increment();
}

template <class Executor>
static ogi::task<void, ogi::cpu_trait> s11_capture_channel_receive_batch(
    Executor& exec, ogi::owned_channel<int>& channel, m::size_t count,
    atomic_counter* done, m::size_t* sum) {
  co_await exec.schedule();
  m::size_t local_sum = 0;
  for (m::size_t i = 0; i < count; ++i) {
    auto result = co_await channel.receive();
    CHECK(exec.running_in_this_thread());
    CHECK(!result.closed);
    if (!result.closed) local_sum += static_cast<m::size_t>(result.value);
  }
  m::atomic_fetch_add(sum, local_sum, m::memory_order::release);
  done->increment();
}

static void s11_fill_channel_one(ogi::owned_channel<int>& channel, int value) {
  auto send = channel.send(value);
  CHECK(!send.await_ready());
  auto did_suspend = send.await_suspend(std::noop_coroutine());
  CHECK(!did_suspend);
  send.await_resume();
}

static void test_s11_capture_mutex_slow_stress() {
  ogi::work_stealing_executor<> exec_a{2};
  ogi::work_stealing_executor<> exec_b{2};
  ogi::async_mutex mutex{ogi::capture_current_executor};
  m::size_t protected_counter = 0;
  auto* progress = static_cast<m::size_t*>(
      ::calloc(s11_slow_mutex_tasks, sizeof(m::size_t)));
  CHECK(progress != nullptr);
  if (!progress) return;

  atomic_counter done;
  for (m::size_t id = 0; id < s11_slow_mutex_tasks; ++id) {
    if ((id & 1) == 0) {
      ogi::spawn_detached(exec_a, [&, id] {
        return s11_capture_mutex_worker(exec_a, mutex, &protected_counter,
                                        progress, id, &done);
      });
    } else {
      ogi::spawn_detached(exec_b, [&, id] {
        return s11_capture_mutex_worker(exec_b, mutex, &protected_counter,
                                        progress, id, &done);
      });
    }
  }

  CHECK(done.wait_for(s11_slow_mutex_tasks, "s11_capture_mutex_done"));
  CHECK(done.load() == s11_slow_mutex_tasks);
  CHECK(m::atomic_load(&protected_counter, m::memory_order::acquire) ==
        s11_slow_mutex_tasks * s11_slow_mutex_iters);
  for (m::size_t id = 0; id < s11_slow_mutex_tasks; ++id) {
    CHECK(m::atomic_load(&progress[id], m::memory_order::acquire) ==
          s11_slow_mutex_iters);
  }
  ::free(progress);
}

static void test_s11_capture_event_slow_stress() {
  ogi::work_stealing_executor<> exec_a{2};
  ogi::work_stealing_executor<> exec_b{2};
  ogi::work_stealing_executor<> exec_c{1};
  ogi::async_event event{ogi::capture_current_executor};
  atomic_counter suspended;
  atomic_counter done;
  atomic_counter signalled;

  for (m::size_t i = 0; i < s11_slow_waiters; ++i) {
    if ((i & 1) == 0) {
      ogi::spawn_detached(exec_a, [&] {
        return s11_capture_event_waiter(exec_a, event, &suspended, &done);
      });
    } else {
      ogi::spawn_detached(exec_b, [&] {
        return s11_capture_event_waiter(exec_b, event, &suspended, &done);
      });
    }
  }

  CHECK(suspended.wait_for(s11_slow_waiters, "s11_event_suspended"));
  ogi::spawn_detached(exec_c, [&] {
    return s11_capture_event_setter(exec_c, event, &signalled);
  });
  CHECK(signalled.wait_for(1, "s11_event_signalled"));
  CHECK(done.wait_for(s11_slow_waiters, "s11_event_done"));
  CHECK(done.load() == s11_slow_waiters);
}

static void test_s11_capture_semaphore_slow_stress() {
  ogi::work_stealing_executor<> exec_a{2};
  ogi::work_stealing_executor<> exec_b{2};
  ogi::work_stealing_executor<> exec_c{1};
  ogi::async_semaphore semaphore{0, ogi::capture_current_executor};
  atomic_counter suspended;
  atomic_counter done;
  atomic_counter released;

  for (m::size_t i = 0; i < s11_slow_waiters; ++i) {
    if ((i & 1) == 0) {
      ogi::spawn_detached(exec_a, [&] {
        return s11_capture_semaphore_waiter(exec_a, semaphore, &suspended,
                                            &done);
      });
    } else {
      ogi::spawn_detached(exec_b, [&] {
        return s11_capture_semaphore_waiter(exec_b, semaphore, &suspended,
                                            &done);
      });
    }
  }

  CHECK(suspended.wait_for(s11_slow_waiters, "s11_semaphore_suspended"));
  ogi::spawn_detached(exec_c, [&] {
    return s11_capture_semaphore_releaser(exec_c, semaphore, s11_slow_waiters,
                                          &released);
  });
  CHECK(released.wait_for(1, "s11_semaphore_released"));
  CHECK(done.wait_for(s11_slow_waiters, "s11_semaphore_done"));
  CHECK(done.load() == s11_slow_waiters);
}

static void test_s11_capture_latch_slow_stress() {
  ogi::work_stealing_executor<> exec_a{2};
  ogi::work_stealing_executor<> exec_b{2};
  ogi::work_stealing_executor<> exec_c{1};
  ogi::async_latch latch{1, ogi::capture_current_executor};
  atomic_counter suspended;
  atomic_counter done;
  atomic_counter counted;

  for (m::size_t i = 0; i < s11_slow_waiters; ++i) {
    if ((i & 1) == 0) {
      ogi::spawn_detached(exec_a, [&] {
        return s11_capture_latch_waiter(exec_a, latch, &suspended, &done);
      });
    } else {
      ogi::spawn_detached(exec_b, [&] {
        return s11_capture_latch_waiter(exec_b, latch, &suspended, &done);
      });
    }
  }

  CHECK(suspended.wait_for(s11_slow_waiters, "s11_latch_suspended"));
  ogi::spawn_detached(exec_c, [&] {
    return s11_capture_latch_counter(exec_c, latch, &counted);
  });
  CHECK(counted.wait_for(1, "s11_latch_counted"));
  CHECK(done.wait_for(s11_slow_waiters, "s11_latch_done"));
  CHECK(done.load() == s11_slow_waiters);
}

static void test_s11_capture_channel_receivers_slow_stress() {
  ogi::work_stealing_executor<> exec_a{2};
  ogi::work_stealing_executor<> exec_b{2};
  ogi::work_stealing_executor<> exec_c{1};
  ogi::owned_channel<int> channel{ogi::capture_current_executor};
  atomic_counter suspended;
  atomic_counter done;
  atomic_counter produced;
  m::size_t sum = 0;

  for (m::size_t i = 0; i < s11_slow_waiters; ++i) {
    if ((i & 1) == 0) {
      ogi::spawn_detached(exec_a, [&] {
        return s11_capture_channel_receiver(exec_a, channel, &suspended, &done,
                                            &sum);
      });
    } else {
      ogi::spawn_detached(exec_b, [&] {
        return s11_capture_channel_receiver(exec_b, channel, &suspended, &done,
                                            &sum);
      });
    }
  }

  CHECK(
      suspended.wait_for(s11_slow_waiters, "s11_channel_receivers_suspended"));
  ogi::spawn_detached(exec_c, [&] {
    return s11_capture_channel_send_batch(exec_c, channel, s11_slow_waiters,
                                          &produced);
  });
  CHECK(produced.wait_for(1, "s11_channel_receivers_produced"));
  CHECK(done.wait_for(s11_slow_waiters, "s11_channel_receivers_done"));
  CHECK(done.load() == s11_slow_waiters);
  CHECK(m::atomic_load(&sum, m::memory_order::acquire) ==
        triangular_sum(s11_slow_waiters));
}

static void test_s11_capture_channel_senders_slow_stress() {
  ogi::work_stealing_executor<> exec_a{2};
  ogi::work_stealing_executor<> exec_b{2};
  ogi::work_stealing_executor<> exec_c{1};
  ogi::owned_channel<int> channel{1, ogi::capture_current_executor};
  s11_fill_channel_one(channel, 1);

  atomic_counter suspended;
  atomic_counter done;
  atomic_counter consumed;
  m::size_t sum = 0;

  for (m::size_t i = 0; i < s11_slow_waiters; ++i) {
    auto value = static_cast<int>(i + 2);
    if ((i & 1) == 0) {
      ogi::spawn_detached(exec_a, [&, value] {
        return s11_capture_channel_sender(exec_a, channel, value, &suspended,
                                          &done);
      });
    } else {
      ogi::spawn_detached(exec_b, [&, value] {
        return s11_capture_channel_sender(exec_b, channel, value, &suspended,
                                          &done);
      });
    }
  }

  CHECK(suspended.wait_for(s11_slow_waiters, "s11_channel_senders_suspended"));
  ogi::spawn_detached(exec_c, [&] {
    return s11_capture_channel_receive_batch(
        exec_c, channel, s11_slow_waiters + 1, &consumed, &sum);
  });
  CHECK(consumed.wait_for(1, "s11_channel_senders_consumed"));
  CHECK(done.wait_for(s11_slow_waiters, "s11_channel_senders_done"));
  CHECK(done.load() == s11_slow_waiters);
  CHECK(m::atomic_load(&sum, m::memory_order::acquire) ==
        triangular_sum(s11_slow_waiters + 1));
}

static void test_s11_capture_slow_stress() {
  test_s11_capture_mutex_slow_stress();
  test_s11_capture_event_slow_stress();
  test_s11_capture_semaphore_slow_stress();
  test_s11_capture_latch_slow_stress();
  test_s11_capture_channel_receivers_slow_stress();
  test_s11_capture_channel_senders_slow_stress();
}

int main(int argc, char** argv) {
  ogi::test::parse_args(argc, argv);

  test_deque_bounded_full_rejects_without_overwrite();
  test_sync_primitive_destructor_contract_death_tests();
  test_wse_default_local_deque_grows_for_large_local_batch();
  test_wse_priority_posting_stress();
  test_wse_tiny_deques_grow_on_every_worker_and_stop_drains();
  test_wse_post_stop_fresh_empty_scan_drains_late_accepted_work();
  test_wse_external_publish_park_boundary();
  test_wse_worker_self_publish_park_boundary();
  test_synchronized_shutdown_producer_quiescence_contract();
  test_work_stealing_record_helper();
  test_thread_pool_record_helper();
  test_async_event_bound_wakeup_posts_to_wse();
  test_async_mutex_bound_wakeup_posts_to_wse();
  test_async_semaphore_bound_wakeup_posts_to_wse();
  test_async_barrier_bound_wakeup_posts_to_wse();
  test_sync_affinity_matrix();
  test_channel_bound_foreign_send_posts_receiver_to_wse();
  test_channel_bound_foreign_receive_posts_sender_to_wse();
  test_channel_bound_close_posts_receiver_to_wse();
  test_channel_bound_close_posts_sender_to_wse();
  test_channel_destructor_closes_waiting_receiver();
  test_channel_destructor_closes_waiting_sender();
  test_wse_randomized_steal_skew_stress();
  test_wse_parked_bitmap_wake_fairness();
  test_work_stealing_counter_batch();
  if (ogi::test::slow()) test_s11_capture_slow_stress();

  return ogi::test::report("test_coro_exec_stress");
}
