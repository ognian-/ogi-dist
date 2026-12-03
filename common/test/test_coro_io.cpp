#ifdef __linux__
#define OGI_CORO_REACTOR_TEST_HOOKS 1
#endif

#include <coroutine>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <ogi/type_traits.hpp>

#include <fcntl.h>
#include <sys/eventfd.h>
#endif

#include <ogi/coro/buffer.hpp>
#include <ogi/coro/execution_context.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_ref.hpp>
#ifdef __linux__
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/io_reactor.hpp>
#endif
#include <ogi/coro/io_result.hpp>
#include <ogi/coro/io_thread.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/stream.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/when_all.hpp>
#include <ogi/coro/when_any.hpp>
#include <ogi/atomic.hpp>
#include <ogi/thread_pool.hpp>

#include "coro_test_owner.hpp"

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

// ── compile-time checks ────────────────────────────────────────

static_assert(sizeof(ogi::executor_ref) == 2 * sizeof(void*));

static_assert(sizeof(ogi::promise_fields<ogi::cpu_trait>) >=
              4 * sizeof(std::coroutine_handle<>));

// IoAwaitable concept: mock with two-arg await_suspend.
struct mock_io_awaitable {
  bool await_ready() { return false; }
  void await_suspend(std::coroutine_handle<>, ogi::io_env const*) {}
  int await_resume() { return 0; }
};
static_assert(ogi::IoAwaitable<mock_io_awaitable>);

// Non-IoAwaitable: single-arg await_suspend.
struct mock_plain_awaitable {
  bool await_ready() { return false; }
  void await_suspend(std::coroutine_handle<>) {}
  void await_resume() {}
};
static_assert(!ogi::IoAwaitable<mock_plain_awaitable>);

static m::size_t context_destroy_order = 0;
static m::size_t context_a_destroyed_at = 0;
static m::size_t context_b_destroyed_at = 0;
static m::size_t context_stop_order = 0;
static m::size_t context_a_stopped_at = 0;
static m::size_t context_b_stopped_at = 0;

struct context_service_a {
  void stop() noexcept {
    context_a_stopped_at =
        m::atomic_fetch_add(&context_stop_order, m::size_t{1},
                            m::memory_order::relaxed) +
        1;
  }
  ~context_service_a() {
    context_a_destroyed_at =
        m::atomic_fetch_add(&context_destroy_order, m::size_t{1},
                            m::memory_order::relaxed) +
        1;
  }
};

struct context_service_b {
  context_service_a* dependency{};
  int value{};

  void stop() noexcept {
    context_b_stopped_at =
        m::atomic_fetch_add(&context_stop_order, m::size_t{1},
                            m::memory_order::relaxed) +
        1;
  }
  ~context_service_b() {
    context_b_destroyed_at =
        m::atomic_fetch_add(&context_destroy_order, m::size_t{1},
                            m::memory_order::relaxed) +
        1;
  }
};

struct context_missing_service {};
struct context_cycle_a {};
struct context_cycle_b {};
struct context_duplicate_dependency {};

namespace ogi {
template <>
struct service_traits<::context_service_b> {
  using dependencies = service_dependencies<::context_service_a>;
  static constexpr uint32_t required_capabilities =
      static_cast<uint32_t>(resource_capability::committed_memory);

  template <class Pack>
  static ::context_service_b* construct(void* storage, Pack& pack) noexcept {
    return ::new (storage)::context_service_b{
        &pack.template get<::context_service_a>(), 99};
  }

  static void stop(::context_service_b& service) noexcept { service.stop(); }
};

template <>
struct service_traits<::context_cycle_a> {
  using dependencies = service_dependencies<::context_cycle_b>;
};

template <>
struct service_traits<::context_cycle_b> {
  using dependencies = service_dependencies<::context_cycle_a>;
};

template <>
struct service_traits<::context_duplicate_dependency> {
  using dependencies =
      service_dependencies<::context_service_a, ::context_service_a>;
};
}  // namespace ogi

static_assert(
    ogi::service_graph_validation<context_service_a, context_service_b>::valid);
static_assert(!ogi::service_graph_validation<context_service_a,
                                             context_service_a>::unique);
static_assert(
    !ogi::service_graph_validation<context_service_b>::dependencies_present);
static_assert(!ogi::service_graph_validation<
              context_service_b, context_service_a>::topologically_ordered);
static_assert(!ogi::service_graph_validation<
              context_cycle_a, context_cycle_b>::topologically_ordered);
static_assert(
    !ogi::service_graph_validation<
        context_service_a, context_duplicate_dependency>::dependencies_unique);

struct env_check_io_awaitable {
  ogi::io_env const* expected_env = nullptr;
  ogi::stop_token parent_token{};
  m::size_t* saw_env = nullptr;
  m::size_t* saw_env_token = nullptr;
  m::size_t* saw_parent_token = nullptr;

  void set_parent_token(ogi::stop_token tok) noexcept { parent_token = tok; }

  bool await_ready() noexcept { return false; }

  void await_suspend(std::coroutine_handle<> h, ogi::io_env const* env) {
    bool same_env_context = env == expected_env;
    if (!same_env_context && env && expected_env) {
      auto same_executor_or_empty = [](ogi::executor_ref const& a,
                                       ogi::executor_ref const& b) noexcept {
        if (!a || !b) return !a && !b;
        return ogi::same_executor(a, b);
      };
      same_env_context =
          same_executor_or_empty(env->executor, expected_env->executor) &&
          same_executor_or_empty(env->compute_executor,
                                 expected_env->compute_executor) &&
          env->frame_domain == expected_env->frame_domain;
    }
    if (same_env_context)
      m::atomic_store(saw_env, m::size_t{1}, m::memory_order::release);
    if (env && env->token.stop_possible() && !env->token.stop_requested())
      m::atomic_store(saw_env_token, m::size_t{1}, m::memory_order::release);
    if (env && parent_token.stop_possible() &&
        parent_token.stop_requested() == env->token.stop_requested())
      m::atomic_store(saw_parent_token, m::size_t{1}, m::memory_order::release);

    ogi::executor_ref target;
    if (env)
      target = env->compute_executor ? env->compute_executor : env->executor;
    if (!target) m::trap();
    target.post(h);
  }

  int await_resume() noexcept { return 77; }
};
static_assert(ogi::IoAwaitable<env_check_io_awaitable>);

// AsyncReadStream mock.
struct mock_read_stream {
  mock_io_awaitable read_some(ogi::mutable_buffer) { return {}; }
};
static_assert(ogi::AsyncReadStream<mock_read_stream>);

// AsyncWriteStream mock.
struct mock_write_stream {
  mock_io_awaitable write_some(ogi::const_buffer) { return {}; }
};
static_assert(ogi::AsyncWriteStream<mock_write_stream>);

struct fake_executor {
  m::size_t posts = 0;
  m::size_t dispatches = 0;
  m::size_t destroys = 0;
  m::size_t drain_arg = 0;

  void post(std::coroutine_handle<>) noexcept { ++posts; }
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    ++dispatches;
    return h;
  }
  bool running_in_this_thread() const noexcept { return true; }
  void enqueue_destroy(std::coroutine_handle<>) noexcept { ++destroys; }
  m::size_t drain_destroy(m::size_t n) noexcept {
    drain_arg = n;
    return 7;
  }
};
static_assert(ogi::Executor<fake_executor>);

struct manual_executor {
  std::coroutine_handle<> posted{};
  std::coroutine_handle<> destroy_slot{};
  m::size_t posts = 0;
  m::size_t destroys = 0;
  m::size_t final_destroys = 0;
  bool running = false;

