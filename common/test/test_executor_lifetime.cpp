#define OGI_CORO_STRAND_TEST_HOOKS 1
#ifdef __FreeBSD__
#define OGI_CORO_REACTOR_TEST_HOOKS 1
#endif

#include <coroutine>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/async_event.hpp>
#ifdef __FreeBSD__
#include <ogi/coro/async_fd.hpp>
#endif
#include <ogi/coro/detail/executor_lifetime.hpp>
#include <ogi/coro/executor_handle.hpp>
#include <ogi/coro/io_thread.hpp>
#ifdef __FreeBSD__
#include <ogi/coro/io_reactor.hpp>
#endif
#include <ogi/coro/parallel_for.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/stop_token.hpp>
#include <ogi/coro/strand.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/test.hpp>
#include <ogi/thread_pool.hpp>

#include "coro_test_owner.hpp"

namespace m = ogi;

// ── small racy-test scaffolding ──────────────────────────────────

static void yield_cpu() noexcept { sched_yield(); }

static m::size_t load_size(m::size_t* p) noexcept {
  return m::atomic_load(p, m::memory_order::acquire);
}

static void wait_until_at_least(m::size_t* p, m::size_t target) noexcept {
  while (load_size(p) < target) yield_cpu();
}

struct atomic_latch {
  m::size_t count;

  explicit atomic_latch(m::size_t initial) noexcept : count{initial} {}

  void count_down() noexcept {
    m::atomic_fetch_sub(&count, m::size_t{1}, m::memory_order::release);
  }

  void wait() noexcept {
    while (m::atomic_load(&count, m::memory_order::acquire) != 0) yield_cpu();
  }
};

struct spin_barrier {
  m::size_t const parties;
  m::size_t arrived = 0;
  m::size_t generation = 0;

  explicit spin_barrier(m::size_t party_count) noexcept
      : parties{party_count} {}

  bool arrive_and_wait() noexcept {
    auto const gen = m::atomic_load(&generation, m::memory_order::acquire);
    auto const n =
        m::atomic_fetch_add(&arrived, m::size_t{1}, m::memory_order::acq_rel) +
        1;
    if (n == parties) {
      m::atomic_store(&arrived, m::size_t{0}, m::memory_order::relaxed);
      m::atomic_fetch_add(&generation, m::size_t{1}, m::memory_order::release);
      return true;
    }
    while (m::atomic_load(&generation, m::memory_order::acquire) == gen)
      yield_cpu();
    return false;
  }
};

// ── manual coroutine handle helper ───────────────────────────────

struct once_counts {
  m::size_t resumed = 0;
  m::size_t destroyed = 0;
  m::size_t accepted = 0;
  m::size_t rejected = 0;
};

struct manual_once_task {
  struct promise_type {
    once_counts* counts = nullptr;

    promise_type() noexcept = default;
    explicit promise_type(once_counts* c) noexcept : counts{c} {}

    manual_once_task get_return_object() noexcept {
      return manual_once_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }

    ~promise_type() noexcept {
      if (counts)
        m::atomic_fetch_add(&counts->destroyed, m::size_t{1},
                            m::memory_order::release);
    }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  handle_type handle{};

  manual_once_task() noexcept = default;
  explicit manual_once_task(handle_type h) noexcept : handle{h} {}

  manual_once_task(manual_once_task&& other) noexcept : handle{other.handle} {
    other.handle = {};
  }

  manual_once_task& operator=(manual_once_task&& other) noexcept {
    if (this != &other) {
      if (handle) handle.destroy();
      handle = other.handle;
      other.handle = {};
    }
    return *this;
  }

  ~manual_once_task() noexcept {
    if (handle) handle.destroy();
  }

  manual_once_task(manual_once_task const&) = delete;
  manual_once_task& operator=(manual_once_task const&) = delete;

  std::coroutine_handle<> raw() const noexcept { return handle; }

  std::coroutine_handle<> release() noexcept {
    auto h = std::coroutine_handle<>{handle};
    handle = {};
    return h;
  }
};

static manual_once_task make_once(once_counts* counts) {
  m::atomic_fetch_add(&counts->resumed, m::size_t{1}, m::memory_order::release);
  co_return;
}

struct raw_pool_task {
  struct promise_type {
    raw_pool_task get_return_object() noexcept {
      return raw_pool_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<> handle{};

  explicit raw_pool_task(std::coroutine_handle<> h) noexcept : handle{h} {}
};

static raw_pool_task pool_blocking_task(m::size_t* started,
                                        m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) yield_cpu();
  co_return;
}

static raw_pool_task pool_self_stop_task(ogi::thread_pool<>* pool) {
  pool->stop();
  co_return;
}

struct counted_owned_task {
  struct promise_type {
    m::executor_ref owner;
    m::size_t* destroyed = nullptr;
    m::size_t* finaled = nullptr;

    promise_type(m::size_t*, m::size_t* destroyed_count,
                 m::size_t* finaled_count, m::size_t*, m::size_t*) noexcept
        : owner{m::detail::current_owner()},
          destroyed{destroyed_count},
          finaled{finaled_count} {}

    counted_owned_task get_return_object() noexcept {
      return counted_owned_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }

    struct final_awaitable {
      bool await_ready() const noexcept { return false; }
      std::coroutine_handle<> await_suspend(
          std::coroutine_handle<promise_type> h) const noexcept {
        auto& promise = h.promise();
        if (promise.finaled)
          m::atomic_fetch_add(promise.finaled, m::size_t{1},
                              m::memory_order::release);
        if (!promise.owner) m::trap();
        promise.owner.enqueue_destroy_from_final_suspend(h);
        return std::noop_coroutine();
      }
      void await_resume() const noexcept {}
    };

    final_awaitable final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }

    ~promise_type() noexcept {
      if (destroyed)
        m::atomic_fetch_add(destroyed, m::size_t{1}, m::memory_order::release);
    }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  handle_type handle{};

  explicit counted_owned_task(handle_type h) noexcept : handle{h} {}
  counted_owned_task(counted_owned_task&& other) noexcept
      : handle{other.handle} {
    other.handle = {};
  }
  counted_owned_task& operator=(counted_owned_task&& other) noexcept {
    if (this != &other) {
      if (handle) handle.destroy();
      handle = other.handle;
      other.handle = {};
    }
    return *this;
  }
  ~counted_owned_task() noexcept {
    if (handle) handle.destroy();
  }

  counted_owned_task(counted_owned_task const&) = delete;
  counted_owned_task& operator=(counted_owned_task const&) = delete;

