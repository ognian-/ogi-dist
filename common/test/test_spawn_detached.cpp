#include <sys/wait.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/thread_pool.hpp>

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

struct counted_value {
  m::size_t* destroyed = nullptr;
  bool active = true;

  explicit counted_value(m::size_t* d = nullptr) noexcept : destroyed{d} {}
  counted_value(const counted_value&) = delete;
  counted_value& operator=(const counted_value&) = delete;

  counted_value(counted_value&& other) noexcept
      : destroyed{other.destroyed}, active{other.active} {
    other.active = false;
  }

  ~counted_value() noexcept {
    if (active && destroyed)
      m::atomic_fetch_add(destroyed, m::size_t{1}, m::memory_order::release);
  }
};

static void spin_until(m::size_t* counter, m::size_t target) {
  while (m::atomic_load(counter, m::memory_order::acquire) < target) {
  }
}

static ogi::task<counted_value, ogi::cpu_trait> detached_ws(
    ogi::work_stealing_executor<>& exec, m::size_t* ran,
    m::size_t* destroyed) {
  co_await exec.schedule();
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return counted_value{destroyed};
}

static ogi::task<counted_value, ogi::cpu_trait> detached_pool(
    ogi::thread_pool<>& pool, m::size_t* ran, m::size_t* destroyed) {
  co_await pool.schedule();
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return counted_value{destroyed};
}

static ogi::task<counted_value, ogi::cpu_trait> detached_handle_root(
    m::size_t* ran, m::size_t* destroyed) {
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return counted_value{destroyed};
}

static ogi::task<counted_value, ogi::io_trait> detached_io_env_handle_root(
    ogi::io_env const* expected_env, m::size_t* saw_env,
    m::size_t* saw_handle_refs, m::size_t* ran, m::size_t* destroyed) {
  auto const* env = ogi::current_io_env();
  if (env == expected_env)
    m::atomic_fetch_add(saw_env, m::size_t{1}, m::memory_order::release);
  if (env && ogi::same_executor(env->executor, expected_env->executor) &&
      ogi::same_executor(env->compute_executor,
                         expected_env->compute_executor))
    m::atomic_fetch_add(saw_handle_refs, m::size_t{1},
                        m::memory_order::release);
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return counted_value{destroyed};
}

static ogi::task<void, ogi::cpu_trait> bare_off_thread() { co_return; }

static bool bare_off_thread_traps() {
  pid_t pid = fork();
  if (pid == 0) {
    auto t = bare_off_thread();
    (void)t;
    _exit(0);
  }

  int status = 0;
  if (waitpid(pid, &status, 0) != pid) return false;
  if (WIFSIGNALED(status)) return true;
  if (WIFEXITED(status)) return WEXITSTATUS(status) != 0;
  return true;
}

int main() {
  // Callable is invoked under the executor owner guard; the returned task is
  // released and scheduled as the sanctioned off-thread fire-and-forget path.
  {
    ogi::work_stealing_executor<> exec{2};
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    ogi::spawn_detached(exec, [&] { return detached_ws(exec, &ran, &destroyed); });
    spin_until(&ran, 1);
    spin_until(&destroyed, 1);
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 1,
          "spawn callable ran");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "spawn frame destroyed");
  }
  printf("PASS: spawn_detached_runs_and_destroys\n");

  // Owning handles can be the root API boundary.  A temporary share() handle is
  // allowed because the task promise stores a lifetime-aware executor_ref.
  {
    ogi::thread_pool<> pool{1};
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    ogi::spawn_detached(pool.share(),
                        [&] { return detached_handle_root(&ran, &destroyed); });
    spin_until(&destroyed, 1);
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 1,
          "spawn handle root ran");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "spawn handle root destroyed");
  }
  printf("PASS: spawn_detached_executor_handle_root\n");

  // make_io_env builds handle-backed refs from owning handles, including
  // temporary handles.  Dropping the original handles leaves the env refs and
  // task promise owner responsible for retaining the cores.
  {
    ogi::thread_pool<> io_pool{1};
    ogi::thread_pool<> compute_pool{1};
    ogi::stop_source src;
    auto env = ogi::make_io_env(io_pool.share(), compute_pool.share(),
                                src.get_token());
    m::size_t saw_env = 0;
    m::size_t saw_handle_refs = 0;
    m::size_t ran = 0;
    m::size_t destroyed = 0;

    ogi::spawn_detached(io_pool.share(), env, [&] {
      return detached_io_env_handle_root(&env, &saw_env, &saw_handle_refs,
                                         &ran, &destroyed);
    });

    spin_until(&destroyed, 1);
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 1,
          "handle io_env root ran");
    CHECK(m::atomic_load(&saw_env, m::memory_order::acquire) == 1,
          "handle io_env root saw env");
    CHECK(m::atomic_load(&saw_handle_refs, m::memory_order::acquire) == 1,
          "handle io_env refs compare by core identity");
  }
  printf("PASS: spawn_detached_handle_io_env\n");

  // A bare task<> constructed off an executor has no TLS owner and traps.
  CHECK(bare_off_thread_traps(), "bare off-thread task traps");
  printf("PASS: bare_off_thread_traps\n");

  // Executor shutdown drains completion destroy work for detached tasks even
  // when the caller does not wait for them inside the executor lifetime.
  {
    constexpr m::size_t N = 64;
    m::size_t ran = 0;
    m::size_t destroyed = 0;
    {
      ogi::thread_pool<> pool{2};
      for (m::size_t i = 0; i < N; ++i) {
        ogi::spawn_detached(pool,
                            [&] { return detached_pool(pool, &ran, &destroyed); });
      }
      spin_until(&ran, N);
    }
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == N,
          "shutdown ran detached tasks");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == N,
          "shutdown drained detached destroys");
  }
  printf("PASS: shutdown_drain\n");

  return EXIT_SUCCESS;
}