  void post(std::coroutine_handle<> h) noexcept {
    if (posted) m::trap();
    posted = h;
    ++posts;
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    if (running) return h;
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept { return running; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (destroy_slot) m::trap();
    destroy_slot = h;
    ++destroys;
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    if (destroy_slot) m::trap();
    destroy_slot = h;
    ++final_destroys;
  }

  m::size_t drain_destroy(m::size_t n) noexcept {
    if (n == 0 || !destroy_slot) return 0;
    auto h = destroy_slot;
    destroy_slot = {};
    h.destroy();
    return 1;
  }

  bool run_one() noexcept {
    if (!posted) return false;
    auto h = posted;
    posted = {};
    running = true;
    h.resume();
    running = false;
    return true;
  }
};
static_assert(ogi::Executor<manual_executor>);

static void spin_until(m::size_t* counter, m::size_t target) {
  while (m::atomic_load(counter, m::memory_order::acquire) < target) {
  }
}

static void complete_size_t(void* object) noexcept {
  auto* done = static_cast<m::size_t*>(object);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

struct counted_task {
  struct promise_type {
    m::size_t* destroyed = nullptr;

    counted_task get_return_object() noexcept {
      return {std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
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

struct io_manual_task {
  struct promise_type {
    io_manual_task get_return_object() noexcept {
      return {std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };
  std::coroutine_handle<> handle;
};

static io_manual_task io_increment_coro(m::size_t* counter) {
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_return;
}

struct io_thread_producer_args {
  ogi::io_thread* iot;
  m::size_t* counter;
  m::size_t* accepted;
  m::size_t* rejected;
  m::size_t count;
};

static void* io_thread_producer(void* p) {
  auto* args = static_cast<io_thread_producer_args*>(p);
  for (m::size_t i = 0; i < args->count; ++i) {
    auto c = io_increment_coro(args->counter);
    if (args->iot->try_post(c.handle)) {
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

static void child_io_thread_post_after_stop() {
  ogi::io_thread iot{1};
  iot.stop();
  iot.post(std::noop_coroutine());
}

static void child_io_thread_enqueue_destroy_after_stop() {
  ogi::io_thread iot{1};
  iot.stop();
  auto t = make_counted();
  iot.enqueue_destroy(t.handle);
}

static void child_io_thread_tiny_queue_capacity() {
  ogi::io_thread_options options{};
  options.queue_capacity = 1;
  ogi::io_thread iot{1, options};
  (void)iot;
}

static void child_io_thread_oversize_queue_capacity() {
  ogi::io_thread_options options{};
  options.queue_capacity = ogi::detail::max_executor_queue_capacity + 1;
  ogi::io_thread iot{1, options};
  (void)iot;
}

static io_manual_task io_blocking_coro(m::size_t* started, m::size_t* unblock) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0) {
  }
  co_return;
}

using io_task = ogi::task<int, ogi::io_trait>;
using io_void_task = ogi::task<void, ogi::io_trait>;

struct io_unexpected_exception {};

struct result_lifetime_probe {
  m::size_t* destroyed = nullptr;

  explicit result_lifetime_probe(m::size_t* counter) noexcept
      : destroyed{counter} {}
  result_lifetime_probe(result_lifetime_probe const&) = delete;
  result_lifetime_probe& operator=(result_lifetime_probe const&) = delete;
  result_lifetime_probe(result_lifetime_probe&& other) noexcept
      : destroyed{m::exchange(other.destroyed, nullptr)} {}
  ~result_lifetime_probe() noexcept {
    if (destroyed)
      m::atomic_fetch_add(destroyed, m::size_t{1}, m::memory_order::release);
  }
};

static void child_inactive_result_pack_get() {
  ogi::detail::result_pack<int> values;
  (void)values.template get<0>();
}

static io_task io_throwing_value_task() {
  throw io_unexpected_exception{};
  co_return 0;
}

static io_task io_normal_value_task() { co_return 7; }

static io_task io_when_all_throwing_child_task() {
  auto values = co_await ogi::when_all<ogi::io_trait>(io_normal_value_task(),
                                                      io_throwing_value_task());
  (void)values;
  co_return 0;
}

static io_task io_when_any_throwing_child_task() {
  auto value = co_await ogi::when_any<ogi::io_trait>(io_normal_value_task(),
                                                     io_throwing_value_task());
  (void)value;
  co_return 0;
}

static io_void_task io_thread_run_throwing_callable_task(ogi::io_thread& iot,
                                                         m::size_t* done) {
  (void)co_await iot.run([]() -> int {
    throw io_unexpected_exception{};
    return 0;
  });
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static void child_io_when_all_unexpected_exception() {
  ogi::thread_pool<> pool{2};
  ogi::test::with_owner_guard owner{pool};
  auto task = io_when_all_throwing_child_task();
  ogi::test::resume_and_wait(task);
}

static void child_io_when_any_unexpected_exception() {
  ogi::thread_pool<> pool{2};
  ogi::test::with_owner_guard owner{pool};
  auto task = io_when_any_throwing_child_task();
  ogi::test::resume_and_wait(task);
}

static void child_io_thread_run_unexpected_exception() {
  ogi::io_thread iot{1};
  ogi::thread_pool<> compute{1};
  ogi::stop_source source;
  ogi::io_env env{ogi::executor_ref{iot}, ogi::executor_ref{compute},
                  source.get_token(), nullptr};
  m::size_t done = 0;
  ogi::spawn_detached(compute, env, [&] {
    return io_thread_run_throwing_callable_task(iot, &done);
  });
  spin_until(&done, 1);
}

struct io_thread_run_matrix_state {
  m::size_t callable_started = 0;
  m::size_t release_callable = 0;
  m::size_t callable_on_io = 0;
  m::size_t resumed_on_compute = 0;
  m::size_t result_ok = 0;
  m::size_t cancellation_seen = 0;
  m::size_t done = 0;
};

static io_void_task io_thread_run_value_task(
    ogi::io_thread& iot, ogi::thread_pool<>& compute,
    io_thread_run_matrix_state* state) {
  int value = co_await iot.run([&] {
    if (iot.running_in_this_thread())
      m::atomic_store(&state->callable_on_io, m::size_t{1},
                      m::memory_order::release);
    return 41;
  });
  if (compute.running_in_this_thread())
    m::atomic_store(&state->resumed_on_compute, m::size_t{1},
                    m::memory_order::release);
  if (value == 41)
    m::atomic_store(&state->result_ok, m::size_t{1}, m::memory_order::release);
  co_await ogi::final_completion_awaiter{{&state->done, &complete_size_t}};
  co_return;
}

static io_void_task io_thread_run_void_task(ogi::io_thread& iot,
                                            ogi::thread_pool<>& compute,
                                            io_thread_run_matrix_state* state) {
  co_await iot.run([&] {
    if (iot.running_in_this_thread())
      m::atomic_store(&state->callable_on_io, m::size_t{1},
                      m::memory_order::release);
  });
  if (compute.running_in_this_thread())
    m::atomic_store(&state->resumed_on_compute, m::size_t{1},
                    m::memory_order::release);
  co_await ogi::final_completion_awaiter{{&state->done, &complete_size_t}};
  co_return;
}

static io_void_task io_thread_run_cancel_during_callable_task(
    ogi::io_thread& iot, ogi::thread_pool<>& compute,
    io_thread_run_matrix_state* state) {
  int value = co_await iot.run([&] {
    if (iot.running_in_this_thread())
      m::atomic_store(&state->callable_on_io, m::size_t{1},
                      m::memory_order::release);
    m::atomic_store(&state->callable_started, m::size_t{1},
                    m::memory_order::release);
    spin_until(&state->release_callable, 1);
    return 43;
  });
  if (compute.running_in_this_thread())
    m::atomic_store(&state->resumed_on_compute, m::size_t{1},
                    m::memory_order::release);
  if (value == 43)
    m::atomic_store(&state->result_ok, m::size_t{1}, m::memory_order::release);
  if (co_await ogi::cancel_point{})
    m::atomic_store(&state->cancellation_seen, m::size_t{1},
                    m::memory_order::release);
  co_await ogi::final_completion_awaiter{{&state->done, &complete_size_t}};
  co_return;
}

struct stop_io_thread_args {
  ogi::io_thread* iot;
  m::size_t* started;
};

static void* stop_io_thread(void* p) {
  auto* args = static_cast<stop_io_thread_args*>(p);
  m::atomic_store(args->started, m::size_t{1}, m::memory_order::release);
  args->iot->stop();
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

static ogi::task<detached_counted_value, ogi::io_trait>
foreign_finish_after_io_stop_coro(ogi::io_thread& iot,
                                  ogi::thread_pool<>& target,
                                  m::size_t* on_target, m::size_t* finish,
                                  m::size_t* ran, m::size_t* destroyed) {
  co_await ogi::schedule_on(iot);
  co_await ogi::dispatch_on(target);
  m::atomic_store(on_target, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(finish, m::memory_order::acquire) == 0) {
  }
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return detached_counted_value{destroyed};
}

// ── test trait for io context ──────────────────────────────────

io_void_task enqueue_destroy_coro(ogi::io_thread& iot, m::size_t* destroyed,
                                  m::size_t* done) {
  co_await ogi::schedule_on(iot);
  auto t = make_counted();
  t.handle.promise().destroyed = destroyed;
  iot.enqueue_destroy(t.handle);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

// ── test coroutines ────────────────────────────────────────────

io_task check_tls_task() {
  // After initial_suspend::await_resume(), TLS should be set.
  auto* env_ptr = ogi::current_io_env();
  co_return env_ptr ? 1 : 0;
}

io_void_task check_io_env_await_task(
    ogi::io_env const* expected_env, m::size_t* entry_tls, m::size_t* saw_env,
    m::size_t* saw_env_token, m::size_t* saw_parent_token, m::size_t* result_ok,
    m::size_t* after_await_tls, m::size_t* done) {
  if (ogi::current_io_env() == expected_env)
    m::atomic_store(entry_tls, m::size_t{1}, m::memory_order::release);

  int value = co_await env_check_io_awaitable{
      expected_env, {}, saw_env, saw_env_token, saw_parent_token};
  if (value == 77)
    m::atomic_store(result_ok, m::size_t{1}, m::memory_order::release);
  if (ogi::current_io_env() == expected_env)
    m::atomic_store(after_await_tls, m::size_t{1}, m::memory_order::release);
  // Signal after final_suspend has deregistered the env parent-stop bridge;
  // the test's stop_source may then be destroyed safely.
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static ogi::task<detached_counted_value, ogi::io_trait> spawn_owner_probe_task(
    ogi::io_env const* expected_env, m::size_t* ran, m::size_t* saw_env,
    m::size_t* destroyed) {
  if (ogi::current_io_env() == expected_env)
    m::atomic_store(saw_env, m::size_t{1}, m::memory_order::release);
  m::atomic_store(ran, m::size_t{1}, m::memory_order::release);
  co_return detached_counted_value{destroyed};
}

#ifdef __linux__
static bool write_all_native_fd(int fd, void const* data,
                                m::size_t count) noexcept {
  auto const* bytes = static_cast<char const*>(data);
  m::size_t offset = 0;
  while (offset < count) {
    errno = 0;
    auto n = ::write(fd, bytes + offset, count - offset);
    if (n > 0) {
      offset += static_cast<m::size_t>(n);
      continue;
    }
    if (n == 0) return false;
    if (errno == EINTR) continue;
    return false;
  }
  return true;
}

static bool linux_read_operation_pending(
    ogi::async_file_descriptor& fd) noexcept {
  auto* state = ogi::detail::async_fd_test_access::state(fd);
  return state && state->has_pending_operation(
                      ogi::detail::linux_io_operation_slot_key::read);
}

static bool linux_write_operation_pending(
    ogi::async_file_descriptor& fd) noexcept {
  auto* state = ogi::detail::async_fd_test_access::state(fd);
  return state && state->has_pending_operation(
                      ogi::detail::linux_io_operation_slot_key::write);
}

static bool linux_read_operation_registered(
    ogi::async_file_descriptor& fd) noexcept {
  return ogi::detail::async_fd_test_access::pending_operation_registered(
      fd, ogi::detail::linux_io_operation_slot_key::read);
}

static bool linux_write_operation_registered(
    ogi::async_file_descriptor& fd) noexcept {
  return ogi::detail::async_fd_test_access::pending_operation_registered(
      fd, ogi::detail::linux_io_operation_slot_key::write);
}

static void spin_until_linux_read_pending(
    ogi::async_file_descriptor& fd) noexcept {
  while (!linux_read_operation_pending(fd)) {
  }
}

static void spin_until_linux_write_pending(
    ogi::async_file_descriptor& fd) noexcept {
  while (!linux_write_operation_pending(fd)) {
  }
}

static void spin_until_linux_read_registered(
    ogi::async_file_descriptor& fd) noexcept {
  while (!linux_read_operation_registered(fd)) {
  }
}

static void spin_until_linux_write_registered(
    ogi::async_file_descriptor& fd) noexcept {
  while (!linux_write_operation_registered(fd)) {
  }
}

static bool wait_linux_setup_pause_entered(
    ogi::detail::async_fd_setup_pause_hook& hook) noexcept {
  for (m::size_t i = 0; i < 100000000; ++i) {
    if (m::atomic_load(&hook.entered, m::memory_order::acquire) != 0)
      return true;
  }
  return false;
}

static bool write_until_native_eagain(int fd) noexcept {
  char buf[4096] = {};
  for (;;) {
    errno = 0;
    auto n = ::write(fd, buf, sizeof(buf));
    if (n > 0) continue;
    if (n == 0) return false;
    if (errno == EINTR) continue;
    return errno == EAGAIN || errno == EWOULDBLOCK;
  }
}

static bool read_some_native_fd(int fd) noexcept {
  char buf[8192];
  for (;;) {
    errno = 0;
    auto n = ::read(fd, buf, sizeof(buf));
    if (n > 0) return true;
    if (n == 0) return false;
    if (errno == EINTR) continue;
    return false;
  }
}

static bool force_pipe_read_fd_number(int pipe_fd[2], int target) noexcept {
  if (pipe_fd[0] == target) return true;

  if (pipe_fd[1] == target) {
    errno = 0;
    int moved_write = ::fcntl(pipe_fd[1], F_DUPFD_CLOEXEC, 0);
    if (moved_write < 0) return false;
    (void)::close(pipe_fd[1]);
    pipe_fd[1] = moved_write;
  }

  errno = 0;
  int moved_read = ::dup3(pipe_fd[0], target, O_CLOEXEC);
  if (moved_read < 0) return false;
  (void)::close(pipe_fd[0]);
  pipe_fd[0] = moved_read;
  return true;
}

static bool force_pipe_write_fd_number(int pipe_fd[2], int target) noexcept {
  if (pipe_fd[1] == target) return true;

  if (pipe_fd[0] == target) {
    errno = 0;
    int moved_read = ::fcntl(pipe_fd[0], F_DUPFD_CLOEXEC, 0);
    if (moved_read < 0) return false;
    (void)::close(pipe_fd[0]);
    pipe_fd[0] = moved_read;
  }

  errno = 0;
  int moved_write = ::dup3(pipe_fd[1], target, O_CLOEXEC);
  if (moved_write < 0) return false;
  (void)::close(pipe_fd[1]);
  pipe_fd[1] = moved_write;
  return true;
}

static io_void_task linux_pipe_read_write_task(
    ogi::async_file_descriptor& read_fd, ogi::async_file_descriptor& write_fd,
    ogi::thread_pool<>& compute, m::size_t* write_ok, m::size_t* read_ok,
    m::size_t* on_compute, m::size_t* done) {
  char out[3] = {'o', 'g', 'i'};
  auto wr = co_await write_fd.write_some(
      ogi::const_buffer{reinterpret_cast<m::byte const*>(out), 3});
  if (wr && wr.get<0>() == 3)
    m::atomic_store(write_ok, m::size_t{1}, m::memory_order::release);
  if (compute.running_in_this_thread())
    m::atomic_fetch_add(on_compute, m::size_t{1}, m::memory_order::release);

  char in[3] = {};
  auto rr = co_await read_fd.read_some(
      ogi::mutable_buffer{reinterpret_cast<m::byte*>(in), 3});
  if (rr && rr.get<0>() == 3 && in[0] == 'o' && in[1] == 'g' && in[2] == 'i')
    m::atomic_store(read_ok, m::size_t{1}, m::memory_order::release);
  if (compute.running_in_this_thread())
    m::atomic_fetch_add(on_compute, m::size_t{1}, m::memory_order::release);

  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static io_void_task linux_wait_readable_task(ogi::async_file_descriptor& fd,
                                             ogi::thread_pool<>& compute,
                                             m::size_t* started, int* ec_out,
                                             m::size_t* on_compute,
                                             m::size_t* done) {
  m::atomic_fetch_add(started, m::size_t{1}, m::memory_order::release);
  auto result = co_await fd.wait_readable();
  *ec_out = result.ec;
  if (compute.running_in_this_thread())
    m::atomic_fetch_add(on_compute, m::size_t{1}, m::memory_order::release);
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static io_void_task linux_wait_writable_task(ogi::async_file_descriptor& fd,
                                             ogi::thread_pool<>& compute,
                                             m::size_t* started, int* ec_out,
                                             m::size_t* on_compute,
                                             m::size_t* done) {
  m::atomic_fetch_add(started, m::size_t{1}, m::memory_order::release);
  auto result = co_await fd.wait_writable();
  *ec_out = result.ec;
  if (compute.running_in_this_thread())
    m::atomic_fetch_add(on_compute, m::size_t{1}, m::memory_order::release);
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static io_void_task linux_read_some_cancel_task(ogi::async_file_descriptor& fd,
                                                ogi::thread_pool<>& compute,
                                                m::size_t* started, int* ec_out,
                                                m::size_t* bytes_out,
                                                m::size_t* on_compute,
                                                m::size_t* done) {
  m::atomic_fetch_add(started, m::size_t{1}, m::memory_order::release);
  char buf[4] = {};
  auto result = co_await fd.read_some(
      ogi::mutable_buffer{reinterpret_cast<m::byte*>(buf), sizeof(buf)});
  *ec_out = result.ec;
  *bytes_out = result ? result.get<0>() : m::size_t{0};
  if (compute.running_in_this_thread())
    m::atomic_fetch_add(on_compute, m::size_t{1}, m::memory_order::release);
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static io_void_task linux_read_some_zero_task(ogi::async_file_descriptor& fd,
                                              ogi::thread_pool<>& compute,
                                              m::size_t* started, int* ec_out,
                                              m::size_t* bytes_out,
                                              m::size_t* on_compute,
                                              m::size_t* done) {
  m::atomic_fetch_add(started, m::size_t{1}, m::memory_order::release);
  m::byte dummy{};
  auto result =
      co_await fd.read_some(ogi::mutable_buffer{&dummy, m::size_t{0}});
  *ec_out = result.ec;
  *bytes_out = result ? result.get<0>() : m::size_t{0};
  if (compute.running_in_this_thread())
    m::atomic_fetch_add(on_compute, m::size_t{1}, m::memory_order::release);
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static io_void_task linux_write_some_cancel_task(
    ogi::async_file_descriptor& fd, ogi::thread_pool<>& compute,
    m::size_t* started, int* ec_out, m::size_t* bytes_out,
    m::size_t* on_compute, m::size_t* done) {
  m::atomic_fetch_add(started, m::size_t{1}, m::memory_order::release);
  char buf[4] = {'o', 'g', 'i', '!'};
  auto result = co_await fd.write_some(
      ogi::const_buffer{reinterpret_cast<m::byte const*>(buf), sizeof(buf)});
  *ec_out = result.ec;
  *bytes_out = result ? result.get<0>() : m::size_t{0};
  if (compute.running_in_this_thread())
    m::atomic_fetch_add(on_compute, m::size_t{1}, m::memory_order::release);
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static io_void_task linux_eventfd_read_task(
    ogi::async_file_descriptor& fd, ogi::thread_pool<>& compute,
    m::uint64_t expected, m::size_t* started, m::size_t* read_ok,
    m::size_t* on_compute, m::size_t* done) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  m::uint64_t value = 0;
  auto result = co_await fd.read_some(
      ogi::mutable_buffer{reinterpret_cast<m::byte*>(&value),
                          static_cast<m::size_t>(sizeof(value))});
  if (result && result.get<0>() == sizeof(value) && value == expected)
    m::atomic_store(read_ok, m::size_t{1}, m::memory_order::release);
  if (compute.running_in_this_thread())
    m::atomic_fetch_add(on_compute, m::size_t{1}, m::memory_order::release);
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}

static io_void_task linux_block_reactor_task(m::size_t* entered,
                                             m::size_t* release,
                                             m::size_t* done) {
  m::atomic_store(entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(release, m::memory_order::acquire) == 0) {
  }
  co_await ogi::final_completion_awaiter{{done, &complete_size_t}};
  co_return;
}
#endif

// ── main ───────────────────────────────────────────────────────

int main() {
  // 1. executor_ref wraps thread_pool: post through type erasure
  {
    ogi::thread_pool<> pool{2};
    ogi::executor_ref ref{pool};
    CHECK(static_cast<bool>(ref), "executor_ref non-null");
    CHECK(!ref.running_in_this_thread(), "executor_ref not running from main");

    // Post a raw coroutine handle and verify it runs.  This deliberately stays
    // below task<>/spawn_detached because executor_ref forwarding is the unit
    // under test; the completed frame is still transferred through the destroy
    // queue instead of self-destroying at final_suspend.
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    struct test_coro {
      struct promise_type {
        m::size_t* flag = nullptr;
        m::size_t* destroyed = nullptr;
        test_coro get_return_object() {
          return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {
          m::atomic_store(flag, m::size_t{1}, m::memory_order::release);
        }
        void unhandled_exception() noexcept { m::trap(); }
        ~promise_type() noexcept {
          if (destroyed)
            m::atomic_fetch_add(destroyed, m::size_t{1},
                                m::memory_order::release);
        }
      };
      std::coroutine_handle<promise_type> h;
    };
    auto c = [&]() -> test_coro { co_return; }();
    c.h.promise().flag = &ran;
    c.h.promise().destroyed = &destroyed;
    ref.post(c.h);
    spin_until(&ran, 1);
    ref.enqueue_destroy(c.h);
    spin_until(&destroyed, 1);
    CHECK(ran == 1, "executor_ref post ran coroutine");
    CHECK(destroyed == 1, "executor_ref post destroy queued");
  }
  printf("PASS: executor_ref_type_erasure\n");

  // 2. executor_ref dispatch (inline when on pool)
  {
    ogi::thread_pool<> pool{2};
    ogi::executor_ref ref{pool};

    // Dispatch a raw coroutine handle from main; this deliberately stays below
    // task<>/spawn_detached because executor_ref forwarding is the unit under
    // test; the completed frame is still transferred through the destroy queue.
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    struct test_coro2 {
      struct promise_type {
        m::size_t* flag = nullptr;
        m::size_t* destroyed = nullptr;
        test_coro2 get_return_object() {
          return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {
          m::atomic_store(flag, m::size_t{1}, m::memory_order::release);
        }
        void unhandled_exception() noexcept { m::trap(); }
        ~promise_type() noexcept {
          if (destroyed)
            m::atomic_fetch_add(destroyed, m::size_t{1},
                                m::memory_order::release);
        }
      };
      std::coroutine_handle<promise_type> h;
    };
    auto c = [&]() -> test_coro2 { co_return; }();
    c.h.promise().flag = &ran;
    c.h.promise().destroyed = &destroyed;
    // From main (not a pool worker), dispatch must post and return
    // noop_coroutine().  The post is what drives ran=1.
    auto r = ref.dispatch(c.h);
    CHECK(r == std::noop_coroutine(),
          "executor_ref dispatch off-executor returns noop_coroutine");
    spin_until(&ran, 1);
    ref.enqueue_destroy(c.h);
    spin_until(&destroyed, 1);
    CHECK(ran == 1, "executor_ref dispatch ran");
    CHECK(destroyed == 1, "executor_ref dispatch destroy queued");
  }
  printf("PASS: executor_ref_dispatch\n");

  // 3. executor_ref forwards destroy operations
  {
    fake_executor fake;
    ogi::executor_ref ref{fake};
    auto h = std::noop_coroutine();
    ref.post(h);
    CHECK(fake.posts == 1, "fake post forwarded");
    CHECK(ref.dispatch(h) == h, "fake dispatch forwarded");
    CHECK(fake.dispatches == 1, "fake dispatch count");
    CHECK(ref.running_in_this_thread(), "fake running forwarded");
    ref.enqueue_destroy(h);
    CHECK(fake.destroys == 1, "fake enqueue_destroy forwarded");
    CHECK(ref.drain_destroy(16) == 7, "fake drain_destroy return");
    CHECK(fake.drain_arg == 16, "fake drain_destroy arg");
  }
  printf("PASS: executor_ref_destroy_forwarding\n");

  // 4. null executor_ref
  {
    ogi::executor_ref null_ref;
    CHECK(!static_cast<bool>(null_ref), "null executor_ref is falsy");
  }
  printf("PASS: executor_ref_null\n");

  // 4b. io_thread queue capacity defaults and explicit legacy opt-in.
  {
    constexpr m::size_t expected_default = m::size_t{64} << 20;
    ogi::io_thread_options options{};
    CHECK(options.queue_capacity == expected_default,
          "io_thread options default queue capacity");
    CHECK(ogi::io_thread::default_queue_capacity == expected_default,
          "io_thread default queue capacity constant");
    CHECK(ogi::io_thread::legacy_queue_capacity == (m::size_t{1} << 32),
          "io_thread legacy queue capacity constant");
    CHECK(ogi::detail::max_executor_queue_capacity ==
              ogi::io_thread::legacy_queue_capacity,
          "io_thread max queue capacity constant");

    ogi::io_thread iot{1};
    CHECK(iot.queue_capacity() == ogi::io_thread::default_queue_capacity,
          "io_thread default queue capacity accessor");
    iot.stop();
  }
  {
    ogi::io_thread_options options{};
    options.queue_capacity = ogi::io_thread::legacy_queue_capacity;
    ogi::io_thread iot{1, options};
    CHECK(iot.queue_capacity() == ogi::io_thread::legacy_queue_capacity,
          "io_thread legacy queue capacity option");
    iot.stop();
  }
  printf("PASS: io_thread_queue_capacity_defaults_and_legacy\n");

  // 4c. configurable io_thread queue capacity — one-page virtual reservation.
  {
    ogi::io_thread_options options{};
    options.queue_capacity = ogi::io_thread::minimum_queue_capacity();
    ogi::io_thread iot{1, options};
    CHECK(iot.queue_capacity() == options.queue_capacity,
          "io_thread queue capacity option");
    m::size_t counter = 0;
    auto c = io_increment_coro(&counter);
    iot.post(c.handle);
    spin_until(&counter, 1);
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == 1,
          "io_thread small-capacity post");
    iot.stop();
  }
  printf("PASS: io_thread_configurable_queue_capacity\n");

  // 4d. normal posts leave one reserved stop-token slot per worker, so stop()
  //     can append poison even when the configured queue is otherwise full.
  {
    using executor_queue = ogi::queue<std::coroutine_handle<>, 14>;
    constexpr m::size_t workers = 1;
    ogi::io_thread_options options{};
    options.queue_capacity = ogi::io_thread::minimum_queue_capacity();
    auto const total_slots =
        executor_queue::slot_capacity_for_bytes(options.queue_capacity);
    auto const normal_slots = total_slots - workers;
    CHECK(normal_slots >= 8, "io_thread normal slot reserve size");

    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    m::size_t ran = 0;
    ogi::io_thread iot{workers, options};

    auto blocker = io_blocking_coro(&blocker_started, &unblock);
    if (!iot.try_post(blocker.handle)) {
      blocker.handle.destroy();
      CHECK(false, "io_thread blocker accepted");
    }
    spin_until(&blocker_started, 1);

    for (m::size_t i = 0; i < normal_slots; ++i) {
      auto c = io_increment_coro(&ran);
      if (!iot.try_post(c.handle)) {
        c.handle.destroy();
        m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
        CHECK(false, "io_thread reserved normal slot accepted");
      }
    }

    auto extra = io_increment_coro(&ran);
    if (iot.try_post(extra.handle)) {
      m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
      CHECK(false, "io_thread try_post rejects before stop-token reserve");
    }
    extra.handle.destroy();

    m::size_t armed = 0;
    delayed_unblock_args unblock_args{&armed, &unblock};
    pthread_t unblocker{};
    if (pthread_create(&unblocker, nullptr, &delayed_unblock, &unblock_args) !=
        0) {
      m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
      CHECK(false, "io_thread delayed unblock create");
    }
    m::atomic_store(&armed, m::size_t{1}, m::memory_order::release);
    iot.stop();
    CHECK(pthread_join(unblocker, nullptr) == 0,
          "io_thread delayed unblock join");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == normal_slots,
          "io_thread stop drains full reserved queue");
  }
  printf("PASS: io_thread_reserved_stop_token_capacity\n");

  // 4d. io_thread destroy queue drains after resume and during stop.
  {
    ogi::io_thread iot{1};
    m::size_t destroyed = 0;
    m::size_t done = 0;
    ogi::spawn_detached(
        iot, [&] { return enqueue_destroy_coro(iot, &destroyed, &done); });
    spin_until(&done, 1);
    spin_until(&destroyed, 1);
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "io_thread destroy after resume");
    iot.stop();
  }
  {
    m::size_t destroyed = 0;
    {
      ogi::io_thread iot{1};
      auto t = make_counted();
      t.handle.promise().destroyed = &destroyed;
      iot.enqueue_destroy(t.handle);
      iot.stop();
    }
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "io_thread destroy during stop");
  }
  printf("PASS: io_thread_destroy_queue\n");

  // 4e. Synchronized stop: producers are joined before stop(), already
  //     accepted handles drain before poison, and after-stop posts reject.
  {
    constexpr m::size_t N = 128;
    ogi::io_thread iot{2};
    m::size_t counter = 0;
    m::size_t accepted = 0;
    m::size_t rejected = 0;
    io_thread_producer_args args{&iot, &counter, &accepted, &rejected, N};
    pthread_t producer{};
    CHECK(pthread_create(&producer, nullptr, &io_thread_producer, &args) == 0,
          "io_thread producer create");
    CHECK(pthread_join(producer, nullptr) == 0, "io_thread producer join");
    CHECK(m::atomic_load(&accepted, m::memory_order::acquire) == N,
          "io_thread producer accepted all");
    CHECK(m::atomic_load(&rejected, m::memory_order::acquire) == 0,
          "io_thread producer rejected none");
    iot.stop();
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == N,
          "io_thread stop drains accepted work");
    iot.stop();
    CHECK(!iot.try_post(std::noop_coroutine()),
          "io_thread try_post rejects after stop");
  }
  printf("PASS: io_thread_synchronized_stop\n");

  // 4f. An io_thread-owned detached task may finish on a foreign executor while
  //     io_thread::stop() is already in its drain window.  This is an
  //     executor-internal final-suspend destroy enqueue, not a public
  //     after-stop enqueue_destroy().
  {
    ogi::io_thread iot{1};
    ogi::thread_pool<> target{1};
    m::size_t on_target = 0;
    m::size_t finish = 0;
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    m::size_t stop_started = 0;

    ogi::spawn_detached(iot, [&] {
      return foreign_finish_after_io_stop_coro(iot, target, &on_target, &finish,
                                               &ran, &destroyed);
    });
    spin_until(&on_target, 1);

    auto blocker = io_blocking_coro(&blocker_started, &unblock);
    iot.post(blocker.handle);
    spin_until(&blocker_started, 1);

    stop_io_thread_args stop_args{&iot, &stop_started};
    pthread_t stopper{};
    CHECK(pthread_create(&stopper, nullptr, &stop_io_thread, &stop_args) == 0,
          "io_thread stop thread create");
    spin_until(&stop_started, 1);

    m::atomic_store(&finish, m::size_t{1}, m::memory_order::release);
    spin_until(&ran, 1);
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(stopper, nullptr) == 0, "io_thread stop thread join");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "io_thread foreign final-suspend destroy during stop");
  }
  printf("PASS: io_thread_foreign_final_suspend_destroy_during_stop\n");

  CHECK(child_exits_by_signal(&child_io_thread_tiny_queue_capacity,
                              "io_thread tiny queue capacity"),
        "io_thread tiny queue capacity traps");
  CHECK(child_exits_by_signal(&child_io_thread_oversize_queue_capacity,
                              "io_thread oversize queue capacity"),
        "io_thread oversize queue capacity traps");
  printf("PASS: io_thread_queue_capacity_death\n");

  CHECK(child_exits_by_signal(&child_io_thread_post_after_stop,
                              "io_thread post after stop"),
        "io_thread post after stop traps");
  CHECK(child_exits_by_signal(&child_io_thread_enqueue_destroy_after_stop,
                              "io_thread enqueue_destroy after stop"),
        "io_thread enqueue_destroy after stop traps");
  printf("PASS: io_thread_after_stop_death\n");

  // 4g. io_thread::run() covers value, void, unexpected-exception, and
  // cooperative cancellation semantics.  Cancellation does not interrupt an
  // opaque blocking callable; accepted work returns normally and the resumed
  // coroutine observes its stop token at the next cancel_point.
  {
    ogi::io_thread iot{1};
    ogi::thread_pool<> compute{1};
    ogi::stop_source source;
    ogi::io_env env{ogi::executor_ref{iot}, ogi::executor_ref{compute},
                    source.get_token(), nullptr};
    io_thread_run_matrix_state state;
    ogi::spawn_detached(compute, env, [&] {
      return io_thread_run_value_task(iot, compute, &state);
    });
    spin_until(&state.done, 1);
    CHECK(m::atomic_load(&state.callable_on_io, m::memory_order::acquire) == 1,
          "io_thread run value callable on I/O worker");
    CHECK(m::atomic_load(&state.resumed_on_compute, m::memory_order::acquire) ==
              1,
          "io_thread run value resumed on compute");
    CHECK(m::atomic_load(&state.result_ok, m::memory_order::acquire) == 1,
          "io_thread run value returned");
    iot.stop();
    compute.stop();
  }
  printf("PASS: io_thread_run_value\n");

  {
    ogi::io_thread iot{1};
    ogi::thread_pool<> compute{1};
    ogi::stop_source source;
    ogi::io_env env{ogi::executor_ref{iot}, ogi::executor_ref{compute},
                    source.get_token(), nullptr};
    io_thread_run_matrix_state state;
    ogi::spawn_detached(compute, env, [&] {
      return io_thread_run_void_task(iot, compute, &state);
    });
    spin_until(&state.done, 1);
    CHECK(m::atomic_load(&state.callable_on_io, m::memory_order::acquire) == 1,
          "io_thread run void callable on I/O worker");
    CHECK(m::atomic_load(&state.resumed_on_compute, m::memory_order::acquire) ==
              1,
          "io_thread run void resumed on compute");
    iot.stop();
    compute.stop();
  }
  printf("PASS: io_thread_run_void\n");

  {
    ogi::io_thread iot{1};
    ogi::thread_pool<> compute{1};
    ogi::stop_source source;
    ogi::io_env env{ogi::executor_ref{iot}, ogi::executor_ref{compute},
                    source.get_token(), nullptr};
    io_thread_run_matrix_state state;
    ogi::spawn_detached(compute, env, [&] {
      return io_thread_run_cancel_during_callable_task(iot, compute, &state);
    });
    spin_until(&state.callable_started, 1);
    CHECK(source.request_stop(), "io_thread run cancellation requested");
    m::atomic_store(&state.release_callable, m::size_t{1},
                    m::memory_order::release);
    spin_until(&state.done, 1);
    CHECK(m::atomic_load(&state.callable_on_io, m::memory_order::acquire) == 1,
          "io_thread cancelled run callable on I/O worker");
    CHECK(m::atomic_load(&state.resumed_on_compute, m::memory_order::acquire) ==
              1,
          "io_thread cancelled run resumed on compute");
    CHECK(m::atomic_load(&state.result_ok, m::memory_order::acquire) == 1,
          "io_thread cancelled run preserves accepted result");
    CHECK(
        m::atomic_load(&state.cancellation_seen, m::memory_order::acquire) == 1,
        "io_thread cancelled run observes stop at cancel point");
    iot.stop();
    compute.stop();
  }
  printf("PASS: io_thread_run_cancel_during_callable\n");

  CHECK(child_exits_by_signal(&child_io_thread_run_unexpected_exception,
                              "io_thread run unexpected exception"),
        "io_thread run unexpected exception traps");
  CHECK(child_exits_by_signal(&child_io_when_all_unexpected_exception,
                              "io when_all unexpected exception"),
        "io when_all unexpected exception traps");
  CHECK(child_exits_by_signal(&child_io_when_any_unexpected_exception,
                              "io when_any unexpected exception"),
        "io when_any unexpected exception traps");
  printf("PASS: io_result_unexpected_exception_death_checks\n");

  {
    m::size_t destroyed = 0;
    {
      ogi::detail::result_pack<result_lifetime_probe, result_lifetime_probe>
          values;
      CHECK(!values.all_valid(), "partial result pack initially invalid");
      ::new (values.template slot_ptr<0>()) result_lifetime_probe{&destroyed};
      *values.template flag_ptr<0>() = true;
      CHECK(values.template valid<0>(), "partial result first slot valid");
      CHECK(!values.template valid<1>(),
            "partial result second slot remains invalid");
      CHECK(!values.all_valid(), "partial result pack reports partial state");
    }
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "partial result pack destroys only active slot");
  }
  CHECK(child_exits_by_signal(&child_inactive_result_pack_get,
                              "inactive result pack get"),
        "inactive result pack access traps");
  printf("PASS: combinator_result_slot_validity\n");

  // 5. io_result<size_t> with success
  {
    ogi::io_result<m::size_t> r{0, {42}};
    CHECK(static_cast<bool>(r), "io_result success is truthy");
    CHECK(r.get<0>() == 42, "io_result get<0> returns value");
  }
  printf("PASS: io_result_success\n");

  // 5. io_result<size_t> with error
  {
    ogi::io_result<m::size_t> r{EAGAIN, {0}};
    CHECK(!static_cast<bool>(r), "io_result error is falsy");
  }
  printf("PASS: io_result_error\n");

  // 6. io_result<> (no payload)
  {
    ogi::io_result<> ok{0};
    CHECK(static_cast<bool>(ok), "io_result<> success");
    ogi::io_result<> err{EIO};
    CHECK(!static_cast<bool>(err), "io_result<> error");
    ogi::io_result<> pressure{EAGAIN, ogi::resource_errc::capacity_exhausted};
    CHECK(!static_cast<bool>(pressure), "io_result<> resource pressure");
    CHECK(pressure.ec == EAGAIN &&
              pressure.resource == ogi::resource_errc::capacity_exhausted,
          "io_result<> preserves errno and resource channels");
  }
  printf("PASS: io_result_empty\n");

  // 7. io_env construction
  {
    ogi::thread_pool<> pool{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{pool}, ogi::executor_ref{pool},
                    src.get_token(), nullptr};
    CHECK(static_cast<bool>(env.executor), "io_env has executor");
    CHECK(!env.token.stop_requested(), "io_env token not stopped");
    CHECK(!env.frame_domain, "io_env frame domain null");
  }
  printf("PASS: io_env_construction\n");

  // 8. buffer construction
  {
    m::byte buf[64];
    ogi::mutable_buffer mb{buf, 64};
    CHECK(mb.data == buf, "mutable_buffer data");
    CHECK(mb.count == 64, "mutable_buffer count");

    ogi::const_buffer cb{buf, 32};
    CHECK(cb.data == buf, "const_buffer data");
    CHECK(cb.count == 32, "const_buffer count");
  }
  printf("PASS: buffer\n");

  // 9. TLS restoration via scoped_io_env and initial_suspend
  {
    auto* previous_env = ogi::current_io_env();
    ogi::thread_pool<> pool{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{pool}, ogi::executor_ref{pool},
                    src.get_token(), nullptr};

    ogi::test::with_owner_guard owner{pool};
    {
      ogi::scoped_io_env scoped{env};
      CHECK(ogi::current_io_env() == &env, "scoped_io_env installs env");
      auto t = check_tls_task();
      ogi::test::resume_and_wait(t);
      CHECK(t.handle().done(), "tls task done");
      CHECK(t.handle().promise().result() == 1,
            "io env set after initial_suspend");
    }
    CHECK(ogi::current_io_env() == previous_env,
          "scoped_io_env restores previous env");
  }
  printf("PASS: scoped_io_env_tls_restoration\n");

  // 9b. spawn_detached with io_env captures env and stop token for a root task.
  {
    auto* previous_env = ogi::current_io_env();
    ogi::thread_pool<> pool{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{pool}, ogi::executor_ref{pool},
                    src.get_token(), nullptr};
    m::size_t entry_tls = 0;
    m::size_t saw_env = 0;
    m::size_t saw_env_token = 0;
    m::size_t saw_parent_token = 0;
    m::size_t result_ok = 0;
    m::size_t after_await_tls = 0;
    m::size_t done = 0;

    ogi::spawn_detached(pool, env, [&] {
      return check_io_env_await_task(&env, &entry_tls, &saw_env, &saw_env_token,
                                     &saw_parent_token, &result_ok,
                                     &after_await_tls, &done);
    });

    spin_until(&done, 1);
    CHECK(m::atomic_load(&entry_tls, m::memory_order::acquire) == 1,
          "spawn io task entry sees env");
    CHECK(m::atomic_load(&saw_env, m::memory_order::acquire) == 1,
          "IoAwaitable receives expected env context");
    CHECK(m::atomic_load(&saw_env_token, m::memory_order::acquire) == 1,
          "IoAwaitable receives effective stop token");
    CHECK(m::atomic_load(&saw_parent_token, m::memory_order::acquire) == 1,
          "IoAwaitable receives bridged parent stop token");
    CHECK(m::atomic_load(&result_ok, m::memory_order::acquire) == 1,
          "IoAwaitable result observed");
    CHECK(m::atomic_load(&after_await_tls, m::memory_order::acquire) == 1,
          "TLS restored after IoAwaitable resume");
    CHECK(ogi::current_io_env() == previous_env,
          "spawn io helper restores caller env");
  }
  printf("PASS: spawn_detached_io_env\n");

  // 9c. spawn_detached(exec, env, ...) schedules on exec but stamps the root
  //     task with env.compute_executor as its destroy owner.
  {
    manual_executor scheduler;
    manual_executor compute;
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{scheduler}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};
    m::size_t ran = 0;
    m::size_t saw_env = 0;
    m::size_t destroyed = 0;

    ogi::spawn_detached(scheduler, env, [&] {
      return spawn_owner_probe_task(&env, &ran, &saw_env, &destroyed);
    });

    CHECK(scheduler.posts == 1, "spawn io owner probe posted to scheduler");
    CHECK(compute.posts == 0,
          "spawn io owner probe not initially posted to compute");
    CHECK(scheduler.run_one(), "spawn io owner probe scheduler ran task");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 1,
          "spawn io owner probe task ran");
    CHECK(m::atomic_load(&saw_env, m::memory_order::acquire) == 1,
          "spawn io owner probe task saw env");
    CHECK(compute.final_destroys == 1,
          "spawn io owner probe final destroy queued on compute");
    CHECK(scheduler.final_destroys == 0,
          "spawn io owner probe final destroy not queued on scheduler");
    CHECK(compute.drain_destroy(1) == 1,
          "spawn io owner probe compute drained destroy");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "spawn io owner probe frame destroyed by compute owner");
  }
  printf("PASS: spawn_detached_io_env_compute_owner\n");

#ifdef __linux__
  // 9d. Linux epoll reactor: nonblocking pipe write/read completes on compute.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux pipe2 nonblocking");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(read_fd.supported(), "linux pipe read fd supported");
    CHECK(write_fd.supported(), "linux pipe write fd supported");

    m::size_t write_ok = 0;
    m::size_t read_ok = 0;
    m::size_t on_compute = 0;
    m::size_t done = 0;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_pipe_read_write_task(read_fd, write_fd, compute, &write_ok,
                                        &read_ok, &on_compute, &done);
    });

    spin_until(&done, 1);
    CHECK(m::atomic_load(&write_ok, m::memory_order::acquire) == 1,
          "linux pipe write_some completed");
    CHECK(m::atomic_load(&read_ok, m::memory_order::acquire) == 1,
          "linux pipe read_some completed");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 2,
          "linux pipe completions resumed on compute executor");
  }
  printf("PASS: linux_epoll_pipe_read_write\n");

  // 9e. Linux epoll reactor: one read-side op per native fd.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux duplicate pipe2 nonblocking");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(read_fd.supported(), "linux duplicate read fd supported");

    m::size_t started = 0;
    m::size_t done_a = 0;
    m::size_t done_b = 0;
    m::size_t on_compute = 0;
    int ec_a = -1;
    int ec_b = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(read_fd, compute, &started, &ec_a,
                                      &on_compute, &done_a);
    });
    spin_until(&started, 1);
    spin_until_linux_read_pending(read_fd);

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(read_fd, compute, &started, &ec_b,
                                      &on_compute, &done_b);
    });
    spin_until(&started, 2);

    while (m::atomic_load(&done_a, m::memory_order::acquire) == 0 &&
           m::atomic_load(&done_b, m::memory_order::acquire) == 0) {
    }

    char byte = 'x';
    CHECK(write_all_native_fd(write_fd.native_handle(), &byte, 1),
          "linux duplicate readiness wake write");
    spin_until(&done_a, 1);
    spin_until(&done_b, 1);

    bool a_ok_b_duplicate = ec_a == 0 && (ec_b == EALREADY || ec_b == EBUSY);
    bool b_ok_a_duplicate = ec_b == 0 && (ec_a == EALREADY || ec_a == EBUSY);
    CHECK(a_ok_b_duplicate || b_ok_a_duplicate,
          "linux duplicate read readiness rejected");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 2,
          "linux duplicate completions resumed on compute executor");
  }
  printf("PASS: linux_epoll_duplicate_readiness\n");

  // 9f. Linux epoll reactor: descriptor cancellation posts to compute.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux cancel pipe2 nonblocking");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(read_fd.supported(), "linux cancel read fd supported");

    m::size_t started = 0;
    m::size_t done = 0;
    m::size_t on_compute = 0;
    int ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(read_fd, compute, &started, &ec,
                                      &on_compute, &done);
    });
    spin_until(&started, 1);
    spin_until_linux_read_pending(read_fd);

    CHECK(read_fd.cancel_read(), "linux cancel_read requested");
    spin_until(&done, 1);
    CHECK(ec == ECANCELED, "linux cancel_read result");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux cancel_read completion resumed on compute executor");
  }
  printf("PASS: linux_epoll_cancel_read\n");

  // 9g. Linux epoll reactor: write descriptor cancellation posts to compute.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux cancel write pipe2 nonblocking");
    CHECK(write_until_native_eagain(pipe_fd[1]),
          "linux cancel write filled pipe");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(write_fd.supported(), "linux cancel write fd supported");

    m::size_t started = 0;
    m::size_t done = 0;
    m::size_t on_compute = 0;
    int ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_writable_task(write_fd, compute, &started, &ec,
                                      &on_compute, &done);
    });
    spin_until(&started, 1);
    spin_until_linux_write_pending(write_fd);

    CHECK(write_fd.cancel_write(), "linux cancel_write requested");
    spin_until(&done, 1);
    CHECK(ec == ECANCELED, "linux cancel_write result");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux cancel_write completion resumed on compute executor");
  }
  printf("PASS: linux_epoll_cancel_write\n");

  // 9h. Linux epoll reactor: read_some cancellation posts to compute.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux cancel read_some pipe2 nonblocking");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(read_fd.supported(), "linux cancel read_some fd supported");

    m::size_t started = 0;
    m::size_t done = 0;
    m::size_t on_compute = 0;
    m::size_t bytes = 99;
    int ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_read_some_cancel_task(read_fd, compute, &started, &ec,
                                         &bytes, &on_compute, &done);
    });
    spin_until(&started, 1);
    spin_until_linux_read_pending(read_fd);

    CHECK(read_fd.cancel_read(), "linux cancel read_some requested");
    spin_until(&done, 1);
    CHECK(ec == ECANCELED, "linux cancel read_some result");
    CHECK(bytes == 0, "linux cancel read_some byte count");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux cancel read_some completion resumed on compute executor");
  }
  printf("PASS: linux_epoll_cancel_read_some\n");

  // 9i. Linux epoll reactor: write_some cancellation posts to compute.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux cancel write_some pipe2 nonblocking");
    CHECK(write_until_native_eagain(pipe_fd[1]),
          "linux cancel write_some filled pipe");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(write_fd.supported(), "linux cancel write_some fd supported");

    m::size_t started = 0;
    m::size_t done = 0;
    m::size_t on_compute = 0;
    m::size_t bytes = 99;
    int ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_write_some_cancel_task(write_fd, compute, &started, &ec,
                                          &bytes, &on_compute, &done);
    });
    spin_until(&started, 1);
    spin_until_linux_write_pending(write_fd);

    CHECK(write_fd.cancel_write(), "linux cancel write_some requested");
    spin_until(&done, 1);
    CHECK(ec == ECANCELED, "linux cancel write_some result");
    CHECK(bytes == 0, "linux cancel write_some byte count");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux cancel write_some completion resumed on compute executor");
  }
  printf("PASS: linux_epoll_cancel_write_some\n");

  // 9j. Linux epoll reactor: setup-time descriptor cancellation is deferred.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux setup cancel pipe2 nonblocking");
    int const read_native = pipe_fd[0];

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(read_fd.supported(), "linux setup cancel read fd supported");

    ogi::detail::async_fd_setup_pause_hook hook{};
    hook.fd = read_native;
    hook.slot_key = ogi::detail::linux_io_operation_slot_key::read;
    m::atomic_store(&ogi::detail::async_fd_setup_pause_hook_ptr, &hook,
                    m::memory_order::release);

    m::size_t started = 0;
    m::size_t done = 0;
    m::size_t on_compute = 0;
    int ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(read_fd, compute, &started, &ec,
                                      &on_compute, &done);
    });
    spin_until(&started, 1);
    CHECK(wait_linux_setup_pause_entered(hook),
          "linux setup cancel reached published slot");

    CHECK(read_fd.cancel_read(), "linux setup cancel_read requested");
    ::usleep(20000);
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == 0,
          "linux setup cancellation deferred until setup release");

    m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
    spin_until(&done, 1);
    m::atomic_store(
        &ogi::detail::async_fd_setup_pause_hook_ptr,
        static_cast<ogi::detail::async_fd_setup_pause_hook*>(nullptr),
        m::memory_order::release);

    CHECK(ec == ECANCELED, "linux setup cancel result");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux setup cancel completion resumed on compute executor");
  }
  printf("PASS: linux_epoll_setup_cancel_read\n");

  // 9k. Linux epoll reactor: setup cancellation wins over immediate read_some.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux setup cancel zero pipe2 nonblocking");
    int const read_native = pipe_fd[0];

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(read_fd.supported(), "linux setup cancel zero read fd supported");

    ogi::detail::async_fd_setup_pause_hook hook{};
    hook.fd = read_native;
    hook.slot_key = ogi::detail::linux_io_operation_slot_key::read;
    m::atomic_store(&ogi::detail::async_fd_setup_pause_hook_ptr, &hook,
                    m::memory_order::release);

    m::size_t started = 0;
    m::size_t done = 0;
    m::size_t on_compute = 0;
    m::size_t bytes = 99;
    int ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_read_some_zero_task(read_fd, compute, &started, &ec, &bytes,
                                       &on_compute, &done);
    });
    spin_until(&started, 1);
    CHECK(wait_linux_setup_pause_entered(hook),
          "linux setup zero cancel reached published slot");

    CHECK(read_fd.cancel_read(), "linux setup zero cancel_read requested");
    m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
    spin_until(&done, 1);
    m::atomic_store(
        &ogi::detail::async_fd_setup_pause_hook_ptr,
        static_cast<ogi::detail::async_fd_setup_pause_hook*>(nullptr),
        m::memory_order::release);

    CHECK(ec == ECANCELED, "linux setup zero cancel result");
    CHECK(bytes == 0, "linux setup zero cancel byte count");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux setup zero cancel resumed on compute executor");
  }
  printf("PASS: linux_epoll_setup_cancel_read_some_zero\n");

  // 9l. Linux epoll reactor: pending stop token cancels asynchronously.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux pending stop pipe2 nonblocking");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(read_fd.supported(), "linux pending stop read fd supported");

    m::size_t started = 0;
    m::size_t done = 0;
    m::size_t on_compute = 0;
    int ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(read_fd, compute, &started, &ec,
                                      &on_compute, &done);
    });
    spin_until(&started, 1);
    spin_until_linux_read_pending(read_fd);

    CHECK(src.request_stop(), "linux pending stop requested");
    spin_until(&done, 1);
    CHECK(ec == ECANCELED, "linux pending stop cancellation result");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux pending stop completion resumed on compute executor");
  }
  printf("PASS: linux_epoll_pending_stop_read\n");

  // 9m. Linux epoll reactor: already-stopped token cancels asynchronously.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    src.request_stop();
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux stopped token pipe2 nonblocking");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(read_fd.supported(), "linux stopped token read fd supported");

    m::size_t started = 0;
    m::size_t done = 0;
    m::size_t on_compute = 0;
    int ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(read_fd, compute, &started, &ec,
                                      &on_compute, &done);
    });
    spin_until(&done, 1);
    CHECK(m::atomic_load(&started, m::memory_order::acquire) == 1,
          "linux stopped token task started");
    CHECK(ec == ECANCELED, "linux stopped token cancellation result");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux stopped token completion resumed on compute executor");
  }
  printf("PASS: linux_epoll_stopped_token_read\n");

  // 9n. Linux epoll reactor: one write-side op per native fd.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int pipe_fd[2] = {-1, -1};
    CHECK(::pipe2(pipe_fd, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux duplicate writable pipe2 nonblocking");

    ogi::async_file_descriptor read_fd{reactor, pipe_fd[0]};
    ogi::async_file_descriptor write_fd{reactor, pipe_fd[1]};
    CHECK(write_fd.supported(), "linux duplicate write fd supported");
    CHECK(write_until_native_eagain(write_fd.native_handle()),
          "linux duplicate writable pipe filled");

    m::size_t started = 0;
    m::size_t done_a = 0;
    m::size_t done_b = 0;
    m::size_t on_compute = 0;
    int ec_a = -1;
    int ec_b = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_writable_task(write_fd, compute, &started, &ec_a,
                                      &on_compute, &done_a);
    });
    spin_until(&started, 1);
    spin_until_linux_write_pending(write_fd);

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_writable_task(write_fd, compute, &started, &ec_b,
                                      &on_compute, &done_b);
    });
    spin_until(&started, 2);

    while (m::atomic_load(&done_a, m::memory_order::acquire) == 0 &&
           m::atomic_load(&done_b, m::memory_order::acquire) == 0) {
    }

    CHECK(read_some_native_fd(read_fd.native_handle()),
          "linux duplicate writable pipe drained");
    spin_until(&done_a, 1);
    spin_until(&done_b, 1);

    bool a_ok_b_duplicate = ec_a == 0 && (ec_b == EALREADY || ec_b == EBUSY);
    bool b_ok_a_duplicate = ec_b == 0 && (ec_a == EALREADY || ec_a == EBUSY);
    CHECK(a_ok_b_duplicate || b_ok_a_duplicate,
          "linux duplicate write readiness rejected");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 2,
          "linux duplicate write completions resumed on compute executor");
  }
  printf("PASS: linux_epoll_duplicate_writable\n");

  // 9o. Linux epoll reactor: retired ready registrations drop stale events.
  {
    ogi::io_reactor reactor;
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{},
                    src.get_token(), nullptr};

    m::size_t block_entered = 0;
    m::size_t block_release = 0;
    m::size_t block_done = 0;
    ogi::spawn_detached(reactor, env, [&] {
      return linux_block_reactor_task(&block_entered, &block_release,
                                      &block_done);
    });
    spin_until(&block_entered, 1);

    int read_pipe[2] = {-1, -1};
    CHECK(::pipe2(read_pipe, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux stale read pipe2 nonblocking");
    auto* read_op =
        ogi::detail::io_reactor_test_access::register_linux_operation(
            reactor, read_pipe[0],
            ogi::detail::linux_io_operation_kind::wait_readable,
            ogi::detail::linux_io_operation_slot_key::read, EPOLLIN);
    CHECK(read_op != nullptr, "linux stale read registered");

    char read_byte = 's';
    CHECK(write_all_native_fd(read_pipe[1], &read_byte, 1),
          "linux stale read made ready");
    m::size_t read_fetched = 0;
    for (m::size_t i = 0; i < 1000000 && read_fetched == 0; ++i) {
      read_fetched =
          ogi::detail::io_reactor_test_access::fetch_linux_ready_events(
              reactor);
    }
    CHECK(read_fetched != 0, "linux stale read event fetched");
    ogi::detail::io_reactor_test_access::retire_linux_operation_cancelled(
        reactor, read_op);
    auto read_stale =
        ogi::detail::io_reactor_test_access::process_linux_fetched_events(
            reactor, read_fetched);
    CHECK(read_stale != 0, "linux stale read event dropped");
    CHECK(
        ogi::detail::io_reactor_test_access::drain_linux_retired_registrations(
            reactor) == 1,
        "linux stale read registration released");
    read_op->release_ref();
    (void)::close(read_pipe[0]);
    (void)::close(read_pipe[1]);

    int write_pipe[2] = {-1, -1};
    CHECK(::pipe2(write_pipe, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux stale write pipe2 nonblocking");
    auto* write_op =
        ogi::detail::io_reactor_test_access::register_linux_operation(
            reactor, write_pipe[1],
            ogi::detail::linux_io_operation_kind::wait_writable,
            ogi::detail::linux_io_operation_slot_key::write, EPOLLOUT);
    CHECK(write_op != nullptr, "linux stale write registered");

    m::size_t write_fetched = 0;
    for (m::size_t i = 0; i < 1000000 && write_fetched == 0; ++i) {
      write_fetched =
          ogi::detail::io_reactor_test_access::fetch_linux_ready_events(
              reactor);
    }
    CHECK(write_fetched != 0, "linux stale write event fetched");
    ogi::detail::io_reactor_test_access::retire_linux_operation_cancelled(
        reactor, write_op);
    auto write_stale =
        ogi::detail::io_reactor_test_access::process_linux_fetched_events(
            reactor, write_fetched);
    CHECK(write_stale != 0, "linux stale write event dropped");
    CHECK(
        ogi::detail::io_reactor_test_access::drain_linux_retired_registrations(
            reactor) == 1,
        "linux stale write registration released");
    write_op->release_ref();
    (void)::close(write_pipe[0]);
    (void)::close(write_pipe[1]);

    m::atomic_store(&block_release, m::size_t{1}, m::memory_order::release);
    spin_until(&block_done, 1);
  }
  printf("PASS: linux_epoll_retired_stale_events\n");

  // 9p. Linux epoll reactor: cancelled fd number can be safely reused.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int old_pipe[2] = {-1, -1};
    CHECK(::pipe2(old_pipe, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux cancel reuse old pipe2 nonblocking");

    ogi::async_file_descriptor old_read{reactor, old_pipe[0]};
    ogi::async_file_descriptor old_write{reactor, old_pipe[1]};
    int const reused_number = old_read.native_handle();

    m::size_t old_started = 0;
    m::size_t old_done = 0;
    m::size_t old_on_compute = 0;
    int old_ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(old_read, compute, &old_started, &old_ec,
                                      &old_on_compute, &old_done);
    });
    spin_until(&old_started, 1);
    spin_until_linux_read_pending(old_read);
    spin_until_linux_read_registered(old_read);
    CHECK(old_read.cancel_read(), "linux cancel reuse cancel_read requested");
    spin_until(&old_done, 1);
    CHECK(old_ec == ECANCELED, "linux cancel reuse old read cancelled");
    old_read.close();
    old_write.close();

    int new_pipe[2] = {-1, -1};
    CHECK(::pipe2(new_pipe, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux cancel reuse new pipe2 nonblocking");
    CHECK(force_pipe_read_fd_number(new_pipe, reused_number),
          "linux cancel reuse forced fd number");

    ogi::async_file_descriptor new_read{reactor, new_pipe[0]};
    ogi::async_file_descriptor new_write{reactor, new_pipe[1]};

    m::size_t new_started = 0;
    m::size_t new_done = 0;
    m::size_t new_on_compute = 0;
    int new_ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(new_read, compute, &new_started, &new_ec,
                                      &new_on_compute, &new_done);
    });
    spin_until(&new_started, 1);
    spin_until_linux_read_pending(new_read);
    spin_until_linux_read_registered(new_read);

    char byte = 'r';
    CHECK(write_all_native_fd(new_write.native_handle(), &byte, 1),
          "linux cancel reuse write new pipe");
    spin_until(&new_done, 1);
    CHECK(new_ec == 0, "linux cancel reuse new read completed");
    CHECK(m::atomic_load(&new_on_compute, m::memory_order::acquire) == 1,
          "linux cancel reuse new read resumed on compute");
  }
  printf("PASS: linux_epoll_cancel_fd_reuse\n");

  // 9q. Linux epoll reactor: live reused fd number preserves read one-op rule.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int old_pipe[2] = {-1, -1};
    CHECK(::pipe2(old_pipe, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux live reuse old pipe2 nonblocking");

    int const reused_number = old_pipe[0];
    ogi::async_file_descriptor old_read =
        ogi::async_file_descriptor::borrowed(reactor, old_pipe[0]);
    ogi::async_file_descriptor old_write{reactor, old_pipe[1]};

    m::size_t old_started = 0;
    m::size_t old_done = 0;
    m::size_t old_on_compute = 0;
    int old_ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(old_read, compute, &old_started, &old_ec,
                                      &old_on_compute, &old_done);
    });
    spin_until(&old_started, 1);
    spin_until_linux_read_pending(old_read);
    spin_until_linux_read_registered(old_read);

    CHECK(::close(old_pipe[0]) == 0, "linux live reuse external close");

    int new_pipe[2] = {-1, -1};
    CHECK(::pipe2(new_pipe, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux live reuse new pipe2 nonblocking");
    CHECK(force_pipe_read_fd_number(new_pipe, reused_number),
          "linux live reuse forced fd number");

    ogi::async_file_descriptor new_read{reactor, new_pipe[0]};
    ogi::async_file_descriptor new_write{reactor, new_pipe[1]};

    m::size_t rejected_started = 0;
    m::size_t rejected_done = 0;
    m::size_t rejected_on_compute = 0;
    int rejected_ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(new_read, compute, &rejected_started,
                                      &rejected_ec, &rejected_on_compute,
                                      &rejected_done);
    });
    spin_until(&rejected_done, 1);
    CHECK(m::atomic_load(&rejected_started, m::memory_order::acquire) == 1,
          "linux live reuse rejected task started");
    CHECK(rejected_ec == EALREADY,
          "linux live reuse same fd read rejected while old op live");

    CHECK(old_read.cancel_read(), "linux live reuse cancel old read");
    spin_until(&old_done, 1);
    CHECK(old_ec == ECANCELED, "linux live reuse old read cancelled");

    m::size_t retry_started = 0;
    m::size_t retry_done = 0;
    m::size_t retry_on_compute = 0;
    int retry_ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_readable_task(new_read, compute, &retry_started,
                                      &retry_ec, &retry_on_compute,
                                      &retry_done);
    });
    spin_until(&retry_started, 1);
    spin_until_linux_read_pending(new_read);
    spin_until_linux_read_registered(new_read);

    char byte = 'R';
    CHECK(write_all_native_fd(new_write.native_handle(), &byte, 1),
          "linux live reuse write new pipe");
    spin_until(&retry_done, 1);
    CHECK(retry_ec == 0, "linux live reuse retry completed");
    CHECK(m::atomic_load(&retry_on_compute, m::memory_order::acquire) == 1,
          "linux live reuse retry resumed on compute");
  }
  printf("PASS: linux_epoll_active_fd_reuse_rejects\n");

  // 9r. Linux epoll reactor: live reused fd number preserves write one-op rule.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int old_pipe[2] = {-1, -1};
    CHECK(::pipe2(old_pipe, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux live write reuse old pipe2 nonblocking");
    CHECK(write_until_native_eagain(old_pipe[1]),
          "linux live write reuse old pipe filled");

    int const reused_number = old_pipe[1];
    ogi::async_file_descriptor old_read{reactor, old_pipe[0]};
    ogi::async_file_descriptor old_write =
        ogi::async_file_descriptor::borrowed(reactor, old_pipe[1]);

    m::size_t old_started = 0;
    m::size_t old_done = 0;
    m::size_t old_on_compute = 0;
    int old_ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_writable_task(old_write, compute, &old_started, &old_ec,
                                      &old_on_compute, &old_done);
    });
    spin_until(&old_started, 1);
    spin_until_linux_write_pending(old_write);
    spin_until_linux_write_registered(old_write);

    CHECK(::close(old_pipe[1]) == 0, "linux live write reuse external close");

    int new_pipe[2] = {-1, -1};
    CHECK(::pipe2(new_pipe, O_NONBLOCK | O_CLOEXEC) == 0,
          "linux live write reuse new pipe2 nonblocking");
    CHECK(force_pipe_write_fd_number(new_pipe, reused_number),
          "linux live write reuse forced fd number");

    ogi::async_file_descriptor new_read{reactor, new_pipe[0]};
    ogi::async_file_descriptor new_write{reactor, new_pipe[1]};

    m::size_t rejected_started = 0;
    m::size_t rejected_done = 0;
    m::size_t rejected_on_compute = 0;
    int rejected_ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_writable_task(new_write, compute, &rejected_started,
                                      &rejected_ec, &rejected_on_compute,
                                      &rejected_done);
    });
    spin_until(&rejected_done, 1);
    CHECK(m::atomic_load(&rejected_started, m::memory_order::acquire) == 1,
          "linux live write reuse rejected task started");
    CHECK(rejected_ec == EALREADY,
          "linux live write reuse same fd write rejected while old op live");

    CHECK(old_write.cancel_write(), "linux live write reuse cancel old write");
    spin_until(&old_done, 1);
    CHECK(old_ec == ECANCELED, "linux live write reuse old write cancelled");

    m::size_t retry_started = 0;
    m::size_t retry_done = 0;
    m::size_t retry_on_compute = 0;
    int retry_ec = -1;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_wait_writable_task(new_write, compute, &retry_started,
                                      &retry_ec, &retry_on_compute,
                                      &retry_done);
    });
    spin_until(&retry_started, 1);
    spin_until(&retry_done, 1);
    CHECK(retry_ec == 0, "linux live write reuse retry completed");
    CHECK(m::atomic_load(&retry_on_compute, m::memory_order::acquire) == 1,
          "linux live write reuse retry resumed on compute");
  }
  printf("PASS: linux_epoll_active_write_fd_reuse_rejects\n");

  // 9s. Linux epoll reactor: eventfd readiness/read_some capability.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> compute{1};
    ogi::stop_source src;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{compute},
                    src.get_token(), nullptr};

    int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(efd >= 0, "linux eventfd create");

    ogi::async_file_descriptor fd{reactor, efd};
    CHECK(fd.supported(), "linux eventfd supported");

    m::size_t started = 0;
    m::size_t read_ok = 0;
    m::size_t on_compute = 0;
    m::size_t done = 0;
    m::uint64_t value = 7;

    ogi::spawn_detached(reactor, env, [&] {
      return linux_eventfd_read_task(fd, compute, value, &started, &read_ok,
                                     &on_compute, &done);
    });

    spin_until(&started, 1);
    CHECK(write_all_native_fd(fd.native_handle(), &value, sizeof(value)),
          "linux eventfd wake write");
    spin_until(&done, 1);
    CHECK(m::atomic_load(&read_ok, m::memory_order::acquire) == 1,
          "linux eventfd read_some completed");
    CHECK(m::atomic_load(&on_compute, m::memory_order::acquire) == 1,
          "linux eventfd completion resumed on compute executor");
  }
  printf("PASS: linux_epoll_eventfd_read\n");