  std::coroutine_handle<> release() noexcept {
    auto h = std::coroutine_handle<>{handle};
    handle = {};
    return h;
  }
};

static counted_owned_task lifetime_owned_task(m::size_t* ran,
                                              m::size_t* destroyed,
                                              m::size_t* finaled,
                                              m::size_t* started,
                                              m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) yield_cpu();
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return;
}

struct raw_io_task {
  struct promise_type {
    raw_io_task get_return_object() noexcept {
      return raw_io_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<> handle{};

  explicit raw_io_task(std::coroutine_handle<> h) noexcept : handle{h} {}
};

static raw_io_task io_blocking_task(m::size_t* started, m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) yield_cpu();
  co_return;
}

static raw_io_task io_self_stop_task(ogi::io_thread* iot) {
  iot->stop();
  co_return;
}

static m::task<void, m::io_trait> io_run_race_task(
    ogi::io_thread& iot, ogi::thread_pool<>& compute,
    m::size_t* blocking_started, m::size_t* unblock,
    m::size_t* resumed_on_compute, m::size_t* result_ok, m::size_t* done) {
  int const value = co_await iot.run([&] {
    m::atomic_store(blocking_started, m::size_t{1}, m::memory_order::release);
    while (m::atomic_load(unblock, m::memory_order::acquire) == 0) yield_cpu();
    return 17;
  });

  if (compute.running_in_this_thread())
    m::atomic_store(resumed_on_compute, m::size_t{1}, m::memory_order::release);
  if (value == 17)
    m::atomic_store(result_ok, m::size_t{1}, m::memory_order::release);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
  co_return;
}

struct raw_wse_task {
  struct promise_type {
    raw_wse_task get_return_object() noexcept {
      return raw_wse_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<> handle{};

  explicit raw_wse_task(std::coroutine_handle<> h) noexcept : handle{h} {}
};

static raw_wse_task wse_blocking_task(m::size_t* started, m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) yield_cpu();
  co_return;
}

static raw_wse_task wse_self_stop_task(ogi::work_stealing_executor<>* exec) {
  exec->stop();
  co_return;
}

static m::task<void, m::cpu_trait> wse_local_spill_until_full_task(
    ogi::work_stealing_executor<>& exec, once_counts* counts,
    m::size_t max_attempts, m::size_t* accepted, m::size_t* rejected,
    m::size_t* done) {
  co_await exec.schedule();

  for (m::size_t i = 0; i < max_attempts; ++i) {
    auto task = make_once(counts);
    if (exec.try_post(task.raw())) {
      task.release();
      m::atomic_fetch_add(accepted, m::size_t{1}, m::memory_order::release);
    } else {
      m::atomic_fetch_add(rejected, m::size_t{1}, m::memory_order::release);
      break;
    }
  }

  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
  co_return;
}

using lifetime_strand = ogi::strand<ogi::thread_pool<>>;
using shared_lifetime_strand = ogi::strand<ogi::executor_handle>;

static_assert(m::SharedExecutorCore<lifetime_strand>);
static_assert(m::SharedExecutorCore<shared_lifetime_strand>);

struct raw_strand_task {
  struct promise_type {
    raw_strand_task get_return_object() noexcept {
      return raw_strand_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  handle_type handle{};

  raw_strand_task() noexcept = default;
  explicit raw_strand_task(handle_type h) noexcept : handle{h} {}

  raw_strand_task(raw_strand_task&& other) noexcept : handle{other.handle} {
    other.handle = {};
  }

  raw_strand_task& operator=(raw_strand_task&& other) noexcept {
    if (this != &other) {
      if (handle) handle.destroy();
      handle = other.handle;
      other.handle = {};
    }
    return *this;
  }

  ~raw_strand_task() noexcept {
    if (handle) handle.destroy();
  }

  raw_strand_task(raw_strand_task const&) = delete;
  raw_strand_task& operator=(raw_strand_task const&) = delete;

  std::coroutine_handle<> raw() const noexcept { return handle; }

  std::coroutine_handle<> release() noexcept {
    auto h = std::coroutine_handle<>{handle};
    handle = {};
    return h;
  }
};

static raw_strand_task strand_serial_task(m::size_t* active,
                                          m::size_t* violations,
                                          m::size_t* completed) {
  auto const old_active =
      m::atomic_fetch_add(active, m::size_t{1}, m::memory_order::acq_rel);
  if (old_active != 0)
    m::atomic_fetch_add(violations, m::size_t{1}, m::memory_order::release);

  for (m::size_t i = 0; i < 1000; ++i) yield_cpu();

  auto const old_after =
      m::atomic_fetch_sub(active, m::size_t{1}, m::memory_order::acq_rel);
  if (old_after != 1)
    m::atomic_fetch_add(violations, m::size_t{1}, m::memory_order::release);

  m::atomic_fetch_add(completed, m::size_t{1}, m::memory_order::release);
  co_return;
}

static raw_strand_task strand_blocking_task(m::size_t* started,
                                            m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) yield_cpu();
  co_return;
}

static raw_strand_task strand_self_close_task(lifetime_strand* s) {
  s->close();
  co_return;
}

#ifdef __FreeBSD__
struct raw_reactor_task {
  struct promise_type {
    raw_reactor_task get_return_object() noexcept {
      return raw_reactor_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<> handle{};

  explicit raw_reactor_task(std::coroutine_handle<> h) noexcept : handle{h} {}
};

static raw_reactor_task reactor_blocking_task(m::size_t* started,
                                              m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) yield_cpu();
  co_return;
}

static raw_reactor_task reactor_self_stop_task(ogi::io_reactor* reactor) {
  reactor->stop();
  co_return;
}
#endif

// ── producer-thread harness ──────────────────────────────────────

struct producer_args {
  ogi::thread_pool<>* pool = nullptr;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* try_post_until_stopped(void* p) {
  auto* args = static_cast<producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->pool->try_post(task.raw())) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

struct handle_producer_args {
  m::executor_handle handle;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* handle_try_post_until_stopped(void* p) {
  auto* args = static_cast<handle_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->handle.try_post(task.raw())) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

static m::size_t total_attempts(once_counts* counts) noexcept {
  return load_size(&counts->accepted) + load_size(&counts->rejected);
}

struct pool_stop_thread_args {
  ogi::thread_pool<>* pool = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* pool_stop_thread(void* p) {
  auto* args = static_cast<pool_stop_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->pool->stop();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct pool_delete_thread_args {
  ogi::thread_pool<>* pool = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* pool_delete_thread(void* p) {
  auto* args = static_cast<pool_delete_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->pool;
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct enqueue_destroy_once_args {
  ogi::thread_pool<>* pool = nullptr;
  once_counts* counts = nullptr;
  m::size_t* start = nullptr;
  m::size_t* entered = nullptr;
};

static void* enqueue_destroy_once_thread(void* p) {
  auto* args = static_cast<enqueue_destroy_once_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(args->start, m::memory_order::acquire) == 0)
    yield_cpu();

  auto task = make_once(args->counts);
  args->pool->enqueue_destroy(task.release());
  return nullptr;
}

struct io_producer_args {
  ogi::io_thread* iot = nullptr;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* io_try_post_until_stopped(void* p) {
  auto* args = static_cast<io_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->iot->try_post(task.raw())) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

struct io_stop_thread_args {
  ogi::io_thread* iot = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* io_stop_thread(void* p) {
  auto* args = static_cast<io_stop_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->iot->stop();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct io_delete_thread_args {
  ogi::io_thread* iot = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* io_delete_thread(void* p) {
  auto* args = static_cast<io_delete_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->iot;
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct io_enqueue_destroy_once_args {
  ogi::io_thread* iot = nullptr;
  once_counts* counts = nullptr;
  m::size_t* start = nullptr;
  m::size_t* entered = nullptr;
};

static void* io_enqueue_destroy_once_thread(void* p) {
  auto* args = static_cast<io_enqueue_destroy_once_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(args->start, m::memory_order::acquire) == 0)
    yield_cpu();

  auto task = make_once(args->counts);
  args->iot->enqueue_destroy(task.release());
  return nullptr;
}

struct wse_producer_args {
  ogi::work_stealing_executor<>* exec = nullptr;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* wse_try_post_until_stopped(void* p) {
  auto* args = static_cast<wse_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->exec->try_post(task.raw())) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

struct wse_target_producer_args {
  ogi::work_stealing_executor<>* exec = nullptr;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* wse_try_post_to_until_stopped(void* p) {
  auto* args = static_cast<wse_target_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  auto const workers = args->exec->num_workers();
  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->exec->try_post_to(task.raw(), workers ? i % workers : 0)) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

using wse_compute_executor = ogi::work_stealing_executor<ogi::compute_trait>;

struct wse_priority_producer_args {
  wse_compute_executor* exec = nullptr;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* wse_priority_try_post_until_stopped(void* p) {
  auto* args = static_cast<wse_priority_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->exec->try_post(task.raw(), static_cast<ogi::priority_t>(i))) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

struct wse_stop_thread_args {
  ogi::work_stealing_executor<>* exec = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* wse_stop_thread(void* p) {
  auto* args = static_cast<wse_stop_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->exec->stop();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct wse_delete_thread_args {
  ogi::work_stealing_executor<>* exec = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* wse_delete_thread(void* p) {
  auto* args = static_cast<wse_delete_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->exec;
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct wse_typed_target_handle_producer_args {
  ogi::work_stealing_executor<>::handle handle;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* wse_typed_handle_try_post_to_until_stopped(void* p) {
  auto* args = static_cast<wse_typed_target_handle_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  auto const workers = args->handle.num_workers();
  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->handle.try_post_to(task.raw(), workers ? i % workers : 0)) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

struct wse_typed_priority_handle_producer_args {
  wse_compute_executor::handle handle;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* wse_typed_handle_priority_try_post_until_stopped(void* p) {
  auto* args = static_cast<wse_typed_priority_handle_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->handle.try_post(task.raw(), static_cast<ogi::priority_t>(i))) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

struct wse_drain_destroy_thread_args {
  ogi::work_stealing_executor<>* exec = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
  m::size_t* drained = nullptr;
};

static void* wse_drain_destroy_thread(void* p) {
  auto* args = static_cast<wse_drain_destroy_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  auto const n = args->exec->drain_destroy(m::detail::destroy_drain_bound);
  m::atomic_store(args->drained, n, m::memory_order::release);
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct wse_enqueue_destroy_once_args {
  ogi::work_stealing_executor<>* exec = nullptr;
  once_counts* counts = nullptr;
  m::size_t* start = nullptr;
  m::size_t* entered = nullptr;
};

static void* wse_enqueue_destroy_once_thread(void* p) {
  auto* args = static_cast<wse_enqueue_destroy_once_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(args->start, m::memory_order::acquire) == 0)
    yield_cpu();

  auto task = make_once(args->counts);
  args->exec->enqueue_destroy(task.release());
  return nullptr;
}

struct strand_producer_args {
  lifetime_strand* strand = nullptr;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* strand_try_post_until_closed(void* p) {
  auto* args = static_cast<strand_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->strand->try_post(task.raw())) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

struct strand_close_thread_args {
  lifetime_strand* strand = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* strand_close_thread(void* p) {
  auto* args = static_cast<strand_close_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->strand->close();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct strand_delete_thread_args {
  lifetime_strand* strand = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* strand_delete_thread(void* p) {
  auto* args = static_cast<strand_delete_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->strand;
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct shared_strand_close_thread_args {
  shared_lifetime_strand* strand = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* shared_strand_close_thread(void* p) {
  auto* args = static_cast<shared_strand_close_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->strand->close();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct shared_strand_delete_thread_args {
  shared_lifetime_strand* strand = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* shared_strand_delete_thread(void* p) {
  auto* args = static_cast<shared_strand_delete_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->strand;
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

#ifdef __FreeBSD__
struct reactor_producer_args {
  ogi::io_reactor* reactor = nullptr;
  once_counts* counts = nullptr;
  m::size_t* running = nullptr;
  m::size_t* start = nullptr;
  m::size_t* started = nullptr;
  m::size_t max_attempts = 0;
};

static void* reactor_try_post_until_stopped(void* p) {
  auto* args = static_cast<reactor_producer_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  while (m::atomic_load(args->start, m::memory_order::acquire) == 0 &&
         m::atomic_load(args->running, m::memory_order::acquire) != 0)
    yield_cpu();

  for (m::size_t i = 0;
       i < args->max_attempts &&
       m::atomic_load(args->running, m::memory_order::acquire) != 0;
       ++i) {
    auto task = make_once(args->counts);
    if (args->reactor->try_post(task.raw())) {
      task.release();
      m::atomic_fetch_add(&args->counts->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      m::atomic_fetch_add(&args->counts->rejected, m::size_t{1},
                          m::memory_order::release);
    }

    if ((i & m::size_t{63}) == 0) yield_cpu();
  }
  return nullptr;
}

struct reactor_enqueue_destroy_once_args {
  ogi::io_reactor* reactor = nullptr;
  once_counts* counts = nullptr;
  m::size_t* start = nullptr;
  m::size_t* entered = nullptr;
};

static void* reactor_enqueue_destroy_once_thread(void* p) {
  auto* args = static_cast<reactor_enqueue_destroy_once_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(args->start, m::memory_order::acquire) == 0)
    yield_cpu();

  auto task = make_once(args->counts);
  args->reactor->enqueue_destroy(task.release());
  return nullptr;
}

struct reactor_stop_thread_args {
  ogi::io_reactor* reactor = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* reactor_stop_thread(void* p) {
  auto* args = static_cast<reactor_stop_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->reactor->stop();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct reactor_delete_thread_args {
  ogi::io_reactor* reactor = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* reactor_delete_thread(void* p) {
  auto* args = static_cast<reactor_delete_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->reactor;
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct resume_coroutine_args {
  std::coroutine_handle<> handle{};
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* resume_coroutine_thread(void* p) {
  auto* args = static_cast<resume_coroutine_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->handle.resume();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static bool make_nonblocking_pipe_for_lifetime(int fds[2]) noexcept {
  if (::pipe(fds) != 0) return false;
  auto first = ogi::async_file_descriptor::set_nonblocking(fds[0]);
  auto second = ogi::async_file_descriptor::set_nonblocking(fds[1]);
  return static_cast<bool>(first) && static_cast<bool>(second);
}

static m::task<void, m::io_trait> reactor_wait_readable_task(
    ogi::async_file_descriptor* fd) {
  auto result = co_await fd->wait_readable();
  (void)result;
  co_return;
}

static m::task<void, m::io_trait> reactor_wait_writable_task(
    ogi::async_file_descriptor* fd) {
  auto result = co_await fd->wait_writable();
  (void)result;
  co_return;
}

static m::task<void, m::io_trait> reactor_read_some_task(
    ogi::async_file_descriptor* fd, m::byte* buffer) {
  auto result = co_await fd->read_some(ogi::mutable_buffer{buffer, 1});
  (void)result;
  co_return;
}

static m::task<void, m::io_trait> reactor_write_some_task(
    ogi::async_file_descriptor* fd, m::byte const* buffer) {
  auto result = co_await fd->write_some(ogi::const_buffer{buffer, 1});
  (void)result;
  co_return;
}

static void spawn_reactor_wait_readable(ogi::io_reactor& reactor,
                                        m::io_env const& env,
                                        ogi::async_file_descriptor* fd) {
  ogi::spawn_detached(reactor, env,
                      [fd] { return reactor_wait_readable_task(fd); });
}

static m::detail::io_operation_base* pending_read_ref(
    ogi::async_file_descriptor& fd) noexcept {
  auto* state = m::detail::async_fd_test_access::state(fd);
  if (!state) return nullptr;
  return state->add_ref_to_pending_operation(
      m::detail::io_operation_slot_key::read);
}

static bool wait_for_pending_read_registered(
    ogi::io_reactor& reactor, ogi::async_file_descriptor& fd,
    bool require_stop_callback = false) noexcept {
  for (m::size_t i = 0; i < 2000000; ++i) {
    auto* op = pending_read_ref(fd);
    bool ready =
        op != nullptr && op->registered() &&
        (!require_stop_callback || op->stop_callback_installed()) &&
        m::detail::io_reactor_test_access::command_queues_empty(reactor);
    if (op) op->release_ref();
    if (ready) return true;
    yield_cpu();
  }
  return false;
}

static m::size_t pending_read_ref_count_without_test_ref(
    ogi::async_file_descriptor& fd) noexcept {
  auto* op = pending_read_ref(fd);
  if (!op) return ~m::size_t{0};
  auto const with_test_ref = op->ref_count();
  op->release_ref();
  if (with_test_ref == 0) return ~m::size_t{0};
  return with_test_ref - 1;
}
#endif

// ── subprocess death-test helper ─────────────────────────────────

static bool child_exits_by_signal(void (*fn)() noexcept, char const* label) {
  pid_t const pid = fork();
  if (pid < 0) {
    fprintf(stderr, "FAIL: %s fork failed\n", label);
    return false;
  }
  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  pid_t const got = waitpid(pid, &status, 0);
  if (got != pid) {
    fprintf(stderr, "FAIL: %s waitpid failed\n", label);
    return false;
  }
  if (WIFSIGNALED(status)) return true;

  fprintf(stderr, "FAIL: %s child did not die by signal (status=0x%x)\n", label,
          status);
  return false;
}

static bool child_exits_by_signal_or_zero(void (*fn)() noexcept,
                                          char const* label) {
  pid_t const pid = fork();
  if (pid < 0) {
    fprintf(stderr, "FAIL: %s fork failed\n", label);
    return false;
  }
  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  pid_t const got = waitpid(pid, &status, 0);
  if (got != pid) {
    fprintf(stderr, "FAIL: %s waitpid failed\n", label);
    return false;
  }
  if (WIFSIGNALED(status)) return true;
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;

  fprintf(stderr, "FAIL: %s child failed (status=0x%x)\n", label, status);
  return false;
}

static void child_thread_pool_post_after_stop() noexcept {
  ogi::thread_pool<> pool{1};
  pool.stop();
  pool.post(std::noop_coroutine());
}

static void child_thread_pool_enqueue_destroy_after_stop() noexcept {
  ogi::thread_pool<> pool{1};
  pool.stop();
  once_counts counts{};
  auto task = make_once(&counts);
  pool.enqueue_destroy(task.release());
}

static void child_thread_pool_handle_post_after_stop() noexcept {
  ogi::thread_pool<> pool{1};
  auto handle = pool.share();
  pool.stop();
  handle.post(std::noop_coroutine());
}

static void child_thread_pool_handle_enqueue_destroy_after_stop() noexcept {
  ogi::thread_pool<> pool{1};
  auto handle = pool.share();
  pool.stop();
  once_counts counts{};
  auto task = make_once(&counts);
  handle.enqueue_destroy(task.release());
}

static void child_thread_pool_stop_from_worker() noexcept {
  auto* pool = new ogi::thread_pool<>{1};
  auto task = pool_self_stop_task(pool);
  pool->post(task.handle);
  usleep(1000000);
}

static void child_thread_pool_enqueue_destroy_race_stop() noexcept {
  ogi::thread_pool<> pool{1};
  once_counts counts{};
  m::size_t start = 0;
  m::size_t entered = 0;
  enqueue_destroy_once_args args{&pool, &counts, &start, &entered};
  pthread_t thread{};
  if (pthread_create(&thread, nullptr, &enqueue_destroy_once_thread, &args) !=
      0)
    _exit(2);

  wait_until_at_least(&entered, 1);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  pool.stop();
  if (pthread_join(thread, nullptr) != 0) _exit(3);
  if (load_size(&counts.destroyed) != 1) _exit(4);
}

static void child_thread_pool_handle_post_after_owner_destroy() noexcept {
  auto* pool = new ogi::thread_pool<>{1};
  auto handle = pool->share();
  delete pool;
  handle.post(std::noop_coroutine());
}

static void child_io_thread_post_after_stop() noexcept {
  ogi::io_thread iot{1};
  iot.stop();
  iot.post(std::noop_coroutine());
}

static void child_io_thread_enqueue_destroy_after_stop() noexcept {
  ogi::io_thread iot{1};
  iot.stop();
  once_counts counts{};
  auto task = make_once(&counts);
  iot.enqueue_destroy(task.release());
}

static void child_io_thread_handle_post_after_stop() noexcept {
  ogi::io_thread iot{1};
  auto handle = iot.share();
  iot.stop();
  handle.post(std::noop_coroutine());
}

static void child_io_thread_handle_enqueue_destroy_after_stop() noexcept {
  ogi::io_thread iot{1};
  auto handle = iot.share();
  iot.stop();
  once_counts counts{};
  auto task = make_once(&counts);
  handle.enqueue_destroy(task.release());
}

static void child_io_thread_stop_from_worker() noexcept {
  auto* iot = new ogi::io_thread{1};
  auto task = io_self_stop_task(iot);
  iot->post(task.handle);
  usleep(1000000);
}

static void child_io_thread_enqueue_destroy_race_stop() noexcept {
  ogi::io_thread iot{1};
  once_counts counts{};
  m::size_t start = 0;
  m::size_t entered = 0;
  io_enqueue_destroy_once_args args{&iot, &counts, &start, &entered};
  pthread_t thread{};
  if (pthread_create(&thread, nullptr, &io_enqueue_destroy_once_thread,
                     &args) != 0)
    _exit(2);

  wait_until_at_least(&entered, 1);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  iot.stop();
  if (pthread_join(thread, nullptr) != 0) _exit(3);
  if (load_size(&counts.destroyed) != 1) _exit(4);
}

static void child_io_thread_handle_post_after_owner_destroy() noexcept {
  auto* iot = new ogi::io_thread{1};
  auto handle = iot->share();
  delete iot;
  handle.post(std::noop_coroutine());
}

static void child_wse_post_after_stop() noexcept {
  ogi::work_stealing_executor<> exec{1};
  exec.stop();
  exec.post(std::noop_coroutine());
}

static void child_wse_priority_post_after_stop() noexcept {
  wse_compute_executor exec{1};
  exec.stop();
  exec.post(std::noop_coroutine(), 0);
}

static void child_wse_post_to_after_stop() noexcept {
  ogi::work_stealing_executor<> exec{1};
  exec.stop();
  exec.post_to(std::noop_coroutine(), 0);
}

static void child_wse_enqueue_destroy_after_stop() noexcept {
  ogi::work_stealing_executor<> exec{1};
  exec.stop();
  once_counts counts{};
  auto task = make_once(&counts);
  exec.enqueue_destroy(task.release());
}

static void child_wse_handle_post_after_stop() noexcept {
  ogi::work_stealing_executor<> exec{1};
  auto handle = exec.share();
  exec.stop();
  handle.post(std::noop_coroutine());
}

static void child_wse_handle_enqueue_destroy_after_stop() noexcept {
  ogi::work_stealing_executor<> exec{1};
  auto handle = exec.share();
  exec.stop();
  once_counts counts{};
  auto task = make_once(&counts);
  handle.enqueue_destroy(task.release());
}

static void child_wse_stop_from_worker() noexcept {
  auto* exec = new ogi::work_stealing_executor<>{1};
  auto task = wse_self_stop_task(exec);
  exec->post(task.handle);
  usleep(1000000);
}

static void child_wse_enqueue_destroy_race_stop() noexcept {
  ogi::work_stealing_executor<> exec{1};
  once_counts counts{};
  m::size_t start = 0;
  m::size_t entered = 0;
  wse_enqueue_destroy_once_args args{&exec, &counts, &start, &entered};
  pthread_t thread{};
  if (pthread_create(&thread, nullptr, &wse_enqueue_destroy_once_thread,
                     &args) != 0)
    _exit(2);

  wait_until_at_least(&entered, 1);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  exec.stop();
  if (pthread_join(thread, nullptr) != 0) _exit(3);
  if (load_size(&counts.destroyed) != 1) _exit(4);
}

static void child_wse_handle_post_after_owner_destroy() noexcept {
  auto* exec = new ogi::work_stealing_executor<>{1};
  auto handle = exec->share();
  delete exec;
  handle.post(std::noop_coroutine());
}

static void child_wse_typed_priority_post_after_owner_destroy() noexcept {
  auto* exec = new wse_compute_executor{1};
  auto handle = exec->share_typed();
  delete exec;
  handle.post(std::noop_coroutine(), 0);
}

static void child_wse_typed_post_to_after_owner_destroy() noexcept {
  auto* exec = new ogi::work_stealing_executor<>{1};
  auto handle = exec->share_typed();
  delete exec;
  handle.post_to(std::noop_coroutine(), 0);
}

static void child_strand_post_after_close() noexcept {
  ogi::thread_pool<> pool{1};
  shared_lifetime_strand s{pool.share()};
  s.close();
  s.post(std::noop_coroutine());
}

static void child_strand_enqueue_destroy_after_close() noexcept {
  ogi::thread_pool<> pool{1};
  shared_lifetime_strand s{pool.share()};
  s.close();
  once_counts counts{};
  auto task = make_once(&counts);
  s.enqueue_destroy(task.release());
}

static void child_strand_handle_post_after_close() noexcept {
  ogi::thread_pool<> pool{1};
  shared_lifetime_strand s{pool.share()};
  auto handle = s.share();
  s.close();
  handle.post(std::noop_coroutine());
}

static void child_strand_handle_enqueue_destroy_after_close() noexcept {
  ogi::thread_pool<> pool{1};
  shared_lifetime_strand s{pool.share()};
  auto handle = s.share();
  s.close();
  once_counts counts{};
  auto task = make_once(&counts);
  handle.enqueue_destroy(task.release());
}

static void child_strand_close_from_drain() noexcept {
  auto* pool = new ogi::thread_pool<>{1};
  auto* s = new lifetime_strand{*pool};
  auto task = strand_self_close_task(s);
  s->post(task.release());
  usleep(1000000);
}

static void child_strand_handle_post_after_owner_destroy() noexcept {
  auto* pool = new ogi::thread_pool<>{1};
  auto* s = new shared_lifetime_strand{pool->share()};
  auto handle = s->share();
  delete s;
  handle.post(std::noop_coroutine());
}

static void child_strand_owned_base_stopped_before_post() noexcept {
  ogi::thread_pool<> pool{1};
  shared_lifetime_strand s{pool.share()};
  pool.stop();
  s.post(std::noop_coroutine());
}

#ifdef __FreeBSD__
static void child_reactor_post_after_stop() noexcept {
  ogi::io_reactor reactor{};
  reactor.stop();
  reactor.post(std::noop_coroutine());
}

static void child_reactor_enqueue_destroy_after_stop() noexcept {
  ogi::io_reactor reactor{};
  reactor.stop();
  once_counts counts{};
  auto task = make_once(&counts);
  reactor.enqueue_destroy(task.release());
}

static void child_reactor_handle_post_after_stop() noexcept {
  ogi::io_reactor reactor{};
  auto handle = reactor.share();
  reactor.stop();
  handle.post(std::noop_coroutine());
}

static void child_reactor_handle_enqueue_destroy_after_stop() noexcept {
  ogi::io_reactor reactor{};
  auto handle = reactor.share();
  reactor.stop();
  once_counts counts{};
  auto task = make_once(&counts);
  handle.enqueue_destroy(task.release());
}

static void child_reactor_stop_from_reactor_thread() noexcept {
  auto* reactor = new ogi::io_reactor{};
  auto task = reactor_self_stop_task(reactor);
  reactor->post(task.handle);
  usleep(1000000);
}

static void child_reactor_handle_post_after_owner_destroy() noexcept {
  auto* reactor = new ogi::io_reactor{};
  auto handle = reactor->share();
  delete reactor;
  handle.post(std::noop_coroutine());
}

static void child_reactor_descriptor_start_after_owner_destroy() noexcept {
  int fds[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(fds)) _exit(2);

  auto* reactor = new ogi::io_reactor{};
  auto* fd = new ogi::async_file_descriptor{*reactor, fds[0],
                                            ogi::async_fd_ownership::borrowed};
  delete reactor;

  auto task = reactor_wait_readable_task(fd);
  auto h = task.release();
  h.resume();
  _exit(10);
}

static void child_reactor_enqueue_destroy_race_stop() noexcept {
  ogi::io_reactor reactor{};
  once_counts counts{};
  m::size_t start = 0;
  m::size_t entered = 0;
  reactor_enqueue_destroy_once_args args{&reactor, &counts, &start, &entered};
  pthread_t thread{};
  if (pthread_create(&thread, nullptr, &reactor_enqueue_destroy_once_thread,
                     &args) != 0)
    _exit(2);

  wait_until_at_least(&entered, 1);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  reactor.stop();
  if (pthread_join(thread, nullptr) != 0) _exit(3);
  if (load_size(&counts.destroyed) != 1) _exit(4);
}

static void child_reactor_wait_readable_after_stop() noexcept {
  int fds[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(fds)) _exit(2);
  ogi::io_reactor reactor{};
  ogi::async_file_descriptor fd{reactor, fds[0],
                                ogi::async_fd_ownership::borrowed};
  reactor.stop();
  auto task = reactor_wait_readable_task(&fd);
  auto h = task.release();
  h.resume();
  _exit(10);
}

static void child_reactor_wait_writable_after_stop() noexcept {
  int fds[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(fds)) _exit(2);
  ogi::io_reactor reactor{};
  ogi::async_file_descriptor fd{reactor, fds[1],
                                ogi::async_fd_ownership::borrowed};
  reactor.stop();
  auto task = reactor_wait_writable_task(&fd);
  auto h = task.release();
  h.resume();
  _exit(10);
}

static void child_reactor_read_some_after_stop() noexcept {
  int fds[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(fds)) _exit(2);
  m::byte buffer{};
  ogi::io_reactor reactor{};
  ogi::async_file_descriptor fd{reactor, fds[0],
                                ogi::async_fd_ownership::borrowed};
  reactor.stop();
  auto task = reactor_read_some_task(&fd, &buffer);
  auto h = task.release();
  h.resume();
  _exit(10);
}

static void child_reactor_write_some_after_stop() noexcept {
  int fds[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(fds)) _exit(2);
  m::byte const buffer{};
  ogi::io_reactor reactor{};
  ogi::async_file_descriptor fd{reactor, fds[1],
                                ogi::async_fd_ownership::borrowed};
  reactor.stop();
  auto task = reactor_write_some_task(&fd, &buffer);
  auto h = task.release();
  h.resume();
  _exit(10);
}

static void child_reactor_io_start_gate_waits_before_live_check() noexcept {
  int fds[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(fds)) _exit(2);

  ogi::io_reactor reactor{};
  ogi::async_file_descriptor fd{reactor, fds[0],
                                ogi::async_fd_ownership::borrowed};

  m::detail::async_fd_start_gate_pause_hook hook{};
  hook.fd = fds[0];
  hook.filter = EVFILT_READ;
  m::atomic_store(&m::detail::async_fd_start_gate_pause_hook_ptr, &hook,
                  m::memory_order::release);

  auto task = reactor_wait_readable_task(&fd);
  auto h = std::coroutine_handle<>{task.release()};
  m::size_t resume_entered = 0;
  m::size_t resume_returned = 0;
  resume_coroutine_args resume_args{h, &resume_entered, &resume_returned};
  pthread_t resume_thread{};
  if (pthread_create(&resume_thread, nullptr, &resume_coroutine_thread,
                     &resume_args) != 0)
    _exit(3);

  wait_until_at_least(&resume_entered, 1);
  wait_until_at_least(&hook.entered, 1);
  if (m::detail::io_reactor_test_access::live_io_operations(reactor) != 0)
    _exit(4);
  if (m::detail::io_reactor_test_access::active_fd_filter_count(reactor) != 0)
    _exit(5);
  if (m::detail::io_reactor_test_access::operation_submit_gate_active_count(
          reactor) != 1)
    _exit(6);

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  reactor_stop_thread_args stop_args{&reactor, &stop_entered, &stop_returned};
  pthread_t stopper{};
  if (pthread_create(&stopper, nullptr, &reactor_stop_thread, &stop_args) != 0)
    _exit(7);

  wait_until_at_least(&stop_entered, 1);
  while (
      !m::detail::io_reactor_test_access::operation_submit_gate_closed(reactor))
    yield_cpu();
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  if (load_size(&stop_returned) != 0) _exit(8);
  if (m::detail::io_reactor_test_access::live_io_operations(reactor) != 0)
    _exit(9);
  if (m::detail::io_reactor_test_access::active_fd_filter_count(reactor) != 0)
    _exit(10);
  if (m::detail::io_reactor_test_access::operation_submit_gate_active_count(
          reactor) != 1)
    _exit(11);

  m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);

  // The accepted wait becomes a live pending operation after the permit is
  // released, so the stopper must report the existing live-operation
  // precondition violation.  If it does not trap promptly, fail the child.
  for (m::size_t i = 0; i < 200000; ++i) yield_cpu();
  _exit(12);
}

static void child_reactor_descriptor_cancel_after_gate_close() noexcept {
  int first_pipe[2] = {-1, -1};
  int pause_pipe[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(first_pipe)) _exit(2);
  if (!make_nonblocking_pipe_for_lifetime(pause_pipe)) _exit(3);

  ogi::io_reactor reactor{};
  ogi::async_file_descriptor first_fd{reactor, first_pipe[0],
                                      ogi::async_fd_ownership::borrowed};
  ogi::async_file_descriptor pause_fd{reactor, pause_pipe[0],
                                      ogi::async_fd_ownership::borrowed};
  m::io_env env{m::executor_ref{reactor}, m::executor_ref{}, {}, nullptr};

  spawn_reactor_wait_readable(reactor, env, &first_fd);
  if (!wait_for_pending_read_registered(reactor, first_fd)) _exit(4);
  auto const baseline = pending_read_ref_count_without_test_ref(first_fd);
  if (baseline == ~m::size_t{0}) _exit(5);

  m::detail::async_fd_start_gate_pause_hook hook{};
  hook.fd = pause_pipe[0];
  hook.filter = EVFILT_READ;
  m::atomic_store(&m::detail::async_fd_start_gate_pause_hook_ptr, &hook,
                  m::memory_order::release);
  spawn_reactor_wait_readable(reactor, env, &pause_fd);
  wait_until_at_least(&hook.entered, 1);
  if (m::detail::io_reactor_test_access::operation_submit_gate_active_count(
          reactor) != 1)
    _exit(6);

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  reactor_stop_thread_args stop_args{&reactor, &stop_entered, &stop_returned};
  pthread_t stopper{};
  if (pthread_create(&stopper, nullptr, &reactor_stop_thread, &stop_args) != 0)
    _exit(7);

  wait_until_at_least(&stop_entered, 1);
  while (
      !m::detail::io_reactor_test_access::operation_submit_gate_closed(reactor))
    yield_cpu();
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  if (load_size(&stop_returned) != 0) _exit(8);

  for (m::size_t i = 0; i < 16; ++i) {
    if (first_fd.cancel_read()) _exit(9);
    if (!m::detail::io_reactor_test_access::command_queues_empty(reactor))
      _exit(10);
    if (pending_read_ref_count_without_test_ref(first_fd) != baseline)
      _exit(11);
  }

  m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < 200000; ++i) yield_cpu();
  _exit(12);
}

static void child_reactor_descriptor_cancel_setup_after_gate_close() noexcept {
  int fds[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(fds)) _exit(2);

  ogi::io_reactor reactor{};
  ogi::async_file_descriptor fd{reactor, fds[0],
                                ogi::async_fd_ownership::borrowed};
  m::io_env env{m::executor_ref{reactor}, m::executor_ref{}, {}, nullptr};

  m::detail::async_fd_setup_pause_hook hook{};
  hook.fd = fds[0];
  hook.filter = EVFILT_READ;
  m::atomic_store(&m::detail::async_fd_setup_pause_hook_ptr, &hook,
                  m::memory_order::release);
  spawn_reactor_wait_readable(reactor, env, &fd);
  wait_until_at_least(&hook.entered, 1);
  auto const baseline = pending_read_ref_count_without_test_ref(fd);
  if (baseline == ~m::size_t{0}) _exit(3);
  if (m::detail::io_reactor_test_access::operation_submit_gate_active_count(
          reactor) != 1)
    _exit(4);

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  reactor_stop_thread_args stop_args{&reactor, &stop_entered, &stop_returned};
  pthread_t stopper{};
  if (pthread_create(&stopper, nullptr, &reactor_stop_thread, &stop_args) != 0)
    _exit(5);

  wait_until_at_least(&stop_entered, 1);
  while (
      !m::detail::io_reactor_test_access::operation_submit_gate_closed(reactor))
    yield_cpu();
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  if (load_size(&stop_returned) != 0) _exit(6);

  for (m::size_t i = 0; i < 16; ++i) {
    if (fd.cancel_read()) _exit(7);
    if (!m::detail::io_reactor_test_access::command_queues_empty(reactor))
      _exit(8);
    if (pending_read_ref_count_without_test_ref(fd) != baseline) _exit(9);
  }

  m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < 200000; ++i) yield_cpu();
  _exit(10);
}

static void child_reactor_stop_callback_after_gate_close() noexcept {
  int first_pipe[2] = {-1, -1};
  int pause_pipe[2] = {-1, -1};
  if (!make_nonblocking_pipe_for_lifetime(first_pipe)) _exit(2);
  if (!make_nonblocking_pipe_for_lifetime(pause_pipe)) _exit(3);

  ogi::io_reactor reactor{};
  ogi::async_file_descriptor first_fd{reactor, first_pipe[0],
                                      ogi::async_fd_ownership::borrowed};
  ogi::async_file_descriptor pause_fd{reactor, pause_pipe[0],
                                      ogi::async_fd_ownership::borrowed};
  ogi::stop_source stop_source{};
  m::io_env cancel_env{m::executor_ref{reactor}, m::executor_ref{},
                       stop_source.get_token(), nullptr};
  m::io_env pause_env{m::executor_ref{reactor}, m::executor_ref{}, {}, nullptr};

  spawn_reactor_wait_readable(reactor, cancel_env, &first_fd);
  if (!wait_for_pending_read_registered(reactor, first_fd, true)) _exit(4);
  auto const baseline = pending_read_ref_count_without_test_ref(first_fd);
  if (baseline == ~m::size_t{0}) _exit(5);

  m::detail::async_fd_start_gate_pause_hook hook{};
  hook.fd = pause_pipe[0];
  hook.filter = EVFILT_READ;
  m::atomic_store(&m::detail::async_fd_start_gate_pause_hook_ptr, &hook,
                  m::memory_order::release);
  spawn_reactor_wait_readable(reactor, pause_env, &pause_fd);
  wait_until_at_least(&hook.entered, 1);
  if (m::detail::io_reactor_test_access::operation_submit_gate_active_count(
          reactor) != 1)
    _exit(6);

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  reactor_stop_thread_args stop_args{&reactor, &stop_entered, &stop_returned};
  pthread_t stopper{};
  if (pthread_create(&stopper, nullptr, &reactor_stop_thread, &stop_args) != 0)
    _exit(7);

  wait_until_at_least(&stop_entered, 1);
  while (
      !m::detail::io_reactor_test_access::operation_submit_gate_closed(reactor))
    yield_cpu();
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  if (load_size(&stop_returned) != 0) _exit(8);

  if (!stop_source.request_stop()) _exit(9);
  if (!m::detail::io_reactor_test_access::command_queues_empty(reactor))
    _exit(10);
  if (pending_read_ref_count_without_test_ref(first_fd) != baseline) _exit(11);
  if (stop_source.request_stop()) _exit(12);
  if (!m::detail::io_reactor_test_access::command_queues_empty(reactor))
    _exit(13);
  if (pending_read_ref_count_without_test_ref(first_fd) != baseline) _exit(14);

  m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < 200000; ++i) yield_cpu();
  _exit(15);
}
#endif

// ── tests ────────────────────────────────────────────────────────

static void test_manual_once_task_smoke() {
  once_counts counts{};

  {
    auto task = make_once(&counts);
    CHECK(load_size(&counts.resumed) == 0);
    CHECK(load_size(&counts.destroyed) == 0);
    auto h = task.release();
    h.resume();
  }

  CHECK(load_size(&counts.resumed) == 1);
  CHECK(load_size(&counts.destroyed) == 1);

  {
    auto task = make_once(&counts);
    (void)task;
  }

  CHECK(load_size(&counts.resumed) == 1);
  CHECK(load_size(&counts.destroyed) == 2);
  printf("PASS: manual_once_task_smoke\n");
}

struct barrier_thread_args {
  spin_barrier* barrier = nullptr;
  m::size_t* before = nullptr;
  m::size_t* after = nullptr;
  m::size_t* serial = nullptr;
};

static void* barrier_thread(void* p) {
  auto* args = static_cast<barrier_thread_args*>(p);
  m::atomic_fetch_add(args->before, m::size_t{1}, m::memory_order::release);
  if (args->barrier->arrive_and_wait())
    m::atomic_fetch_add(args->serial, m::size_t{1}, m::memory_order::release);
  m::atomic_fetch_add(args->after, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static void test_barrier_and_latch_smoke() {
  {
    spin_barrier barrier{2};
    m::size_t before = 0;
    m::size_t after = 0;
    m::size_t serial = 0;
    barrier_thread_args args{&barrier, &before, &after, &serial};

    pthread_t t{};
    int const rc = pthread_create(&t, nullptr, &barrier_thread, &args);
    CHECK(rc == 0);
    if (rc == 0) {
      wait_until_at_least(&before, 1);
      CHECK(load_size(&after) == 0);
      if (barrier.arrive_and_wait())
        m::atomic_fetch_add(&serial, m::size_t{1}, m::memory_order::release);
      CHECK(pthread_join(t, nullptr) == 0);
      CHECK(load_size(&after) == 1);
      CHECK(load_size(&serial) == 1);
    }
  }

  {
    atomic_latch latch{1};
    m::size_t done = 0;
    struct latch_args {
      atomic_latch* latch;
      m::size_t* done;
    } args{&latch, &done};

    auto worker = [](void* p) -> void* {
      auto* a = static_cast<latch_args*>(p);
      a->latch->count_down();
      m::atomic_store(a->done, m::size_t{1}, m::memory_order::release);
      return nullptr;
    };

    pthread_t t{};
    int const rc = pthread_create(&t, nullptr, worker, &args);
    CHECK(rc == 0);
    if (rc == 0) {
      latch.wait();
      CHECK(pthread_join(t, nullptr) == 0);
      CHECK(load_size(&done) == 1);
    }
  }

  printf("PASS: barrier_and_latch_smoke\n");
}

static void run_producer_harness_smoke(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{4} : m::size_t{2};
  m::size_t const target = slow ? m::size_t{2048} : m::size_t{128};
  m::size_t const max_attempts = slow ? m::size_t{65536} : m::size_t{4096};

  CHECK(producer_count <= max_producers);

  ogi::thread_pool<> pool{2};
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;

  pthread_t threads[max_producers]{};
  producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] =
        producer_args{&pool, &counts, &running, &start, &started, max_attempts};
    int const rc =
        pthread_create(&threads[i], nullptr, &try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    pool.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);

  while (total_attempts(&counts) < target) yield_cpu();

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  // Smoke-only harness: producers are joined here; the D4 tests below exercise
  // actual try_post()/stop() races while the pool object lifetime is held.
  pool.stop();

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= target);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: producer_harness_smoke%s\n", slow ? "_slow" : "");
}

static void test_thread_pool_try_post_races_stop(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = slow ? m::size_t{131072} : m::size_t{8192};

  CHECK(producer_count <= max_producers);

  ogi::thread_pool<> pool{2};
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] =
        producer_args{&pool, &counts, &running, &start, &started, max_attempts};
    int const rc =
        pthread_create(&threads[i], nullptr, &try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    pool.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  pool.stop();
  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!pool.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: thread_pool_try_post_races_stop%s\n", slow ? "_slow" : "");
}

static void test_thread_pool_concurrent_stop_waits_for_join() {
  static constexpr m::size_t nstoppers = 4;

  ogi::thread_pool<> pool{1};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = pool_blocking_task(&blocker_started, &unblock);
  if (!pool.try_post(blocker.handle)) {
    CHECK(false);
    blocker.handle.destroy();
    pool.stop();
    return;
  }
  wait_until_at_least(&blocker_started, 1);

  m::size_t entered = 0;
  m::size_t returned = 0;
  pthread_t threads[nstoppers]{};
  pool_stop_thread_args args{&pool, &entered, &returned};
  m::size_t created = 0;
  for (m::size_t i = 0; i < nstoppers; ++i) {
    int const rc =
        pthread_create(&threads[i], nullptr, &pool_stop_thread, &args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  wait_until_at_least(&entered, created);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);
  CHECK(load_size(&returned) == created);
  CHECK(!pool.try_post(std::noop_coroutine()));

  printf("PASS: thread_pool_concurrent_stop_waits_for_join\n");
}

static void test_thread_pool_enqueue_destroy_stop_paths() {
  {
    ogi::thread_pool<> pool{1};
    once_counts counts{};
    auto task = make_once(&counts);
    pool.enqueue_destroy(task.release());
    pool.stop();
    CHECK(load_size(&counts.destroyed) == 1);
  }

  CHECK(child_exits_by_signal_or_zero(
      &child_thread_pool_enqueue_destroy_race_stop,
      "thread_pool enqueue_destroy race stop"));

  printf("PASS: thread_pool_enqueue_destroy_stop_paths\n");
}

static void test_post_after_stop_death_helper() {
  CHECK(child_exits_by_signal(&child_thread_pool_post_after_stop,
                              "thread_pool post after stop"));
  CHECK(child_exits_by_signal(&child_thread_pool_enqueue_destroy_after_stop,
                              "thread_pool enqueue_destroy after stop"));
  CHECK(child_exits_by_signal(&child_thread_pool_stop_from_worker,
                              "thread_pool stop from worker"));
  printf("PASS: post_after_stop_death_helper\n");
}

static void test_thread_pool_handle_producers_race_owner_destroy(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  auto* pool = new ogi::thread_pool<>{2};
  auto handle = pool->share();
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = handle_producer_args{handle, &counts,  &running,
                                   &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &handle_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete pool;
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  pool_delete_thread_args delete_args{pool, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &pool_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    for (m::size_t i = 0; i < producer_count; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete pool;
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);

  for (m::size_t i = 0; i < 100000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();

  printf("PASS: thread_pool_handle_producers_race_owner_destroy%s\n",
         slow ? "_slow" : "");
}

static void test_thread_pool_lifetime_aware_task_final_suspend_owner_destroy() {
  auto* pool = new ogi::thread_pool<>{1};
  auto handle = pool->share();

  m::size_t ran = 0;
  m::size_t destroyed = 0;
  m::size_t finaled = 0;
  m::size_t started = 0;
  m::size_t unblock = 0;

  m::spawn_detached(handle, [&]() {
    return lifetime_owned_task(&ran, &destroyed, &finaled, &started, &unblock);
  });
  wait_until_at_least(&started, 1);

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  pool_delete_thread_args delete_args{pool, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &pool_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    handle.stop();
    delete pool;
    handle.reset();
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&delete_returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);
  CHECK(load_size(&ran) == 1);
  CHECK(load_size(&finaled) == 1);
  CHECK(load_size(&destroyed) == 1);
  CHECK(!handle.try_post(std::noop_coroutine()));

  handle.reset();

  printf("PASS: thread_pool_lifetime_aware_task_final_suspend_owner_destroy\n");
}

static void test_io_thread_try_post_races_stop(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = slow ? m::size_t{131072} : m::size_t{8192};

  CHECK(producer_count <= max_producers);

  ogi::io_thread iot{2};
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  io_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = io_producer_args{&iot,   &counts,  &running,
                               &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &io_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    iot.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  iot.stop();
  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!iot.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: io_thread_try_post_races_stop%s\n", slow ? "_slow" : "");
}

static void test_io_thread_concurrent_stop_waits_for_join() {
  static constexpr m::size_t nstoppers = 4;

  ogi::io_thread iot{1};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = io_blocking_task(&blocker_started, &unblock);
  if (!iot.try_post(blocker.handle)) {
    CHECK(false);
    blocker.handle.destroy();
    iot.stop();
    return;
  }
  wait_until_at_least(&blocker_started, 1);

  m::size_t entered = 0;
  m::size_t returned = 0;
  pthread_t threads[nstoppers]{};
  io_stop_thread_args args{&iot, &entered, &returned};
  m::size_t created = 0;
  for (m::size_t i = 0; i < nstoppers; ++i) {
    int const rc = pthread_create(&threads[i], nullptr, &io_stop_thread, &args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  wait_until_at_least(&entered, created);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);
  CHECK(load_size(&returned) == created);
  CHECK(!iot.try_post(std::noop_coroutine()));

  printf("PASS: io_thread_concurrent_stop_waits_for_join\n");
}

static void test_io_thread_enqueue_destroy_stop_paths() {
  {
    ogi::io_thread iot{1};
    once_counts counts{};
    auto task = make_once(&counts);
    iot.enqueue_destroy(task.release());
    iot.stop();
    CHECK(load_size(&counts.destroyed) == 1);
  }

  CHECK(
      child_exits_by_signal_or_zero(&child_io_thread_enqueue_destroy_race_stop,
                                    "io_thread enqueue_destroy race stop"));

  printf("PASS: io_thread_enqueue_destroy_stop_paths\n");
}

static void test_io_thread_run_accepted_work_completes_while_stop_waits() {
  ogi::io_thread iot{1};
  ogi::thread_pool<> compute{1};
  m::io_env env{m::executor_ref{iot}, m::executor_ref{compute}, {}, nullptr};
  m::size_t blocking_started = 0;
  m::size_t unblock = 0;
  m::size_t resumed_on_compute = 0;
  m::size_t result_ok = 0;
  m::size_t done = 0;

  ogi::spawn_detached(compute, env, [&] {
    return io_run_race_task(iot, compute, &blocking_started, &unblock,
                            &resumed_on_compute, &result_ok, &done);
  });
  wait_until_at_least(&blocking_started, 1);

  m::size_t entered = 0;
  m::size_t returned = 0;
  io_stop_thread_args args{&iot, &entered, &returned};
  pthread_t stopper{};
  int const rc = pthread_create(&stopper, nullptr, &io_stop_thread, &args);
  CHECK(rc == 0);
  if (rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    iot.stop();
    compute.stop();
    return;
  }

  wait_until_at_least(&entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(stopper, nullptr) == 0);
  CHECK(load_size(&returned) == 1);
  wait_until_at_least(&done, 1);
  CHECK(load_size(&resumed_on_compute) == 1);
  CHECK(load_size(&result_ok) == 1);

  compute.stop();
  printf("PASS: io_thread_run_accepted_work_completes_while_stop_waits\n");
}

static void test_io_thread_after_stop_death_helper() {
  CHECK(child_exits_by_signal(&child_io_thread_post_after_stop,
                              "io_thread post after stop"));
  CHECK(child_exits_by_signal(&child_io_thread_enqueue_destroy_after_stop,
                              "io_thread enqueue_destroy after stop"));
  CHECK(child_exits_by_signal(&child_io_thread_stop_from_worker,
                              "io_thread stop from worker"));
  printf("PASS: io_thread_after_stop_death_helper\n");
}

static void test_io_thread_handle_producers_race_owner_destroy(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  auto* iot = new ogi::io_thread{2};
  auto handle = iot->share();
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = handle_producer_args{handle, &counts,  &running,
                                   &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &handle_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete iot;
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  io_delete_thread_args delete_args{iot, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &io_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    for (m::size_t i = 0; i < producer_count; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete iot;
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);

  for (m::size_t i = 0; i < 100000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();

  printf("PASS: io_thread_handle_producers_race_owner_destroy%s\n",
         slow ? "_slow" : "");
}

static void test_io_thread_run_accepted_work_completes_across_owner_destroy() {
  auto* iot = new ogi::io_thread{1};
  ogi::thread_pool<> compute{1};
  m::io_env env{m::executor_ref{*iot}, m::executor_ref{compute}, {}, nullptr};
  m::size_t blocking_started = 0;
  m::size_t unblock = 0;
  m::size_t resumed_on_compute = 0;
  m::size_t result_ok = 0;
  m::size_t done = 0;

  ogi::spawn_detached(compute, env, [&] {
    return io_run_race_task(*iot, compute, &blocking_started, &unblock,
                            &resumed_on_compute, &result_ok, &done);
  });
  wait_until_at_least(&blocking_started, 1);

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  io_delete_thread_args args{iot, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const rc = pthread_create(&deleter, nullptr, &io_delete_thread, &args);
  CHECK(rc == 0);
  if (rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    delete iot;
    compute.stop();
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&delete_returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);
  wait_until_at_least(&done, 1);
  CHECK(load_size(&resumed_on_compute) == 1);
  CHECK(load_size(&result_ok) == 1);

  compute.stop();
  printf("PASS: io_thread_run_accepted_work_completes_across_owner_destroy\n");
}

static void test_io_thread_handle_after_owner_destroy_paths() {
  auto* iot = new ogi::io_thread{1};
  auto handle = iot->share();
  delete iot;
  CHECK(!handle.try_post(std::noop_coroutine()));
  handle.reset();

  CHECK(child_exits_by_signal(&child_io_thread_handle_post_after_owner_destroy,
                              "io_thread handle post after owner destroy"));

  printf("PASS: io_thread_handle_after_owner_destroy_paths\n");
}

static void test_io_thread_lifetime_aware_task_final_suspend_owner_destroy() {
  auto* iot = new ogi::io_thread{1};
  auto handle = iot->share();

  m::size_t ran = 0;
  m::size_t destroyed = 0;
  m::size_t finaled = 0;
  m::size_t started = 0;
  m::size_t unblock = 0;

  m::spawn_detached(handle, [&]() {
    return lifetime_owned_task(&ran, &destroyed, &finaled, &started, &unblock);
  });
  wait_until_at_least(&started, 1);

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  io_delete_thread_args delete_args{iot, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &io_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    handle.stop();
    delete iot;
    handle.reset();
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&delete_returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);
  CHECK(load_size(&ran) == 1);
  CHECK(load_size(&finaled) == 1);
  CHECK(load_size(&destroyed) == 1);
  CHECK(!handle.try_post(std::noop_coroutine()));

  handle.reset();

  printf("PASS: io_thread_lifetime_aware_task_final_suspend_owner_destroy\n");
}

static void test_wse_try_post_races_stop(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = slow ? m::size_t{131072} : m::size_t{8192};

  CHECK(producer_count <= max_producers);

  ogi::work_stealing_executor<> exec{2};
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  wse_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = wse_producer_args{&exec,  &counts,  &running,
                                &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &wse_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    exec.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  exec.stop();
  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!exec.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: wse_try_post_races_stop%s\n", slow ? "_slow" : "");
}

static void test_wse_priority_try_post_races_stop(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = slow ? m::size_t{131072} : m::size_t{8192};

  CHECK(producer_count <= max_producers);

  wse_compute_executor exec{2};
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  wse_priority_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = wse_priority_producer_args{&exec,  &counts,  &running,
                                         &start, &started, max_attempts};
    int const rc = pthread_create(
        &threads[i], nullptr, &wse_priority_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    exec.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  exec.stop();
  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!exec.try_post(task.raw(), 0));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: wse_priority_try_post_races_stop%s\n", slow ? "_slow" : "");
}

static void test_wse_try_post_to_races_stop(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = slow ? m::size_t{131072} : m::size_t{8192};

  CHECK(producer_count <= max_producers);

  ogi::work_stealing_executor<> exec{2};
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  wse_target_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = wse_target_producer_args{&exec,  &counts,  &running,
                                       &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &wse_try_post_to_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    exec.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  exec.stop();
  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!exec.try_post_to(task.raw(), 0));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }
  CHECK(!exec.try_post_to(std::noop_coroutine(), exec.num_workers()));

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: wse_try_post_to_races_stop%s\n", slow ? "_slow" : "");
}

static void test_wse_try_post_to_full_inbox_races_stop(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = slow ? m::size_t{131072} : m::size_t{8192};

  CHECK(producer_count <= max_producers);

  ogi::work_stealing_executor_options options{};
  options.thread_inbox_capacity = 1;
  options.spin_count = 0;
  ogi::work_stealing_executor<> exec{1, options};

  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = wse_blocking_task(&blocker_started, &unblock);
  CHECK(exec.try_post(blocker.handle));
  wait_until_at_least(&blocker_started, 1);

  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  wse_target_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = wse_target_producer_args{&exec,  &counts,  &running,
                                       &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &wse_try_post_to_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    exec.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  wse_stop_thread_args stop_args{&exec, &stop_entered, &stop_returned};
  pthread_t stopper{};
  int const stop_rc =
      pthread_create(&stopper, nullptr, &wse_stop_thread, &stop_args);
  CHECK(stop_rc == 0);
  if (stop_rc != 0) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    exec.stop();
    return;
  }

  wait_until_at_least(&stop_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&stop_returned) == 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(stopper, nullptr) == 0);
  CHECK(load_size(&stop_returned) == 1);

  {
    auto task = make_once(&counts);
    CHECK(!exec.try_post_to(task.raw(), 0));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted > 1);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: wse_try_post_to_full_inbox_races_stop%s\n",
         slow ? "_slow" : "");
}

static void test_wse_concurrent_stop_waits_for_join() {
  static constexpr m::size_t nstoppers = 4;

  ogi::work_stealing_executor<> exec{1};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = wse_blocking_task(&blocker_started, &unblock);
  if (!exec.try_post(blocker.handle)) {
    CHECK(false);
    blocker.handle.destroy();
    exec.stop();
    return;
  }
  wait_until_at_least(&blocker_started, 1);

  m::size_t entered = 0;
  m::size_t returned = 0;
  pthread_t threads[nstoppers]{};
  wse_stop_thread_args args{&exec, &entered, &returned};
  m::size_t created = 0;
  for (m::size_t i = 0; i < nstoppers; ++i) {
    int const rc =
        pthread_create(&threads[i], nullptr, &wse_stop_thread, &args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  wait_until_at_least(&entered, created);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);
  CHECK(load_size(&returned) == created);
  CHECK(!exec.try_post(std::noop_coroutine()));

  printf("PASS: wse_concurrent_stop_waits_for_join\n");
}

static void test_wse_external_drain_waits_during_stop() {
  ogi::work_stealing_executor<> exec{1};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = wse_blocking_task(&blocker_started, &unblock);
  CHECK(exec.try_post(blocker.handle));
  wait_until_at_least(&blocker_started, 1);

  once_counts counts{};
  auto destroy_task = make_once(&counts);
  exec.enqueue_destroy(destroy_task.release());
  CHECK(load_size(&counts.destroyed) == 0);

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  wse_stop_thread_args stop_args{&exec, &stop_entered, &stop_returned};
  pthread_t stopper{};
  int const stop_rc =
      pthread_create(&stopper, nullptr, &wse_stop_thread, &stop_args);
  CHECK(stop_rc == 0);
  if (stop_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    exec.stop();
    return;
  }

  wait_until_at_least(&stop_entered, 1);
  while (exec.try_post(std::noop_coroutine())) yield_cpu();

  m::size_t drain_entered = 0;
  m::size_t drain_returned = 0;
  m::size_t drained = 0;
  wse_drain_destroy_thread_args drain_args{&exec, &drain_entered,
                                           &drain_returned, &drained};
  pthread_t drainer{};
  int const drain_rc =
      pthread_create(&drainer, nullptr, &wse_drain_destroy_thread, &drain_args);
  CHECK(drain_rc == 0);
  if (drain_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(stopper, nullptr) == 0);
    return;
  }

  wait_until_at_least(&drain_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&stop_returned) == 0);
  CHECK(load_size(&drain_returned) == 0);
  CHECK(load_size(&counts.destroyed) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(stopper, nullptr) == 0);
  CHECK(pthread_join(drainer, nullptr) == 0);
  CHECK(load_size(&stop_returned) == 1);
  CHECK(load_size(&drain_returned) == 1);
  CHECK(load_size(&counts.destroyed) == 1);
  CHECK(load_size(&drained) == 0);

  printf("PASS: wse_external_drain_waits_during_stop\n");
}

static void test_wse_enqueue_destroy_stop_paths() {
  {
    ogi::work_stealing_executor<> exec{1};
    once_counts counts{};
    auto task = make_once(&counts);
    exec.enqueue_destroy(task.release());
    exec.stop();
    CHECK(load_size(&counts.destroyed) == 1);
  }

  CHECK(child_exits_by_signal_or_zero(&child_wse_enqueue_destroy_race_stop,
                                      "wse enqueue_destroy race stop"));

  printf("PASS: wse_enqueue_destroy_stop_paths\n");
}

static void test_wse_targeted_full_inbox_shared_fallback() {
  ogi::work_stealing_executor_options options{};
  options.shared_queue_capacity =
      ogi::work_stealing_executor<>::minimum_shared_queue_capacity();
  options.thread_inbox_capacity = 1;
  options.spin_count = 0;

  ogi::work_stealing_executor<> exec{1, options};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = wse_blocking_task(&blocker_started, &unblock);
  CHECK(exec.try_post(blocker.handle));
  wait_until_at_least(&blocker_started, 1);

  once_counts counts{};
  m::size_t accepted = 0;
  m::size_t rejected = 0;
  constexpr m::size_t max_attempts = 4096;
  for (m::size_t i = 0; i < max_attempts; ++i) {
    auto task = make_once(&counts);
    if (exec.try_post_to(task.raw(), 0)) {
      task.release();
      ++accepted;
    } else {
      ++rejected;
      break;
    }
  }

  CHECK(accepted > 1);
  CHECK(rejected == 1);
  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  exec.stop();
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: wse_targeted_full_inbox_shared_fallback\n");
}

static void test_wse_local_spill_full_shared_returns_false() {
  ogi::work_stealing_executor_options options{};
  options.shared_queue_capacity =
      ogi::work_stealing_executor<>::minimum_shared_queue_capacity();
  options.local_deque_capacity = 2;
  options.local_deque_max_capacity = 2;
  options.spin_count = 0;

  ogi::work_stealing_executor<> exec{1, options};
  once_counts counts{};
  m::size_t accepted = 0;
  m::size_t rejected = 0;
  m::size_t done = 0;
  constexpr m::size_t max_attempts = 4096;

  ogi::spawn_detached(exec, [&] {
    return wse_local_spill_until_full_task(exec, &counts, max_attempts,
                                           &accepted, &rejected, &done);
  });
  wait_until_at_least(&done, 1);
  CHECK(load_size(&accepted) > 2);
  CHECK(load_size(&rejected) == 1);

  exec.stop();
  auto const accepted_count = load_size(&accepted);
  auto const rejected_count = load_size(&rejected);
  CHECK(load_size(&counts.resumed) == accepted_count);
  CHECK(load_size(&counts.destroyed) == accepted_count + rejected_count);

  printf("PASS: wse_local_spill_full_shared_returns_false\n");
}

static void test_wse_after_stop_death_helper() {
  CHECK(
      child_exits_by_signal(&child_wse_post_after_stop, "wse post after stop"));
  CHECK(child_exits_by_signal(&child_wse_priority_post_after_stop,
                              "wse priority post after stop"));
  CHECK(child_exits_by_signal(&child_wse_post_to_after_stop,
                              "wse post_to after stop"));
  CHECK(child_exits_by_signal(&child_wse_enqueue_destroy_after_stop,
                              "wse enqueue_destroy after stop"));
  CHECK(child_exits_by_signal(&child_wse_stop_from_worker,
                              "wse stop from worker"));
  printf("PASS: wse_after_stop_death_helper\n");
}

static void test_wse_handle_producers_race_owner_destroy(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  auto* exec = new ogi::work_stealing_executor<>{2};
  auto handle = exec->share();
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = handle_producer_args{handle, &counts,  &running,
                                   &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &handle_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete exec;
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  wse_delete_thread_args delete_args{exec, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &wse_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    for (m::size_t i = 0; i < producer_count; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete exec;
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);

  for (m::size_t i = 0; i < 100000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();

  printf("PASS: wse_handle_producers_race_owner_destroy%s\n",
         slow ? "_slow" : "");
}

static void test_wse_typed_priority_handle_producers_race_owner_destroy(
    bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  auto* exec = new wse_compute_executor{2};
  auto handle = exec->share_typed();
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  wse_typed_priority_handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = wse_typed_priority_handle_producer_args{
        handle, &counts, &running, &start, &started, max_attempts};
    int const rc = pthread_create(
        &threads[i], nullptr, &wse_typed_handle_priority_try_post_until_stopped,
        &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete exec;
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  delete exec;

  for (m::size_t i = 0; i < 100000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post(task.raw(), 0));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();

  printf("PASS: wse_typed_priority_handle_producers_race_owner_destroy%s\n",
         slow ? "_slow" : "");
}

static void test_wse_typed_target_handle_producers_race_owner_destroy(
    bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  auto* exec = new ogi::work_stealing_executor<>{2};
  auto handle = exec->share_typed();
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  wse_typed_target_handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = wse_typed_target_handle_producer_args{
        handle, &counts, &running, &start, &started, max_attempts};
    int const rc =
        pthread_create(&threads[i], nullptr,
                       &wse_typed_handle_try_post_to_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete exec;
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  delete exec;

  for (m::size_t i = 0; i < 100000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post_to(task.raw(), 0));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }
  CHECK(!handle.try_post_to(std::noop_coroutine(), handle.num_workers()));

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();

  printf("PASS: wse_typed_target_handle_producers_race_owner_destroy%s\n",
         slow ? "_slow" : "");
}

static void test_wse_lifetime_aware_task_final_suspend_owner_destroy() {
  auto* exec = new ogi::work_stealing_executor<>{1};
  auto handle = exec->share();

  m::size_t ran = 0;
  m::size_t destroyed = 0;
  m::size_t finaled = 0;
  m::size_t started = 0;
  m::size_t unblock = 0;

  m::spawn_detached(handle, [&]() {
    return lifetime_owned_task(&ran, &destroyed, &finaled, &started, &unblock);
  });
  wait_until_at_least(&started, 1);

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  wse_delete_thread_args delete_args{exec, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &wse_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    handle.stop();
    handle.reset();
    delete exec;
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&delete_returned) == 0);
  CHECK(load_size(&destroyed) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);
  CHECK(load_size(&ran) == 1);
  CHECK(load_size(&finaled) == 1);
  CHECK(load_size(&destroyed) == 1);

  CHECK(!handle.try_post(std::noop_coroutine()));
  handle.reset();

  printf("PASS: wse_lifetime_aware_task_final_suspend_owner_destroy\n");
}

static void test_wse_handle_after_owner_destroy_death_helper() {
  CHECK(child_exits_by_signal(&child_wse_handle_post_after_owner_destroy,
                              "wse handle post after owner destroy"));
  CHECK(
      child_exits_by_signal(&child_wse_typed_priority_post_after_owner_destroy,
                            "wse typed priority post after owner destroy"));
  CHECK(child_exits_by_signal(&child_wse_typed_post_to_after_owner_destroy,
                              "wse typed post_to after owner destroy"));
  printf("PASS: wse_handle_after_owner_destroy_death_helper\n");
}

static void test_strand_try_post_races_close(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = slow ? m::size_t{131072} : m::size_t{8192};

  CHECK(producer_count <= max_producers);

  ogi::thread_pool<> pool{2};
  lifetime_strand s{pool};
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  strand_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = strand_producer_args{&s,     &counts,  &running,
                                   &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &strand_try_post_until_closed, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    s.close();
    pool.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  s.close();
  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  CHECK(m::detail::strand_test_access::submit_gate_closed(s));
  CHECK(m::detail::strand_test_access::submit_gate_active_count(s) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!s.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  pool.stop();

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: strand_try_post_races_close%s\n", slow ? "_slow" : "");
}

static void test_strand_close_drains_successful_posts_serially() {
  ogi::thread_pool<> pool{3};
  lifetime_strand s{pool};
  m::size_t active = 0;
  m::size_t violations = 0;
  m::size_t completed = 0;
  static constexpr m::size_t ntasks = 64;

  for (m::size_t i = 0; i < ntasks; ++i) {
    auto task = strand_serial_task(&active, &violations, &completed);
    CHECK(s.try_post(task.raw()));
    task.release();
  }

  s.close();
  CHECK(load_size(&completed) == ntasks);
  CHECK(load_size(&active) == 0);
  CHECK(load_size(&violations) == 0);

  {
    auto rejected = strand_serial_task(&active, &violations, &completed);
    CHECK(!s.try_post(rejected.raw()));
  }
  CHECK(load_size(&completed) == ntasks);

  pool.stop();
  printf("PASS: strand_close_drains_successful_posts_serially\n");
}

static void test_strand_concurrent_close_waits_for_idle() {
  static constexpr m::size_t nclosers = 4;

  ogi::thread_pool<> pool{2};
  lifetime_strand s{pool};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = strand_blocking_task(&blocker_started, &unblock);
  CHECK(s.try_post(blocker.raw()));
  blocker.release();
  wait_until_at_least(&blocker_started, 1);

  m::size_t entered = 0;
  m::size_t returned = 0;
  pthread_t threads[nclosers]{};
  strand_close_thread_args args{&s, &entered, &returned};
  m::size_t created = 0;
  for (m::size_t i = 0; i < nclosers; ++i) {
    int const rc =
        pthread_create(&threads[i], nullptr, &strand_close_thread, &args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  wait_until_at_least(&entered, created);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);
  CHECK(load_size(&returned) == created);
  CHECK(m::detail::strand_test_access::submit_gate_closed(s));
  CHECK(m::detail::strand_test_access::submit_gate_active_count(s) == 0);
  CHECK(!s.try_post(std::noop_coroutine()));

  pool.stop();
  printf("PASS: strand_concurrent_close_waits_for_idle\n");
}

static void test_strand_destructor_observes_in_progress_close() {
  auto* pool = new ogi::thread_pool<>{1};
  auto* s = new lifetime_strand{*pool};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = strand_blocking_task(&blocker_started, &unblock);
  CHECK(s->try_post(blocker.raw()));
  blocker.release();
  wait_until_at_least(&blocker_started, 1);

  m::size_t close_entered = 0;
  m::size_t close_returned = 0;
  strand_close_thread_args close_args{s, &close_entered, &close_returned};
  pthread_t closer{};
  int const close_rc =
      pthread_create(&closer, nullptr, &strand_close_thread, &close_args);
  CHECK(close_rc == 0);
  if (close_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    delete s;
    pool->stop();
    delete pool;
    return;
  }

  wait_until_at_least(&close_entered, 1);
  while (!m::detail::strand_test_access::submit_gate_closed(*s)) yield_cpu();
  CHECK(m::detail::strand_test_access::submit_gate_active_count(*s) == 0);
  CHECK(load_size(&close_returned) == 0);

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  strand_delete_thread_args delete_args{s, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &strand_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(closer, nullptr) == 0);
    delete s;
    pool->stop();
    delete pool;
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&close_returned) == 0);
  CHECK(load_size(&delete_returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(closer, nullptr) == 0);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&close_returned) == 1);
  CHECK(load_size(&delete_returned) == 1);

  pool->stop();
  delete pool;
  printf("PASS: strand_destructor_observes_in_progress_close\n");
}

static void test_strand_after_close_death_helper() {
  CHECK(child_exits_by_signal(&child_strand_post_after_close,
                              "strand post after close"));
  CHECK(child_exits_by_signal(&child_strand_close_from_drain,
                              "strand close from drain"));
  CHECK(child_exits_by_signal(&child_strand_handle_post_after_owner_destroy,
                              "strand handle post after owner destroy"));
  CHECK(child_exits_by_signal(&child_strand_owned_base_stopped_before_post,
                              "strand owned base stopped before post"));
  printf("PASS: strand_after_close_death_helper\n");
}

static void test_strand_handle_producers_race_owner_destroy(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  auto* pool = new ogi::thread_pool<>{2};
  auto base_handle = pool->share();
  auto* s = new shared_lifetime_strand{base_handle};
  auto handle = s->share();
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = handle_producer_args{handle, &counts,  &running,
                                   &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &handle_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete s;
    handle.reset();
    base_handle.reset();
    pool->stop();
    delete pool;
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  shared_strand_delete_thread_args delete_args{s, &delete_entered,
                                               &delete_returned};
  pthread_t deleter{};
  int const delete_rc = pthread_create(
      &deleter, nullptr, &shared_strand_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    for (m::size_t i = 0; i < producer_count; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete s;
    handle.reset();
    base_handle.reset();
    pool->stop();
    delete pool;
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);

  for (m::size_t i = 0; i < 100000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post(task.raw()));
    CHECK(handle.drain_destroy(1) == 0);
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();
  base_handle.reset();
  pool->stop();
  delete pool;

  printf("PASS: strand_handle_producers_race_owner_destroy%s\n",
         slow ? "_slow" : "");
}

static void test_strand_base_capacity_rejection_does_not_consume() {
  using executor_queue = ogi::queue<std::coroutine_handle<>, 14>;
  constexpr m::size_t workers = 1;

  ogi::thread_pool_options options{};
  options.queue_capacity = ogi::thread_pool<>::minimum_queue_capacity();
  auto const total_slots =
      executor_queue::slot_capacity_for_bytes(options.queue_capacity);
  auto const normal_slots = total_slots - workers;
  CHECK(normal_slots >= 8);

  ogi::thread_pool<> pool{workers, options};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = pool_blocking_task(&blocker_started, &unblock);
  bool const blocker_accepted = pool.try_post(blocker.handle);
  CHECK(blocker_accepted);
  if (!blocker_accepted) {
    blocker.handle.destroy();
    return;
  }
  wait_until_at_least(&blocker_started, 1);

  once_counts filler_counts{};
  for (m::size_t i = 0; i < normal_slots; ++i) {
    auto filler = make_once(&filler_counts);
    bool const accepted = pool.try_post(filler.raw());
    CHECK(accepted);
    if (accepted) filler.release();
  }

  {
    auto extra = make_once(&filler_counts);
    bool const accepted = pool.try_post(extra.raw());
    CHECK(!accepted);
    if (accepted) extra.release();
  }

  once_counts counts{};
  {
    shared_lifetime_strand s{pool.share()};
    auto task = make_once(&counts);
    bool const accepted = s.try_post(task.raw());
    CHECK(!accepted);
    if (accepted) task.release();
    CHECK(load_size(&counts.destroyed) == 0);
  }
  CHECK(load_size(&counts.resumed) == 0);
  CHECK(load_size(&counts.destroyed) == 1);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  pool.stop();

  printf("PASS: strand_base_capacity_rejection_does_not_consume\n");
}

static void test_strand_owned_base_handle_keeps_base_core_until_idle() {
  auto* pool = new ogi::thread_pool<>{1};
  auto* s = new shared_lifetime_strand{pool->share()};

  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = strand_blocking_task(&blocker_started, &unblock);
  CHECK(s->try_post(blocker.raw()));
  blocker.release();
  wait_until_at_least(&blocker_started, 1);

  m::size_t close_entered = 0;
  m::size_t close_returned = 0;
  shared_strand_close_thread_args close_args{s, &close_entered,
                                             &close_returned};
  pthread_t closer{};
  int const close_rc = pthread_create(&closer, nullptr,
                                      &shared_strand_close_thread, &close_args);
  CHECK(close_rc == 0);
  if (close_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    delete s;
    pool->stop();
    delete pool;
    return;
  }

  wait_until_at_least(&close_entered, 1);
  while (!m::detail::strand_test_access::submit_gate_closed(*s)) yield_cpu();
  CHECK(m::detail::strand_test_access::submit_gate_active_count(*s) == 0);

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  pool_delete_thread_args delete_args{pool, &delete_entered, &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &pool_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(closer, nullptr) == 0);
    delete s;
    pool->stop();
    delete pool;
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&close_returned) == 0);
  CHECK(load_size(&delete_returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(closer, nullptr) == 0);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&close_returned) == 1);
  CHECK(load_size(&delete_returned) == 1);
  CHECK(!s->try_post(std::noop_coroutine()));

  delete s;

  printf("PASS: strand_owned_base_handle_keeps_base_core_until_idle\n");
}

#ifdef __FreeBSD__
static void test_reactor_try_post_races_stop(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = slow ? m::size_t{131072} : m::size_t{8192};

  CHECK(producer_count <= max_producers);

  ogi::io_reactor reactor{};
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  reactor_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = reactor_producer_args{&reactor, &counts,  &running,
                                    &start,   &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &reactor_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    reactor.stop();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  reactor.stop();
  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  CHECK(m::detail::io_reactor_test_access::public_submit_gate_closed(reactor));
  CHECK(m::detail::io_reactor_test_access::public_submit_gate_active_count(
            reactor) == 0);
  CHECK(
      m::detail::io_reactor_test_access::operation_submit_gate_closed(reactor));
  CHECK(m::detail::io_reactor_test_access::operation_submit_gate_active_count(
            reactor) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!reactor.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  printf("PASS: reactor_try_post_races_stop%s\n", slow ? "_slow" : "");
}

static void test_reactor_enqueue_destroy_stop_paths() {
  {
    ogi::io_reactor reactor{};
    once_counts counts{};
    auto task = make_once(&counts);
    reactor.enqueue_destroy(task.release());
    reactor.stop();
    CHECK(load_size(&counts.destroyed) == 1);
    CHECK(
        m::detail::io_reactor_test_access::public_submit_gate_closed(reactor));
    CHECK(m::detail::io_reactor_test_access::public_submit_gate_active_count(
              reactor) == 0);
    CHECK(m::detail::io_reactor_test_access::operation_submit_gate_closed(
        reactor));
    CHECK(m::detail::io_reactor_test_access::operation_submit_gate_active_count(
              reactor) == 0);
  }

  CHECK(child_exits_by_signal_or_zero(&child_reactor_enqueue_destroy_race_stop,
                                      "reactor enqueue_destroy race stop"));

  printf("PASS: reactor_enqueue_destroy_stop_paths\n");
}

static void test_reactor_concurrent_stop_waits_for_join() {
  static constexpr m::size_t nstoppers = 4;

  ogi::io_reactor reactor{};
  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = reactor_blocking_task(&blocker_started, &unblock);
  if (!reactor.try_post(blocker.handle)) {
    CHECK(false);
    blocker.handle.destroy();
    reactor.stop();
    return;
  }
  wait_until_at_least(&blocker_started, 1);

  m::size_t entered = 0;
  m::size_t returned = 0;
  pthread_t threads[nstoppers]{};
  reactor_stop_thread_args args{&reactor, &entered, &returned};
  m::size_t created = 0;
  for (m::size_t i = 0; i < nstoppers; ++i) {
    int const rc =
        pthread_create(&threads[i], nullptr, &reactor_stop_thread, &args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  wait_until_at_least(&entered, created);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);
  CHECK(load_size(&returned) == created);
  CHECK(!reactor.try_post(std::noop_coroutine()));

  printf("PASS: reactor_concurrent_stop_waits_for_join\n");
}

static void test_reactor_no_commands_after_live_validation() {
  ogi::io_reactor reactor{};
  m::detail::io_reactor_stop_pause_hook hook{};
  m::detail::io_reactor_test_access::set_stop_pause_hook(reactor, &hook);

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  reactor_stop_thread_args args{&reactor, &stop_entered, &stop_returned};
  pthread_t stopper{};
  int const rc = pthread_create(&stopper, nullptr, &reactor_stop_thread, &args);
  CHECK(rc == 0);
  if (rc != 0) {
    m::detail::io_reactor_test_access::set_stop_pause_hook(reactor, nullptr);
    reactor.stop();
    return;
  }

  wait_until_at_least(&stop_entered, 1);
  wait_until_at_least(&hook.after_live_validation_entered, 1);
  CHECK(load_size(&stop_returned) == 0);
  CHECK(m::detail::io_reactor_test_access::public_submit_gate_closed(reactor));
  CHECK(
      m::detail::io_reactor_test_access::operation_submit_gate_closed(reactor));
  CHECK(m::detail::io_reactor_test_access::public_submit_gate_active_count(
            reactor) == 0);
  CHECK(m::detail::io_reactor_test_access::operation_submit_gate_active_count(
            reactor) == 0);
  CHECK(m::detail::io_reactor_test_access::command_queues_empty(reactor));
  CHECK(!reactor.try_post(std::noop_coroutine()));

  auto* during_stop_op =
      m::detail::io_reactor_test_access::try_create_operation(reactor);
  CHECK(during_stop_op != nullptr);
  m::detail::io_reactor_test_access::publish_cancel(reactor, during_stop_op);
  CHECK(m::detail::io_reactor_test_access::command_queues_empty(reactor));
  during_stop_op->release_awaiter_ref();

  m::atomic_store(&hook.release_after_live_validation, m::size_t{1},
                  m::memory_order::release);
  CHECK(pthread_join(stopper, nullptr) == 0);
  CHECK(load_size(&stop_returned) == 1);

  auto* after_stop_op =
      m::detail::io_reactor_test_access::try_create_operation(reactor);
  CHECK(after_stop_op != nullptr);
  m::detail::io_reactor_test_access::publish_cancel(reactor, after_stop_op);
  CHECK(m::detail::io_reactor_test_access::command_queues_empty(reactor));
  after_stop_op->release_awaiter_ref();

  printf("PASS: reactor_no_commands_after_live_validation\n");
}

static void test_reactor_after_stop_death_helper() {
  CHECK(child_exits_by_signal(&child_reactor_post_after_stop,
                              "reactor post after stop"));
  CHECK(child_exits_by_signal(&child_reactor_enqueue_destroy_after_stop,
                              "reactor enqueue_destroy after stop"));
  CHECK(child_exits_by_signal(&child_reactor_stop_from_reactor_thread,
                              "reactor stop from reactor thread"));
  CHECK(child_exits_by_signal(&child_reactor_wait_readable_after_stop,
                              "reactor wait_readable after stop"));
  CHECK(child_exits_by_signal(&child_reactor_wait_writable_after_stop,
                              "reactor wait_writable after stop"));
  CHECK(child_exits_by_signal(&child_reactor_read_some_after_stop,
                              "reactor read_some after stop"));
  CHECK(child_exits_by_signal(&child_reactor_write_some_after_stop,
                              "reactor write_some after stop"));
  printf("PASS: reactor_after_stop_death_helper\n");
}

static void test_reactor_io_start_gate_waits_before_live_check() {
  CHECK(child_exits_by_signal(
      &child_reactor_io_start_gate_waits_before_live_check,
      "reactor I/O start gate waits before live check"));
  printf("PASS: reactor_io_start_gate_waits_before_live_check\n");
}

static void test_reactor_cancel_commands_after_gate_close() {
  CHECK(child_exits_by_signal(
      &child_reactor_descriptor_cancel_after_gate_close,
      "reactor descriptor cancel after operation gate close"));
  CHECK(child_exits_by_signal(
      &child_reactor_descriptor_cancel_setup_after_gate_close,
      "reactor setup cancel after operation gate close"));
  CHECK(child_exits_by_signal(
      &child_reactor_stop_callback_after_gate_close,
      "reactor stop callback after operation gate close"));
  printf("PASS: reactor_cancel_commands_after_gate_close\n");
}

static void test_reactor_handle_producers_race_owner_destroy(bool slow) {
  static constexpr m::size_t max_producers = 8;
  m::size_t const producer_count = slow ? m::size_t{6} : m::size_t{3};
  m::size_t const warmup_attempts = slow ? m::size_t{512} : m::size_t{64};
  m::size_t const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  auto* reactor = new ogi::io_reactor{};
  auto handle = reactor->share();
  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = handle_producer_args{handle, &counts,  &running,
                                   &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &handle_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete reactor;
    handle.reset();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  reactor_delete_thread_args delete_args{reactor, &delete_entered,
                                         &delete_returned};
  pthread_t deleter{};
  int const delete_rc =
      pthread_create(&deleter, nullptr, &reactor_delete_thread, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    for (m::size_t i = 0; i < producer_count; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete reactor;
    handle.reset();
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);

  for (m::size_t i = 0; i < 100000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < producer_count; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();

  printf("PASS: reactor_handle_producers_race_owner_destroy%s\n",
         slow ? "_slow" : "");
}

static void test_reactor_descriptor_outlives_owner_after_clean_stop() {
  {
    int fds[2] = {-1, -1};
    CHECK(make_nonblocking_pipe_for_lifetime(fds));
    ogi::io_reactor reactor{};
    ogi::async_file_descriptor fd{reactor, fds[0],
                                  ogi::async_fd_ownership::borrowed};
    reactor.stop();
    CHECK(m::detail::io_reactor_test_access::command_queues_empty(reactor));
    fd.close();
    CHECK(m::detail::io_reactor_test_access::command_queues_empty(reactor));
    (void)::close(fds[0]);
    (void)::close(fds[1]);
  }

  int fds[2] = {-1, -1};
  CHECK(make_nonblocking_pipe_for_lifetime(fds));
  auto* reactor = new ogi::io_reactor{};
  auto wrapper_handle = reactor->share();
  ogi::async_file_descriptor fd{*reactor, fds[0],
                                ogi::async_fd_ownership::borrowed};
  auto descriptor_handle = fd.reactor_executor();
  CHECK(descriptor_handle);
  CHECK(fd.reactor() == nullptr);

  delete reactor;

  CHECK(!wrapper_handle.try_post(std::noop_coroutine()));
  CHECK(!descriptor_handle.try_post(std::noop_coroutine()));
  CHECK(!fd.cancel_read());
  CHECK(!fd.cancel_write());
  CHECK(!fd.cancel());

  fd.close();
  descriptor_handle.reset();
  wrapper_handle.reset();
  (void)::close(fds[0]);
  (void)::close(fds[1]);

  CHECK(
      child_exits_by_signal(&child_reactor_descriptor_start_after_owner_destroy,
                            "reactor descriptor start after owner destroy"));
  CHECK(child_exits_by_signal(&child_reactor_handle_post_after_owner_destroy,
                              "reactor handle post after owner destroy"));

  printf("PASS: reactor_descriptor_outlives_owner_after_clean_stop\n");
}
#endif

// ── D17 cross-executor lifetime race-stress matrix ────────────────

struct matrix_blocking_task {
  struct promise_type {
    matrix_blocking_task get_return_object() noexcept {
      return matrix_blocking_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<> handle{};

  explicit matrix_blocking_task(std::coroutine_handle<> h) noexcept
      : handle{h} {}
};

static matrix_blocking_task make_matrix_blocking_task(m::size_t* started,
                                                      m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) yield_cpu();
  co_return;
}

template <class Owner>
struct matrix_owner_stop_args {
  Owner* owner = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

template <class Owner>
static void* matrix_owner_stop_thread(void* p) {
  auto* args = static_cast<matrix_owner_stop_args<Owner>*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->owner->stop();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

template <class Owner>
struct matrix_owner_delete_args {
  Owner* owner = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

template <class Owner>
static void* matrix_owner_delete_thread(void* p) {
  auto* args = static_cast<matrix_owner_delete_args<Owner>*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->owner;
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct matrix_handle_stop_args {
  m::executor_handle handle;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* matrix_handle_stop_thread(void* p) {
  auto* args = static_cast<matrix_handle_stop_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->handle.stop();
  m::atomic_fetch_add(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static m::size_t matrix_producer_count(bool slow) noexcept {
  return slow ? m::size_t{8} : m::size_t{4};
}

static m::size_t matrix_warmup_attempts(bool slow) noexcept {
  return slow ? m::size_t{2048} : m::size_t{96};
}

template <class Owner>
static void run_matrix_handle_producers_race_owner_stop_case(
    char const* name, Owner* owner, m::executor_handle handle, bool slow) {
  static constexpr m::size_t max_producers = 12;
  auto const producer_count = matrix_producer_count(slow);
  auto const warmup_attempts = matrix_warmup_attempts(slow);
  auto const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = handle_producer_args{handle, &counts,  &running,
                                   &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &handle_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    owner->stop();
    handle.reset();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  matrix_owner_stop_args<Owner> stop_args{owner, &stop_entered, &stop_returned};
  pthread_t stopper{};
  int const stop_rc = pthread_create(
      &stopper, nullptr, &matrix_owner_stop_thread<Owner>, &stop_args);
  CHECK(stop_rc == 0);
  if (stop_rc != 0) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    owner->stop();
    handle.reset();
    return;
  }

  wait_until_at_least(&stop_entered, 1);
  CHECK(pthread_join(stopper, nullptr) == 0);
  CHECK(load_size(&stop_returned) == 1);

  for (m::size_t i = 0; i < 200000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();
  printf("PASS: lifetime_matrix_%s_handle_producers_race_owner_stop%s\n", name,
         slow ? "_slow" : "");
}

template <class Owner>
static void run_matrix_handle_producers_race_owner_destroy_case(
    char const* name, Owner* owner, m::executor_handle handle, bool slow) {
  static constexpr m::size_t max_producers = 12;
  auto const producer_count = matrix_producer_count(slow);
  auto const warmup_attempts = matrix_warmup_attempts(slow);
  auto const max_attempts = ~m::size_t{0};

  CHECK(producer_count <= max_producers);

  once_counts counts{};
  m::size_t running = 1;
  m::size_t start = 0;
  m::size_t started = 0;
  pthread_t threads[max_producers]{};
  handle_producer_args args[max_producers]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < producer_count; ++i) {
    args[i] = handle_producer_args{handle, &counts,  &running,
                                   &start, &started, max_attempts};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &handle_try_post_until_stopped, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created != producer_count) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete owner;
    handle.reset();
    return;
  }

  wait_until_at_least(&started, producer_count);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  while (total_attempts(&counts) < warmup_attempts) yield_cpu();

  m::size_t delete_entered = 0;
  m::size_t delete_returned = 0;
  matrix_owner_delete_args<Owner> delete_args{owner, &delete_entered,
                                              &delete_returned};
  pthread_t deleter{};
  int const delete_rc = pthread_create(
      &deleter, nullptr, &matrix_owner_delete_thread<Owner>, &delete_args);
  CHECK(delete_rc == 0);
  if (delete_rc != 0) {
    m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    delete owner;
    handle.reset();
    return;
  }

  wait_until_at_least(&delete_entered, 1);
  CHECK(pthread_join(deleter, nullptr) == 0);
  CHECK(load_size(&delete_returned) == 1);

  for (m::size_t i = 0; i < 200000 && load_size(&counts.rejected) == 0; ++i)
    yield_cpu();
  CHECK(load_size(&counts.rejected) != 0);

  m::atomic_store(&running, m::size_t{0}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  {
    auto task = make_once(&counts);
    CHECK(!handle.try_post(task.raw()));
    m::atomic_fetch_add(&counts.rejected, m::size_t{1},
                        m::memory_order::release);
  }

  auto const accepted = load_size(&counts.accepted);
  auto const rejected = load_size(&counts.rejected);
  CHECK(accepted + rejected >= warmup_attempts + 1);
  CHECK(load_size(&counts.resumed) == accepted);
  CHECK(load_size(&counts.destroyed) == accepted + rejected);

  handle.reset();
  printf("PASS: lifetime_matrix_%s_handle_producers_race_owner_destroy%s\n",
         name, slow ? "_slow" : "");
}

static void run_matrix_concurrent_handle_stop_case(char const* name,
                                                   m::executor_handle handle,
                                                   bool slow) {
  static constexpr m::size_t max_stoppers = 8;
  auto const nstoppers = slow ? m::size_t{8} : m::size_t{4};
  CHECK(nstoppers <= max_stoppers);

  m::size_t blocker_started = 0;
  m::size_t unblock = 0;
  auto blocker = make_matrix_blocking_task(&blocker_started, &unblock);
  if (!handle.try_post(blocker.handle)) {
    CHECK(false);
    blocker.handle.destroy();
    handle.stop();
    handle.reset();
    return;
  }
  wait_until_at_least(&blocker_started, 1);

  m::size_t entered = 0;
  m::size_t returned = 0;
  pthread_t threads[max_stoppers]{};
  matrix_handle_stop_args args{handle, &entered, &returned};
  m::size_t created = 0;
  for (m::size_t i = 0; i < nstoppers; ++i) {
    int const rc =
        pthread_create(&threads[i], nullptr, &matrix_handle_stop_thread, &args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  wait_until_at_least(&entered, created);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&returned) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);
  CHECK(load_size(&returned) == created);
  CHECK(!handle.try_post(std::noop_coroutine()));

  handle.reset();
  printf("PASS: lifetime_matrix_%s_concurrent_handle_stop%s\n", name,
         slow ? "_slow" : "");
}

template <class Owner>
static void run_matrix_final_suspend_during_owner_stop_case(
    char const* name, Owner* owner, m::executor_handle handle, bool slow) {
  m::size_t ran = 0;
  m::size_t destroyed = 0;
  m::size_t finaled = 0;
  m::size_t started = 0;
  m::size_t unblock = 0;

  m::spawn_detached(handle, [&]() {
    return lifetime_owned_task(&ran, &destroyed, &finaled, &started, &unblock);
  });
  wait_until_at_least(&started, 1);

  m::size_t stop_entered = 0;
  m::size_t stop_returned = 0;
  matrix_owner_stop_args<Owner> stop_args{owner, &stop_entered, &stop_returned};
  pthread_t stopper{};
  int const rc = pthread_create(&stopper, nullptr,
                                &matrix_owner_stop_thread<Owner>, &stop_args);
  CHECK(rc == 0);
  if (rc != 0) {
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    owner->stop();
    handle.reset();
    return;
  }

  wait_until_at_least(&stop_entered, 1);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&stop_returned) == 0);
  CHECK(load_size(&destroyed) == 0);

  m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
  CHECK(pthread_join(stopper, nullptr) == 0);
  CHECK(load_size(&stop_returned) == 1);
  wait_until_at_least(&destroyed, 1);
  CHECK(load_size(&ran) == 1);
  CHECK(load_size(&finaled) == 1);
  CHECK(load_size(&destroyed) == 1);
  CHECK(!handle.try_post(std::noop_coroutine()));

  handle.reset();
  printf("PASS: lifetime_matrix_%s_final_suspend_during_owner_stop%s\n", name,
         slow ? "_slow" : "");
}

static ogi::thread_pool<>* make_matrix_thread_pool(bool slow) {
  ogi::thread_pool_options options{};
  if (slow)
    options.queue_capacity = ogi::thread_pool<>::minimum_queue_capacity(16);
  return new ogi::thread_pool<>{2, options};
}

static ogi::io_thread* make_matrix_io_thread(bool slow) {
  ogi::io_thread_options options{};
  if (slow) options.queue_capacity = ogi::io_thread::minimum_queue_capacity(16);
  return new ogi::io_thread{2, options};
}

static ogi::work_stealing_executor<>* make_matrix_wse(bool slow) {
  ogi::work_stealing_executor_options options{};
  if (slow) {
    options.shared_queue_capacity =
        ogi::work_stealing_executor<>::minimum_shared_queue_capacity(16);
    options.local_deque_capacity = 2;
    options.local_deque_max_capacity = 2;
    options.thread_inbox_capacity = 1;
    options.spin_count = 0;
  }
  return new ogi::work_stealing_executor<>{2, options};
}

static void matrix_thread_pool_stop(bool slow) {
  auto* pool = make_matrix_thread_pool(slow);
  auto handle = pool->share();
  run_matrix_handle_producers_race_owner_stop_case("thread_pool", pool, handle,
                                                   slow);
  delete pool;
}

static void matrix_thread_pool_destroy(bool slow) {
  auto* pool = make_matrix_thread_pool(slow);
  auto handle = pool->share();
  run_matrix_handle_producers_race_owner_destroy_case("thread_pool", pool,
                                                      handle, slow);
}

static void matrix_thread_pool_concurrent_stop(bool slow) {
  auto* pool = make_matrix_thread_pool(slow);
  auto handle = pool->share();
  run_matrix_concurrent_handle_stop_case("thread_pool", handle, slow);
  delete pool;
}

static void matrix_thread_pool_final_suspend(bool slow) {
  auto* pool = make_matrix_thread_pool(slow);
  auto handle = pool->share();
  run_matrix_final_suspend_during_owner_stop_case("thread_pool", pool, handle,
                                                  slow);
  delete pool;
}

static void matrix_io_thread_stop(bool slow) {
  auto* iot = make_matrix_io_thread(slow);
  auto handle = iot->share();
  run_matrix_handle_producers_race_owner_stop_case("io_thread", iot, handle,
                                                   slow);
  delete iot;
}

static void matrix_io_thread_destroy(bool slow) {
  auto* iot = make_matrix_io_thread(slow);
  auto handle = iot->share();
  run_matrix_handle_producers_race_owner_destroy_case("io_thread", iot, handle,
                                                      slow);
}

static void matrix_io_thread_concurrent_stop(bool slow) {
  auto* iot = make_matrix_io_thread(slow);
  auto handle = iot->share();
  run_matrix_concurrent_handle_stop_case("io_thread", handle, slow);
  delete iot;
}

static void matrix_io_thread_final_suspend(bool slow) {
  auto* iot = make_matrix_io_thread(slow);
  auto handle = iot->share();
  run_matrix_final_suspend_during_owner_stop_case("io_thread", iot, handle,
                                                  slow);
  delete iot;
}

static void matrix_wse_stop(bool slow) {
  auto* exec = make_matrix_wse(slow);
  auto handle = exec->share();
  run_matrix_handle_producers_race_owner_stop_case("work_stealing", exec,
                                                   handle, slow);
  delete exec;
}

static void matrix_wse_destroy(bool slow) {
  auto* exec = make_matrix_wse(slow);
  auto handle = exec->share();
  run_matrix_handle_producers_race_owner_destroy_case("work_stealing", exec,
                                                      handle, slow);
}

static void matrix_wse_concurrent_stop(bool slow) {
  auto* exec = make_matrix_wse(slow);
  auto handle = exec->share();
  run_matrix_concurrent_handle_stop_case("work_stealing", handle, slow);
  delete exec;
}

static void matrix_wse_final_suspend(bool slow) {
  auto* exec = make_matrix_wse(slow);
  auto handle = exec->share();
  run_matrix_final_suspend_during_owner_stop_case("work_stealing", exec, handle,
                                                  slow);
  delete exec;
}

template <class Strand>
static void matrix_strand_stop_impl(char const* name, bool slow) {
  auto* pool = make_matrix_thread_pool(slow);
  auto base_handle = pool->share();
  auto* s = new Strand{base_handle};
  auto handle = s->share();
  run_matrix_handle_producers_race_owner_stop_case(name, s, handle, slow);
  delete s;
  base_handle.reset();
  pool->stop();
  delete pool;
}

template <class Strand>
static void matrix_strand_destroy_impl(char const* name, bool slow) {
  auto* pool = make_matrix_thread_pool(slow);
  auto base_handle = pool->share();
  auto* s = new Strand{base_handle};
  auto handle = s->share();
  run_matrix_handle_producers_race_owner_destroy_case(name, s, handle, slow);
  base_handle.reset();
  pool->stop();
  delete pool;
}

template <class Strand>
static void matrix_strand_concurrent_stop_impl(char const* name, bool slow) {
  auto* pool = make_matrix_thread_pool(slow);
  auto base_handle = pool->share();
  auto* s = new Strand{base_handle};
  auto handle = s->share();
  run_matrix_concurrent_handle_stop_case(name, handle, slow);
  delete s;
  base_handle.reset();
  pool->stop();
  delete pool;
}

template <class Strand>
static void matrix_strand_final_suspend_impl(char const* name, bool slow) {
  auto* pool = make_matrix_thread_pool(slow);
  auto base_handle = pool->share();
  auto* s = new Strand{base_handle};
  auto handle = s->share();
  run_matrix_final_suspend_during_owner_stop_case(name, s, handle, slow);
  delete s;
  base_handle.reset();
  pool->stop();
  delete pool;
}

static void matrix_strand_stop(bool slow) {
  if (slow) {
    using tiny_strand = ogi::strand<ogi::executor_handle, 4>;
    matrix_strand_stop_impl<tiny_strand>("strand", slow);
  } else {
    matrix_strand_stop_impl<shared_lifetime_strand>("strand", slow);
  }
}

static void matrix_strand_destroy(bool slow) {
  if (slow) {
    using tiny_strand = ogi::strand<ogi::executor_handle, 4>;
    matrix_strand_destroy_impl<tiny_strand>("strand", slow);
  } else {
    matrix_strand_destroy_impl<shared_lifetime_strand>("strand", slow);
  }
}

static void matrix_strand_concurrent_stop(bool slow) {
  if (slow) {
    using tiny_strand = ogi::strand<ogi::executor_handle, 4>;
    matrix_strand_concurrent_stop_impl<tiny_strand>("strand", slow);
  } else {
    matrix_strand_concurrent_stop_impl<shared_lifetime_strand>("strand", slow);
  }
}

static void matrix_strand_final_suspend(bool slow) {
  if (slow) {
    using tiny_strand = ogi::strand<ogi::executor_handle, 4>;
    matrix_strand_final_suspend_impl<tiny_strand>("strand", slow);
  } else {
    matrix_strand_final_suspend_impl<shared_lifetime_strand>("strand", slow);
  }
}

#ifdef __FreeBSD__
static ogi::io_reactor* make_matrix_reactor(bool slow) {
  ogi::io_reactor_options options{};
  if (slow) {
    options.post_queue_capacity =
        ogi::io_reactor::minimum_post_queue_capacity(16);
    options.event_batch_size = 8;
  }
  return new ogi::io_reactor{options};
}

static void matrix_reactor_stop(bool slow) {
  auto* reactor = make_matrix_reactor(slow);
  auto handle = reactor->share();
  run_matrix_handle_producers_race_owner_stop_case("io_reactor", reactor,
                                                   handle, slow);
  delete reactor;
}

static void matrix_reactor_destroy(bool slow) {
  auto* reactor = make_matrix_reactor(slow);
  auto handle = reactor->share();
  run_matrix_handle_producers_race_owner_destroy_case("io_reactor", reactor,
                                                      handle, slow);
}

static void matrix_reactor_concurrent_stop(bool slow) {
  auto* reactor = make_matrix_reactor(slow);
  auto handle = reactor->share();
  run_matrix_concurrent_handle_stop_case("io_reactor", handle, slow);
  delete reactor;
}

static void matrix_reactor_final_suspend(bool slow) {
  auto* reactor = make_matrix_reactor(slow);
  auto handle = reactor->share();
  run_matrix_final_suspend_during_owner_stop_case("io_reactor", reactor, handle,
                                                  slow);
  delete reactor;
}
#endif

struct lifetime_matrix_entry {
  char const* name;
  void (*race_owner_stop)(bool);
  void (*race_owner_destroy)(bool);
  void (*concurrent_stop)(bool);
  void (*final_suspend)(bool);
  void (*handle_post_after_stop_child)() noexcept;
  void (*handle_post_after_destroy_child)() noexcept;
  void (*handle_enqueue_destroy_after_stop_child)() noexcept;
};

static lifetime_matrix_entry const lifetime_matrix[] = {
    {"thread_pool", &matrix_thread_pool_stop, &matrix_thread_pool_destroy,
     &matrix_thread_pool_concurrent_stop, &matrix_thread_pool_final_suspend,
     &child_thread_pool_handle_post_after_stop,
     &child_thread_pool_handle_post_after_owner_destroy,
     &child_thread_pool_handle_enqueue_destroy_after_stop},
    {"io_thread", &matrix_io_thread_stop, &matrix_io_thread_destroy,
     &matrix_io_thread_concurrent_stop, &matrix_io_thread_final_suspend,
     &child_io_thread_handle_post_after_stop,
     &child_io_thread_handle_post_after_owner_destroy,
     &child_io_thread_handle_enqueue_destroy_after_stop},
    {"work_stealing", &matrix_wse_stop, &matrix_wse_destroy,
     &matrix_wse_concurrent_stop, &matrix_wse_final_suspend,
     &child_wse_handle_post_after_stop,
     &child_wse_handle_post_after_owner_destroy,
     &child_wse_handle_enqueue_destroy_after_stop},
    {"strand", &matrix_strand_stop, &matrix_strand_destroy,
     &matrix_strand_concurrent_stop, &matrix_strand_final_suspend,
     &child_strand_handle_post_after_close,
     &child_strand_handle_post_after_owner_destroy,
     &child_strand_handle_enqueue_destroy_after_close},
#ifdef __FreeBSD__
    {"io_reactor", &matrix_reactor_stop, &matrix_reactor_destroy,
     &matrix_reactor_concurrent_stop, &matrix_reactor_final_suspend,
     &child_reactor_handle_post_after_stop,
     &child_reactor_handle_post_after_owner_destroy,
     &child_reactor_handle_enqueue_destroy_after_stop},
#endif
};

static void run_lifetime_matrix_death_child(char const* component,
                                            char const* suffix,
                                            void (*child)() noexcept) {
  char label[160];
  (void)snprintf(label, sizeof(label), "lifetime matrix %s %s", component,
                 suffix);
  CHECK(child_exits_by_signal(child, label));
}

static void test_executor_lifetime_race_stress_matrix(bool slow) {
  for (auto const& entry : lifetime_matrix) {
    entry.race_owner_stop(slow);
    entry.race_owner_destroy(slow);
    entry.concurrent_stop(slow);
    entry.final_suspend(slow);

    if (!slow) {
      run_lifetime_matrix_death_child(entry.name, "handle post after stop",
                                      entry.handle_post_after_stop_child);
      run_lifetime_matrix_death_child(entry.name, "handle post after destroy",
                                      entry.handle_post_after_destroy_child);
      run_lifetime_matrix_death_child(
          entry.name, "handle enqueue_destroy after stop",
          entry.handle_enqueue_destroy_after_stop_child);
    }
  }

  printf("PASS: executor_lifetime_race_stress_matrix%s\n", slow ? "_slow" : "");
}

// ── D3 generic lifetime primitive tests ───────────────────────────

struct submit_gate_holder_args {
  m::detail::submit_gate* gate = nullptr;
  m::size_t* release = nullptr;
  m::size_t* started = nullptr;
  m::size_t* active = nullptr;
  m::size_t* acquire_failed = nullptr;
  m::size_t* after_close_failed = nullptr;
  m::size_t* unexpected_after_close = nullptr;
};

static void* submit_gate_holder_thread(void* p) {
  auto* args = static_cast<submit_gate_holder_args*>(p);
  m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);

  auto permit = args->gate->try_acquire();
  if (!permit) {
    m::atomic_fetch_add(args->acquire_failed, m::size_t{1},
                        m::memory_order::release);
    return nullptr;
  }

  m::atomic_fetch_add(args->active, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(args->release, m::memory_order::acquire) == 0)
    yield_cpu();

  permit->release();
  auto after_close = args->gate->try_acquire();
  if (after_close) {
    after_close->release();
    m::atomic_fetch_add(args->unexpected_after_close, m::size_t{1},
                        m::memory_order::release);
  } else {
    m::atomic_fetch_add(args->after_close_failed, m::size_t{1},
                        m::memory_order::release);
  }

  return nullptr;
}

struct submit_gate_closer_args {
  m::detail::submit_gate* gate = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* done = nullptr;
};

static void* submit_gate_closer_thread(void* p) {
  auto* args = static_cast<submit_gate_closer_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  args->gate->close_and_wait();
  m::atomic_store(args->done, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static void test_submit_gate_close_wait() {
  static constexpr m::size_t nthreads = 8;

  m::detail::submit_gate gate;
  m::size_t release = 0;
  m::size_t started = 0;
  m::size_t active = 0;
  m::size_t acquire_failed = 0;
  m::size_t after_close_failed = 0;
  m::size_t unexpected_after_close = 0;
  pthread_t threads[nthreads]{};
  submit_gate_holder_args args[nthreads]{};
  m::size_t created = 0;

  for (m::size_t i = 0; i < nthreads; ++i) {
    args[i] = submit_gate_holder_args{&gate,
                                      &release,
                                      &started,
                                      &active,
                                      &acquire_failed,
                                      &after_close_failed,
                                      &unexpected_after_close};
    int const rc = pthread_create(&threads[i], nullptr,
                                  &submit_gate_holder_thread, &args[i]);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  wait_until_at_least(&started, created);
  while (load_size(&active) + load_size(&acquire_failed) < created) yield_cpu();
  CHECK(load_size(&acquire_failed) == 0);
  CHECK(gate.active_count() == created);

  m::size_t closer_entered = 0;
  m::size_t closer_done = 0;
  submit_gate_closer_args closer_args{&gate, &closer_entered, &closer_done};
  pthread_t closer{};
  int const close_rc = pthread_create(&closer, nullptr,
                                      &submit_gate_closer_thread, &closer_args);
  CHECK(close_rc == 0);
  if (close_rc != 0) {
    m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < created; ++i)
      CHECK(pthread_join(threads[i], nullptr) == 0);
    return;
  }

  wait_until_at_least(&closer_entered, 1);
  while (!gate.closed()) yield_cpu();
  CHECK(load_size(&closer_done) == 0);
  CHECK(gate.active_count() == created);

  auto rejected_while_active = gate.try_acquire();
  CHECK(!rejected_while_active);
  CHECK(gate.active_count() == created);

  m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);
  CHECK(pthread_join(closer, nullptr) == 0);

  CHECK(load_size(&closer_done) == 1);
  CHECK(load_size(&after_close_failed) == created);
  CHECK(load_size(&unexpected_after_close) == 0);
  CHECK(gate.closed());
  CHECK(gate.active_count() == 0);

  auto rejected = gate.try_acquire();
  CHECK(!rejected);
  CHECK(gate.active_count() == 0);
  gate.close_and_wait();
  CHECK(gate.closed());
  CHECK(gate.active_count() == 0);

  printf("PASS: submit_gate_close_wait\n");
}

struct stop_latch_thread_args {
  m::detail::stop_latch* latch = nullptr;
  m::size_t* start = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* owners = nullptr;
  m::size_t* waiters = nullptr;
  m::size_t* finish = nullptr;
  m::size_t* finish_stop_entered = nullptr;
  m::size_t* finish_stop_done = nullptr;
  m::size_t* returned_before_finish = nullptr;
  m::size_t* returned_before_finish_stop = nullptr;
  m::size_t* returned_before_stopped = nullptr;
};

static void* stop_latch_thread(void* p) {
  auto* args = static_cast<stop_latch_thread_args*>(p);
  m::atomic_fetch_add(args->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(args->start, m::memory_order::acquire) == 0)
    yield_cpu();

  bool const owner = args->latch->begin_stop();
  if (owner) {
    m::atomic_fetch_add(args->owners, m::size_t{1}, m::memory_order::release);
    while (m::atomic_load(args->finish, m::memory_order::acquire) == 0)
      yield_cpu();

    // Keep a deliberate window after the test releases the owner but before
    // finish_stop() publishes stopped.  Waiters must still not return here.
    for (m::size_t i = 0; i < 10000; ++i) yield_cpu();

    m::atomic_store(args->finish_stop_entered, m::size_t{1},
                    m::memory_order::release);
    args->latch->finish_stop();
    m::atomic_store(args->finish_stop_done, m::size_t{1},
                    m::memory_order::release);
  } else {
    if (m::atomic_load(args->finish, m::memory_order::acquire) == 0)
      m::atomic_fetch_add(args->returned_before_finish, m::size_t{1},
                          m::memory_order::release);
    if (m::atomic_load(args->finish_stop_entered, m::memory_order::acquire) ==
        0)
      m::atomic_fetch_add(args->returned_before_finish_stop, m::size_t{1},
                          m::memory_order::release);
    if (args->latch->state() != m::detail::stop_latch::state_stopped)
      m::atomic_fetch_add(args->returned_before_stopped, m::size_t{1},
                          m::memory_order::release);
    m::atomic_fetch_add(args->waiters, m::size_t{1}, m::memory_order::release);
  }

  return nullptr;
}

static void test_stop_latch_concurrent_callers() {
  static constexpr m::size_t nthreads = 8;

  m::detail::stop_latch latch;
  m::size_t start = 0;
  m::size_t entered = 0;
  m::size_t owners = 0;
  m::size_t waiters = 0;
  m::size_t finish = 0;
  m::size_t finish_stop_entered = 0;
  m::size_t finish_stop_done = 0;
  m::size_t returned_before_finish = 0;
  m::size_t returned_before_finish_stop = 0;
  m::size_t returned_before_stopped = 0;
  pthread_t threads[nthreads]{};
  stop_latch_thread_args args{&latch,
                              &start,
                              &entered,
                              &owners,
                              &waiters,
                              &finish,
                              &finish_stop_entered,
                              &finish_stop_done,
                              &returned_before_finish,
                              &returned_before_finish_stop,
                              &returned_before_stopped};
  m::size_t created = 0;

  for (m::size_t i = 0; i < nthreads; ++i) {
    int const rc =
        pthread_create(&threads[i], nullptr, &stop_latch_thread, &args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  if (created == 0) return;

  wait_until_at_least(&entered, created);
  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  wait_until_at_least(&owners, 1);
  CHECK(latch.state() == m::detail::stop_latch::state_stopping);

  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&owners) == 1);
  CHECK(load_size(&returned_before_finish) == 0);

  m::atomic_store(&finish, m::size_t{1}, m::memory_order::release);
  while (load_size(&finish_stop_entered) == 0) {
    CHECK(load_size(&waiters) == 0);
    CHECK(load_size(&returned_before_finish_stop) == 0);
    CHECK(load_size(&returned_before_stopped) == 0);
    yield_cpu();
  }

  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  CHECK(load_size(&owners) == 1);
  CHECK(load_size(&waiters) == created - 1);
  CHECK(load_size(&finish_stop_done) == 1);
  CHECK(load_size(&returned_before_finish) == 0);
  CHECK(load_size(&returned_before_finish_stop) == 0);
  CHECK(load_size(&returned_before_stopped) == 0);
  CHECK(latch.stopped());
  CHECK(!latch.begin_stop());

  printf("PASS: stop_latch_concurrent_callers\n");
}

struct drain_lock_thread_args {
  m::detail::destroy_drain_lock* lock = nullptr;
  m::size_t* start = nullptr;
  m::size_t* inside = nullptr;
  m::size_t* entries = nullptr;
  m::size_t* violations = nullptr;
};

static void* drain_lock_thread(void* p) {
  auto* args = static_cast<drain_lock_thread_args*>(p);
  while (m::atomic_load(args->start, m::memory_order::acquire) == 0)
    yield_cpu();

  {
    auto guard = args->lock->lock();
    auto const old_inside = m::atomic_fetch_add(args->inside, m::size_t{1},
                                                m::memory_order::acq_rel);
    if (old_inside != 0)
      m::atomic_fetch_add(args->violations, m::size_t{1},
                          m::memory_order::release);

    for (m::size_t i = 0; i < 1000; ++i) yield_cpu();

    auto const old_after = m::atomic_fetch_sub(args->inside, m::size_t{1},
                                               m::memory_order::acq_rel);
    if (old_after != 1)
      m::atomic_fetch_add(args->violations, m::size_t{1},
                          m::memory_order::release);
  }

  m::atomic_fetch_add(args->entries, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static void test_destroy_drain_lock_serializes() {
  static constexpr m::size_t nthreads = 8;

  m::detail::destroy_drain_lock lock;
  auto final_drain = lock.lock();
  m::size_t start = 0;
  m::size_t inside = 0;
  m::size_t entries = 0;
  m::size_t violations = 0;
  pthread_t threads[nthreads]{};
  drain_lock_thread_args args{&lock, &start, &inside, &entries, &violations};
  m::size_t created = 0;

  for (m::size_t i = 0; i < nthreads; ++i) {
    int const rc =
        pthread_create(&threads[i], nullptr, &drain_lock_thread, &args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&entries) == 0);
  CHECK(load_size(&inside) == 0);

  final_drain.release();
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  CHECK(load_size(&entries) == created);
  CHECK(load_size(&inside) == 0);
  CHECK(load_size(&violations) == 0);

  auto guard = lock.lock();
  CHECK(guard.owns_lock());
  guard.release();

  printf("PASS: destroy_drain_lock_serializes\n");
}

// ── D9 shared executor core / handle ABI tests ─────────────────────

struct fake_shared_core : m::detail::executor_core_base {
  m::detail::submit_gate submit_gate;
  m::detail::stop_latch stop_latch;
  m::detail::destroy_drain_lock drain_lock;
  m::size_t* destroyed_counter;
  m::size_t accepted_posts = 0;
  m::size_t rejected_posts = 0;
  m::size_t priority_posts = 0;
  m::size_t last_priority = 0;
  m::size_t destroy_enqueues = 0;
  m::size_t drain_entries = 0;
  m::size_t drain_inside = 0;
  m::size_t drain_violations = 0;
  m::size_t final_drain_entered = 0;
  m::size_t block_final_drain = 0;
  m::size_t release_final_drain = 1;
  m::size_t stop_done = 0;
  bool capture_next_post = false;
  std::coroutine_handle<> captured_post{};

  explicit fake_shared_core(m::size_t* destroyed) noexcept
      : m::detail::executor_core_base{
            &m::detail::executor_core_base::destroy_as<fake_shared_core>},
        destroyed_counter{destroyed} {}

  ~fake_shared_core() noexcept {
    m::atomic_fetch_add(destroyed_counter, m::size_t{1},
                        m::memory_order::release);
  }

  bool try_post(std::coroutine_handle<> h) noexcept {
    auto permit = submit_gate.try_acquire();
    if (!permit) {
      m::atomic_fetch_add(&rejected_posts, m::size_t{1},
                          m::memory_order::release);
      return false;
    }

    if (capture_next_post) {
      if (captured_post) m::trap();
      captured_post = h;
      capture_next_post = false;
    }
    m::atomic_fetch_add(&accepted_posts, m::size_t{1},
                        m::memory_order::release);
    return true;
  }

  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) m::trap();
  }

  void post(std::coroutine_handle<> h, m::priority_t prio) noexcept {
    m::atomic_store(&last_priority, static_cast<m::size_t>(prio),
                    m::memory_order::release);
    m::atomic_fetch_add(&priority_posts, m::size_t{1},
                        m::memory_order::release);
    post(h);
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    if (running_in_this_thread()) return h;
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept { return false; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (!h) return;
    auto permit = submit_gate.try_acquire();
    if (!permit) m::trap();
    m::atomic_fetch_add(&destroy_enqueues, m::size_t{1},
                        m::memory_order::release);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    enqueue_destroy(h);
  }

  size_t drain_destroy(size_t n) noexcept {
    auto guard = drain_lock.lock();
    auto const old_inside = m::atomic_fetch_add(&drain_inside, m::size_t{1},
                                                m::memory_order::acq_rel);
    if (old_inside != 0)
      m::atomic_fetch_add(&drain_violations, m::size_t{1},
                          m::memory_order::release);

    for (m::size_t i = 0; i < 1000; ++i) yield_cpu();

    auto const old_after = m::atomic_fetch_sub(&drain_inside, m::size_t{1},
                                               m::memory_order::acq_rel);
    if (old_after != 1)
      m::atomic_fetch_add(&drain_violations, m::size_t{1},
                          m::memory_order::release);

    m::atomic_fetch_add(&drain_entries, m::size_t{1}, m::memory_order::release);
    return n == 0 ? 0 : 1;
  }

  void stop() noexcept {
    if (!stop_latch.begin_stop()) return;

    submit_gate.close_and_wait();
    {
      auto final_drain = drain_lock.lock();
      m::atomic_store(&final_drain_entered, m::size_t{1},
                      m::memory_order::release);
      while (
          m::atomic_load(&block_final_drain, m::memory_order::acquire) != 0 &&
          m::atomic_load(&release_final_drain, m::memory_order::acquire) == 0)
        yield_cpu();
    }
    m::atomic_store(&stop_done, m::size_t{1}, m::memory_order::release);
    stop_latch.finish_stop();
  }
};

struct fake_shared_executor {
  fake_shared_core* core_;

  explicit fake_shared_executor(fake_shared_core* core) noexcept
      : core_{core} {}

  ~fake_shared_executor() noexcept { destroy_owner(); }

  void destroy_owner() noexcept {
    if (!core_) return;
    core_->stop();
    core_->release_owner();
    core_ = nullptr;
  }

  m::executor_handle share() noexcept;

  bool try_post(std::coroutine_handle<> h) noexcept {
    return core_->try_post(h);
  }
  void post(std::coroutine_handle<> h) noexcept { core_->post(h); }
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return core_->dispatch(h);
  }
  bool running_in_this_thread() const noexcept {
    return core_->running_in_this_thread();
  }
  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy(h);
  }
  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy_from_final_suspend(h);
  }
  size_t drain_destroy(size_t n) noexcept { return core_->drain_destroy(n); }
  void stop() noexcept { core_->stop(); }
};

struct fake_legacy_executor {
  fake_legacy_executor() noexcept = default;
  fake_legacy_executor(fake_legacy_executor const&) = delete;
  fake_legacy_executor& operator=(fake_legacy_executor const&) = delete;

  void post(std::coroutine_handle<>) noexcept {}
  std::coroutine_handle<> dispatch(std::coroutine_handle<>) noexcept {
    return std::noop_coroutine();
  }
  bool running_in_this_thread() const noexcept { return false; }
  void enqueue_destroy(std::coroutine_handle<>) noexcept {}
  size_t drain_destroy(size_t) noexcept { return 0; }
};

static m::executor_core_vtable const fake_shared_core_vtable{
    [](void* p) noexcept { static_cast<fake_shared_core*>(p)->retain(); },
    [](void* p) noexcept { static_cast<fake_shared_core*>(p)->release(); },
    [](void const* p) noexcept -> void const* { return p; },
    [](void const*) noexcept -> void const* { return nullptr; },
    [](void* p, std::coroutine_handle<> h) noexcept -> bool {
      return static_cast<fake_shared_core*>(p)->try_post(h);
    },
    [](void* p, std::coroutine_handle<> h) noexcept {
      static_cast<fake_shared_core*>(p)->post(h);
    },
    [](void* p, std::coroutine_handle<> h) noexcept -> std::coroutine_handle<> {
      return static_cast<fake_shared_core*>(p)->dispatch(h);
    },
    [](void const* p) noexcept -> bool {
      return static_cast<fake_shared_core const*>(p)->running_in_this_thread();
    },
    [](void* p, std::coroutine_handle<> h) noexcept {
      static_cast<fake_shared_core*>(p)->enqueue_destroy(h);
    },
    [](void* p, std::coroutine_handle<> h) noexcept {
      static_cast<fake_shared_core*>(p)->enqueue_destroy_from_final_suspend(h);
    },
    [](void* p, size_t n) noexcept -> size_t {
      return static_cast<fake_shared_core*>(p)->drain_destroy(n);
    },
    [](void* p) noexcept { static_cast<fake_shared_core*>(p)->stop(); },
};

namespace ogi {
template <>
struct executor_core_traits<::fake_shared_executor> {
  static constexpr bool enabled = true;
  using core_type = ::fake_shared_core;
  static core_type* core(::fake_shared_executor& ex) noexcept {
    return ex.core_;
  }
  static executor_core_vtable const* vtable() noexcept {
    return &::fake_shared_core_vtable;
  }
};
}  // namespace ogi

m::executor_handle fake_shared_executor::share() noexcept {
  return m::executor_handle{*this};
}

static_assert(m::Executor<fake_shared_executor>);
static_assert(m::Executor<fake_legacy_executor>);
static_assert(m::SharedExecutorCore<fake_shared_executor>);
static_assert(!m::SharedExecutorCore<fake_legacy_executor>);
static_assert(m::Executor<m::work_stealing_executor<>::handle const>);
static_assert(m::SharedExecutorCore<m::work_stealing_executor<>::handle const>);

static void
test_strand_owned_base_handle_retains_base_core_after_owner_destroy() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  auto* ex = new fake_shared_executor{core};

  CHECK(core->strong_refs_for_test() == 1);
  auto* s = new shared_lifetime_strand{ex->share()};
  CHECK(core->strong_refs_for_test() == 2);

  delete ex;
  CHECK(load_size(&destroyed) == 0);
  CHECK(core->strong_refs_for_test() == 1);
  CHECK(load_size(&core->stop_done) == 1);

  once_counts counts{};
  {
    auto task = make_once(&counts);
    bool const accepted = s->try_post(task.raw());
    CHECK(!accepted);
    if (accepted) task.release();
  }
  CHECK(load_size(&counts.resumed) == 0);
  CHECK(load_size(&counts.destroyed) == 1);
  CHECK(load_size(&core->rejected_posts) == 1);

  delete s;
  CHECK(load_size(&destroyed) == 1);

  printf(
      "PASS: strand_owned_base_handle_retains_base_core_after_owner_destroy\n");
}

static void test_executor_handle_retains_and_releases_fake_core() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};

  CHECK(core->strong_refs_for_test() == 1);
  {
    auto h = ex.share();
    CHECK(core->strong_refs_for_test() == 2);
    CHECK(h.identity_key() == core);

    {
      auto h2 = h;
      CHECK(core->strong_refs_for_test() == 3);
      auto h3 = m::move(h2);
      CHECK(!h2);
      CHECK(core->strong_refs_for_test() == 3);
      CHECK(same_executor(h, h3));
    }
    CHECK(core->strong_refs_for_test() == 2);

    m::executor_handle assigned;
    assigned = h;
    CHECK(core->strong_refs_for_test() == 3);
    assigned.reset();
    CHECK(core->strong_refs_for_test() == 2);
  }

  CHECK(core->strong_refs_for_test() == 1);
  CHECK(load_size(&destroyed) == 0);
  ex.destroy_owner();
  CHECK(load_size(&destroyed) == 1);

  printf("PASS: executor_handle_retains_and_releases_fake_core\n");
}

static void test_executor_handle_rejects_after_owner_destroy() {
  m::size_t destroyed = 0;
  auto* ex = new fake_shared_executor{new fake_shared_core{&destroyed}};
  auto* core = ex->core_;
  auto h = ex->share();

  CHECK(core->strong_refs_for_test() == 2);
  CHECK(h.try_post(std::noop_coroutine()));
  CHECK(load_size(&core->accepted_posts) == 1);

  delete ex;
  CHECK(load_size(&destroyed) == 0);
  CHECK(core->owner_released());
  CHECK(core->strong_refs_for_test() == 1);

  CHECK(!h.try_post(std::noop_coroutine()));
  CHECK(load_size(&core->rejected_posts) == 1);
  h.stop();
  CHECK(load_size(&core->stop_done) == 1);
  CHECK(h.drain_destroy(1) == 1);

  h.reset();
  CHECK(load_size(&destroyed) == 1);

  printf("PASS: executor_handle_rejects_after_owner_destroy\n");
}

struct fake_handle_stop_args {
  m::executor_handle* handle = nullptr;
};

static void* fake_handle_stop_thread(void* p) {
  auto* args = static_cast<fake_handle_stop_args*>(p);
  args->handle->stop();
  return nullptr;
}

struct fake_handle_drain_args {
  m::executor_handle* handle = nullptr;
  m::size_t* start = nullptr;
  m::size_t* entries = nullptr;
  m::size_t* bad_returns = nullptr;
};

static void* fake_handle_drain_thread(void* p) {
  auto* args = static_cast<fake_handle_drain_args*>(p);
  while (m::atomic_load(args->start, m::memory_order::acquire) == 0)
    yield_cpu();

  if (args->handle->drain_destroy(1) != 1)
    m::atomic_fetch_add(args->bad_returns, m::size_t{1},
                        m::memory_order::release);
  m::atomic_fetch_add(args->entries, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static void test_executor_handle_drain_serializes_with_stop() {
  static constexpr m::size_t nthreads = 6;

  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  auto h = ex.share();

  m::atomic_store(&core->block_final_drain, m::size_t{1},
                  m::memory_order::release);
  m::atomic_store(&core->release_final_drain, m::size_t{0},
                  m::memory_order::release);

  fake_handle_stop_args stop_args{&h};
  pthread_t stopper{};
  int const stop_rc =
      pthread_create(&stopper, nullptr, &fake_handle_stop_thread, &stop_args);
  CHECK(stop_rc == 0);
  if (stop_rc != 0) {
    m::atomic_store(&core->block_final_drain, m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&core->release_final_drain, m::size_t{1},
                    m::memory_order::release);
    h.reset();
    ex.destroy_owner();
    return;
  }
  wait_until_at_least(&core->final_drain_entered, 1);

  m::size_t start = 0;
  m::size_t entries = 0;
  m::size_t bad_returns = 0;
  pthread_t threads[nthreads]{};
  fake_handle_drain_args drain_args{&h, &start, &entries, &bad_returns};
  m::size_t created = 0;

  for (m::size_t i = 0; i < nthreads; ++i) {
    int const rc = pthread_create(&threads[i], nullptr,
                                  &fake_handle_drain_thread, &drain_args);
    CHECK(rc == 0);
    if (rc != 0) break;
    ++created;
  }

  m::atomic_store(&start, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < 10000; ++i) yield_cpu();
  CHECK(load_size(&entries) == 0);
  CHECK(load_size(&core->drain_entries) == 0);

  m::atomic_store(&core->release_final_drain, m::size_t{1},
                  m::memory_order::release);
  CHECK(pthread_join(stopper, nullptr) == 0);
  for (m::size_t i = 0; i < created; ++i)
    CHECK(pthread_join(threads[i], nullptr) == 0);

  CHECK(load_size(&core->stop_done) == 1);
  CHECK(load_size(&entries) == created);
  CHECK(load_size(&bad_returns) == 0);
  CHECK(load_size(&core->drain_entries) == created);
  CHECK(load_size(&core->drain_violations) == 0);
  CHECK(!h.try_post(std::noop_coroutine()));

  h.reset();
  CHECK(load_size(&destroyed) == 0);
  ex.destroy_owner();
  CHECK(load_size(&destroyed) == 1);

  printf("PASS: executor_handle_drain_serializes_with_stop\n");
}

static m::task<void> fake_shared_owner_task() { co_return; }

static m::task<void> fake_shared_spawn_root_task() { co_return; }

struct lifetime_cancel_trait {
  static constexpr m::scheduler_kind scheduler =
      m::scheduler_kind::work_stealing;
  static constexpr m::priority_t priority = 1;
  static constexpr m::cancel_kind cancellation = m::cancel_kind::stop_token;
  static constexpr m::context_kind context = m::context_kind::both;
  static constexpr m::error_kind error_mode = m::error_kind::fail_fast;
  using frame_provider = m::hosted_cache_aligned_frame_provider;
  static constexpr m::sync_kind sync_level = m::sync_kind::minimal;
};
static_assert(m::validate_coro_trait_dag<lifetime_cancel_trait>());

struct shared_handle_cancel_root_state {
  m::size_t started = 0;
  m::size_t pre_stop_checks = 0;
  m::size_t cancel_seen = 0;
};

static m::task<void, lifetime_cancel_trait> shared_handle_cancel_root_task(
    m::executor_handle handle, shared_handle_cancel_root_state* state) {
  co_await m::schedule_on(handle);
  m::atomic_store(&state->started, m::size_t{1}, m::memory_order::release);

  for (;;) {
    if (co_await m::cancel_point{}) {
      m::atomic_store(&state->cancel_seen, m::size_t{1},
                      m::memory_order::release);
      co_return;
    }
    m::atomic_fetch_add(&state->pre_stop_checks, m::size_t{1},
                        m::memory_order::release);
    for (int i = 0; i < 128; ++i) yield_cpu();
  }
}

struct simple_suspend_task {
  struct promise_type {
    simple_suspend_task get_return_object() noexcept {
      return simple_suspend_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  handle_type handle{};

  explicit simple_suspend_task(handle_type h) noexcept : handle{h} {}
  simple_suspend_task(simple_suspend_task&& other) noexcept
      : handle{other.handle} {
    other.handle = {};
  }
  simple_suspend_task& operator=(simple_suspend_task&& other) noexcept {
    if (this != &other) {
      destroy_now();
      handle = other.handle;
      other.handle = {};
    }
    return *this;
  }
  ~simple_suspend_task() noexcept { destroy_now(); }

  simple_suspend_task(simple_suspend_task const&) = delete;
  simple_suspend_task& operator=(simple_suspend_task const&) = delete;

  void start() noexcept { handle.resume(); }

  void destroy_now() noexcept {
    if (handle) {
      auto h = handle;
      handle = {};
      h.destroy();
    }
  }
};

static simple_suspend_task schedule_dispatch_chain_task(
    m::executor_handle* handle, m::size_t* stage) {
  m::atomic_store(stage, m::size_t{1}, m::memory_order::release);
  co_await m::schedule_on(*handle);
  m::atomic_store(stage, m::size_t{2}, m::memory_order::release);
  co_await m::dispatch_on(*handle);
  m::atomic_store(stage, m::size_t{3}, m::memory_order::release);
}

static simple_suspend_task event_wait_task(m::async_event* event,
                                           m::size_t* resumed) {
  co_await event->wait();
  m::atomic_store(resumed, m::size_t{1}, m::memory_order::release);
}

static void test_schedule_dispatch_handle_chain_retains_core() {
  m::size_t destroyed = 0;
  m::size_t stage = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  auto handle = ex.share();

  core->capture_next_post = true;
  auto task = schedule_dispatch_chain_task(&handle, &stage);
  task.start();
  CHECK(load_size(&stage) == 1);
  CHECK(load_size(&core->accepted_posts) == 1);
  CHECK(static_cast<bool>(core->captured_post));
  CHECK(core->strong_refs_for_test() >= 3);

  auto first = core->captured_post;
  core->captured_post = {};
  core->capture_next_post = true;
  first.resume();
  CHECK(load_size(&stage) == 2);
  CHECK(load_size(&core->accepted_posts) == 2);
  CHECK(static_cast<bool>(core->captured_post));
  CHECK(core->strong_refs_for_test() >= 3);

  handle.reset();
  ex.destroy_owner();
  CHECK(load_size(&destroyed) == 0);

  auto second = core->captured_post;
  core->captured_post = {};
  second.resume();
  CHECK(load_size(&stage) == 3);
  task.destroy_now();
  CHECK(load_size(&destroyed) == 1);

  printf("PASS: schedule_dispatch_handle_chain_retains_core\n");
}

static void test_executor_bound_event_uses_lifetime_aware_ref() {
  m::size_t destroyed = 0;
  m::size_t resumed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  auto handle = ex.share();

  {
    m::async_event event{m::executor_ref{handle}};
    CHECK(core->strong_refs_for_test() == 3);
    handle.reset();
    CHECK(core->strong_refs_for_test() == 2);

    auto task = event_wait_task(&event, &resumed);
    task.start();
    CHECK(load_size(&resumed) == 0);

    core->capture_next_post = true;
    event.set();
    CHECK(load_size(&core->accepted_posts) == 1);
    CHECK(static_cast<bool>(core->captured_post));

    auto posted = core->captured_post;
    core->captured_post = {};
    posted.resume();
    CHECK(load_size(&resumed) == 1);
    task.destroy_now();
  }

  CHECK(core->strong_refs_for_test() == 1);
  ex.destroy_owner();
  CHECK(load_size(&destroyed) == 1);

  printf("PASS: executor_bound_event_uses_lifetime_aware_ref\n");
}

static void test_parallel_for_handle_awaiter_retains_core() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  auto handle = ex.share();
  int value = 0;
  m::span<int> range{&value, 1};

  {
    auto awaiter = m::parallel_for(handle, range, [](int& v) { ++v; });
    CHECK(core->strong_refs_for_test() == 3);
    handle.reset();
    CHECK(core->strong_refs_for_test() == 2);
    ex.destroy_owner();
    CHECK(load_size(&destroyed) == 0);
    CHECK(awaiter.await_ready() == false);
  }

  CHECK(load_size(&destroyed) == 1);

  fake_legacy_executor legacy{};
  m::span<int> empty{&value, 0};
  auto legacy_awaiter = m::parallel_for(legacy, empty, [](int& v) { ++v; });
  CHECK(legacy_awaiter.await_ready());

  printf("PASS: parallel_for_handle_awaiter_retains_core\n");
}

static void test_parallel_for_shared_executor_awaiter_retains_core() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  int value = 0;
  m::span<int> range{&value, 1};

  {
    auto awaiter = m::parallel_for(ex, range, [](int& v) { ++v; });
    CHECK(core->strong_refs_for_test() == 2);
    ex.destroy_owner();
    CHECK(load_size(&destroyed) == 0);
    CHECK(awaiter.await_ready() == false);
  }

  CHECK(load_size(&destroyed) == 1);

  printf("PASS: parallel_for_shared_executor_awaiter_retains_core\n");
}

static void test_parallel_for_shared_priority_path() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  int value = 0;
  m::span<int> range{&value, 1};

  {
    m::parallel_for_options options{};
    options.prio = 7;
    options.chunk_size = 1;
    options.target_chunk_count = 1;
    auto awaiter = m::parallel_for<m::inline_trait>(
        ex, range, [](int& v) { ++v; }, options);
    CHECK(core->strong_refs_for_test() == 2);

    core->capture_next_post = true;
    auto transfer = awaiter.await_suspend(std::noop_coroutine());
    CHECK(transfer == std::noop_coroutine());
    CHECK(load_size(&core->priority_posts) == 1);
    CHECK(load_size(&core->last_priority) == 7);
    CHECK(load_size(&core->accepted_posts) == 1);
    CHECK(static_cast<bool>(core->captured_post));

    auto posted = core->captured_post;
    core->captured_post = {};
    posted.resume();
    awaiter.await_resume();
    CHECK(value == 1);

    ex.destroy_owner();
    CHECK(load_size(&destroyed) == 0);
  }

  CHECK(load_size(&destroyed) == 1);

  printf("PASS: parallel_for_shared_priority_path\n");
}

static void child_parallel_for_erased_priority_traps() noexcept {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  auto handle = ex.share();
  int value = 0;
  m::span<int> range{&value, 1};
  auto awaiter = m::parallel_for<m::inline_trait>(
      handle, range, [](int& v) { ++v; }, static_cast<m::priority_t>(1), 1, 1);
  (void)awaiter.await_suspend(std::noop_coroutine());
}

static void test_parallel_for_erased_priority_rejected() {
  CHECK(child_exits_by_signal(&child_parallel_for_erased_priority_traps,
                              "parallel_for erased priority"));
  printf("PASS: parallel_for_erased_priority_rejected\n");
}

static void test_const_typed_handle_shared_lifetime_paths_compile() {
  m::work_stealing_executor<> exec{1};
  auto const typed = exec.share_typed();

  m::executor_ref ref{typed};
  m::executor_handle erased{typed};
  auto schedule = m::schedule_on(typed);
  auto dispatch = m::dispatch_on(typed);
  m::resume_via_post resume{typed, std::noop_coroutine()};

  int value = 0;
  m::span<int> range{&value, 1};
  auto awaiter = m::parallel_for(
      typed, range, [](int& v) { ++v; }, static_cast<m::priority_t>(3), 1, 1);

  CHECK(static_cast<bool>(ref));
  CHECK(static_cast<bool>(erased));
  (void)schedule;
  (void)dispatch;
  (void)resume;
  (void)awaiter;

  printf("PASS: const_typed_handle_shared_lifetime_paths_compile\n");
}

static void test_resume_via_post_stop_callback_retains_core() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  auto handle = ex.share();
  m::stop_source source{};

  {
    m::stop_callback callback{
        source.get_token(), m::resume_via_post{handle, std::noop_coroutine()}};
    CHECK(core->strong_refs_for_test() == 3);
    handle.reset();
    CHECK(core->strong_refs_for_test() == 2);

    core->capture_next_post = true;
    source.request_stop();
    CHECK(load_size(&core->accepted_posts) == 1);
    CHECK(core->captured_post == std::noop_coroutine());
    core->captured_post = {};
  }

  CHECK(core->strong_refs_for_test() == 1);
  ex.destroy_owner();
  CHECK(load_size(&destroyed) == 1);

  fake_legacy_executor legacy{};
  m::stop_source legacy_source{};
  m::stop_callback legacy_callback{
      legacy_source.get_token(),
      m::resume_via_post{legacy, std::noop_coroutine()}};
  legacy_source.request_stop();

  printf("PASS: resume_via_post_stop_callback_retains_core\n");
}

static void test_spawn_detached_handle_root_promise_keeps_fake_core_alive() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};
  auto handle = ex.share();
  auto copied_handle = handle;

  CHECK(core->strong_refs_for_test() == 3);
  core->capture_next_post = true;
  m::spawn_detached(copied_handle,
                    [] { return fake_shared_spawn_root_task(); });
  CHECK(load_size(&core->accepted_posts) == 1);
  CHECK(static_cast<bool>(core->captured_post));
  CHECK(core->strong_refs_for_test() == 4);

  copied_handle.reset();
  CHECK(core->strong_refs_for_test() == 3);
  handle.reset();
  CHECK(core->strong_refs_for_test() == 2);

  ex.destroy_owner();
  CHECK(core->owner_released());
  CHECK(core->strong_refs_for_test() == 1);
  CHECK(load_size(&destroyed) == 0);

  auto posted = core->captured_post;
  core->captured_post = {};
  posted.destroy();
  CHECK(load_size(&destroyed) == 1);

  printf("PASS: spawn_detached_handle_root_promise_keeps_fake_core_alive\n");
}

static void test_shared_handle_cancellable_root_join_before_wrapper_destroy() {
  auto* exec = new m::work_stealing_executor<lifetime_cancel_trait>{2};
  auto handle = exec->share();
  shared_handle_cancel_root_state state;
  m::optional<m::task<void, lifetime_cancel_trait>> root;

  {
    m::detail::current_owner_guard owner{m::executor_ref{handle}};
    root.emplace(shared_handle_cancel_root_task(handle, &state));
  }

  m::test::task_completion done;
  done.arm(*root);
  handle.post(root->handle());

  wait_until_at_least(&state.started, 1);
  wait_until_at_least(&state.pre_stop_checks, 1);
  CHECK(load_size(&state.cancel_seen) == 0);

  CHECK(root->request_cancel());
  done.wait();
  CHECK(load_size(&state.cancel_seen) == 1);

  // The task frame is released while the public wrapper is still alive, so the
  // explicit stop/join protocol does not depend on post-after-stop behaviour.
  root.reset();
  delete exec;

  CHECK(!handle.try_post(std::noop_coroutine()));
  handle.reset();

  printf("PASS: shared_handle_cancellable_root_join_before_wrapper_destroy\n");
}

static bool async_fd_style_target_is_internal(
    m::executor_ref selected, fake_shared_executor& reactor_like) noexcept {
  return selected.refers_to(reactor_like);
}

static void test_executor_ref_retains_and_releases_fake_core() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};

  CHECK(core->strong_refs_for_test() == 1);
  {
    m::executor_ref r1{ex};
    CHECK(core->strong_refs_for_test() == 2);
    CHECK(r1.refers_to(ex));

    {
      m::executor_ref r2{r1};
      CHECK(core->strong_refs_for_test() == 3);
      m::executor_ref r3{m::move(r2)};
      CHECK(!r2);
      CHECK(core->strong_refs_for_test() == 3);
      CHECK(same_executor(r1, r3));

      m::executor_ref assigned;
      assigned = r3;
      CHECK(core->strong_refs_for_test() == 4);
      assigned = nullptr;
      CHECK(core->strong_refs_for_test() == 3);
    }

    CHECK(core->strong_refs_for_test() == 2);

    auto h = ex.share();
    CHECK(core->strong_refs_for_test() == 3);
    {
      m::executor_ref from_handle{h};
      CHECK(core->strong_refs_for_test() == 4);
      CHECK(same_executor(r1, from_handle));
      CHECK(from_handle.refers_to(ex));
    }
    CHECK(core->strong_refs_for_test() == 3);
  }

  CHECK(core->strong_refs_for_test() == 1);
  CHECK(load_size(&destroyed) == 0);
  ex.destroy_owner();
  CHECK(load_size(&destroyed) == 1);

  printf("PASS: executor_ref_retains_and_releases_fake_core\n");
}

static void test_executor_ref_task_promise_keeps_fake_core_alive() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};

  {
    m::optional<m::task<void>> task;
    {
      m::detail::current_owner_guard owner{m::executor_ref{ex}};
      task.emplace(fake_shared_owner_task());
    }

    CHECK(core->strong_refs_for_test() == 2);
    ex.destroy_owner();
    CHECK(core->owner_released());
    CHECK(core->strong_refs_for_test() == 1);
    CHECK(load_size(&destroyed) == 0);

    task.reset();
    CHECK(load_size(&destroyed) == 1);
  }

  printf("PASS: executor_ref_task_promise_keeps_fake_core_alive\n");
}

static void test_executor_ref_legacy_noop_lifetime_behavior() {
  fake_legacy_executor legacy{};
  fake_legacy_executor other{};

  m::executor_ref r1{legacy};
  m::executor_ref r2{r1};
  m::executor_ref r3{other};
  m::executor_ref moved{m::move(r2)};

  CHECK(!r2);
  CHECK(r1.refers_to(legacy));
  CHECK(moved.refers_to(legacy));
  CHECK(same_executor(r1, moved));
  CHECK(!same_executor(r1, r3));
  CHECK(!r1.refers_to(other));

  r1 = nullptr;
  moved.reset();
  r3.reset();

  printf("PASS: executor_ref_legacy_noop_lifetime_behavior\n");
}

static void test_executor_ref_identity_for_wrapper_handle_and_async_fd_style() {
  m::size_t destroyed = 0;
  auto* core = new fake_shared_core{&destroyed};
  fake_shared_executor ex{core};

  auto h = ex.share();
  m::executor_ref wrapper_ref{ex};
  m::executor_ref wrapper_ref2{ex};
  m::executor_ref handle_ref{h};
  m::executor_ref copied_handle_ref{handle_ref};

  CHECK(m::same_executor(ex, ex));
  CHECK(same_executor(wrapper_ref, wrapper_ref2));
  CHECK(same_executor(wrapper_ref, handle_ref));
  CHECK(same_executor(h, handle_ref));
  CHECK(same_executor(copied_handle_ref, wrapper_ref));
  CHECK(wrapper_ref.refers_to(ex));
  CHECK(handle_ref.refers_to(ex));
  CHECK(async_fd_style_target_is_internal(handle_ref, ex));

  fake_legacy_executor legacy{};
  m::executor_ref legacy_ref{legacy};
  CHECK(m::same_executor(legacy, legacy));
  CHECK(!m::same_executor(legacy, ex));
  CHECK(!same_executor(legacy_ref, wrapper_ref));
  CHECK(!async_fd_style_target_is_internal(legacy_ref, ex));

  copied_handle_ref.reset();
  handle_ref.reset();
  wrapper_ref2.reset();
  wrapper_ref.reset();
  h.reset();
  ex.destroy_owner();
  CHECK(load_size(&destroyed) == 1);

  printf("PASS: executor_ref_identity_for_wrapper_handle_and_async_fd_style\n");
}

int main(int argc, char** argv) {
  ogi::test::parse_args(argc, argv);

  test_manual_once_task_smoke();
  test_barrier_and_latch_smoke();
  run_producer_harness_smoke(false);
  test_thread_pool_try_post_races_stop(false);
  test_thread_pool_concurrent_stop_waits_for_join();
  test_thread_pool_enqueue_destroy_stop_paths();
  test_post_after_stop_death_helper();
  test_thread_pool_handle_producers_race_owner_destroy(false);
  test_thread_pool_lifetime_aware_task_final_suspend_owner_destroy();
  test_io_thread_try_post_races_stop(false);
  test_io_thread_concurrent_stop_waits_for_join();
  test_io_thread_enqueue_destroy_stop_paths();
  test_io_thread_run_accepted_work_completes_while_stop_waits();
  test_io_thread_after_stop_death_helper();
  test_io_thread_handle_producers_race_owner_destroy(false);
  test_io_thread_run_accepted_work_completes_across_owner_destroy();
  test_io_thread_handle_after_owner_destroy_paths();
  test_io_thread_lifetime_aware_task_final_suspend_owner_destroy();
  test_wse_try_post_races_stop(false);
  test_wse_priority_try_post_races_stop(false);
  test_wse_try_post_to_races_stop(false);
  test_wse_try_post_to_full_inbox_races_stop(false);
  test_wse_concurrent_stop_waits_for_join();
  test_wse_external_drain_waits_during_stop();
  test_wse_enqueue_destroy_stop_paths();
  test_wse_targeted_full_inbox_shared_fallback();
  test_wse_local_spill_full_shared_returns_false();
  test_wse_after_stop_death_helper();
  test_wse_handle_producers_race_owner_destroy(false);
  test_wse_typed_priority_handle_producers_race_owner_destroy(false);
  test_wse_typed_target_handle_producers_race_owner_destroy(false);
  test_wse_lifetime_aware_task_final_suspend_owner_destroy();
  test_wse_handle_after_owner_destroy_death_helper();
  test_strand_try_post_races_close(false);
  test_strand_close_drains_successful_posts_serially();
  test_strand_concurrent_close_waits_for_idle();
  test_strand_destructor_observes_in_progress_close();
  test_strand_after_close_death_helper();
  test_strand_handle_producers_race_owner_destroy(false);
  test_strand_base_capacity_rejection_does_not_consume();
  test_strand_owned_base_handle_keeps_base_core_until_idle();
  test_strand_owned_base_handle_retains_base_core_after_owner_destroy();
#ifdef __FreeBSD__
  test_reactor_try_post_races_stop(false);
  test_reactor_enqueue_destroy_stop_paths();
  test_reactor_concurrent_stop_waits_for_join();
  test_reactor_no_commands_after_live_validation();
  test_reactor_after_stop_death_helper();
  test_reactor_io_start_gate_waits_before_live_check();
  test_reactor_cancel_commands_after_gate_close();
  test_reactor_handle_producers_race_owner_destroy(false);
  test_reactor_descriptor_outlives_owner_after_clean_stop();
#endif
  test_executor_lifetime_race_stress_matrix(false);
  test_submit_gate_close_wait();
  test_stop_latch_concurrent_callers();
  test_destroy_drain_lock_serializes();
  test_executor_handle_retains_and_releases_fake_core();
  test_executor_handle_rejects_after_owner_destroy();
  test_executor_handle_drain_serializes_with_stop();
  test_schedule_dispatch_handle_chain_retains_core();
  test_executor_bound_event_uses_lifetime_aware_ref();
  test_parallel_for_handle_awaiter_retains_core();
  test_parallel_for_shared_executor_awaiter_retains_core();
  test_parallel_for_shared_priority_path();
  test_parallel_for_erased_priority_rejected();
  test_const_typed_handle_shared_lifetime_paths_compile();
  test_resume_via_post_stop_callback_retains_core();
  test_spawn_detached_handle_root_promise_keeps_fake_core_alive();
  test_shared_handle_cancellable_root_join_before_wrapper_destroy();
  test_executor_ref_retains_and_releases_fake_core();
  test_executor_ref_task_promise_keeps_fake_core_alive();
  test_executor_ref_legacy_noop_lifetime_behavior();
  test_executor_ref_identity_for_wrapper_handle_and_async_fd_style();

  if (ogi::test::slow()) {
    run_producer_harness_smoke(true);
    test_thread_pool_try_post_races_stop(true);
    test_thread_pool_handle_producers_race_owner_destroy(true);
    test_io_thread_try_post_races_stop(true);
    test_io_thread_handle_producers_race_owner_destroy(true);
    test_wse_try_post_races_stop(true);
    test_wse_priority_try_post_races_stop(true);
    test_wse_try_post_to_races_stop(true);
    test_wse_try_post_to_full_inbox_races_stop(true);
    test_wse_handle_producers_race_owner_destroy(true);
    test_wse_typed_priority_handle_producers_race_owner_destroy(true);
    test_wse_typed_target_handle_producers_race_owner_destroy(true);
    test_strand_try_post_races_close(true);
    test_strand_handle_producers_race_owner_destroy(true);
#ifdef __FreeBSD__
    test_reactor_try_post_races_stop(true);
    test_reactor_handle_producers_race_owner_destroy(true);
#endif
    test_executor_lifetime_race_stress_matrix(true);
  }

  return ogi::test::report("test_executor_lifetime");
}