#endif

  // 10. execution_context: fixed graph, dependency construction, reverse stop
  {
    using context_type =
        ogi::execution_context<context_service_a, context_service_b>;
    context_destroy_order = 0;
    context_a_destroyed_at = 0;
    context_b_destroyed_at = 0;
    context_stop_order = 0;
    context_a_stopped_at = 0;
    context_b_stopped_at = 0;

    auto required = context_type::requirements();
    CHECK(required.has_value(), "service requirements");
    ogi::mapped_region<12> storage{required->backing_bytes};
    auto region = ogi::borrowed_region<context_type::storage_tag>::try_make(
        storage.as_span().data, required->backing_bytes, required->alignment,
        ogi::resource_provenance{71});
    CHECK(region.has_value(), "service region");
    ::memset(region->data(), 0xa5, region->size());

    auto short_region = ogi::one_byte_short(*region);
    CHECK(short_region.has_value(), "service short region formed");
    auto short_prepare = context_type::try_prepare(*short_region);
    CHECK(!short_prepare.has_value(), "service short rejected");
    bool short_unchanged = true;
    auto const* short_bytes =
        reinterpret_cast<unsigned char const*>(region->data());
    for (m::size_t i = 0; i < region->size(); ++i)
      short_unchanged = short_unchanged && short_bytes[i] == 0xa5;
    CHECK(short_unchanged, "service short prepare is read-only");

    auto no_committed = ogi::resource_capabilities::all();
    no_committed.mask &=
        ~static_cast<m::uint32_t>(ogi::resource_capability::committed_memory);
    auto unsupported = context_type::try_prepare(*region, no_committed);
    CHECK(!unsupported.has_value(), "service capability rejected");
    bool capability_unchanged = true;
    for (m::size_t i = 0; i < region->size(); ++i)
      capability_unchanged = capability_unchanged && short_bytes[i] == 0xa5;
    CHECK(capability_unchanged, "service capability rejection is read-only");

    auto prepared = context_type::try_prepare(*region);
    CHECK(prepared.has_value(), "service preparation");

    {
      context_type ctx{*prepared};
      auto& a = ctx.get<context_service_a>();
      auto& b = ctx.get<context_service_b>();
      CHECK(b.value == 99, "service custom construction");
      CHECK(b.dependency == &a, "service dependency resolved");
      CHECK(&ctx.get<context_service_a>() == &a, "service lookup stable");
      ctx.stop();
      ctx.stop();
      CHECK(context_b_stopped_at == 1, "dependent service stopped first");
      CHECK(context_a_stopped_at == 2, "dependency service stopped second");
    }
    CHECK(context_b_destroyed_at == 1, "dependent service destroyed first");
    CHECK(context_a_destroyed_at == 2, "dependency service destroyed second");
  }
  printf("PASS: execution_context\n");

  return EXIT_SUCCESS;
}
