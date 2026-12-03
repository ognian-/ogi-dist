#if defined(__FreeBSD__) || defined(__linux__)
#define OGI_CORO_REACTOR_TEST_HOOKS 1
#endif

#ifdef __FreeBSD__

#include <coroutine>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/detail/freebsd_kqueue.hpp>
#include <ogi/coro/detail/io_operation.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/stream.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/when_any.hpp>
#include <ogi/thread_pool.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

#include "coro_test_owner.hpp"

static size_t freebsd_global_allocation_calls = 0;
static size_t freebsd_global_deallocation_calls = 0;

static void note_freebsd_global_allocation() noexcept {
  __atomic_fetch_add(&freebsd_global_allocation_calls, size_t{1},
                     __ATOMIC_RELAXED);
}

static void note_freebsd_global_deallocation() noexcept {
  __atomic_fetch_add(&freebsd_global_deallocation_calls, size_t{1},
                     __ATOMIC_RELAXED);
}

static void* allocate_freebsd_global(size_t bytes) {
  note_freebsd_global_allocation();
  auto* result = ::malloc(bytes == 0 ? size_t{1} : bytes);
  if (!result) ::abort();
  return result;
}

static void* allocate_freebsd_global_aligned(size_t bytes, size_t alignment) {
  note_freebsd_global_allocation();
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* result = nullptr;
  if (::posix_memalign(&result, alignment, bytes == 0 ? size_t{1} : bytes) != 0)
    ::abort();
  return result;
}

void* operator new(size_t bytes) { return allocate_freebsd_global(bytes); }
void* operator new[](size_t bytes) { return allocate_freebsd_global(bytes); }
void* operator new(size_t bytes, const std::nothrow_t&) noexcept {
  return allocate_freebsd_global(bytes);
}
void* operator new[](size_t bytes, const std::nothrow_t&) noexcept {
  return allocate_freebsd_global(bytes);
}
void* operator new(size_t bytes, std::align_val_t alignment) {
  return allocate_freebsd_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new[](size_t bytes, std::align_val_t alignment) {
  return allocate_freebsd_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new(size_t bytes, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  return allocate_freebsd_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new[](size_t bytes, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  return allocate_freebsd_global_aligned(bytes, static_cast<size_t>(alignment));
}

void operator delete(void* ptr) noexcept {
  note_freebsd_global_deallocation();
  ::free(ptr);
}
void operator delete[](void* ptr) noexcept {
  note_freebsd_global_deallocation();
  ::free(ptr);
}
void operator delete(void* ptr, size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, size_t) noexcept { ::operator delete[](ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept {
  ::operator delete(ptr);
}
void operator delete[](void* ptr, std::align_val_t) noexcept {
  ::operator delete[](ptr);
}
void operator delete(void* ptr, size_t, std::align_val_t) noexcept {
  ::operator delete(ptr);
}
void operator delete[](void* ptr, size_t, std::align_val_t) noexcept {
  ::operator delete[](ptr);
}

struct freebsd_global_allocation_snapshot {
  size_t allocations{};
  size_t deallocations{};

  static freebsd_global_allocation_snapshot take() noexcept {
    return {
        __atomic_load_n(&freebsd_global_allocation_calls, __ATOMIC_RELAXED),
        __atomic_load_n(&freebsd_global_deallocation_calls, __ATOMIC_RELAXED)};
  }
};

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

// ── reusable reactor-test shell helpers ──────────────────────────

static m::uintptr_t current_thread_id() noexcept {
  auto self = ::pthread_self();
  m::uintptr_t id = 0;
  constexpr m::size_t n = sizeof(self) < sizeof(id) ? sizeof(self) : sizeof(id);
  m::memcpy(&id, &self, n);
  return id;
}

static bool wait_until_at_least(m::size_t* counter, m::size_t target,
                                char const* label) noexcept {
#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif

  for (m::size_t i = 0; i < attempts; ++i) {
    auto value = m::atomic_load(counter, m::memory_order::acquire);
    if (value >= target) return true;
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }

  auto value = m::atomic_load(counter, m::memory_order::acquire);
  fprintf(stderr, "TIMEOUT [%s]: counter=%zu target=%zu\n", label, value,
          target);
  return false;
}

static unsigned long long monotonic_millis() noexcept {
  struct timespec ts{};
  if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return static_cast<unsigned long long>(ts.tv_sec) * 1000ull +
         static_cast<unsigned long long>(ts.tv_nsec / 1000000ull);
}

static bool wait_until_at_least_for_ms(m::size_t* counter, m::size_t target,
                                       unsigned long long timeout_ms,
                                       char const* label) noexcept {
  auto const start = monotonic_millis();
  if (start == 0) return wait_until_at_least(counter, target, label);
  auto const deadline = start + timeout_ms;

  for (;;) {
    auto value = m::atomic_load(counter, m::memory_order::acquire);
    if (value >= target) return true;

    auto now = monotonic_millis();
    if (now != 0 && now >= deadline) break;
    ::usleep(100);
  }

  auto value = m::atomic_load(counter, m::memory_order::acquire);
  fprintf(stderr, "TIMEOUT [%s]: counter=%zu target=%zu timeout_ms=%llu\n",
          label, value, target, timeout_ms);
  return false;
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

class unique_fd {
  int fd_ = -1;

 public:
  unique_fd() noexcept = default;
  explicit unique_fd(int fd) noexcept : fd_{fd} {}

  unique_fd(unique_fd const&) = delete;
  unique_fd& operator=(unique_fd const&) = delete;

  unique_fd(unique_fd&& other) noexcept : fd_{other.fd_} { other.fd_ = -1; }

  unique_fd& operator=(unique_fd&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  ~unique_fd() noexcept { reset(); }

  int get() const noexcept { return fd_; }
  explicit operator bool() const noexcept { return fd_ >= 0; }

  int release() noexcept {
    int fd = fd_;
    fd_ = -1;
    return fd;
  }

  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) (void)::close(fd_);
    fd_ = fd;
  }
};

struct fd_pair {
  unique_fd first;
  unique_fd second;

  fd_pair() noexcept = default;
  fd_pair(int a, int b) noexcept : first{a}, second{b} {}

  fd_pair(fd_pair const&) = delete;
  fd_pair& operator=(fd_pair const&) = delete;
  fd_pair(fd_pair&&) noexcept = default;
  fd_pair& operator=(fd_pair&&) noexcept = default;

  bool valid() const noexcept { return first && second; }
};

static bool set_nonblocking_and_cloexec(int fd) noexcept {
  int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) return false;
  if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;

  int fd_flags = ::fcntl(fd, F_GETFD, 0);
  if (fd_flags < 0) return false;
  if (::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0) return false;
  return true;
}

static bool fd_is_nonblocking(int fd) noexcept {
  int flags = ::fcntl(fd, F_GETFL, 0);
  return flags >= 0 && ((flags & O_NONBLOCK) != 0);
}

static fd_pair make_nonblocking_pipe() noexcept {
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) return {};

  fd_pair pair{fds[0], fds[1]};
  if (!set_nonblocking_and_cloexec(pair.first.get()) ||
      !set_nonblocking_and_cloexec(pair.second.get()))
    return {};
  return pair;
}

static fd_pair make_nonblocking_socketpair() noexcept {
  int fds[2] = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return {};

  fd_pair pair{fds[0], fds[1]};
  if (!set_nonblocking_and_cloexec(pair.first.get()) ||
      !set_nonblocking_and_cloexec(pair.second.get()))
    return {};
  return pair;
}

static bool would_block_errno(int ec) noexcept {
  return ec == EAGAIN || ec == EWOULDBLOCK;
}

static bool duplicate_operation_errno(int ec) noexcept {
  return ec == EALREADY || ec == EBUSY;
}

static bool fill_fd_until_would_block(int fd, char value, m::size_t* total_out,
                                      char const* label) noexcept {
  char chunk[4096];
  __builtin_memset(chunk, value, sizeof(chunk));
  m::size_t total = 0;
  constexpr m::size_t max_total = 16u * 1024u * 1024u;

  for (;;) {
    errno = 0;
    auto n = ::write(fd, chunk, sizeof(chunk));
    if (n > 0) {
      total += static_cast<m::size_t>(n);
      if (total > max_total) {
        fprintf(stderr, "FAIL: %s filled more than max_total\n", label);
        return false;
      }
      continue;
    }
    if (n == 0) {
      fprintf(stderr, "FAIL: %s write returned zero while filling\n", label);
      return false;
    }

    int ec = errno;
    if (ec == EINTR) continue;
    if (would_block_errno(ec)) {
      if (total_out) *total_out = total;
      return total != 0;
    }

    fprintf(stderr, "FAIL: %s fill write failed ec=%d\n", label, ec);
    return false;
  }
}

static bool drain_fd_exactly(int fd, m::size_t target, m::size_t* drained_out,
                             char const* label) noexcept {
  char chunk[4096];
  m::size_t drained = 0;

  while (drained < target) {
    auto remaining = target - drained;
    auto want = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
    errno = 0;
    auto n = ::read(fd, chunk, want);
    if (n > 0) {
      drained += static_cast<m::size_t>(n);
      continue;
    }
    if (n == 0) {
      fprintf(stderr, "FAIL: %s read EOF after %zu/%zu bytes\n", label, drained,
              target);
      return false;
    }

    int ec = errno;
    if (ec == EINTR) continue;
    fprintf(stderr, "FAIL: %s read failed ec=%d after %zu/%zu bytes\n", label,
            ec, drained, target);
    return false;
  }

  if (drained_out) *drained_out = drained;
  return true;
}

static bool drain_fd_until_would_block(int fd, char needle, bool* saw_needle,
                                       m::size_t* drained_out,
                                       char const* label) noexcept {
  char chunk[4096];
  m::size_t drained = 0;
  bool saw = false;

  for (;;) {
    errno = 0;
    auto n = ::read(fd, chunk, sizeof(chunk));
    if (n > 0) {
      auto count = static_cast<m::size_t>(n);
      for (m::size_t i = 0; i < count; ++i) {
        if (chunk[i] == needle) saw = true;
      }
      drained += count;
      continue;
    }
    if (n == 0) {
      fprintf(stderr, "FAIL: %s read EOF while draining\n", label);
      return false;
    }

    int ec = errno;
    if (ec == EINTR) continue;
    if (would_block_errno(ec)) {
      if (saw_needle) *saw_needle = saw;
      if (drained_out) *drained_out = drained;
      return true;
    }

    fprintf(stderr, "FAIL: %s drain read failed ec=%d\n", label, ec);
    return false;
  }
}

static bool read_exact_nonblocking(int fd, void* buffer, m::size_t count,
                                   char const* label) noexcept {
  auto* out = static_cast<char*>(buffer);
  m::size_t got = 0;

#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif

  for (m::size_t attempt = 0; got < count && attempt < attempts; ++attempt) {
    errno = 0;
    auto n = ::read(fd, out + got, count - got);
    if (n > 0) {
      got += static_cast<m::size_t>(n);
      continue;
    }
    if (n == 0) {
      fprintf(stderr, "FAIL: %s read EOF after %zu/%zu bytes\n", label, got,
              count);
      return false;
    }

    int ec = errno;
    if (ec == EINTR) continue;
    if (would_block_errno(ec)) {
      ::usleep(100);
      continue;
    }

    fprintf(stderr, "FAIL: %s read failed ec=%d after %zu/%zu bytes\n", label,
            ec, got, count);
    return false;
  }

  if (got != count) {
    fprintf(stderr, "FAIL: %s timed out after %zu/%zu bytes\n", label, got,
            count);
    return false;
  }

  return true;
}

static bool child_exits_by_signal(void (*fn)(), char const* label) {
  pid_t pid = ::fork();
  if (pid < 0) {
    fprintf(stderr, "FAIL: %s fork failed\n", label);
    return false;
  }
  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  pid_t got = ::waitpid(pid, &status, 0);
  if (got != pid) {
    fprintf(stderr, "FAIL: %s waitpid failed\n", label);
    return false;
  }
  if (WIFSIGNALED(status)) return true;
  fprintf(stderr, "FAIL: %s child did not die by signal (status=0x%x)\n", label,
          status);
  return false;
}

static bool child_returns_success_with_timeout(
    int (*fn)(), char const* label, unsigned long long timeout_ms = 0) {
  if (timeout_ms == 0) {
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
    timeout_ms = 120000ull;
#else
    timeout_ms = 30000ull;
#endif
  }

  pid_t pid = ::fork();
  if (pid < 0) {
    fprintf(stderr, "FAIL: %s fork failed\n", label);
    return false;
  }
  if (pid == 0) {
    int rc = fn();
    _exit(rc == EXIT_SUCCESS ? 0 : 1);
  }

  auto const start = monotonic_millis();
  m::size_t fallback_attempts = 0;
  for (;;) {
    int status = 0;
    pid_t got = ::waitpid(pid, &status, WNOHANG);
    if (got == pid) {
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
      if (WIFSIGNALED(status)) {
        fprintf(stderr, "FAIL: %s child died by signal %d\n", label,
                WTERMSIG(status));
      } else {
        fprintf(stderr, "FAIL: %s child exited status=0x%x\n", label, status);
      }
      return false;
    }
    if (got < 0) {
      fprintf(stderr, "FAIL: %s waitpid failed while polling\n", label);
      (void)::kill(pid, SIGKILL);
      (void)::waitpid(pid, &status, 0);
      return false;
    }

    bool timed_out = false;
    auto const now = monotonic_millis();
    if (start != 0 && now != 0) {
      timed_out = now - start >= timeout_ms;
    } else {
      timed_out = ++fallback_attempts >= timeout_ms;
    }
    if (timed_out) {
      fprintf(stderr, "FAIL: %s child timed out after %llu ms\n", label,
              timeout_ms);
      (void)::kill(pid, SIGKILL);
      (void)::waitpid(pid, &status, 0);
      return false;
    }

    ::usleep(1000);
  }
}

static void child_trap_for_death_helper() { m::trap(); }

struct resume_record {
  atomic_counter resumes;
  m::size_t running_on_executor = 0;
  m::size_t running_via_executor_ref = 0;
  m::uintptr_t start_thread = 0;
  m::uintptr_t resume_thread = 0;

  void note_start() noexcept {
    m::atomic_store(&start_thread, current_thread_id(),
                    m::memory_order::release);
  }

  void record(bool on_executor, bool via_ref) noexcept {
    m::atomic_store(&resume_thread, current_thread_id(),
                    m::memory_order::release);
    m::atomic_store(&running_on_executor,
                    on_executor ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&running_via_executor_ref,
                    via_ref ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    resumes.increment();
  }

  bool wait_for_resume(char const* label) noexcept {
    return resumes.wait_for(1, label);
  }

  bool observed_executor() const noexcept {
    return m::atomic_load(&running_on_executor, m::memory_order::acquire) == 1;
  }

  bool observed_executor_ref() const noexcept {
    return m::atomic_load(&running_via_executor_ref,
                          m::memory_order::acquire) == 1;
  }

  bool changed_thread() const noexcept {
    auto start = m::atomic_load(&start_thread, m::memory_order::acquire);
    auto resume = m::atomic_load(&resume_thread, m::memory_order::acquire);
    return start != 0 && resume != 0 && start != resume;
  }
};

template <ogi::Executor Executor>
ogi::task<void, ogi::cpu_trait> record_resume_on(Executor& executor,
                                                 resume_record* record) {
  co_await ogi::schedule_on(executor);
  ogi::executor_ref ref{executor};
  record->record(executor.running_in_this_thread(),
                 ref.running_in_this_thread());
}

static atomic_counter* destroy_probe_counter = nullptr;

struct destroy_probe_task {
  struct promise_type {
    using handle_type = std::coroutine_handle<promise_type>;

    destroy_probe_task get_return_object() noexcept {
      return destroy_probe_task{handle_type::from_promise(*this)};
    }

    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }

    ~promise_type() noexcept {
      if (destroy_probe_counter) destroy_probe_counter->increment();
    }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  handle_type handle{};

  explicit destroy_probe_task(handle_type h) noexcept : handle{h} {}
  destroy_probe_task(destroy_probe_task const&) = delete;
  destroy_probe_task& operator=(destroy_probe_task const&) = delete;
  destroy_probe_task(destroy_probe_task&& other) noexcept
      : handle{m::exchange(other.handle, {})} {}
  ~destroy_probe_task() noexcept {
    if (handle) handle.destroy();
  }

  std::coroutine_handle<> release() noexcept { return m::exchange(handle, {}); }
};

static destroy_probe_task make_destroy_probe() { co_return; }

struct reactor_manual_task {
  struct promise_type {
    reactor_manual_task get_return_object() noexcept {
      return {std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<> handle{};
};

static reactor_manual_task reactor_increment_coro(m::size_t* counter) {
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_return;
}

template <ogi::Executor Executor>
static bool executor_roundtrip(Executor& executor, char const* label) {
  m::size_t ran = 0;
  auto c = reactor_increment_coro(&ran);
  executor.post(c.handle);
  return wait_until_at_least(&ran, 1, label);
}

static reactor_manual_task reactor_blocking_coro(m::size_t* started,
                                                 m::size_t* unblock) {
  m::atomic_fetch_add(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(unblock, m::memory_order::acquire) == 0)
    ::sched_yield();
  co_return;
}

static reactor_manual_task reactor_thread_name_coro(char* out,
                                                    m::size_t out_size,
                                                    atomic_counter* done) {
  if (!out || out_size == 0 || !done) m::trap();
  if (::pthread_getname_np(::pthread_self(), out, out_size) != 0) out[0] = '\0';
  done->increment();
  co_return;
}

static reactor_manual_task reactor_budget_blocker_setup(
    ogi::io_reactor* reactor, m::size_t* noop_counter,
    m::size_t* blocker_started, m::size_t* unblock) {
  if (!reactor) m::trap();

  auto const budget = m::detail::io_reactor_test_access::post_drain_budget();
  if (budget < 2) m::trap();

  for (m::size_t i = 0; i < budget - 2; ++i) {
    auto c = reactor_increment_coro(noop_counter);
    if (!reactor->try_post(c.handle)) m::trap();
  }

  auto blocker = reactor_blocking_coro(blocker_started, unblock);
  if (!reactor->try_post(blocker.handle)) m::trap();

  co_return;
}

struct reactor_producer_args {
  ogi::io_reactor* reactor;
  m::size_t* counter;
  m::size_t* accepted;
  m::size_t* rejected;
  m::size_t count;
};

static void* reactor_producer(void* p) {
  auto* args = static_cast<reactor_producer_args*>(p);
  for (m::size_t i = 0; i < args->count; ++i) {
    auto c = reactor_increment_coro(args->counter);
    if (args->reactor->try_post(c.handle)) {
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

static void child_io_reactor_post_after_stop() {
  ogi::io_reactor reactor;
  reactor.stop();
  reactor.post(std::noop_coroutine());
}

static void child_io_reactor_tiny_post_queue_capacity() {
  ogi::io_reactor_options options;
  options.post_queue_capacity = 1;
  ogi::io_reactor reactor{options};
  (void)reactor;
}

static void child_io_reactor_oversize_post_queue_capacity() {
  ogi::io_reactor_options options;
  options.post_queue_capacity = ogi::detail::max_executor_queue_capacity + 1;
  ogi::io_reactor reactor{options};
  (void)reactor;
}

static void child_io_reactor_zero_event_batch_size() {
  ogi::io_reactor_options options;
  options.event_batch_size = 0;
  ogi::io_reactor reactor{options};
}

static void child_io_reactor_debug_pending_operation_limit() {
  auto pipe = make_nonblocking_pipe();
  if (!pipe.valid()) m::trap();

  ogi::io_reactor_options options;
  options.debug_max_pending_operations = 1;
  ogi::io_reactor reactor{options};
  ogi::async_file_descriptor fd{reactor, pipe.first.get(),
                                ogi::async_fd_ownership::borrowed};
  auto* state = ogi::detail::async_fd_test_access::state(fd);
  state->begin_live_operation();
  state->begin_live_operation();
  state->end_live_operation();
  state->end_live_operation();
}

static void child_async_fd_destructor_with_live_operation() {
  auto pipe = make_nonblocking_pipe();
  if (!pipe.valid()) m::trap();

  ogi::io_reactor reactor;
  ogi::async_file_descriptor fd{reactor, pipe.first.release()};
  auto* state = ogi::detail::async_fd_test_access::state(fd);
  state->begin_live_operation();
}

static void child_async_fd_close_with_live_operation() {
  auto pipe = make_nonblocking_pipe();
  if (!pipe.valid()) m::trap();

  ogi::io_reactor reactor;
  ogi::async_file_descriptor fd{reactor, pipe.first.release()};
  auto* state = ogi::detail::async_fd_test_access::state(fd);
  state->begin_live_operation();
  fd.close();
}

static void child_async_fd_release_with_live_operation() {
  auto pipe = make_nonblocking_pipe();
  if (!pipe.valid()) m::trap();

  ogi::io_reactor reactor;
  ogi::async_file_descriptor fd{reactor, pipe.first.release()};
  auto* state = ogi::detail::async_fd_test_access::state(fd);
  state->begin_live_operation();
  (void)fd.release();
}

static void child_async_fd_move_assign_with_live_destination() {
  auto a = make_nonblocking_pipe();
  auto b = make_nonblocking_pipe();
  if (!a.valid() || !b.valid()) m::trap();

  ogi::io_reactor reactor;
  ogi::async_file_descriptor dest{reactor, a.first.release()};
  ogi::async_file_descriptor src{reactor, b.first.release()};
  auto* state = ogi::detail::async_fd_test_access::state(dest);
  state->begin_live_operation();
  dest = ogi::move(src);
}

static void child_io_reactor_stop_with_live_descriptor_operation() {
  auto pipe = make_nonblocking_pipe();
  if (!pipe.valid()) m::trap();

  ogi::io_reactor reactor;
  ogi::async_file_descriptor fd{reactor, pipe.first.release()};
  auto* state = ogi::detail::async_fd_test_access::state(fd);
  state->begin_live_operation();
  reactor.stop();
  // If stop() ever failed to enforce the live-operation precondition, clean up
  // so this death test would exit normally rather than passing via the
  // descriptor destructor's separate live-operation trap.
  state->end_live_operation();
}

static void child_io_reactor_stop_with_live_external_completion_operation() {
  auto pipe = make_nonblocking_pipe();
  if (!pipe.valid()) m::trap();

  ogi::io_reactor reactor;
  ogi::async_file_descriptor fd{reactor, pipe.first.release()};
  auto* state = ogi::detail::async_fd_test_access::state(fd);
  state->begin_live_operation(true);
  reactor.stop();
  // See the non-external death helper above: if stop() does not trap, balance
  // the debug counter and let the child return successfully so the test fails.
  state->end_live_operation(true);
}

struct counted_io_operation : m::detail::io_operation_base {
  atomic_counter* destroyed;

  explicit counted_io_operation(atomic_counter* counter) noexcept
      : io_operation_base{}, destroyed{counter} {}

  ~counted_io_operation() noexcept {
    if (destroyed) destroyed->increment();
  }
};

using cancel_command_queue = m::detail::io_operation_command_queue<
    m::detail::io_operation_command_queue_kind::cancel>;

struct c3_cancel_publisher_args {
  cancel_command_queue* queue = nullptr;
  m::detail::io_operation_base* op = nullptr;
  m::size_t pushed = ~m::size_t{0};
};

static void* c3_cancel_publisher(void* raw) {
  auto* args = static_cast<c3_cancel_publisher_args*>(raw);
  args->op->add_cancel_command_ref();
  bool const pushed =
      args->queue->push_adopt_ref_or_coalesce_adopted_ref(args->op);
  m::atomic_store(&args->pushed, pushed ? m::size_t{1} : m::size_t{0},
                  m::memory_order::release);
  return nullptr;
}

struct c3_cancel_drainer_args {
  cancel_command_queue* queue = nullptr;
  m::detail::io_operation_base* op = nullptr;
  m::size_t first_popped = 0;
  m::size_t release_first = 0;
  m::size_t publisher_done = 0;
  m::size_t error = 0;
  m::size_t finished = 0;
};

static void* c3_cancel_drainer(void* raw) {
  auto* args = static_cast<c3_cancel_drainer_args*>(raw);
  auto* first = args->queue->try_pop();
  if (first != args->op) {
    m::atomic_store(&args->error, m::size_t{1}, m::memory_order::release);
    return nullptr;
  }
  m::atomic_store(&args->first_popped, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&args->release_first, m::memory_order::acquire) == 0)
    ::sched_yield();

  first->release_coalesced_cancel_command_refs();
  first->release_cancel_command_ref();

  while (m::atomic_load(&args->publisher_done, m::memory_order::acquire) == 0)
    ::sched_yield();
  auto* second = args->queue->try_pop();
  if (second != args->op) {
    m::atomic_store(&args->error, m::size_t{2}, m::memory_order::release);
    return nullptr;
  }
  second->release_coalesced_cancel_command_refs();
  second->release_cancel_command_ref();
  second->release_awaiter_ref();
  m::atomic_store(&args->finished, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static void child_io_operation_without_continuation() {
  m::io_reactor reactor;
  auto* op = m::detail::io_reactor_test_access::try_create_operation(reactor);
  if (!op) m::trap();
  (void)op->claim_completed(0, 0);
}

static void child_io_operation_double_completion() {
  m::io_reactor reactor;
  auto* op = m::detail::io_reactor_test_access::try_create_operation(reactor);
  if (!op) m::trap();
  op->set_continuation(std::noop_coroutine());
  (void)op->claim_completed(0, 1);
  (void)op->claim_completed(0, 2);
}

static void child_io_operation_ref_underflow() {
  m::detail::io_operation_base op{nullptr,
                                  m::detail::io_operation_initial_ref::none};
  op.release_awaiter_ref();
}

enum class synthetic_command_mode {
  start,
  cancel,
  cancel_twice,
  start_and_cancel
};

struct synthetic_command_record {
  atomic_counter resumes;
  atomic_counter destroyed;
  m::size_t ec_value = ~m::size_t{0};
  m::size_t on_reactor = 0;
  m::size_t on_pool = 0;

  void record(int ec, bool reactor_thread, bool pool_thread) noexcept {
    m::atomic_store(&ec_value, static_cast<m::size_t>(ec),
                    m::memory_order::release);
    m::atomic_store(&on_reactor, reactor_thread ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&on_pool, pool_thread ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    resumes.increment();
  }

  int ec() const noexcept {
    return static_cast<int>(
        m::atomic_load(&ec_value, m::memory_order::acquire));
  }

  bool resumed_on_reactor() const noexcept {
    return m::atomic_load(&on_reactor, m::memory_order::acquire) == 1;
  }

  bool resumed_on_pool() const noexcept {
    return m::atomic_load(&on_pool, m::memory_order::acquire) == 1;
  }
};

struct synthetic_command_operation : m::detail::io_operation_base {
  atomic_counter* destroyed;

  explicit synthetic_command_operation(atomic_counter* counter) noexcept
      : io_operation_base{}, destroyed{counter} {
    kind = m::detail::io_operation_kind::synthetic;
  }

  ~synthetic_command_operation() noexcept {
    if (destroyed) destroyed->increment();
  }
};

struct readiness_command_operation : m::detail::io_operation_base {
  atomic_counter* destroyed;

  readiness_command_operation(atomic_counter* counter, int native_fd,
                              int16_t event_filter) noexcept
      : io_operation_base{}, destroyed{counter} {
    fd = native_fd;
    filter = event_filter;
    slot_key = m::detail::io_operation_slot_for_filter(event_filter);
    if (event_filter == EVFILT_READ)
      kind = m::detail::io_operation_kind::wait_readable;
    else if (event_filter == EVFILT_WRITE)
      kind = m::detail::io_operation_kind::wait_writable;
    else
      kind = m::detail::io_operation_kind::none;
  }

  ~readiness_command_operation() noexcept {
    if (destroyed) destroyed->increment();
  }
};

struct synthetic_command_awaiter {
  ogi::io_reactor* reactor = nullptr;
  m::detail::io_operation_base* op = nullptr;
  ogi::executor_ref completion_executor{};
  bool completion_target_is_reactor = true;
  synthetic_command_mode mode = synthetic_command_mode::start;

  synthetic_command_awaiter() noexcept = default;
  synthetic_command_awaiter(ogi::io_reactor& r,
                            m::detail::io_operation_base* operation,
                            ogi::executor_ref target, bool target_is_reactor,
                            synthetic_command_mode publish_mode) noexcept
      : reactor{&r},
        op{operation},
        completion_executor{target},
        completion_target_is_reactor{target_is_reactor},
        mode{publish_mode} {}

  synthetic_command_awaiter(synthetic_command_awaiter const&) = delete;
  synthetic_command_awaiter& operator=(synthetic_command_awaiter const&) =
      delete;

  synthetic_command_awaiter(synthetic_command_awaiter&& other) noexcept
      : reactor{m::exchange(other.reactor, nullptr)},
        op{m::exchange(other.op, nullptr)},
        completion_executor{other.completion_executor},
        completion_target_is_reactor{other.completion_target_is_reactor},
        mode{other.mode} {}

  ~synthetic_command_awaiter() noexcept {
    if (op) op->release_awaiter_ref();
  }

  bool await_ready() const noexcept { return false; }

  void await_suspend(std::coroutine_handle<> h) noexcept {
    auto* reactor_local = reactor;
    auto* op_local = op;
    auto executor_local = completion_executor;
    auto target_is_reactor = completion_target_is_reactor;
    auto mode_local = mode;

    if (!reactor_local || !op_local) m::trap();

    // Publishing a command can allow another thread to post and run the
    // continuation before await_suspend returns.  Keep a temporary reference
    // and use only stack locals after the first publication.
    op_local->add_ref();
    op_local->set_continuation(h);
    op_local->set_completion_target(executor_local, target_is_reactor);

    if (mode_local == synthetic_command_mode::start ||
        mode_local == synthetic_command_mode::start_and_cancel)
      m::detail::io_reactor_test_access::publish_start(*reactor_local,
                                                       op_local);

    if (mode_local == synthetic_command_mode::cancel ||
        mode_local == synthetic_command_mode::cancel_twice ||
        mode_local == synthetic_command_mode::start_and_cancel)
      m::detail::io_reactor_test_access::publish_cancel(*reactor_local,
                                                        op_local);

    if (mode_local == synthetic_command_mode::cancel_twice)
      m::detail::io_reactor_test_access::publish_cancel(*reactor_local,
                                                        op_local);

    op_local->release_ref();
  }

  int await_resume() noexcept {
    auto* op_local = op;
    if (!op_local) m::trap();
    op = nullptr;
    int ec = op_local->result_errno;
    op_local->release_awaiter_ref();
    return ec;
  }
};

struct synthetic_command_task {
  struct promise_type {
    synthetic_command_task get_return_object() noexcept {
      return synthetic_command_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<> handle{};

  explicit synthetic_command_task(std::coroutine_handle<> h) noexcept
      : handle{h} {}

  void start() noexcept {
    auto h = m::exchange(handle, {});
    if (!h) m::trap();
    h.resume();
  }
};

static synthetic_command_task run_existing_command(
    ogi::io_reactor& reactor, ogi::thread_pool<>* pool,
    m::detail::io_operation_base* op, synthetic_command_mode mode,
    bool target_reactor, synthetic_command_record* record) {
  ogi::executor_ref target{};
  if (!target_reactor) {
    if (!pool) m::trap();
    target = ogi::executor_ref{*pool};
  }

  int ec = co_await synthetic_command_awaiter{reactor, op, target,
                                              target_reactor, mode};
  record->record(ec, reactor.running_in_this_thread(),
                 pool != nullptr && pool->running_in_this_thread());
}

static synthetic_command_task run_synthetic_command(
    ogi::io_reactor& reactor, ogi::thread_pool<>* pool,
    synthetic_command_mode mode, bool target_reactor,
    synthetic_command_record* record) {
  auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
      synthetic_command_operation>(reactor, &record->destroyed);
  if (!op) m::trap();
  return run_existing_command(reactor, pool, op, mode, target_reactor, record);
}

static bool wait_reactor_commands_empty(ogi::io_reactor& reactor,
                                        char const* label) noexcept {
#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif

  for (m::size_t i = 0; i < attempts; ++i) {
    if (m::detail::io_reactor_test_access::command_queues_empty(reactor))
      return true;
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }

  fprintf(stderr, "TIMEOUT [%s]: reactor command queues not empty\n", label);
  return false;
}

static bool wait_reactor_active_fd_filter_count(ogi::io_reactor& reactor,
                                                m::size_t expected,
                                                char const* label) noexcept {
#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif

  for (m::size_t i = 0; i < attempts; ++i) {
    auto count =
        m::detail::io_reactor_test_access::active_fd_filter_count(reactor);
    if (count == expected) return true;
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }

  auto count =
      m::detail::io_reactor_test_access::active_fd_filter_count(reactor);
  fprintf(stderr, "TIMEOUT [%s]: active fd/filter count=%zu expected=%zu\n",
          label, count, expected);
  return false;
}

static bool wait_reactor_commands_non_empty(ogi::io_reactor& reactor,
                                            char const* label) noexcept {
#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif

  for (m::size_t i = 0; i < attempts; ++i) {
    if (!m::detail::io_reactor_test_access::command_queues_empty(reactor))
      return true;
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }

  fprintf(stderr, "TIMEOUT [%s]: reactor command queues stayed empty\n", label);
  return false;
}

static bool wait_event_pause_entered(
    m::detail::io_reactor_event_pause_hook& hook, char const* label) noexcept {
  return wait_until_at_least(&hook.entered, 1, label);
}

static bool wait_event_pause_exited(
    m::detail::io_reactor_event_pause_hook& hook, char const* label) noexcept {
  auto const entered = m::atomic_load(&hook.entered, m::memory_order::acquire);
  return wait_until_at_least(&hook.exited, entered, label);
}

static bool wait_setup_pause_entered(m::detail::async_fd_setup_pause_hook& hook,
                                     char const* label) noexcept {
  return wait_until_at_least(&hook.entered, 1, label);
}

struct public_wait_record {
  atomic_counter resumes;
  m::size_t ec_value = ~m::size_t{0};
  m::size_t on_reactor = 0;
  m::size_t on_pool = 0;
  m::size_t tls_restored = 0;

  void record(int ec, bool reactor_thread, bool pool_thread,
              bool env_restored) noexcept {
    m::atomic_store(&ec_value, static_cast<m::size_t>(ec),
                    m::memory_order::release);
    m::atomic_store(&on_reactor, reactor_thread ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&on_pool, pool_thread ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&tls_restored, env_restored ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    resumes.increment();
  }

  int ec() const noexcept {
    return static_cast<int>(
        m::atomic_load(&ec_value, m::memory_order::acquire));
  }

  bool resumed_on_reactor() const noexcept {
    return m::atomic_load(&on_reactor, m::memory_order::acquire) == 1;
  }

  bool resumed_on_pool() const noexcept {
    return m::atomic_load(&on_pool, m::memory_order::acquire) == 1;
  }

  bool observed_tls_restored() const noexcept {
    return m::atomic_load(&tls_restored, m::memory_order::acquire) == 1;
  }
};

static ogi::task<void, ogi::io_trait> run_public_wait_readable(
    ogi::async_file_descriptor* fd, ogi::io_reactor* reactor,
    ogi::thread_pool<>* pool, ogi::io_env const* expected_env,
    public_wait_record* record) {
  auto result = co_await fd->wait_readable();
  record->record(result.ec, reactor->running_in_this_thread(),
                 pool->running_in_this_thread(),
                 ogi::current_io_env() == expected_env);
}

static ogi::task<void, ogi::io_trait> run_public_wait_writable(
    ogi::async_file_descriptor* fd, ogi::io_reactor* reactor,
    ogi::thread_pool<>* pool, ogi::io_env const* expected_env,
    public_wait_record* record) {
  auto result = co_await fd->wait_writable();
  record->record(result.ec, reactor->running_in_this_thread(),
                 pool->running_in_this_thread(),
                 ogi::current_io_env() == expected_env);
}

struct planned_wait_record {
  atomic_counter resumes;
  m::size_t ec_value = ~m::size_t{0};
  m::size_t resource_value = static_cast<m::size_t>(m::resource_errc::none);

  void record(m::io_result<> result) noexcept {
    m::atomic_store(&ec_value, static_cast<m::size_t>(result.ec),
                    m::memory_order::release);
    m::atomic_store(&resource_value, static_cast<m::size_t>(result.resource),
                    m::memory_order::release);
    resumes.increment();
  }

  int ec() const noexcept {
    return static_cast<int>(
        m::atomic_load(&ec_value, m::memory_order::acquire));
  }

  m::resource_errc resource() const noexcept {
    return static_cast<m::resource_errc>(
        m::atomic_load(&resource_value, m::memory_order::acquire));
  }
};

static ogi::task<void, ogi::io_trait> run_planned_wait_readable(
    ogi::async_file_descriptor* fd, planned_wait_record* record) {
  record->record(co_await fd->wait_readable());
}

static ogi::task<void, ogi::io_trait> run_planned_wait_writable(
    ogi::async_file_descriptor* fd, planned_wait_record* record) {
  record->record(co_await fd->wait_writable());
}

struct planned_churn_record {
  atomic_counter done;
  atomic_counter completions;
  int ec = -1;
  m::resource_errc resource = m::resource_errc::none;

  void finish(m::io_result<> result) noexcept {
    ec = result.ec;
    resource = result.resource;
    done.increment();
  }
};

static ogi::task<void, ogi::io_trait> run_planned_wait_writable_churn(
    ogi::async_file_descriptor* fd, m::size_t iterations,
    planned_churn_record* record) {
  for (m::size_t i = 0; i < iterations; ++i) {
    auto result = co_await fd->wait_writable();
    if (!result) {
      record->finish(result);
      co_return;
    }
    record->completions.increment();
  }
  record->finish(m::io_result<>{0});
}

struct public_read_record {
  atomic_counter resumes;
  m::size_t ec_value = ~m::size_t{0};
  m::size_t byte_count = ~m::size_t{0};
  m::size_t on_reactor = 0;
  m::size_t on_pool = 0;
  m::size_t tls_restored = 0;

  void record(int ec, m::size_t bytes, bool reactor_thread, bool pool_thread,
              bool env_restored) noexcept {
    m::atomic_store(&ec_value, static_cast<m::size_t>(ec),
                    m::memory_order::release);
    m::atomic_store(&byte_count, bytes, m::memory_order::release);
    m::atomic_store(&on_reactor, reactor_thread ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&on_pool, pool_thread ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&tls_restored, env_restored ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    resumes.increment();
  }

  int ec() const noexcept {
    return static_cast<int>(
        m::atomic_load(&ec_value, m::memory_order::acquire));
  }

  m::size_t bytes() const noexcept {
    return m::atomic_load(&byte_count, m::memory_order::acquire);
  }

  bool resumed_on_reactor() const noexcept {
    return m::atomic_load(&on_reactor, m::memory_order::acquire) == 1;
  }

  bool resumed_on_pool() const noexcept {
    return m::atomic_load(&on_pool, m::memory_order::acquire) == 1;
  }

  bool observed_tls_restored() const noexcept {
    return m::atomic_load(&tls_restored, m::memory_order::acquire) == 1;
  }
};

static ogi::task<void, ogi::io_trait> run_public_read_some(
    ogi::async_file_descriptor* fd, ogi::mutable_buffer buffer,
    ogi::io_reactor* reactor, ogi::thread_pool<>* pool,
    ogi::io_env const* expected_env, public_read_record* record) {
  auto result = co_await fd->read_some(buffer);
  record->record(result.ec, result.get<0>(), reactor->running_in_this_thread(),
                 pool->running_in_this_thread(),
                 ogi::current_io_env() == expected_env);
}

static ogi::task<void, ogi::io_trait> run_reactor_local_read_some(
    ogi::async_file_descriptor* fd, ogi::mutable_buffer buffer,
    ogi::io_reactor* reactor, ogi::io_env const* expected_env,
    public_read_record* record) {
  auto result = co_await fd->read_some(buffer);
  record->record(result.ec, result.get<0>(),
                 reactor->running_in_this_thread(), false,
                 ogi::current_io_env() == expected_env);
}

static ogi::task<void, ogi::io_trait> run_public_write_some(
    ogi::async_file_descriptor* fd, ogi::const_buffer buffer,
    ogi::io_reactor* reactor, ogi::thread_pool<>* pool,
    ogi::io_env const* expected_env, public_read_record* record) {
  auto result = co_await fd->write_some(buffer);
  record->record(result.ec, result.get<0>(), reactor->running_in_this_thread(),
                 pool->running_in_this_thread(),
                 ogi::current_io_env() == expected_env);
}

struct c7_counted_frame_value {
  m::size_t* destroyed = nullptr;
  bool active = true;

  explicit c7_counted_frame_value(m::size_t* counter = nullptr) noexcept
      : destroyed{counter} {}

  c7_counted_frame_value(c7_counted_frame_value const&) = delete;
  c7_counted_frame_value& operator=(c7_counted_frame_value const&) = delete;

  c7_counted_frame_value(c7_counted_frame_value&& other) noexcept
      : destroyed{other.destroyed}, active{other.active} {
    other.active = false;
  }

  c7_counted_frame_value& operator=(c7_counted_frame_value&& other) noexcept {
    if (this != &other) {
      if (active && destroyed)
        m::atomic_fetch_add(destroyed, m::size_t{1}, m::memory_order::release);
      destroyed = other.destroyed;
      active = other.active;
      other.active = false;
    }
    return *this;
  }

  ~c7_counted_frame_value() noexcept {
    if (active && destroyed)
      m::atomic_fetch_add(destroyed, m::size_t{1}, m::memory_order::release);
  }
};

using c7_counted_io_task = ogi::task<c7_counted_frame_value, ogi::io_trait>;

static c7_counted_io_task c7_read_some_counted_task(
    ogi::async_file_descriptor* fd, ogi::io_reactor* reactor,
    ogi::thread_pool<>* pool, ogi::io_env const* expected_env,
    public_read_record* record, m::size_t* destroyed) {
  m::byte buffer[1]{};
  auto result = co_await fd->read_some(ogi::mutable_buffer{buffer, 1});
  record->record(result.ec, result.get<0>(), reactor->running_in_this_thread(),
                 pool->running_in_this_thread(),
                 ogi::current_io_env() == expected_env);
  co_return c7_counted_frame_value{destroyed};
}

struct c7_destroy_task_args {
  ogi::joining_task<c7_counted_frame_value, ogi::io_trait>* task = nullptr;
  m::size_t* entered = nullptr;
  m::size_t* returned = nullptr;
};

static void* c7_destroy_task_thread(void* p) {
  auto* args = static_cast<c7_destroy_task_args*>(p);
  m::atomic_store(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->task;
  m::atomic_store(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static bool wait_read_pending_registered(ogi::async_file_descriptor& fd,
                                         char const* label) noexcept;

static int run_c7_destroy_time_io_cancel() {
  auto pipe = make_nonblocking_pipe();
  CHECK(pipe.valid(), "C7 destroy-time I/O pipe created");

  ogi::io_reactor reactor;
  ogi::thread_pool<> pool{1};
  ogi::stop_source env_stop;
  ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                  env_stop.get_token(), nullptr};
  ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                     ogi::async_fd_ownership::borrowed};
  public_read_record record;
  m::size_t destroyed = 0;
  m::size_t destroy_entered = 0;
  m::size_t destroy_returned = 0;

  auto* taskp = [&] {
    ogi::test::with_owner_guard owner{pool};
    ogi::scoped_io_env scoped{env};
    return new ogi::joining_task<c7_counted_frame_value, ogi::io_trait>{
        c7_read_some_counted_task(&read_fd, &reactor, &pool, &env, &record,
                                  &destroyed)};
  }();

  {
    ogi::scoped_io_env scoped{env};
    taskp->get().handle().resume();
  }
  bool registered = wait_read_pending_registered(
      read_fd, "C7 destroy-time read_some registered");
  if (!registered) delete taskp;
  CHECK(registered, "C7 destroy-time read_some operation registered");
  CHECK(record.resumes.load() == 0,
        "C7 destroy-time operation pending before task destruction");
  CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 1,
        "C7 destroy-time live operation counted before destruction");

  c7_destroy_task_args destroy_args{taskp, &destroy_entered, &destroy_returned};
  pthread_t destroy_thread{};
  int destroy_create_rc = ::pthread_create(
      &destroy_thread, nullptr, &c7_destroy_task_thread, &destroy_args);
  if (destroy_create_rc != 0) delete taskp;
  CHECK(destroy_create_rc == 0, "C7 destroy-time destroy thread created");
  CHECK(wait_until_at_least(&destroy_entered, 1,
                            "C7 destroy-time destroy thread entered"),
        "C7 destroy-time destroy thread entered");

  bool completed =
      record.resumes.wait_for(1, "C7 destroy-time cancellation completion");
  if (!completed) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1,
                                  "C7 destroy-time descriptor-cancel cleanup");
  }
  bool returned = wait_until_at_least(
      &destroy_returned, 1, "C7 destroy-time destroy thread returned");
  if (returned) {
    CHECK(::pthread_join(destroy_thread, nullptr) == 0,
          "C7 destroy-time destroy thread joined");
  } else {
    // Do not block this process forever in pthread_join().  This helper runs
    // in a subprocess, so exit immediately without unwinding local reactor/
    // descriptor state that the stuck destroy thread may still reference.
    fprintf(stderr, "FAIL: C7 destroy-time destroy thread returned\n");
    _exit(EXIT_FAILURE);
  }

  CHECK(completed, "C7 explicit joining_task cancelled pending I/O");
  CHECK(record.ec() == ECANCELED,
        "C7 destroy-time read_some returns ECANCELED");
  CHECK(record.bytes() == 0, "C7 destroy-time read_some returns zero bytes");
  CHECK(!record.resumed_on_reactor(),
        "C7 destroy-time continuation did not resume on reactor thread");
  CHECK(record.resumed_on_pool(),
        "C7 destroy-time continuation resumed on compute executor");
  CHECK(record.observed_tls_restored(), "C7 destroy-time restored io_env TLS");
  CHECK(wait_reactor_active_fd_filter_count(reactor, 0,
                                            "C7 destroy-time registry release"),
        "C7 destroy-time releases fd/filter registry");
  CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
        "C7 destroy-time releases live operation count");
  CHECK(wait_until_at_least(&destroyed, 1, "C7 destroy-time frame destruction"),
        "C7 destroy-time frame destruction drained");
  ::usleep(20000);
  CHECK(record.resumes.load() == 1,
        "C7 destroy-time I/O completion observed exactly once");
  CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
        "C7 destroy-time frame destroyed exactly once");

  reactor.stop();
  pool.stop();
  return EXIT_SUCCESS;
}

static reactor_manual_task reactor_block_until(m::size_t* started,
                                               m::size_t* release_flag) {
  m::atomic_fetch_add(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(release_flag, m::memory_order::acquire) == 0)
    ::usleep(100);
  co_return;
}

struct external_cancel_storm_args {
  ogi::async_file_descriptor* fd = nullptr;
  m::size_t iterations = 0;
  m::size_t requested = 0;
  m::size_t rejected = 0;
};

static void* external_cancel_read_storm(void* raw) {
  auto* args = static_cast<external_cancel_storm_args*>(raw);
  for (m::size_t i = 0; i < args->iterations; ++i) {
    if (args->fd->cancel_read())
      ++args->requested;
    else
      ++args->rejected;
  }
  return nullptr;
}

struct stop_request_thread_args {
  ogi::stop_source* source = nullptr;
  int requested = 0;
};

static void* request_stop_thread(void* p) {
  auto* args = static_cast<stop_request_thread_args*>(p);
  args->requested = args->source->request_stop() ? 1 : 0;
  return nullptr;
}

struct write_byte_thread_args {
  int fd = -1;
  char value = 0;
  ssize_t result = -1;
  int ec = 0;
};

static void* write_one_byte_thread(void* p) {
  auto* args = static_cast<write_byte_thread_args*>(p);
  errno = 0;
  args->result = ::write(args->fd, &args->value, 1);
  args->ec = args->result < 0 ? errno : 0;
  return nullptr;
}

static bool join_thread(pthread_t thread, char const* label) noexcept {
  if (::pthread_join(thread, nullptr) == 0) return true;
  fprintf(stderr, "FAIL: %s pthread_join failed\n", label);
  return false;
}

static bool wait_pending_registered(ogi::async_file_descriptor& fd,
                                    m::detail::io_operation_slot_key slot,
                                    char const* label) noexcept {
#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif

  auto* state = ogi::detail::async_fd_test_access::state(fd);
  if (!state) return false;

  for (m::size_t i = 0; i < attempts; ++i) {
    auto* op = state->add_ref_to_pending_operation(slot);
    if (op) {
      bool registered = op->registered();
      op->release_ref();
      if (registered) return true;
    }
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }

  fprintf(stderr, "TIMEOUT [%s]: pending operation not registered\n", label);
  return false;
}

static bool wait_read_pending_registered(ogi::async_file_descriptor& fd,
                                         char const* label) noexcept {
  return wait_pending_registered(fd, m::detail::io_operation_slot_key::read,
                                 label);
}

static bool wait_write_pending_registered(ogi::async_file_descriptor& fd,
                                          char const* label) noexcept {
  return wait_pending_registered(fd, m::detail::io_operation_slot_key::write,
                                 label);
}

static bool wait_pending_slot_empty(ogi::async_file_descriptor& fd,
                                    m::detail::io_operation_slot_key slot,
                                    char const* label) noexcept {
#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif

  auto* state = ogi::detail::async_fd_test_access::state(fd);
  if (!state) return false;

  for (m::size_t i = 0; i < attempts; ++i) {
    if (state->pending_operation(slot) == nullptr) return true;
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }

  fprintf(stderr, "TIMEOUT [%s]: pending operation slot not empty\n", label);
  return false;
}

enum class readable_race_variant {
  cancel_before_start_processed,
  cancel_after_registration,
  cancel_while_event_batch,
};

static char const* readable_race_variant_name(
    readable_race_variant variant) noexcept {
  switch (variant) {
    case readable_race_variant::cancel_before_start_processed:
      return "cancel_before_start_processed";
    case readable_race_variant::cancel_after_registration:
      return "cancel_after_registration";
    case readable_race_variant::cancel_while_event_batch:
      return "cancel_while_event_batch";
  }
  return "unknown";
}

static bool readable_race_fail(readable_race_variant variant,
                               m::size_t iteration,
                               char const* reason) noexcept {
  fprintf(stderr, "FAIL: R13 readable race %s iteration=%zu: %s\n",
          readable_race_variant_name(variant), iteration, reason);
  return false;
}

static bool run_public_readable_race_once(ogi::io_reactor& reactor,
                                          ogi::thread_pool<>& pool,
                                          readable_race_variant variant,
                                          m::size_t iteration) {
  auto pipe = make_nonblocking_pipe();
  if (!pipe.valid())
    return readable_race_fail(variant, iteration, "pipe creation failed");

  ogi::stop_source stop;
  ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                  stop.get_token(), nullptr};
  ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                     ogi::async_fd_ownership::borrowed};
  public_wait_record record;

  m::size_t blocker_started = 0;
  m::size_t blocker_release = 0;
  if (variant == readable_race_variant::cancel_before_start_processed) {
    auto blocker = reactor_block_until(&blocker_started, &blocker_release);
    reactor.post(blocker.handle);
    if (!wait_until_at_least(&blocker_started, 1,
                             "R13 pre-start blocker entered")) {
      m::atomic_store(&blocker_release, m::size_t{1}, m::memory_order::release);
      return readable_race_fail(variant, iteration,
                                "reactor blocker did not start");
    }
  }

  ogi::spawn_detached(pool, env, [&] {
    return run_public_wait_readable(&read_fd, &reactor, &pool, &env, &record);
  });

  if (variant == readable_race_variant::cancel_before_start_processed) {
    if (!wait_reactor_active_fd_filter_count(reactor, 1,
                                             "R13 pre-start active registry")) {
      m::atomic_store(&blocker_release, m::size_t{1}, m::memory_order::release);
      return readable_race_fail(variant, iteration,
                                "operation did not reserve registry");
    }
    if (!wait_reactor_commands_non_empty(reactor,
                                         "R13 pre-start queued command")) {
      m::atomic_store(&blocker_release, m::size_t{1}, m::memory_order::release);
      return readable_race_fail(variant, iteration,
                                "start command was not queued");
    }
  } else {
    if (!wait_read_pending_registered(read_fd, "R13 readable race registered"))
      return readable_race_fail(variant, iteration,
                                "operation did not register with kqueue");
  }

  stop_request_thread_args stop_args{&stop, 0};
  write_byte_thread_args write_args{pipe.second.get(), 'r', -1, 0};
  pthread_t stop_thread{};
  pthread_t write_thread{};

  if (variant == readable_race_variant::cancel_while_event_batch) {
    m::detail::io_reactor_event_pause_hook hook;
    hook.fd = pipe.first.get();
    hook.filter = EVFILT_READ;
    m::detail::io_reactor_test_access::set_event_pause_hook(reactor, &hook);

    if (::pthread_create(&write_thread, nullptr, &write_one_byte_thread,
                         &write_args) != 0) {
      m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
      return readable_race_fail(variant, iteration,
                                "writer thread create failed");
    }
    if (!wait_event_pause_entered(hook, "R13 event-batch pause entered")) {
      m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
      (void)wait_event_pause_exited(hook, "R13 event-batch pause exit cleanup");
      m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
      (void)join_thread(write_thread, "R13 event-batch writer");
      return readable_race_fail(variant, iteration,
                                "reactor did not pause on fd event");
    }
    if (::pthread_create(&stop_thread, nullptr, &request_stop_thread,
                         &stop_args) != 0) {
      m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
      (void)wait_event_pause_exited(hook, "R13 event-batch pause exit cleanup");
      m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
      (void)join_thread(write_thread, "R13 event-batch writer");
      return readable_race_fail(variant, iteration,
                                "stop thread create failed");
    }
    if (!join_thread(stop_thread, "R13 event-batch stop")) {
      m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
      (void)wait_event_pause_exited(hook, "R13 event-batch pause exit cleanup");
      m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
      (void)join_thread(write_thread, "R13 event-batch writer");
      return false;
    }
    m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
    if (!wait_event_pause_exited(hook, "R13 event-batch pause exited")) {
      m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
      (void)join_thread(write_thread, "R13 event-batch writer");
      return readable_race_fail(variant, iteration,
                                "reactor did not leave fd-event pause");
    }
    if (!join_thread(write_thread, "R13 event-batch writer")) {
      m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
      return false;
    }
    m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
  } else {
    if (::pthread_create(&stop_thread, nullptr, &request_stop_thread,
                         &stop_args) != 0) {
      if (variant == readable_race_variant::cancel_before_start_processed)
        m::atomic_store(&blocker_release, m::size_t{1},
                        m::memory_order::release);
      return readable_race_fail(variant, iteration,
                                "stop thread create failed");
    }
    if (::pthread_create(&write_thread, nullptr, &write_one_byte_thread,
                         &write_args) != 0) {
      (void)join_thread(stop_thread, "R13 readable race stop cleanup");
      if (variant == readable_race_variant::cancel_before_start_processed)
        m::atomic_store(&blocker_release, m::size_t{1},
                        m::memory_order::release);
      return readable_race_fail(variant, iteration,
                                "writer thread create failed");
    }
    if (!join_thread(stop_thread, "R13 readable race stop")) {
      if (variant == readable_race_variant::cancel_before_start_processed)
        m::atomic_store(&blocker_release, m::size_t{1},
                        m::memory_order::release);
      return false;
    }
    if (!join_thread(write_thread, "R13 readable race writer")) {
      if (variant == readable_race_variant::cancel_before_start_processed)
        m::atomic_store(&blocker_release, m::size_t{1},
                        m::memory_order::release);
      return false;
    }

    if (variant == readable_race_variant::cancel_before_start_processed)
      m::atomic_store(&blocker_release, m::size_t{1}, m::memory_order::release);
  }

  if (write_args.result != 1)
    return readable_race_fail(variant, iteration,
                              "writer did not write one byte");

  if (!record.resumes.wait_for(1, "R13 readable race completion"))
    return readable_race_fail(variant, iteration, "wait did not complete");

  int const ec = record.ec();
  if (ec != 0 && ec != ECANCELED)
    return readable_race_fail(variant, iteration,
                              "result was neither success nor ECANCELED");
  if (!record.resumed_on_pool())
    return readable_race_fail(variant, iteration,
                              "completion did not resume on compute pool");
  if (!record.observed_tls_restored())
    return readable_race_fail(variant, iteration,
                              "io_env TLS was not restored");
  if (!wait_reactor_active_fd_filter_count(
          reactor, 0, "R13 readable race registry release"))
    return readable_race_fail(variant, iteration,
                              "registry entry was not released");
  if (!wait_reactor_commands_empty(reactor, "R13 readable race command drain"))
    return readable_race_fail(variant, iteration,
                              "reactor commands did not drain");

  ::usleep(1000);
  if (record.resumes.load() != 1)
    return readable_race_fail(variant, iteration,
                              "operation resumed more than once");

  return true;
}

struct continuous_post_args {
  ogi::io_reactor* reactor = nullptr;
  m::size_t* stop = nullptr;
  m::size_t* accepted = nullptr;
  m::size_t* rejected = nullptr;
  m::size_t* executed = nullptr;
};

static void* continuous_post_producer(void* p) {
  auto* args = static_cast<continuous_post_args*>(p);
  while (m::atomic_load(args->stop, m::memory_order::acquire) == 0) {
    auto accepted = m::atomic_load(args->accepted, m::memory_order::acquire);
    auto executed = m::atomic_load(args->executed, m::memory_order::acquire);
    if (accepted > executed + 256) {
      ::sched_yield();
      continue;
    }

    auto c = reactor_increment_coro(args->executed);
    if (args->reactor->try_post(c.handle)) {
      m::atomic_fetch_add(args->accepted, m::size_t{1},
                          m::memory_order::release);
    } else {
      c.handle.destroy();
      m::atomic_fetch_add(args->rejected, m::size_t{1},
                          m::memory_order::release);
      ::sched_yield();
    }
  }
  return nullptr;
}

struct continuous_cancel_args {
  ogi::io_reactor* reactor = nullptr;
  synthetic_command_record* record = nullptr;
  m::size_t* stop = nullptr;
  m::size_t* started = nullptr;
};

static void* continuous_cancel_producer(void* p) {
  auto* args = static_cast<continuous_cancel_args*>(p);
  while (m::atomic_load(args->stop, m::memory_order::acquire) == 0) {
    auto started = m::atomic_load(args->started, m::memory_order::acquire);
    auto resumed = args->record->resumes.load();
    if (started > resumed + 256) {
      ::sched_yield();
      continue;
    }

    auto task = run_synthetic_command(*args->reactor, nullptr,
                                      synthetic_command_mode::cancel, true,
                                      args->record);
    task.start();
    m::atomic_fetch_add(args->started, m::size_t{1}, m::memory_order::release);
  }
  return nullptr;
}

struct r21_child_result {
  atomic_counter completions;
  m::size_t ec_value = ~m::size_t{0};
  m::size_t value = ~m::size_t{0};

  void record(int ec, m::size_t v) noexcept {
    m::atomic_store(&ec_value, static_cast<m::size_t>(ec),
                    m::memory_order::release);
    m::atomic_store(&value, v, m::memory_order::release);
    completions.increment();
  }

  int ec() const noexcept {
    return static_cast<int>(
        m::atomic_load(&ec_value, m::memory_order::acquire));
  }

  m::size_t stored_value() const noexcept {
    return m::atomic_load(&value, m::memory_order::acquire);
  }
};

struct r21_when_any_record {
  r21_child_result first;
  r21_child_result second;
  r21_child_result timer;
  atomic_counter parent_resumes;
  m::size_t parent_index = ~m::size_t{0};
  m::size_t parent_ec = ~m::size_t{0};
  m::size_t parent_value = ~m::size_t{0};
  m::size_t timer_observed_pending = 0;
  m::size_t parent_on_pool = 0;
  m::size_t tls_restored = 0;

  void record_parent(m::size_t index, int ec, m::size_t value, bool on_pool,
                     bool env_restored) noexcept {
    m::atomic_store(&parent_index, index, m::memory_order::release);
    m::atomic_store(&parent_ec, static_cast<m::size_t>(ec),
                    m::memory_order::release);
    m::atomic_store(&parent_value, value, m::memory_order::release);
    m::atomic_store(&parent_on_pool, on_pool ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    m::atomic_store(&tls_restored, env_restored ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
    parent_resumes.increment();
  }

  m::size_t winner_index() const noexcept {
    return m::atomic_load(&parent_index, m::memory_order::acquire);
  }

  int winner_ec() const noexcept {
    return static_cast<int>(
        m::atomic_load(&parent_ec, m::memory_order::acquire));
  }

  m::size_t winner_value() const noexcept {
    return m::atomic_load(&parent_value, m::memory_order::acquire);
  }

  bool parent_resumed_on_pool() const noexcept {
    return m::atomic_load(&parent_on_pool, m::memory_order::acquire) == 1;
  }

  bool observed_tls_restored() const noexcept {
    return m::atomic_load(&tls_restored, m::memory_order::acquire) == 1;
  }

  bool timer_saw_pending() const noexcept {
    return m::atomic_load(&timer_observed_pending, m::memory_order::acquire) ==
           1;
  }
};

static ogi::task<ogi::io_result<m::size_t>, ogi::io_trait> r21_read_some_child(
    ogi::async_file_descriptor* fd, ogi::mutable_buffer buffer,
    r21_child_result* record) {
  auto result = co_await fd->read_some(buffer);
  record->record(result.ec, result.get<0>());
  co_return result;
}

static ogi::task<ogi::io_result<m::size_t>, ogi::io_trait>
r21_wait_readable_child(ogi::async_file_descriptor* fd,
                        r21_child_result* record, m::size_t success_value) {
  auto result = co_await fd->wait_readable();
  auto value = result.ec == 0 ? success_value : m::size_t{0};
  record->record(result.ec, value);
  co_return ogi::io_result<m::size_t>{result.ec, {value}};
}

static ogi::task<ogi::io_result<m::size_t>, ogi::io_trait> r21_cpu_test_child(
    ogi::thread_pool<>* pool, ogi::async_file_descriptor* pending_fd,
    r21_when_any_record* record, m::size_t success_value) {
  co_await ogi::schedule_on(*pool);
  bool pending = wait_read_pending_registered(
      *pending_fd, "R21 read-vs-timer losing read registered");
  m::atomic_store(&record->timer_observed_pending,
                  pending ? m::size_t{1} : m::size_t{0},
                  m::memory_order::release);
  record->timer.record(0, success_value);
  co_return ogi::io_result<m::size_t>{0, {success_value}};
}

static ogi::task<void, ogi::io_trait> r21_when_any_read_vs_timer(
    ogi::async_file_descriptor* fd, ogi::thread_pool<>* pool,
    ogi::io_env const* expected_env, r21_when_any_record* record) {
  m::byte buffer[1]{};
  auto result = co_await ogi::when_any<ogi::io_trait>(
      r21_read_some_child(fd, ogi::mutable_buffer{buffer, 1}, &record->first),
      r21_cpu_test_child(pool, fd, record, 2101));
  record->record_parent(result.index, result.value.ec, result.value.get<0>(),
                        pool->running_in_this_thread(),
                        ogi::current_io_env() == expected_env);
}

static ogi::task<void, ogi::io_trait> r21_when_any_two_waits(
    ogi::async_file_descriptor* first_fd, ogi::async_file_descriptor* second_fd,
    ogi::thread_pool<>* pool, ogi::io_env const* expected_env,
    r21_when_any_record* record) {
  auto result = co_await ogi::when_any<ogi::io_trait>(
      r21_wait_readable_child(first_fd, &record->first, 2102),
      r21_wait_readable_child(second_fd, &record->second, 2103));
  record->record_parent(result.index, result.value.ec, result.value.get<0>(),
                        pool->running_in_this_thread(),
                        ogi::current_io_env() == expected_env);
}

static ogi::task<void, ogi::io_trait> r21_parent_cancel_read_task(
    ogi::async_file_descriptor* fd, ogi::thread_pool<>* pool,
    ogi::io_env const* expected_env, r21_when_any_record* record) {
  m::byte buffer[1]{};
  auto result = co_await fd->read_some(ogi::mutable_buffer{buffer, 1});
  record->first.record(result.ec, result.get<0>());
  record->record_parent(0, result.ec, result.get<0>(),
                        pool->running_in_this_thread(),
                        ogi::current_io_env() == expected_env);
}

static fd_pair r22_make_churn_pair(m::size_t iteration) noexcept {
  return (iteration & 1) != 0 ? make_nonblocking_socketpair()
                              : make_nonblocking_pipe();
}

static bool r22_fail(char const* mode, m::size_t iteration,
                     char const* reason) noexcept {
  fprintf(stderr, "FAIL: R22 %s iteration=%zu: %s\n", mode, iteration, reason);
  return false;
}

static bool r22_reactor_and_pool_roundtrip(ogi::io_reactor& reactor,
                                           ogi::thread_pool<>& pool,
                                           char const* mode,
                                           m::size_t iteration,
                                           char const* label) {
  if (!executor_roundtrip(reactor, label))
    return r22_fail(mode, iteration, "reactor roundtrip timed out");
  if (!executor_roundtrip(pool, label))
    return r22_fail(mode, iteration, "compute pool roundtrip timed out");
  return true;
}

static bool r22_expect_no_pre_signal_resume(ogi::io_reactor& reactor,
                                            ogi::thread_pool<>& pool,
                                            public_wait_record& record,
                                            char const* mode,
                                            m::size_t iteration,
                                            char const* label) {
  if (!r22_reactor_and_pool_roundtrip(reactor, pool, mode, iteration, label))
    return false;
  if (record.resumes.load() != 0)
    return r22_fail(mode, iteration,
                    "new descriptor resumed before test signalled readiness");
  return true;
}

static bool r22_attempt_duplicate_wrapper_wait(
    ogi::io_reactor& reactor, ogi::thread_pool<>& pool, ogi::io_env const& env,
    ogi::async_file_descriptor& duplicate_fd, public_wait_record& first_record,
    public_wait_record& duplicate_record, char const* mode,
    m::size_t iteration) {
  ogi::spawn_detached(pool, env, [&] {
    return run_public_wait_readable(&duplicate_fd, &reactor, &pool, &env,
                                    &duplicate_record);
  });

  if (!duplicate_record.resumes.wait_for(1, "R22 duplicate wrapper result"))
    return r22_fail(mode, iteration, "duplicate wrapper did not complete");
  if (!duplicate_operation_errno(duplicate_record.ec()))
    return r22_fail(mode, iteration,
                    "duplicate wrapper did not return EALREADY/EBUSY");
  if (!duplicate_record.resumed_on_pool())
    return r22_fail(mode, iteration,
                    "duplicate wrapper did not resume on compute executor");
  if (!duplicate_record.observed_tls_restored())
    return r22_fail(mode, iteration,
                    "duplicate wrapper did not restore io_env TLS");
  if (first_record.resumes.load() != 0)
    return r22_fail(mode, iteration,
                    "duplicate wrapper disturbed the original pending wait");
  if (!wait_reactor_active_fd_filter_count(
          reactor, 1, "R22 duplicate wrapper registry still original only"))
    return r22_fail(mode, iteration,
                    "duplicate wrapper changed active fd/filter registry");
  if (m::detail::io_reactor_test_access::live_io_operations(reactor) != 1)
    return r22_fail(mode, iteration,
                    "duplicate wrapper leaked a live operation");
  return true;
}

static void r22_note_fd_reuse(int fd, int* previous_fd,
                              m::size_t* reuse_hits) noexcept {
  if (!previous_fd || !reuse_hits) return;
  if (*previous_fd == fd) ++*reuse_hits;
  *previous_fd = fd;
}

static bool r22_cleanup_pending_read(ogi::async_file_descriptor& fd,
                                     public_wait_record& record) noexcept {
  if (record.resumes.load() != 0) return true;
  (void)fd.cancel_read();
  return record.resumes.wait_for(1, "R22 cleanup pending read");
}

static bool r22_completion_churn_once(ogi::io_reactor& reactor,
                                      ogi::thread_pool<>& pool,
                                      ogi::io_env const& env,
                                      m::size_t iteration, int* previous_fd,
                                      m::size_t* reuse_hits) {
  auto pair = r22_make_churn_pair(iteration);
  if (!pair.valid())
    return r22_fail("completion churn", iteration, "descriptor pair failed");

  int const native_fd = pair.first.get();
  r22_note_fd_reuse(native_fd, previous_fd, reuse_hits);

  ogi::async_file_descriptor first_fd{reactor, native_fd,
                                      ogi::async_fd_ownership::borrowed};
  ogi::async_file_descriptor duplicate_fd{reactor, native_fd,
                                          ogi::async_fd_ownership::borrowed};
  public_wait_record first_record;
  public_wait_record duplicate_record;

  ogi::spawn_detached(pool, env, [&] {
    return run_public_wait_readable(&first_fd, &reactor, &pool, &env,
                                    &first_record);
  });

  if (!wait_read_pending_registered(first_fd,
                                    "R22 completion churn first registered")) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return r22_fail("completion churn", iteration,
                    "first wait did not register");
  }

  if (!r22_expect_no_pre_signal_resume(
          reactor, pool, first_record, "completion churn", iteration,
          "R22 completion churn pre-signal roundtrip")) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return false;
  }

  if (!r22_attempt_duplicate_wrapper_wait(reactor, pool, env, duplicate_fd,
                                          first_record, duplicate_record,
                                          "completion churn", iteration)) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return false;
  }

  char const out = static_cast<char>('A' + (iteration % 26));
  errno = 0;
  if (::write(pair.second.get(), &out, 1) != 1) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return r22_fail("completion churn", iteration,
                    "peer write did not signal readiness");
  }

  if (!first_record.resumes.wait_for(1, "R22 completion churn first result")) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return r22_fail("completion churn", iteration,
                    "first wait did not complete");
  }
  if (first_record.ec() != 0)
    return r22_fail("completion churn", iteration,
                    "first wait did not complete successfully");
  if (!first_record.resumed_on_pool())
    return r22_fail("completion churn", iteration,
                    "first wait did not resume on compute executor");
  if (!first_record.observed_tls_restored())
    return r22_fail("completion churn", iteration,
                    "first wait did not restore io_env TLS");
  if (first_record.resumes.load() != 1 || duplicate_record.resumes.load() != 1)
    return r22_fail("completion churn", iteration,
                    "unexpected extra completion before close");
  if (!wait_reactor_active_fd_filter_count(
          reactor, 0, "R22 completion churn registry release"))
    return r22_fail("completion churn", iteration,
                    "registry entry not released after completion");
  if (m::detail::io_reactor_test_access::live_io_operations(reactor) != 0)
    return r22_fail("completion churn", iteration,
                    "live operation count not released after completion");

  char in = 0;
  errno = 0;
  if (::read(pair.first.get(), &in, 1) != 1 || in != out)
    return r22_fail("completion churn", iteration,
                    "readiness byte was not left for user code");

  if (!r22_reactor_and_pool_roundtrip(
          reactor, pool, "completion churn", iteration,
          "R22 completion churn post-completion roundtrip"))
    return false;
  if (first_record.resumes.load() != 1 || duplicate_record.resumes.load() != 1)
    return r22_fail("completion churn", iteration,
                    "stale event posted a second completion");
  return true;
}

static bool r22_cancellation_churn_once(ogi::io_reactor& reactor,
                                        ogi::thread_pool<>& pool,
                                        ogi::io_env const& env,
                                        m::size_t iteration, int* previous_fd,
                                        m::size_t* reuse_hits) {
  auto pair = r22_make_churn_pair(iteration);
  if (!pair.valid())
    return r22_fail("cancellation churn", iteration, "descriptor pair failed");

  int const native_fd = pair.first.get();
  r22_note_fd_reuse(native_fd, previous_fd, reuse_hits);

  ogi::async_file_descriptor first_fd{reactor, native_fd,
                                      ogi::async_fd_ownership::borrowed};
  ogi::async_file_descriptor duplicate_fd{reactor, native_fd,
                                          ogi::async_fd_ownership::borrowed};
  public_wait_record first_record;
  public_wait_record duplicate_record;

  ogi::spawn_detached(pool, env, [&] {
    return run_public_wait_readable(&first_fd, &reactor, &pool, &env,
                                    &first_record);
  });

  if (!wait_read_pending_registered(
          first_fd, "R22 cancellation churn first registered")) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return r22_fail("cancellation churn", iteration,
                    "first wait did not register");
  }

  if (!r22_expect_no_pre_signal_resume(
          reactor, pool, first_record, "cancellation churn", iteration,
          "R22 cancellation churn pre-cancel roundtrip")) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return false;
  }

  if (!r22_attempt_duplicate_wrapper_wait(reactor, pool, env, duplicate_fd,
                                          first_record, duplicate_record,
                                          "cancellation churn", iteration)) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return false;
  }

  if (!first_fd.cancel_read()) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return r22_fail("cancellation churn", iteration,
                    "cancel_read did not find pending wait");
  }

  if (!first_record.resumes.wait_for(1,
                                     "R22 cancellation churn first result")) {
    (void)r22_cleanup_pending_read(first_fd, first_record);
    return r22_fail("cancellation churn", iteration,
                    "cancelled wait did not complete");
  }
  if (first_record.ec() != ECANCELED)
    return r22_fail("cancellation churn", iteration,
                    "cancelled wait did not return ECANCELED");
  if (!first_record.resumed_on_pool())
    return r22_fail("cancellation churn", iteration,
                    "cancelled wait did not resume on compute executor");
  if (!first_record.observed_tls_restored())
    return r22_fail("cancellation churn", iteration,
                    "cancelled wait did not restore io_env TLS");
  if (!wait_reactor_active_fd_filter_count(
          reactor, 0, "R22 cancellation churn registry release"))
    return r22_fail("cancellation churn", iteration,
                    "registry entry not released after cancellation");
  if (m::detail::io_reactor_test_access::live_io_operations(reactor) != 0)
    return r22_fail("cancellation churn", iteration,
                    "live operation count not released after cancellation");

  // Generate readiness on the just-cancelled descriptor before closing it.  If
  // a cancelled knote or stale udata survived, this extra byte tends to expose
  // it before the next iteration reuses the same native fd number.
  char const out = static_cast<char>('a' + (iteration % 26));
  errno = 0;
  if (::write(pair.second.get(), &out, 1) != 1)
    return r22_fail("cancellation churn", iteration,
                    "post-cancel peer write failed");
  if (!r22_reactor_and_pool_roundtrip(
          reactor, pool, "cancellation churn", iteration,
          "R22 cancellation churn stale-event roundtrip"))
    return false;
  if (first_record.resumes.load() != 1 || duplicate_record.resumes.load() != 1)
    return r22_fail("cancellation churn", iteration,
                    "post-cancel readiness posted another completion");

  char in = 0;
  errno = 0;
  if (::read(pair.first.get(), &in, 1) != 1 || in != out)
    return r22_fail("cancellation churn", iteration,
                    "post-cancel byte was not readable by user code");
  return true;
}

static bool r22_read_some_rearm_churn_once(
    ogi::io_reactor& reactor, ogi::thread_pool<>& pool, ogi::io_env const& env,
    m::size_t iteration, int* previous_fd, m::size_t* reuse_hits) {
  auto pair = r22_make_churn_pair(iteration);
  if (!pair.valid())
    return r22_fail("read_some rearm churn", iteration,
                    "descriptor pair failed");

  int const native_fd = pair.first.get();
  r22_note_fd_reuse(native_fd, previous_fd, reuse_hits);

  ogi::async_file_descriptor read_fd{reactor, native_fd,
                                     ogi::async_fd_ownership::borrowed};
  public_read_record record;
  m::byte buffer[1]{};

  ogi::spawn_detached(pool, env, [&] {
    return run_public_read_some(&read_fd, ogi::mutable_buffer{buffer, 1},
                                &reactor, &pool, &env, &record);
  });

  if (!wait_read_pending_registered(read_fd,
                                    "R22 read_some rearm first registered")) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return r22_fail("read_some rearm churn", iteration,
                    "read_some did not register");
  }
  auto const registry_before_eagain = m::detail::read_reactor_test_metrics();

  if (!r22_reactor_and_pool_roundtrip(
          reactor, pool, "read_some rearm churn", iteration,
          "R22 read_some rearm pre-signal roundtrip")) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return false;
  }
  if (record.resumes.load() != 0) {
    return r22_fail("read_some rearm churn", iteration,
                    "read_some resumed before readiness");
  }

  m::detail::io_reactor_event_pause_hook hook;
  hook.fd = native_fd;
  hook.filter = EVFILT_READ;
  m::detail::io_reactor_test_access::set_event_pause_hook(reactor, &hook);

  char const first = static_cast<char>('0' + (iteration % 10));
  errno = 0;
  if (::write(pair.second.get(), &first, 1) != 1) {
    m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
    m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return r22_fail("read_some rearm churn", iteration,
                    "first readiness write failed");
  }

  if (!wait_event_pause_entered(hook, "R22 read_some event pause entered")) {
    m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
    m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return r22_fail("read_some rearm churn", iteration,
                    "reactor did not pause on read event");
  }

  char drained = 0;
  errno = 0;
  bool drained_first =
      ::read(pair.first.get(), &drained, 1) == 1 && drained == first;
  m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
  bool pause_exited = wait_event_pause_exited(
      hook, "R22 read_some event pause exited after EAGAIN setup");
  m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);

  if (!drained_first) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return r22_fail("read_some rearm churn", iteration,
                    "test did not drain first readiness byte");
  }
  if (!pause_exited) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return r22_fail("read_some rearm churn", iteration,
                    "reactor pause did not exit");
  }

  if (!r22_reactor_and_pool_roundtrip(reactor, pool, "read_some rearm churn",
                                      iteration,
                                      "R22 read_some rearm EAGAIN roundtrip")) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return false;
  }
  if (record.resumes.load() != 0)
    return r22_fail("read_some rearm churn", iteration,
                    "EAGAIN rearm completed instead of staying pending");
  if (!wait_read_pending_registered(read_fd,
                                    "R22 read_some rearmed registration")) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return r22_fail("read_some rearm churn", iteration,
                    "read_some did not re-register after EAGAIN");
  }
  auto const registry_after_eagain = m::detail::read_reactor_test_metrics();
  if (registry_after_eagain.registry_add_records !=
          registry_before_eagain.registry_add_records ||
      registry_after_eagain.registry_modify_records !=
          registry_before_eagain.registry_modify_records)
    return r22_fail("read_some rearm churn", iteration,
                    "EAGAIN performed a backend rearm transaction");

  char const second = static_cast<char>('R' + (iteration % 8));
  errno = 0;
  if (::write(pair.second.get(), &second, 1) != 1) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return r22_fail("read_some rearm churn", iteration,
                    "second readiness write failed");
  }

  if (!record.resumes.wait_for(1, "R22 read_some rearm completion")) {
    (void)read_fd.cancel_read();
    (void)record.resumes.wait_for(1, "R22 read_some cleanup completion");
    return r22_fail("read_some rearm churn", iteration,
                    "read_some did not complete after rearm");
  }
  if (record.ec() != 0 || record.bytes() != 1)
    return r22_fail("read_some rearm churn", iteration,
                    "read_some result was not one successful byte");
  if (buffer[0] != m::byte{static_cast<unsigned char>(second)})
    return r22_fail("read_some rearm churn", iteration,
                    "read_some payload did not come from rearmed event");
  if (!record.resumed_on_pool() || !record.observed_tls_restored())
    return r22_fail("read_some rearm churn", iteration,
                    "read_some did not resume correctly on compute executor");
  if (!wait_reactor_active_fd_filter_count(
          reactor, 0, "R22 read_some rearm registry release"))
    return r22_fail("read_some rearm churn", iteration,
                    "registry entry not released after read_some");
  if (m::detail::io_reactor_test_access::live_io_operations(reactor) != 0)
    return r22_fail("read_some rearm churn", iteration,
                    "live operation count not released after read_some");
  if (!r22_reactor_and_pool_roundtrip(
          reactor, pool, "read_some rearm churn", iteration,
          "R22 read_some rearm post-completion roundtrip"))
    return false;
  if (record.resumes.load() != 1)
    return r22_fail("read_some rearm churn", iteration,
                    "stale read_some event posted a second completion");
  return true;
}

static bool r22_write_some_churn_once(ogi::io_reactor& reactor,
                                      ogi::thread_pool<>& pool,
                                      ogi::io_env const& env,
                                      m::size_t iteration, int* previous_fd,
                                      m::size_t* reuse_hits) {
  auto pipe = make_nonblocking_pipe();
  if (!pipe.valid())
    return r22_fail("write_some churn", iteration, "pipe creation failed");

  int const native_fd = pipe.second.get();
  r22_note_fd_reuse(native_fd, previous_fd, reuse_hits);

  m::size_t filled = 0;
  if (!fill_fd_until_would_block(pipe.second.get(), 'w', &filled,
                                 "R22 write_some fill pipe"))
    return r22_fail("write_some churn", iteration,
                    "pipe did not fill to EAGAIN");

  ogi::async_file_descriptor write_fd{reactor, native_fd,
                                      ogi::async_fd_ownership::borrowed};
  public_read_record record;
  m::byte const payload[] = {m::byte{static_cast<unsigned char>('!')}};

  ogi::spawn_detached(pool, env, [&] {
    return run_public_write_some(&write_fd,
                                 ogi::const_buffer{payload, sizeof(payload)},
                                 &reactor, &pool, &env, &record);
  });

  if (!wait_write_pending_registered(write_fd,
                                     "R22 write_some full pipe registered")) {
    (void)write_fd.cancel_write();
    (void)record.resumes.wait_for(1, "R22 write_some cleanup completion");
    return r22_fail("write_some churn", iteration,
                    "write_some did not register");
  }
  if (!r22_reactor_and_pool_roundtrip(reactor, pool, "write_some churn",
                                      iteration,
                                      "R22 write_some pre-drain roundtrip")) {
    (void)write_fd.cancel_write();
    (void)record.resumes.wait_for(1, "R22 write_some cleanup completion");
    return false;
  }
  if (record.resumes.load() != 0) {
    return r22_fail("write_some churn", iteration,
                    "write_some completed while pipe was full");
  }

  auto drain_target = filled < 4096 ? filled : m::size_t{4096};
  m::size_t drained = 0;
  if (!drain_fd_exactly(pipe.first.get(), drain_target, &drained,
                        "R22 write_some drain space") ||
      drained != drain_target) {
    (void)write_fd.cancel_write();
    (void)record.resumes.wait_for(1, "R22 write_some cleanup completion");
    return r22_fail("write_some churn", iteration,
                    "peer drain did not make space");
  }

  if (!record.resumes.wait_for(1, "R22 write_some completion")) {
    (void)write_fd.cancel_write();
    (void)record.resumes.wait_for(1, "R22 write_some cleanup completion");
    return r22_fail("write_some churn", iteration,
                    "write_some did not complete after drain");
  }
  if (record.ec() != 0 || record.bytes() != sizeof(payload))
    return r22_fail("write_some churn", iteration,
                    "write_some result was not the payload byte");
  if (!record.resumed_on_pool() || !record.observed_tls_restored())
    return r22_fail("write_some churn", iteration,
                    "write_some did not resume correctly on compute executor");
  if (!wait_reactor_active_fd_filter_count(reactor, 0,
                                           "R22 write_some registry release"))
    return r22_fail("write_some churn", iteration,
                    "registry entry not released after write_some");
  if (m::detail::io_reactor_test_access::live_io_operations(reactor) != 0)
    return r22_fail("write_some churn", iteration,
                    "live operation count not released after write_some");

  bool saw_payload = false;
  m::size_t drained_rest = 0;
  if (!drain_fd_until_would_block(pipe.first.get(), '!', &saw_payload,
                                  &drained_rest,
                                  "R22 write_some drain payload") ||
      !saw_payload)
    return r22_fail("write_some churn", iteration,
                    "write_some payload did not reach peer");
  if (!r22_reactor_and_pool_roundtrip(
          reactor, pool, "write_some churn", iteration,
          "R22 write_some post-completion roundtrip"))
    return false;
  if (record.resumes.load() != 1)
    return r22_fail("write_some churn", iteration,
                    "stale write_some event posted a second completion");
  return true;
}

static_assert(ogi::IoAwaitable<ogi::async_file_descriptor::readiness_awaiter>);
static_assert(ogi::IoAwaitable<ogi::async_file_descriptor::read_some_awaiter>);
static_assert(ogi::IoAwaitable<ogi::async_file_descriptor::write_some_awaiter>);
static_assert(ogi::AsyncReadStream<ogi::async_file_descriptor>);
static_assert(ogi::AsyncWriteStream<ogi::async_file_descriptor>);

// ── smoke tests ──────────────────────────────────────────────────

int main() {
  // Atomic counters and loose wait helpers.
  {
    atomic_counter counter;
    CHECK(counter.load() == 0, "atomic counter starts at zero");
    CHECK(counter.increment() == 1, "atomic counter increment result");
    CHECK(counter.wait_for(1, "atomic counter smoke"),
          "atomic counter wait observes increment");
    counter.reset();
    CHECK(counter.load() == 0, "atomic counter reset");
  }
  printf("PASS: reactor_helper_atomic_counter\n");

  // Nonblocking pipe helper.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "nonblocking pipe created");
    CHECK(fd_is_nonblocking(pipe.first.get()), "pipe read end nonblocking");
    CHECK(fd_is_nonblocking(pipe.second.get()), "pipe write end nonblocking");

    char ch = 0;
    errno = 0;
    auto n = ::read(pipe.first.get(), &ch, 1);
    CHECK(n == -1 && would_block_errno(errno), "empty nonblocking pipe read");

    char out = 'p';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "nonblocking pipe write one byte");
    CHECK(::read(pipe.first.get(), &ch, 1) == 1 && ch == out,
          "nonblocking pipe read one byte");
  }
  printf("PASS: reactor_helper_nonblocking_pipe\n");

  // Nonblocking socketpair helper.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "nonblocking socketpair created");
    CHECK(fd_is_nonblocking(sockets.first.get()), "socket first nonblocking");
    CHECK(fd_is_nonblocking(sockets.second.get()), "socket second nonblocking");

    char ch = 0;
    errno = 0;
    auto n = ::read(sockets.first.get(), &ch, 1);
    CHECK(n == -1 && would_block_errno(errno), "empty nonblocking socket read");

    char out = 's';
    CHECK(::write(sockets.second.get(), &out, 1) == 1,
          "nonblocking socket write one byte");
    CHECK(::read(sockets.first.get(), &ch, 1) == 1 && ch == out,
          "nonblocking socket read one byte");
  }
  printf("PASS: reactor_helper_nonblocking_socketpair\n");

  // FreeBSD kqueue wrapper: EVFILT_USER wake registration + trigger.
  {
    auto created = m::detail::freebsd_kqueue::create();
    if (!created) {
      fprintf(stderr, "FAIL: kqueue create failed ec=%d\n", created.error());
      return EXIT_FAILURE;
    }
    auto kq = m::move(*created);

    int fd_flags = ::fcntl(kq.native_handle(), F_GETFD, 0);
    CHECK(fd_flags >= 0 && ((fd_flags & FD_CLOEXEC) != 0),
          "kqueue fd is close-on-exec");

    auto add = m::detail::make_freebsd_kqueue_wake_add_event();
    auto add_result = kq.apply_one(add);
    if (!add_result) {
      fprintf(stderr, "FAIL: kqueue wake add failed ec=%d\n",
              add_result.error());
      return EXIT_FAILURE;
    }

    auto trigger = m::detail::make_freebsd_kqueue_wake_trigger_event();
    auto trigger_result = kq.apply_one(trigger);
    if (!trigger_result) {
      fprintf(stderr, "FAIL: kqueue wake trigger failed ec=%d\n",
              trigger_result.error());
      return EXIT_FAILURE;
    }

    struct kevent events[4]{};
    m::detail::freebsd_kqueue_wait_result observed{};
    bool observed_non_interrupted_wait = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
      struct timespec timeout{1, 0};
      auto waited = kq.wait(events, 4, &timeout);
      if (!waited) {
        fprintf(stderr, "FAIL: kqueue wait failed ec=%d\n", waited.error());
        return EXIT_FAILURE;
      }
      if (waited->interrupted()) continue;
      observed = *waited;
      observed_non_interrupted_wait = true;
      break;
    }

    CHECK(observed_non_interrupted_wait, "kqueue wait not only interrupted");
    CHECK(observed.count == 1, "kqueue wake returned one event");
    CHECK(events[0].ident == m::detail::freebsd_kqueue_wake_ident,
          "kqueue wake ident matches");
    CHECK(events[0].filter == EVFILT_USER, "kqueue wake filter matches");
    CHECK(!m::detail::freebsd_kqueue_event_is_error(events[0]),
          "kqueue wake event is not EV_ERROR");
  }
  printf("PASS: reactor_helper_kqueue_user_wake\n");

  // R16 kqueue edge mapping: EV_EOF is a readiness/hangup hint, not an
  // errno-bearing error.  Only EV_ERROR maps event.data to io_result::ec.
  {
    auto eof_event =
        m::detail::make_freebsd_kqueue_fd_event(3, EVFILT_READ, EV_EOF);
    CHECK(m::detail::freebsd_kqueue_event_is_eof(eof_event),
          "kqueue EV_EOF helper detects EOF flag");
    CHECK(!m::detail::freebsd_kqueue_event_is_error(eof_event),
          "kqueue EV_EOF is not EV_ERROR");

    auto error_event = m::detail::make_freebsd_kqueue_fd_event(
        3, EVFILT_READ, EV_ERROR, 0, EBADF);
    CHECK(m::detail::freebsd_kqueue_event_is_error(error_event),
          "kqueue EV_ERROR helper detects error flag");
    CHECK(!m::detail::freebsd_kqueue_event_is_eof(error_event),
          "kqueue EV_ERROR without EV_EOF is not EOF");
    CHECK(m::detail::freebsd_kqueue_event_error(error_event) == EBADF,
          "kqueue EV_ERROR maps event data to errno");
  }
  printf("PASS: reactor_helper_kqueue_eof_error_mapping\n");

  // Subprocess death-test helper.
  CHECK(child_exits_by_signal(&child_trap_for_death_helper,
                              "reactor death helper trap"),
        "death helper observes signal death");
  printf("PASS: reactor_helper_death_test\n");

  // Plan-backed reactor operation state: references, race claims, flags, and
  // debug traps work without involving fd readiness.
  {
    ogi::io_reactor reactor;
    atomic_counter destroyed;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        counted_io_operation>(reactor, &destroyed);
    CHECK(op != nullptr, "io_operation pool admission");

    CHECK(op->ref_count() == 1, "io_operation initial awaiter ref");
    CHECK(op->race_value() == m::detail::race_state::idle,
          "io_operation initial race idle");

    op->kind = m::detail::io_operation_kind::wait_readable;
    op->fd = 42;
    op->filter = EVFILT_READ;
    op->slot_key = m::detail::io_operation_slot_for_filter(op->filter);
    op->owns_registry_entry = 1;
    op->set_continuation(std::noop_coroutine());
    op->set_completion_target({}, true);

    CHECK(op->slot_key == m::detail::io_operation_slot_key::read,
          "io_operation read slot key");
    CHECK(op->completion_targets_reactor(),
          "io_operation reactor completion target");

    op->add_descriptor_slot_ref();
    op->add_start_command_ref();
    op->add_cancel_command_ref();
    op->add_kqueue_event_ref();
    CHECK(op->ref_count() == 5, "io_operation named refs added");

    op->mark_registered();
    CHECK(op->registered(), "io_operation mark registered");
    op->mark_unregistered();
    CHECK(!op->registered(), "io_operation mark unregistered");
    op->mark_registered();
    op->mark_retired();
    CHECK(op->retired() && !op->registered(), "io_operation mark retired");

    CHECK(op->claim_completed(0, 7), "io_operation completion wins race");
    CHECK(op->race_value() == m::detail::race_state::completed,
          "io_operation race completed");
    CHECK(op->result_errno == 0 && op->byte_count == 7,
          "io_operation stores result");
    CHECK(!op->claim_cancelled(ECANCELED),
          "io_operation cancellation loses after completion");

    op->release_kqueue_event_ref();
    op->release_cancel_command_ref();
    op->release_start_command_ref();
    op->release_descriptor_slot_ref();
    op->release_awaiter_ref();
    CHECK(destroyed.load() == 1, "io_operation final release destroys");
    reactor.stop();
  }
  printf("PASS: reactor_operation_state_refs_and_race\n");

  // R8 command queues are intrusive and cancellation publication coalesces
  // duplicate queued commands instead of trapping or allocating.
  {
    ogi::io_reactor reactor;
    atomic_counter destroyed;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        counted_io_operation>(reactor, &destroyed);
    CHECK(op != nullptr, "cancel command operation pool admission");
    m::detail::io_operation_command_queue<
        m::detail::io_operation_command_queue_kind::cancel>
        queue;

    op->add_cancel_command_ref();
    CHECK(queue.push_adopt_ref(op), "cancel command first enqueue");
    op->add_cancel_command_ref();
    CHECK(!queue.push_adopt_ref(op), "cancel command duplicate coalesced");
    op->release_cancel_command_ref();
    CHECK(!queue.empty(), "cancel command queue has one entry");

    auto* popped = queue.try_pop();
    CHECK(popped == op, "cancel command pop returns operation");
    CHECK(queue.empty(), "cancel command queue empty after one pop");
    popped->release_cancel_command_ref();
    op->release_awaiter_ref();
    CHECK(destroyed.load() == 1, "cancel command queue final release destroys");
    reactor.stop();
  }
  printf("PASS: reactor_command_queue_cancel_coalesces\n");

  // C3: three independent publishers cross a cancel-command drain
  // generation.  Publisher 2 republishes after command 1 is popped;
  // publisher 3 is paused after observing command 2 but before incrementing
  // its adopted-reference count.  The first drain exchanges zero, the third
  // publisher records its reference in the new generation, and the second
  // drain releases it.  Every reference balances and the operation dies once.
  {
    ogi::io_reactor reactor;
    atomic_counter destroyed;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        counted_io_operation>(reactor, &destroyed);
    CHECK(op != nullptr, "C3 operation pool admission");
    cancel_command_queue queue;
    m::detail::io_operation_cancel_ref_pause_hook hook{};
    hook.target = op;
    m::atomic_store(&m::detail::io_operation_cancel_ref_pause_hook_ptr, &hook,
                    m::memory_order::release);

    c3_cancel_publisher_args first_publisher{&queue, op};
    pthread_t first_thread{};
    CHECK(::pthread_create(&first_thread, nullptr, &c3_cancel_publisher,
                           &first_publisher) == 0,
          "C3 first publisher create");
    CHECK(::pthread_join(first_thread, nullptr) == 0,
          "C3 first publisher join");
    CHECK(
        m::atomic_load(&first_publisher.pushed, m::memory_order::acquire) == 1,
        "C3 first publisher enqueues");

    c3_cancel_drainer_args drainer{&queue, op};
    pthread_t drain_thread{};
    CHECK(::pthread_create(&drain_thread, nullptr, &c3_cancel_drainer,
                           &drainer) == 0,
          "C3 drainer create");
    CHECK(wait_until_at_least(&drainer.first_popped, 1,
                              "C3 first command popped"),
          "C3 first command pop observed");

    c3_cancel_publisher_args second_publisher{&queue, op};
    pthread_t second_thread{};
    CHECK(::pthread_create(&second_thread, nullptr, &c3_cancel_publisher,
                           &second_publisher) == 0,
          "C3 second publisher create");
    CHECK(::pthread_join(second_thread, nullptr) == 0,
          "C3 second publisher join");
    CHECK(
        m::atomic_load(&second_publisher.pushed, m::memory_order::acquire) == 1,
        "C3 second publisher republishes");

    c3_cancel_publisher_args third_publisher{&queue, op};
    pthread_t third_thread{};
    CHECK(::pthread_create(&third_thread, nullptr, &c3_cancel_publisher,
                           &third_publisher) == 0,
          "C3 third publisher create");
    CHECK(wait_until_at_least(&hook.before_coalesce_increment, 1,
                              "C3 third publisher paused"),
          "C3 third publisher reaches coalesce window");

    m::atomic_store(&drainer.release_first, m::size_t{1},
                    m::memory_order::release);
    CHECK(wait_until_at_least(&hook.release_exchanges, 1,
                              "C3 first drain exchange"),
          "C3 first drain exchanges coalesced refs");
    m::atomic_store(&hook.release_coalesce_increment, m::size_t{1},
                    m::memory_order::release);
    CHECK(::pthread_join(third_thread, nullptr) == 0,
          "C3 third publisher join");
    CHECK(
        m::atomic_load(&third_publisher.pushed, m::memory_order::acquire) == 0,
        "C3 third publisher coalesces");
    m::atomic_store(&drainer.publisher_done, m::size_t{1},
                    m::memory_order::release);
    CHECK(::pthread_join(drain_thread, nullptr) == 0, "C3 drainer join");
    m::atomic_store(
        &m::detail::io_operation_cancel_ref_pause_hook_ptr,
        static_cast<m::detail::io_operation_cancel_ref_pause_hook*>(nullptr),
        m::memory_order::release);

    CHECK(m::atomic_load(&drainer.error, m::memory_order::acquire) == 0,
          "C3 drainer observes both command generations");
    CHECK(m::atomic_load(&drainer.finished, m::memory_order::acquire) == 1,
          "C3 drainer completes");
    CHECK(
        m::atomic_load(&hook.release_exchanges, m::memory_order::acquire) == 2,
        "C3 both generations exchange coalesced refs");
    CHECK(destroyed.load() == 1,
          "C3 operation destroyed exactly once after balanced refs");
    reactor.stop();
  }
  printf("PASS: reactor_cancel_ref_three_publisher_generation_race\n");

  CHECK(child_exits_by_signal(&child_io_operation_without_continuation,
                              "io_operation completion without continuation"),
        "io_operation completion without continuation traps");
  CHECK(child_exits_by_signal(&child_io_operation_double_completion,
                              "io_operation double completion"),
        "io_operation double completion traps");
  CHECK(child_exits_by_signal(&child_io_operation_ref_underflow,
                              "io_operation ref underflow"),
        "io_operation ref underflow traps");
  printf("PASS: reactor_operation_state_death_checks\n");

  // R10 async_file_descriptor: default invalid state and attach-time
  // validation distinguish supported nonblocking sockets/pipes from invalid,
  // blocking, and regular-file descriptors.
  {
    ogi::io_reactor reactor;

    ogi::async_file_descriptor invalid;
    CHECK(!invalid, "async_fd default invalid bool");
    CHECK(invalid.native_handle() == -1, "async_fd default native handle");
    CHECK(invalid.validation_error() == EBADF,
          "async_fd default validation EBADF");

    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "async_fd validation pipe created");
    ogi::async_file_descriptor pipe_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    CHECK(pipe_fd.native_handle() == pipe.first.get(),
          "async_fd pipe native handle");
    CHECK(pipe_fd.supported(), "async_fd nonblocking pipe supported");
    CHECK(pipe_fd.validation_error() == 0, "async_fd pipe validation success");

    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "async_fd validation socketpair created");
    ogi::async_file_descriptor socket_fd{reactor, sockets.first.get(),
                                         ogi::async_fd_ownership::borrowed};
    CHECK(socket_fd.supported(), "async_fd nonblocking socket supported");

    int blocking_fds[2] = {-1, -1};
    CHECK(::pipe(blocking_fds) == 0, "async_fd blocking pipe created");
    unique_fd blocking_read{blocking_fds[0]};
    unique_fd blocking_write{blocking_fds[1]};
    ogi::async_file_descriptor blocking_fd{reactor, blocking_read.get(),
                                           ogi::async_fd_ownership::borrowed};
    CHECK(!blocking_fd.supported(), "async_fd blocking pipe unsupported");
    CHECK(blocking_fd.validation_error() == EINVAL,
          "async_fd blocking pipe validation EINVAL");

    char path[] = "/tmp/ogi_async_fd_XXXXXX";
    int regular_raw = ::mkstemp(path);
    CHECK(regular_raw >= 0, "async_fd regular file created");
    (void)::unlink(path);
    unique_fd regular_file{regular_raw};
    auto nb = ogi::async_file_descriptor::set_nonblocking(regular_file.get());
    CHECK(static_cast<bool>(nb), "async_fd regular file set nonblocking");
    ogi::async_file_descriptor regular_fd{reactor, regular_file.get(),
                                          ogi::async_fd_ownership::borrowed};
    CHECK(!regular_fd.supported(), "async_fd regular file unsupported");
    CHECK(regular_fd.validation_error() == EOPNOTSUPP,
          "async_fd regular file validation EOPNOTSUPP");

    int closed_native = pipe.second.release();
    CHECK(::close(closed_native) == 0, "async_fd close raw fd for EBADF");
    ogi::async_file_descriptor closed_fd{reactor, closed_native,
                                         ogi::async_fd_ownership::borrowed};
    CHECK(!closed_fd.supported(), "async_fd closed fd unsupported");
    CHECK(closed_fd.validation_error() == EBADF,
          "async_fd closed fd validation EBADF");

    reactor.stop();
  }
  printf("PASS: reactor_async_fd_validation\n");

  // R10 descriptor ownership: owned wrappers close on reset/destruction,
  // borrowed wrappers observe without closing, and release() detaches the fd.
  {
    ogi::io_reactor reactor;

    int owned_native = -1;
    {
      auto pipe = make_nonblocking_pipe();
      CHECK(pipe.valid(), "async_fd owned close pipe created");
      owned_native = pipe.first.release();
      ogi::async_file_descriptor owned_fd{reactor, owned_native};
      CHECK(owned_fd.owns_native_handle(), "async_fd owns default fd");
    }
    errno = 0;
    CHECK(::fcntl(owned_native, F_GETFD, 0) < 0 && errno == EBADF,
          "async_fd destructor closes owned fd");

    {
      auto pipe = make_nonblocking_pipe();
      CHECK(pipe.valid(), "async_fd borrowed pipe created");
      int borrowed_native = pipe.first.get();
      {
        auto borrowed =
            ogi::async_file_descriptor::borrowed(reactor, borrowed_native);
        CHECK(!borrowed.owns_native_handle(),
              "async_fd borrowed wrapper does not own");
      }
      CHECK(::fcntl(borrowed_native, F_GETFD, 0) >= 0,
            "async_fd borrowed destructor leaves fd open");
    }

    {
      auto pipe = make_nonblocking_pipe();
      CHECK(pipe.valid(), "async_fd release pipe created");
      int native = pipe.first.release();
      ogi::async_file_descriptor fd{reactor, native};
      int released = fd.release();
      CHECK(released == native, "async_fd release returns native fd");
      CHECK(!fd && fd.native_handle() == -1,
            "async_fd release leaves wrapper invalid");
      CHECK(::fcntl(released, F_GETFD, 0) >= 0,
            "async_fd release leaves fd open");
      unique_fd released_owner{released};
    }

    {
      auto pipe = make_nonblocking_pipe();
      CHECK(pipe.valid(), "async_fd close pipe created");
      int native = pipe.first.release();
      ogi::async_file_descriptor fd{reactor, native};
      fd.close();
      CHECK(!fd && fd.native_handle() == -1,
            "async_fd close leaves wrapper invalid");
      errno = 0;
      CHECK(::fcntl(native, F_GETFD, 0) < 0 && errno == EBADF,
            "async_fd close closes owned fd");
    }

    reactor.stop();
  }
  printf("PASS: reactor_async_fd_ownership_close_release\n");

  // R10 descriptor state remains stable across move construction with a live
  // fake operation, and live counts cover completed-but-not-yet-resumed work.
  {
    ogi::io_reactor reactor;
    {
      auto pipe = make_nonblocking_pipe();
      CHECK(pipe.valid(), "async_fd move-live pipe created");
      int native = pipe.first.release();
      ogi::async_file_descriptor fd{reactor, native};
      auto* state = ogi::detail::async_fd_test_access::state(fd);
      state->begin_live_operation();
      CHECK(state->live_operations() == 1,
            "async_fd descriptor live count incremented");
      CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 1,
            "async_fd reactor live count incremented");

      ogi::async_file_descriptor moved{ogi::move(fd)};
      CHECK(!fd && fd.native_handle() == -1,
            "async_fd move construction clears source");
      CHECK(moved.native_handle() == native,
            "async_fd move construction keeps native fd");
      CHECK(ogi::detail::async_fd_test_access::state(moved) == state,
            "async_fd move construction keeps stable state");

      state->end_live_operation();
      CHECK(state->live_operations() == 0,
            "async_fd descriptor live count decremented");
      CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
            "async_fd reactor live count decremented");
    }
    reactor.stop();
  }
  printf("PASS: reactor_async_fd_move_with_live_state\n");

  // R10 descriptor pending slots are stable plan-backed state protected by the
  // slot lock; duplicate same-side slots are rejected without overwriting the
  // original operation pointer.
  {
    ogi::io_reactor reactor;
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "async_fd slot pipe created");
    ogi::async_file_descriptor fd{reactor, pipe.first.get(),
                                  ogi::async_fd_ownership::borrowed};
    auto* state = ogi::detail::async_fd_test_access::state(fd);

    atomic_counter destroyed;
    auto* first = m::detail::io_reactor_test_access::try_create_operation_as<
        counted_io_operation>(reactor, &destroyed);
    CHECK(first != nullptr, "async_fd first pending operation admission");
    first->fd = pipe.first.get();
    first->filter = EVFILT_READ;
    first->slot_key = m::detail::io_operation_slot_key::read;
    auto* second = m::detail::io_reactor_test_access::try_create_operation_as<
        counted_io_operation>(reactor, &destroyed);
    CHECK(second != nullptr, "async_fd second pending operation admission");
    second->fd = pipe.first.get();
    second->filter = EVFILT_READ;
    second->slot_key = m::detail::io_operation_slot_key::read;

    CHECK(state->try_set_pending_operation(
              m::detail::io_operation_slot_key::read, first),
          "async_fd read pending slot accepts first operation");
    CHECK(state->pending_operation(m::detail::io_operation_slot_key::read) ==
              first,
          "async_fd read pending slot stores first operation");
    CHECK(!state->try_set_pending_operation(
              m::detail::io_operation_slot_key::read, second),
          "async_fd read pending slot rejects duplicate operation");
    auto* refed = state->add_ref_to_pending_operation(
        m::detail::io_operation_slot_key::read);
    CHECK(refed == first, "async_fd pending slot ref returns first operation");
    refed->release_ref();
    CHECK(state->clear_pending_operation(m::detail::io_operation_slot_key::read,
                                         first),
          "async_fd read pending slot clears matching operation");
    CHECK(state->pending_operation(m::detail::io_operation_slot_key::read) ==
              nullptr,
          "async_fd read pending slot empty after clear");

    first->release_awaiter_ref();
    second->release_awaiter_ref();
    CHECK(destroyed.wait_for(2, "async_fd pending slot op destroy"),
          "async_fd pending slot operations destroyed");
    reactor.stop();
  }
  printf("PASS: reactor_async_fd_pending_slots\n");

  // R10 reactor-level fd/filter registry is keyed by native fd and kqueue
  // filter, not by wrapper identity.  Opposite directions are independent.
  {
    ogi::io_reactor reactor;
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "active fd/filter registry socketpair created");

    atomic_counter destroyed;
    auto* read_first =
        m::detail::io_reactor_test_access::try_create_operation_as<
            counted_io_operation>(reactor, &destroyed);
    CHECK(read_first != nullptr, "active registry first read admission");
    read_first->fd = sockets.first.get();
    read_first->filter = EVFILT_READ;
    read_first->slot_key = m::detail::io_operation_slot_key::read;
    auto* read_duplicate =
        m::detail::io_reactor_test_access::try_create_operation_as<
            counted_io_operation>(reactor, &destroyed);
    CHECK(read_duplicate != nullptr,
          "active registry duplicate read admission");
    read_duplicate->fd = sockets.first.get();
    read_duplicate->filter = EVFILT_READ;
    read_duplicate->slot_key = m::detail::io_operation_slot_key::read;
    auto* write_first =
        m::detail::io_reactor_test_access::try_create_operation_as<
            counted_io_operation>(reactor, &destroyed);
    CHECK(write_first != nullptr, "active registry first write admission");
    write_first->fd = sockets.first.get();
    write_first->filter = EVFILT_WRITE;
    write_first->slot_key = m::detail::io_operation_slot_key::write;

    CHECK(m::detail::io_reactor_test_access::reserve_active_fd_filter(
              reactor, read_first),
          "active fd/filter registry reserves read operation");
    CHECK(!m::detail::io_reactor_test_access::reserve_active_fd_filter(
              reactor, read_duplicate),
          "active fd/filter registry rejects duplicate read operation");
    CHECK(read_duplicate->owns_registry_entry == 0,
          "active fd/filter duplicate does not own registry entry");
    CHECK(m::detail::io_reactor_test_access::reserve_active_fd_filter(
              reactor, write_first),
          "active fd/filter registry reserves opposite write operation");
    CHECK(m::detail::io_reactor_test_access::active_fd_filter_registered(
              reactor, sockets.first.get(), EVFILT_READ),
          "active fd/filter registry contains read key");
    CHECK(m::detail::io_reactor_test_access::active_fd_filter_registered(
              reactor, sockets.first.get(), EVFILT_WRITE),
          "active fd/filter registry contains write key");
    CHECK(
        m::detail::io_reactor_test_access::active_fd_filter_count(reactor) == 2,
        "active fd/filter registry count includes read and write");

    m::detail::io_reactor_test_access::release_active_fd_filter(reactor,
                                                                read_first);
    m::detail::io_reactor_test_access::release_active_fd_filter(reactor,
                                                                write_first);
    CHECK(
        m::detail::io_reactor_test_access::active_fd_filter_count(reactor) == 0,
        "active fd/filter registry empty after release");

    read_first->release_awaiter_ref();
    read_duplicate->release_awaiter_ref();
    write_first->release_awaiter_ref();
    CHECK(destroyed.wait_for(3, "active fd/filter registry op destroy"),
          "active fd/filter registry operations destroyed");
    reactor.stop();
  }
  printf("PASS: reactor_active_fd_filter_registry\n");

  CHECK(child_exits_by_signal(&child_async_fd_destructor_with_live_operation,
                              "async_fd destructor with live operation"),
        "async_fd destructor with live operation traps");
  CHECK(child_exits_by_signal(&child_async_fd_close_with_live_operation,
                              "async_fd close with live operation"),
        "async_fd close with live operation traps");
  CHECK(child_exits_by_signal(&child_async_fd_release_with_live_operation,
                              "async_fd release with live operation"),
        "async_fd release with live operation traps");
  CHECK(child_exits_by_signal(&child_async_fd_move_assign_with_live_destination,
                              "async_fd move assign with live destination"),
        "async_fd move assign with live destination traps");
  CHECK(child_exits_by_signal(
            &child_io_reactor_stop_with_live_descriptor_operation,
            "io_reactor stop with live descriptor op"),
        "io_reactor stop with live descriptor op traps");
  CHECK(child_exits_by_signal(
            &child_io_reactor_stop_with_live_external_completion_operation,
            "io_reactor stop with live external completion op"),
        "io_reactor stop with live external completion op traps");
  printf("PASS: reactor_async_fd_live_operation_death_checks\n");

  // R8 command queues: a synthetic start command completes through the
  // reactor's deferred completion path and resumes from the internal ready
  // lane, not inline on the submitting thread.
  {
    ogi::io_reactor reactor;
    synthetic_command_record record;
    auto task = run_synthetic_command(
        reactor, nullptr, synthetic_command_mode::start, true, &record);
    task.start();

    CHECK(record.resumes.wait_for(1, "synthetic start completion"),
          "synthetic start command resumed");
    CHECK(record.ec() == 0, "synthetic start completed successfully");
    CHECK(record.resumed_on_reactor(),
          "synthetic start resumed on reactor internal ready lane");
    CHECK(record.destroyed.wait_for(1, "synthetic start operation destroy"),
          "synthetic start operation destroyed after resume");
    CHECK(m::detail::io_reactor_test_access::command_queues_empty(reactor),
          "synthetic start command queues empty");
    reactor.stop();
  }
  printf("PASS: reactor_command_synthetic_start_completion\n");

  // R8 command queues: a synthetic cancel command completes with ECANCELED and
  // posts the continuation to an external completion executor.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    synthetic_command_record record;
    auto task = run_synthetic_command(
        reactor, &pool, synthetic_command_mode::cancel, false, &record);
    task.start();

    CHECK(record.resumes.wait_for(1, "synthetic cancel completion"),
          "synthetic cancel command resumed");
    CHECK(record.ec() == ECANCELED, "synthetic cancel returned ECANCELED");
    CHECK(record.resumed_on_pool(),
          "synthetic cancel resumed on external completion executor");
    CHECK(record.destroyed.wait_for(1, "synthetic cancel operation destroy"),
          "synthetic cancel operation destroyed after resume");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_command_synthetic_cancel_completion\n");

  // R8 cancellation publication is idempotent for duplicate queued cancel
  // requests and still produces exactly one continuation.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    synthetic_command_record record;
    auto task = run_synthetic_command(
        reactor, &pool, synthetic_command_mode::cancel_twice, false, &record);
    task.start();

    CHECK(record.resumes.wait_for(1, "synthetic duplicate cancel completion"),
          "synthetic duplicate cancel command resumed");
    CHECK(record.ec() == ECANCELED,
          "synthetic duplicate cancel returned ECANCELED");
    CHECK(record.destroyed.wait_for(1, "synthetic duplicate cancel destroy"),
          "synthetic duplicate cancel operation destroyed");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "synthetic duplicate cancel posted exactly one continuation");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_command_synthetic_duplicate_cancel_single_resume\n");

  // R8 race gate: when both start and cancel commands are published, exactly
  // one command wins race_state and exactly one continuation is posted.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    synthetic_command_record record;
    auto task = run_synthetic_command(reactor, &pool,
                                      synthetic_command_mode::start_and_cancel,
                                      false, &record);
    task.start();

    CHECK(record.resumes.wait_for(1, "synthetic start/cancel race"),
          "synthetic start/cancel command resumed");
    int ec = record.ec();
    CHECK(ec == 0 || ec == ECANCELED,
          "synthetic start/cancel returned one valid winner result");
    CHECK(record.destroyed.wait_for(1, "synthetic race operation destroy"),
          "synthetic race operation destroyed after command refs release");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "synthetic start/cancel posted exactly one continuation");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_command_synthetic_start_cancel_single_resume\n");

  // Phase 19 command batching: while the reactor is deliberately held, four
  // readiness starts and then four registered cancellations accumulate. Each
  // drained changelist must cross the kevent boundary once, with one receipt
  // per record and no loss of completion ownership.
  {
    auto pipe0 = make_nonblocking_pipe();
    auto pipe1 = make_nonblocking_pipe();
    auto pipe2 = make_nonblocking_pipe();
    auto pipe3 = make_nonblocking_pipe();
    CHECK(pipe0.valid() && pipe1.valid() && pipe2.valid() && pipe3.valid(),
          "batched kqueue command pipes created");

    ogi::io_reactor_options options{};
    options.event_batch_size = 4;
    options.operation_capacity = 4;
    ogi::io_reactor reactor{options};
    synthetic_command_record records[4]{};
    auto* op0 = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &records[0].destroyed,
                                     pipe0.first.get(), EVFILT_READ);
    auto* op1 = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &records[1].destroyed,
                                     pipe1.first.get(), EVFILT_READ);
    auto* op2 = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &records[2].destroyed,
                                     pipe2.first.get(), EVFILT_READ);
    auto* op3 = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &records[3].destroyed,
                                     pipe3.first.get(), EVFILT_READ);
    CHECK(op0 && op1 && op2 && op3, "batched kqueue operations admitted");

    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    auto blocker = reactor_blocking_coro(&blocker_started, &unblock);
    reactor.post(blocker.handle);
    CHECK(wait_until_at_least(&blocker_started, 1,
                              "batched kqueue start blocker"),
          "batched kqueue reactor blocked before starts");
    m::detail::reset_reactor_test_metrics();

    auto task0 = run_existing_command(reactor, nullptr, op0,
                                      synthetic_command_mode::start, true,
                                      &records[0]);
    auto task1 = run_existing_command(reactor, nullptr, op1,
                                      synthetic_command_mode::start, true,
                                      &records[1]);
    auto task2 = run_existing_command(reactor, nullptr, op2,
                                      synthetic_command_mode::start, true,
                                      &records[2]);
    auto task3 = run_existing_command(reactor, nullptr, op3,
                                      synthetic_command_mode::start, true,
                                      &records[3]);
    task0.start();
    task1.start();
    task2.start();
    task3.start();
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);

    bool all_registered = false;
    for (m::size_t attempt = 0; attempt < 50000; ++attempt) {
      if (op0->registered() && op1->registered() && op2->registered() &&
          op3->registered()) {
        all_registered = true;
        break;
      }
      if (attempt < 64)
        ::sched_yield();
      else
        ::usleep(100);
    }
    CHECK(all_registered, "batched kqueue starts all registered");
    auto starts = m::detail::read_reactor_test_metrics();
    CHECK(starts.registry_add_records == 4 &&
              starts.registry_change_syscalls == 1,
          "batched kqueue starts use one change syscall");

    blocker_started = 0;
    unblock = 0;
    auto cancel_blocker = reactor_blocking_coro(&blocker_started, &unblock);
    reactor.post(cancel_blocker.handle);
    CHECK(wait_until_at_least(&blocker_started, 1,
                              "batched kqueue cancel blocker"),
          "batched kqueue reactor blocked before cancels");
    m::detail::reset_reactor_test_metrics();
    m::detail::io_reactor_test_access::publish_cancel(reactor, op0);
    m::detail::io_reactor_test_access::publish_cancel(reactor, op1);
    m::detail::io_reactor_test_access::publish_cancel(reactor, op2);
    m::detail::io_reactor_test_access::publish_cancel(reactor, op3);
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);

    for (m::size_t i = 0; i < 4; ++i) {
      CHECK(records[i].resumes.wait_for(1, "batched kqueue cancellation"),
            "batched kqueue cancellation resumed");
      CHECK(records[i].ec() == ECANCELED,
            "batched kqueue cancellation result");
      CHECK(records[i].destroyed.wait_for(1,
                                          "batched kqueue operation destroy"),
            "batched kqueue operation destroyed");
    }
    auto cancels = m::detail::read_reactor_test_metrics();
    CHECK(cancels.registry_delete_records == 4 &&
              cancels.registry_change_syscalls == 1,
          "batched kqueue cancels use one change syscall");
    reactor.stop();
  }
  printf("PASS: reactor_kqueue_batched_registry_changes\n");

  // R9 kqueue readiness registration: a one-shot EVFILT_READ wait on a pipe
  // completes after the writer makes the read end ready, and the continuation
  // is delivered through the reactor's internal ready lane.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "readiness pipe created");

    ogi::io_reactor reactor;
    synthetic_command_record record;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &record.destroyed,
                                     pipe.first.get(), EVFILT_READ);
    CHECK(op != nullptr, "read readiness operation pool admission");
    auto task = run_existing_command(
        reactor, nullptr, op, synthetic_command_mode::start, true, &record);
    task.start();

    char out = 'r';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "readiness pipe write one byte");
    CHECK(record.resumes.wait_for(1, "pipe read readiness"),
          "pipe read readiness resumed");
    CHECK(record.ec() == 0, "pipe read readiness completed successfully");
    CHECK(record.resumed_on_reactor(),
          "pipe read readiness resumed on reactor");
    CHECK(record.destroyed.wait_for(1, "pipe read readiness destroy"),
          "pipe read readiness operation destroyed");

    char in = 0;
    CHECK(::read(pipe.first.get(), &in, 1) == 1 && in == out,
          "pipe read readiness byte still readable");
    reactor.stop();
  }
  printf("PASS: reactor_readiness_pipe_read_event\n");

  // R9 kqueue readiness registration covers EVFILT_WRITE as well; socketpair
  // write readiness is normally immediately observable and this continuation
  // is posted to an external completion executor.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "write readiness socketpair created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    synthetic_command_record record;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &record.destroyed,
                                     sockets.first.get(), EVFILT_WRITE);
    CHECK(op != nullptr, "write readiness operation pool admission");
    auto task = run_existing_command(
        reactor, &pool, op, synthetic_command_mode::start, false, &record);
    task.start();

    CHECK(record.resumes.wait_for(1, "socket write readiness"),
          "socket write readiness resumed");
    CHECK(record.ec() == 0, "socket write readiness completed successfully");
    CHECK(record.resumed_on_pool(),
          "socket write readiness resumed on external executor");
    CHECK(record.destroyed.wait_for(1, "socket write readiness destroy"),
          "socket write readiness operation destroyed");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_readiness_socket_write_event\n");

  // R9 cancellation deletes a registered one-shot kqueue readiness event and
  // completes asynchronously with ECANCELED.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "registered cancel pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    synthetic_command_record record;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &record.destroyed,
                                     pipe.first.get(), EVFILT_READ);
    CHECK(op != nullptr, "cancel readiness operation pool admission");
    auto task = run_existing_command(
        reactor, &pool, op, synthetic_command_mode::start, false, &record);
    task.start();

    CHECK(wait_reactor_commands_empty(reactor, "readiness start registered"),
          "readiness start command drained before cancel");
    CHECK(record.resumes.load() == 0,
          "readiness wait remains pending before cancel");
    m::detail::io_reactor_test_access::publish_cancel(reactor, op);

    CHECK(record.resumes.wait_for(1, "registered readiness cancel"),
          "registered readiness cancel resumed");
    CHECK(record.ec() == ECANCELED,
          "registered readiness cancel returned ECANCELED");
    CHECK(record.resumed_on_pool(),
          "registered readiness cancel resumed on external executor");
    CHECK(record.destroyed.wait_for(1, "registered readiness cancel destroy"),
          "registered readiness cancel operation destroyed");

    char out = 'c';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "registered cancel post-cancel write");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "registered cancel post-cancel readiness did not resume again");
    char in = 0;
    CHECK(::read(pipe.first.get(), &in, 1) == 1 && in == out,
          "registered cancel post-cancel byte readable");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_readiness_registered_cancel\n");

  // R9 deterministic EV_DELETE/ENOENT coverage: retrieve an EV_ONESHOT event
  // directly through test access while leaving the operation marked registered,
  // then run the delete path.  FreeBSD has already removed the one-shot knote,
  // so the reactor must take the ENOENT branch and retire the kqueue ref
  // without leaving stale udata ownership behind.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "delete ENOENT pipe created");

    ogi::io_reactor reactor;
    reactor.stop();

    atomic_counter destroyed;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &destroyed, pipe.first.get(),
                                     EVFILT_READ);
    CHECK(op != nullptr, "ENOENT readiness operation pool admission");
    op->set_continuation(std::noop_coroutine());
    op->set_completion_target({}, true);

    auto before =
        m::detail::io_reactor_test_access::readiness_delete_enoent_count(
            reactor);
    m::detail::io_reactor_test_access::register_readiness_direct(reactor, op);
    CHECK(op->registered(), "delete ENOENT operation registered");

    char out = 'e';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "delete ENOENT pipe write one byte");
    CHECK(m::detail::io_reactor_test_access::discard_one_event_for(reactor, op),
          "delete ENOENT one-shot event discarded by test access");
    CHECK(op->registered(),
          "delete ENOENT operation still marked registered before delete");

    m::detail::io_reactor_test_access::delete_registered_direct(reactor, op);
    auto after =
        m::detail::io_reactor_test_access::readiness_delete_enoent_count(
            reactor);
    CHECK(after == before + 1, "delete ENOENT branch counter incremented");
    CHECK(!op->registered() && op->retired(),
          "delete ENOENT operation retired");

    op->release_awaiter_ref();
    CHECK(destroyed.wait_for(1, "delete ENOENT operation destroy"),
          "delete ENOENT operation destroyed");

    char in = 0;
    CHECK(::read(pipe.first.get(), &in, 1) == 1 && in == out,
          "delete ENOENT byte remains readable");
  }
  printf("PASS: reactor_readiness_delete_enoent_direct\n");

  // R9 already-fired/cancel race: keep an extra operation reference while a
  // pipe read readiness event and cancellation are both published.  This covers
  // the fired-one-shot path where EV_DELETE may find no live knote but a stale
  // event must not outlive the operation state.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "already-fired race pipe created");

    ogi::io_reactor_options options;
    options.event_batch_size = 1;
    ogi::io_reactor reactor{options};
    ogi::thread_pool<> pool{1};
    synthetic_command_record record;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &record.destroyed,
                                     pipe.first.get(), EVFILT_READ);
    CHECK(op != nullptr, "fired-race operation pool admission");
    auto task = run_existing_command(
        reactor, &pool, op, synthetic_command_mode::start, false, &record);
    task.start();

    CHECK(wait_reactor_commands_empty(reactor,
                                      "already-fired race start registered"),
          "already-fired race start command drained");
    op->add_ref();
    char out = 'f';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "already-fired race pipe write one byte");
    m::detail::io_reactor_test_access::publish_cancel(reactor, op);
    op->release_ref();

    CHECK(record.resumes.wait_for(1, "already-fired readiness cancel race"),
          "already-fired readiness cancel race resumed");
    int ec = record.ec();
    CHECK(ec == 0 || ec == ECANCELED,
          "already-fired race returned one valid winner result");
    CHECK(record.destroyed.wait_for(1, "already-fired race destroy"),
          "already-fired race operation destroyed");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "already-fired race posted exactly one continuation");
    char in = 0;
    CHECK(::read(pipe.first.get(), &in, 1) == 1 && in == out,
          "already-fired race byte remains readable");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_readiness_already_fired_cancel_single_resume\n");

  // R9 readiness/cancel race: fd readiness and cancellation both flow through
  // race_state, so exactly one result and one continuation are observed.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "readiness race pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    synthetic_command_record record;
    auto* op = m::detail::io_reactor_test_access::try_create_operation_as<
        readiness_command_operation>(reactor, &record.destroyed,
                                     pipe.first.get(), EVFILT_READ);
    CHECK(op != nullptr, "readiness-race operation pool admission");
    auto task = run_existing_command(
        reactor, &pool, op, synthetic_command_mode::start, false, &record);
    task.start();
    m::detail::io_reactor_test_access::publish_cancel(reactor, op);

    char out = 'x';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "readiness race pipe write one byte");
    CHECK(record.resumes.wait_for(1, "readiness cancel race"),
          "readiness cancel race resumed");
    int ec = record.ec();
    CHECK(ec == 0 || ec == ECANCELED,
          "readiness cancel race returned one valid winner result");
    CHECK(record.destroyed.wait_for(1, "readiness cancel race destroy"),
          "readiness cancel race operation destroyed");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "readiness cancel race posted exactly one continuation");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_readiness_cancel_race_single_resume\n");

  // R11 public wait_readable(): an io_trait root task waits on a pipe read
  // end, completion is posted to the compute executor, and io_env TLS is
  // restored before await_resume() returns to user code.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "public wait_readable pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_wait_record record;

    ogi::spawn_detached(reactor, env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &env, &record);
    });

    char out = 'R';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "public wait_readable pipe write one byte");
    CHECK(record.resumes.wait_for(1, "public wait_readable completion"),
          "public wait_readable resumed");
    CHECK(record.ec() == 0, "public wait_readable returns success");
    CHECK(!record.resumed_on_reactor(),
          "public wait_readable did not resume on reactor thread");
    CHECK(record.resumed_on_pool(),
          "public wait_readable resumed on compute executor");
    CHECK(record.observed_tls_restored(),
          "public wait_readable restored io_env TLS");
    CHECK(
        m::detail::io_reactor_test_access::active_fd_filter_count(reactor) == 0,
        "public wait_readable releases registry entry");

    char in = 0;
    CHECK(::read(pipe.first.get(), &in, 1) == 1 && in == out,
          "public wait_readable byte remains readable");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_wait_readable_pipe_compute_resume\n");

  // R11 public wait_writable(): socketpair write readiness is exposed through
  // the public async_file_descriptor awaiter and uses the same compute-target
  // completion selection.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "public wait_writable socketpair created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, sockets.first.get(),
                                        ogi::async_fd_ownership::borrowed};
    public_wait_record record;

    ogi::spawn_detached(reactor, env, [&] {
      return run_public_wait_writable(&write_fd, &reactor, &pool, &env,
                                      &record);
    });

    CHECK(record.resumes.wait_for(1, "public wait_writable completion"),
          "public wait_writable resumed");
    CHECK(record.ec() == 0, "public wait_writable returns success");
    CHECK(!record.resumed_on_reactor(),
          "public wait_writable did not resume on reactor thread");
    CHECK(record.resumed_on_pool(),
          "public wait_writable resumed on compute executor");
    CHECK(record.observed_tls_restored(),
          "public wait_writable restored io_env TLS");
    CHECK(
        m::detail::io_reactor_test_access::active_fd_filter_count(reactor) == 0,
        "public wait_writable releases registry entry");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_wait_writable_socket_compute_resume\n");

  // R12 pre-cancelled stop token: the public readiness awaiter completes
  // asynchronously with ECANCELED and never reserves the fd/filter registry.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "public wait pre-cancel pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    CHECK(stop.request_stop(), "public wait pre-cancel request_stop");
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_wait_record record;

    ogi::spawn_detached(reactor, env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &env, &record);
    });

    CHECK(record.resumes.wait_for(1, "public wait pre-cancel completion"),
          "public wait pre-cancel resumed");
    CHECK(record.ec() == ECANCELED, "public wait pre-cancel returns ECANCELED");
    CHECK(record.resumed_on_pool(),
          "public wait pre-cancel resumed on compute executor");
    CHECK(
        m::detail::io_reactor_test_access::active_fd_filter_count(reactor) == 0,
        "public wait pre-cancel does not reserve registry entry");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_wait_readable_precancelled_token\n");

  // R12 pending stop-token cancellation: while a pipe read wait is pending,
  // requesting stop queues a reactor cancel command.  Later fd readiness must
  // not post a second continuation.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "public wait pending cancel pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_wait_record record;

    ogi::spawn_detached(reactor, env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &env, &record);
    });

    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "public wait pending cancel active registry"),
          "public wait pending cancel reserves registry entry");
    CHECK(wait_reactor_commands_empty(reactor,
                                      "public wait pending cancel registered"),
          "public wait pending cancel start command drained");
    CHECK(record.resumes.load() == 0,
          "public wait pending cancel remains pending before stop");

    CHECK(stop.request_stop(), "public wait pending cancel request_stop");
    CHECK(record.resumes.wait_for(1, "public wait pending cancel completion"),
          "public wait pending cancel resumed");
    CHECK(record.ec() == ECANCELED,
          "public wait pending cancel returns ECANCELED");
    CHECK(record.resumed_on_pool(),
          "public wait pending cancel resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "public wait pending cancel registry release"),
          "public wait pending cancel releases registry entry");

    char out = 'K';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "public wait pending cancel post-cancel write");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "public wait pending cancel post-cancel data no second resume");
    char in = 0;
    CHECK(::read(pipe.first.get(), &in, 1) == 1 && in == out,
          "public wait pending cancel post-cancel byte remains readable");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_wait_readable_stop_token_cancel\n");
  printf("PASS: reactor_public_wait_readable_cancel_then_data_single_resume\n");

  // R13 repeated public readiness completion/cancellation races.  The three
  // variants force cancellation before the start command can be processed,
  // after kqueue registration, and while the reactor is paused inside a batch
  // that already contains the fd readiness event.  The operation-state double
  // completion assertions plus the resume counter catch stale events and
  // duplicate continuations.
  {
#if defined(__SANITIZE_THREAD__)
    constexpr m::size_t iterations = 12;
#else
    constexpr m::size_t iterations = 48;
#endif

    ogi::io_reactor_options options;
    options.event_batch_size = 4;
    ogi::io_reactor reactor{options};
    ogi::thread_pool<> pool{1};

    for (m::size_t i = 0; i < iterations; ++i) {
      CHECK(run_public_readable_race_once(
                reactor, pool,
                readable_race_variant::cancel_before_start_processed, i),
            "R13 readable race cancel before start processing");
      CHECK(run_public_readable_race_once(
                reactor, pool, readable_race_variant::cancel_after_registration,
                i),
            "R13 readable race cancel after registration");
      CHECK(run_public_readable_race_once(
                reactor, pool, readable_race_variant::cancel_while_event_batch,
                i),
            "R13 readable race cancel while processing event batch");
    }

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_wait_readable_cancel_completion_race_stress\n");

  // R13 fairness/budget stress: keep public posts and synthetic cancellation
  // commands flowing while a real pipe readiness wait is pending.  The fd
  // completion must still be observed within a generous wall-clock bound.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R13 fairness pipe created");

    ogi::io_reactor_options options;
    options.event_batch_size = 4;
    ogi::io_reactor reactor{options};
    ogi::thread_pool<> pool{1};
    ogi::stop_source wait_stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    wait_stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_wait_record record;

    ogi::spawn_detached(pool, env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &env, &record);
    });
    CHECK(wait_read_pending_registered(read_fd, "R13 fairness wait registered"),
          "R13 fairness public wait registered");

    constexpr m::size_t load_threshold = 16;
    m::size_t producer_stop = 0;
    m::size_t post_accepted = 0;
    m::size_t post_rejected = 0;
    m::size_t post_executed = 0;
    m::size_t cancel_started = 0;
    synthetic_command_record cancel_record;
    continuous_post_args post_args{&reactor, &producer_stop, &post_accepted,
                                   &post_rejected, &post_executed};
    continuous_cancel_args cancel_args{&reactor, &cancel_record, &producer_stop,
                                       &cancel_started};
    pthread_t post_thread{};
    pthread_t cancel_thread{};
    bool post_thread_started = false;
    bool cancel_thread_started = false;
    bool fairness_ok = true;
    bool fairness_completed_in_time = false;

    if (::pthread_create(&post_thread, nullptr, &continuous_post_producer,
                         &post_args) == 0) {
      post_thread_started = true;
    } else {
      fairness_ok = false;
      fprintf(stderr, "FAIL: R13 fairness post producer create failed\n");
    }

    if (::pthread_create(&cancel_thread, nullptr, &continuous_cancel_producer,
                         &cancel_args) == 0) {
      cancel_thread_started = true;
    } else {
      fairness_ok = false;
      fprintf(stderr, "FAIL: R13 fairness cancel producer create failed\n");
    }

    if (fairness_ok) {
      bool posts_loaded = wait_until_at_least_for_ms(
          &post_accepted, load_threshold, 1000,
          "R13 fairness post pressure before fd write");
      bool cancels_loaded = wait_until_at_least_for_ms(
          &cancel_started, load_threshold, 1000,
          "R13 fairness cancel pressure before fd write");
      fairness_ok = posts_loaded && cancels_loaded;
    }

    if (fairness_ok) {
      char out = 'F';
      if (::write(pipe.second.get(), &out, 1) != 1) {
        fairness_ok = false;
        fprintf(stderr, "FAIL: R13 fairness pipe write failed ec=%d\n", errno);
      } else {
        fairness_completed_in_time =
            wait_until_at_least_for_ms(&record.resumes.value, 1, 2000,
                                       "R13 fairness fd completion under load");
        fairness_ok = fairness_ok && fairness_completed_in_time;
      }
    }

    if (!fairness_completed_in_time && record.resumes.load() == 0)
      (void)wait_stop.request_stop();
    if (record.resumes.load() == 0)
      (void)record.resumes.wait_for(1, "R13 fairness cleanup completion");

    m::atomic_store(&producer_stop, m::size_t{1}, m::memory_order::release);
    if (post_thread_started)
      CHECK(join_thread(post_thread, "R13 fairness post producer"),
            "R13 fairness post producer joined");
    if (cancel_thread_started)
      CHECK(join_thread(cancel_thread, "R13 fairness cancel producer"),
            "R13 fairness cancel producer joined");

    CHECK(record.resumes.load() == 1,
          "R13 fairness read operation resumed exactly once");
    auto post_accepted_count =
        m::atomic_load(&post_accepted, m::memory_order::acquire);
    auto cancel_started_count =
        m::atomic_load(&cancel_started, m::memory_order::acquire);
    CHECK(post_accepted_count >= load_threshold,
          "R13 fairness observed public post load before completion");
    CHECK(cancel_started_count >= load_threshold,
          "R13 fairness observed cancellation command load before completion");
    CHECK(fairness_ok, "R13 fairness fd completion was not starved");
    CHECK(record.ec() == 0, "R13 fairness fd completion succeeded");
    CHECK(record.resumed_on_pool(),
          "R13 fairness fd completion resumed on compute pool");
    CHECK(wait_reactor_active_fd_filter_count(reactor, 0,
                                              "R13 fairness registry release"),
          "R13 fairness registry released");

    reactor.stop();
    CHECK(cancel_record.destroyed.wait_for(cancel_started_count,
                                           "R13 fairness cancel destroy"),
          "R13 fairness synthetic cancel operations destroyed");
    CHECK(m::atomic_load(&post_executed, m::memory_order::acquire) ==
              post_accepted_count,
          "R13 fairness accepted posts drained");
    pool.stop();
  }
  printf("PASS: reactor_fairness_posts_and_cancels_do_not_starve_fd\n");

  // Phase 19 opt-in speculative read: pre-ready data completes with one data
  // syscall, no kqueue registration transaction, and the reactor-internal
  // scheduled completion lane.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "speculative ready pipe created");
    char sent = 's';
    CHECK(::write(pipe.second.get(), &sent, 1) == 1,
          "speculative ready pipe primed");

    ogi::io_reactor_options options{};
    options.speculative_io = true;
    ogi::io_reactor reactor{options};
    CHECK(reactor.speculative_io_enabled(),
          "speculative ready policy observable");
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{reactor},
                    {}, nullptr};
    ogi::async_file_descriptor read_fd{
        reactor, pipe.first.get(), ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte value{};
    m::detail::reset_reactor_test_metrics();
    ogi::spawn_detached(reactor, env, [&] {
      return run_reactor_local_read_some(
          &read_fd, ogi::mutable_buffer{&value, 1}, &reactor, &env, &record);
    });
    CHECK(record.resumes.wait_for(1, "speculative ready completion"),
          "speculative ready completed");
    auto metrics = m::detail::read_reactor_test_metrics();
    CHECK(record.ec() == 0 && record.bytes() == 1 &&
              value == m::byte{static_cast<unsigned char>('s')},
          "speculative ready result");
    CHECK(record.resumed_on_reactor() && record.observed_tls_restored(),
          "speculative ready affinity and environment");
    CHECK(metrics.speculative_attempts == 1 &&
              metrics.speculative_hits == 1 &&
              metrics.speculative_misses == 0 &&
              metrics.data_read_syscalls == 1 &&
              metrics.registry_add_records == 0 &&
              metrics.registry_modify_records == 0 &&
              metrics.registry_delete_records == 0 &&
              metrics.completion_posts == 0,
          "speculative ready exact transaction");
    reactor.stop();
  }
  printf("PASS: reactor_kqueue_speculative_ready_exact_transaction\n");

  // A speculative miss installs one persistent EV_CLEAR knote. The eventual
  // ready syscall completes and deletes it without a re-add transaction.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "speculative miss pipe created");
    ogi::io_reactor_options options{};
    options.speculative_io = true;
    ogi::io_reactor reactor{options};
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{reactor},
                    {}, nullptr};
    ogi::async_file_descriptor read_fd{
        reactor, pipe.first.get(), ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte value{};
    m::detail::reset_reactor_test_metrics();
    ogi::spawn_detached(reactor, env, [&] {
      return run_reactor_local_read_some(
          &read_fd, ogi::mutable_buffer{&value, 1}, &reactor, &env, &record);
    });
    CHECK(wait_read_pending_registered(read_fd,
                                       "speculative miss registered"),
          "speculative miss registered once");
    auto pending = m::detail::read_reactor_test_metrics();
    CHECK(pending.speculative_attempts == 1 &&
              pending.speculative_misses == 1 &&
              pending.data_read_syscalls == 1 &&
              pending.registry_add_records == 1 &&
              pending.registry_modify_records == 0,
          "speculative miss admission transaction");
    char sent = 'm';
    CHECK(::write(pipe.second.get(), &sent, 1) == 1,
          "speculative miss made ready");
    CHECK(record.resumes.wait_for(1, "speculative miss completion"),
          "speculative miss completed");
    auto metrics = m::detail::read_reactor_test_metrics();
    CHECK(record.ec() == 0 && record.bytes() == 1 &&
              value == m::byte{static_cast<unsigned char>('m')},
          "speculative miss result");
    CHECK(metrics.speculative_attempts == 1 &&
              metrics.speculative_hits == 0 &&
              metrics.speculative_misses == 1 &&
              metrics.data_read_syscalls == 2 &&
              metrics.registry_add_records == 1 &&
              metrics.registry_modify_records == 0 &&
              metrics.registry_delete_records == 1 &&
              metrics.completion_posts == 0,
          "speculative miss exact transaction");
    reactor.stop();
  }
  printf("PASS: reactor_kqueue_speculative_miss_exact_transaction\n");

  // R14 public read_some(): a pipe read transfers bytes with a partial count,
  // completion resumes on the compute executor, and io_env TLS is restored.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "public read_some pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte buffer[16]{};

    ogi::spawn_detached(reactor, env, [&] {
      return run_public_read_some(&read_fd, ogi::mutable_buffer{buffer, 16},
                                  &reactor, &pool, &env, &record);
    });

    char const payload[] = {'r', '1', '4'};
    CHECK(::write(pipe.second.get(), payload, sizeof(payload)) ==
              static_cast<ssize_t>(sizeof(payload)),
          "public read_some pipe write payload");
    CHECK(record.resumes.wait_for(1, "public read_some completion"),
          "public read_some resumed");
    CHECK(record.ec() == 0, "public read_some returns success");
    CHECK(record.bytes() == sizeof(payload),
          "public read_some returns byte count");
    CHECK(__builtin_memcmp(buffer, payload, sizeof(payload)) == 0,
          "public read_some copied payload bytes");
    CHECK(!record.resumed_on_reactor(),
          "public read_some did not resume on reactor thread");
    CHECK(record.resumed_on_pool(),
          "public read_some resumed on compute executor");
    CHECK(record.observed_tls_restored(),
          "public read_some restored io_env TLS");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "public read_some registry release"),
          "public read_some releases registry entry");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_read_some_pipe_bytes_compute_resume\n");

  // R14 EOF: closing the pipe write end makes read_some complete successfully
  // with a zero byte count.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "public read_some EOF pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte buffer[4]{};

    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&read_fd, ogi::mutable_buffer{buffer, 4},
                                  &reactor, &pool, &env, &record);
    });

    pipe.second.reset();
    CHECK(record.resumes.wait_for(1, "public read_some EOF completion"),
          "public read_some EOF resumed");
    CHECK(record.ec() == 0, "public read_some EOF returns success");
    CHECK(record.bytes() == 0, "public read_some EOF returns zero bytes");
    CHECK(record.resumed_on_pool(),
          "public read_some EOF resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "public read_some EOF registry release"),
          "public read_some EOF releases registry entry");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_read_some_pipe_eof_zero\n");

  // R14 cancellation before data: pending read_some observes ECANCELED and
  // later data does not post a second continuation.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "public read_some cancel pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte buffer[8]{};

    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&read_fd, ogi::mutable_buffer{buffer, 8},
                                  &reactor, &pool, &env, &record);
    });

    CHECK(wait_read_pending_registered(read_fd,
                                       "public read_some cancel registered"),
          "public read_some cancel operation registered");
    CHECK(stop.request_stop(), "public read_some cancel request_stop");
    CHECK(record.resumes.wait_for(1, "public read_some cancel completion"),
          "public read_some cancel resumed");
    CHECK(record.ec() == ECANCELED,
          "public read_some cancel returns ECANCELED");
    CHECK(record.bytes() == 0, "public read_some cancel returns zero bytes");
    CHECK(record.resumed_on_pool(),
          "public read_some cancel resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "public read_some cancel registry release"),
          "public read_some cancel releases registry entry");

    char out = 'Z';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "public read_some cancel post-cancel write");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "public read_some cancel post-cancel data no second resume");
    char in = 0;
    CHECK(::read(pipe.first.get(), &in, 1) == 1 && in == out,
          "public read_some cancel post-cancel byte remains readable");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_read_some_cancel_before_data\n");
  printf("PASS: reactor_public_read_some_cancel_then_data_single_resume\n");

  // R15 public write_some(): a socketpair write transfers bytes to the peer,
  // completion resumes on the compute executor, and io_env TLS is restored.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "public write_some socketpair created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, sockets.first.get(),
                                        ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte const payload[] = {m::byte{static_cast<unsigned char>('w')},
                               m::byte{static_cast<unsigned char>('1')},
                               m::byte{static_cast<unsigned char>('5')}};

    ogi::spawn_detached(reactor, env, [&] {
      return run_public_write_some(&write_fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &reactor, &pool, &env, &record);
    });

    CHECK(record.resumes.wait_for(1, "public write_some completion"),
          "public write_some resumed");
    CHECK(record.ec() == 0, "public write_some returns success");
    CHECK(record.bytes() == sizeof(payload),
          "public write_some returns byte count");
    m::byte incoming[sizeof(payload)]{};
    CHECK(
        read_exact_nonblocking(sockets.second.get(), incoming, sizeof(incoming),
                               "public write_some peer read"),
        "public write_some peer received bytes");
    CHECK(__builtin_memcmp(incoming, payload, sizeof(payload)) == 0,
          "public write_some copied payload bytes");
    CHECK(!record.resumed_on_reactor(),
          "public write_some did not resume on reactor thread");
    CHECK(record.resumed_on_pool(),
          "public write_some resumed on compute executor");
    CHECK(record.observed_tls_restored(),
          "public write_some restored io_env TLS");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "public write_some registry release"),
          "public write_some releases registry entry");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_write_some_socketpair_bytes_compute_resume\n");

  // R15 full pipe: write_some stays pending while the pipe is full, then a
  // peer drain makes it writable and the partial write completes.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "public write_some full pipe created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(pipe.second.get(), 'f', &filled,
                                    "public write_some fill pipe"),
          "public write_some filled pipe to EAGAIN");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.get(),
                                        ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte const payload[] = {m::byte{static_cast<unsigned char>('W')}};

    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(&write_fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &reactor, &pool, &env, &record);
    });

    CHECK(wait_write_pending_registered(write_fd,
                                        "public write_some full registered"),
          "public write_some full pipe operation registered");
    CHECK(record.resumes.load() == 0,
          "public write_some full pipe remains pending before drain");

    auto drain_target = filled < 4096 ? filled : m::size_t{4096};
    m::size_t drained = 0;
    CHECK(drain_fd_exactly(pipe.first.get(), drain_target, &drained,
                           "public write_some drain space"),
          "public write_some peer drained pipe space");
    CHECK(drained == drain_target,
          "public write_some drained requested byte count");

    CHECK(record.resumes.wait_for(1, "public write_some full completion"),
          "public write_some full pipe resumed");
    CHECK(record.ec() == 0, "public write_some full pipe returns success");
    CHECK(record.bytes() == sizeof(payload),
          "public write_some full pipe returns byte count");
    CHECK(record.resumed_on_pool(),
          "public write_some full pipe resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "public write_some full registry release"),
          "public write_some full pipe releases registry entry");

    bool saw_payload = false;
    m::size_t drained_rest = 0;
    CHECK(drain_fd_until_would_block(pipe.first.get(), 'W', &saw_payload,
                                     &drained_rest,
                                     "public write_some drain payload"),
          "public write_some drained remaining pipe bytes");
    CHECK(saw_payload, "public write_some payload reached peer after drain");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_write_some_full_pipe_waits_for_drain\n");

  // R15 cancellation while waiting writable: the write completes with
  // ECANCELED and later peer drains do not cause a stale second resume.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "public write_some cancel pipe created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(pipe.second.get(), 'c', &filled,
                                    "public write_some cancel fill pipe"),
          "public write_some cancel filled pipe to EAGAIN");
    CHECK(filled != 0, "public write_some cancel pipe contains filler");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.get(),
                                        ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte const payload[] = {m::byte{static_cast<unsigned char>('Q')}};

    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(&write_fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &reactor, &pool, &env, &record);
    });

    CHECK(wait_write_pending_registered(write_fd,
                                        "public write_some cancel registered"),
          "public write_some cancel operation registered");
    CHECK(stop.request_stop(), "public write_some cancel request_stop");
    CHECK(record.resumes.wait_for(1, "public write_some cancel completion"),
          "public write_some cancel resumed");
    CHECK(record.ec() == ECANCELED,
          "public write_some cancel returns ECANCELED");
    CHECK(record.bytes() == 0, "public write_some cancel returns zero bytes");
    CHECK(record.resumed_on_pool(),
          "public write_some cancel resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "public write_some cancel registry release"),
          "public write_some cancel releases registry entry");

    bool saw_payload = false;
    m::size_t drained = 0;
    CHECK(drain_fd_until_would_block(pipe.first.get(), 'Q', &saw_payload,
                                     &drained,
                                     "public write_some cancel drain pipe"),
          "public write_some cancel drained pipe after cancellation");
    CHECK(!saw_payload,
          "public write_some cancel did not write payload after cancel");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "public write_some cancel post-drain no second resume");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_write_some_cancel_while_waiting_writable\n");
  printf("PASS: reactor_public_write_some_cancel_then_drain_single_resume\n");

  // R16 peer close before read: socket hangup/EV_EOF is normalized through the
  // read syscall and completes successfully with a zero byte count.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "R16 read EOF socketpair created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, sockets.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte buffer[8]{};

    sockets.second.reset();

    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&read_fd, ogi::mutable_buffer{buffer, 8},
                                  &reactor, &pool, &env, &record);
    });

    CHECK(record.resumes.wait_for(1, "R16 read EOF completion"),
          "R16 read EOF resumed");
    CHECK(record.ec() == 0, "R16 read EOF returns success");
    CHECK(record.bytes() == 0, "R16 read EOF returns zero bytes");
    CHECK(record.resumed_on_pool(), "R16 read EOF resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(reactor, 0,
                                              "R16 read EOF registry release"),
          "R16 read EOF releases registry entry");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_read_some_socket_peer_close_eof_zero\n");

  // R16 peer close before write: the reactor thread masks SIGPIPE, so the
  // closed-peer write reports the syscall errno instead of terminating.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "R16 write closed peer socketpair created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, sockets.first.get(),
                                        ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte const payload[] = {m::byte{static_cast<unsigned char>('X')}};

    sockets.second.reset();

    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(&write_fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &reactor, &pool, &env, &record);
    });

    CHECK(record.resumes.wait_for(1, "R16 write closed peer completion"),
          "R16 write closed peer resumed");
    int const ec = record.ec();
    CHECK(ec == EPIPE || ec == ECONNRESET,
          "R16 write closed peer returns EPIPE or ECONNRESET");
    CHECK(record.bytes() == 0, "R16 write closed peer returns zero bytes");
    CHECK(record.resumed_on_pool(),
          "R16 write closed peer resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R16 write closed peer registry release"),
          "R16 write closed peer releases registry entry");
    reactor.stop();
    pool.stop();
  }
  printf(
      "PASS: reactor_public_write_some_socket_peer_close_errno_no_sigpipe\n");

  // R16 pipe reader close before write: pipe hangup follows the same syscall
  // errno path and relies on the reactor thread's SIGPIPE mask.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R16 write closed pipe reader created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.get(),
                                        ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte const payload[] = {m::byte{static_cast<unsigned char>('P')}};

    pipe.first.reset();

    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(&write_fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &reactor, &pool, &env, &record);
    });

    CHECK(record.resumes.wait_for(1, "R16 write closed pipe completion"),
          "R16 write closed pipe resumed");
    CHECK(record.ec() == EPIPE, "R16 write closed pipe returns EPIPE");
    CHECK(record.bytes() == 0, "R16 write closed pipe returns zero bytes");
    CHECK(record.resumed_on_pool(),
          "R16 write closed pipe resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R16 write closed pipe registry release"),
          "R16 write closed pipe releases registry entry");
    reactor.stop();
    pool.stop();
  }
  printf(
      "PASS: reactor_public_write_some_pipe_reader_close_epipe_no_sigpipe\n");

  // R16 invalid fd assignment: a descriptor state whose attach validation saw
  // EBADF completes the public operation asynchronously with EBADF.
  {
    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor invalid_fd;
    invalid_fd.assign(reactor, -1, ogi::async_fd_ownership::borrowed);
    CHECK(invalid_fd.validation_error() == EBADF,
          "R16 invalid assigned fd validates as EBADF");

    public_read_record record;
    m::byte buffer[1]{};
    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&invalid_fd, ogi::mutable_buffer{buffer, 1},
                                  &reactor, &pool, &env, &record);
    });

    CHECK(record.resumes.wait_for(1, "R16 invalid fd completion"),
          "R16 invalid fd resumed");
    CHECK(record.ec() == EBADF, "R16 invalid fd returns EBADF");
    CHECK(record.bytes() == 0, "R16 invalid fd returns zero bytes");
    CHECK(wait_reactor_active_fd_filter_count(reactor, 0,
                                              "R16 invalid fd registry count"),
          "R16 invalid fd never leaves registry entry");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_read_some_invalid_fd_assignment_ebadf\n");

  // R16 closed descriptor use detected at start: if an fd validated earlier is
  // externally closed before the reactor registration, kevent reports EBADF and
  // the operation completes with that errno rather than hanging.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R16 closed descriptor pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    CHECK(read_fd.supported(), "R16 closed descriptor initially supported");

    int closed_native = pipe.first.release();
    CHECK(::close(closed_native) == 0,
          "R16 closed descriptor raw close succeeds");

    public_read_record record;
    m::byte buffer[1]{};
    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&read_fd, ogi::mutable_buffer{buffer, 1},
                                  &reactor, &pool, &env, &record);
    });

    CHECK(record.resumes.wait_for(1, "R16 closed descriptor completion"),
          "R16 closed descriptor resumed");
    CHECK(record.ec() == EBADF, "R16 closed descriptor returns EBADF");
    CHECK(record.bytes() == 0, "R16 closed descriptor returns zero bytes");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R16 closed descriptor registry release"),
          "R16 closed descriptor releases registry entry");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_public_read_some_closed_descriptor_start_ebadf\n");

  // R17 cancel_read(): descriptor cancellation requests asynchronous
  // ECANCELED completion, does not close the fd, and close() succeeds only
  // after the awaiting coroutine has resumed and released its live count.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R17 cancel_read pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.release()};
    public_read_record record;
    m::byte buffer[8]{};

    CHECK(!read_fd.cancel_read(),
          "R17 cancel_read returns false with no pending read");

    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&read_fd, ogi::mutable_buffer{buffer, 8},
                                  &reactor, &pool, &env, &record);
    });

    CHECK(wait_read_pending_registered(read_fd, "R17 cancel_read registered"),
          "R17 cancel_read operation registered");
    CHECK(read_fd.cancel_read(), "R17 cancel_read requested cancellation");
    CHECK(record.resumes.wait_for(1, "R17 cancel_read completion"),
          "R17 cancel_read resumed");
    CHECK(record.ec() == ECANCELED, "R17 cancel_read returns ECANCELED");
    CHECK(record.bytes() == 0, "R17 cancel_read returns zero bytes");
    CHECK(record.resumed_on_pool(),
          "R17 cancel_read resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R17 cancel_read registry release"),
          "R17 cancel_read releases registry entry");
    char read_probe_out = 'r';
    CHECK(::write(pipe.second.get(), &read_probe_out, 1) == 1,
          "R17 cancel_read leaves native fd open for writes to peer");
    char read_probe_in = 0;
    CHECK(::read(read_fd.native_handle(), &read_probe_in, 1) == 1 &&
              read_probe_in == read_probe_out,
          "R17 cancel_read leaves native fd readable before close");
    CHECK(!read_fd.cancel_read(),
          "R17 cancel_read returns false after completion");

    read_fd.close();
    CHECK(read_fd.native_handle() == -1,
          "R17 cancel_read descriptor closes after resume");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_async_fd_cancel_read_then_close\n");

  // C3 backend lifecycle stress: hold the reactor thread after a real read is
  // registered, then let three external threads repeatedly publish
  // cancellation for the same operation.  kqueue must coalesce every adopted
  // reference, complete once, release the registry/live count, and drain all
  // command generations.
  {
    constexpr m::size_t publishers = 3;
#if defined(__SANITIZE_THREAD__)
    constexpr m::size_t iterations = 256;
#else
    constexpr m::size_t iterations = 2048;
#endif
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "C3 external cancel storm pipe created");
    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::byte buffer[1]{};
    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&read_fd, ogi::mutable_buffer{buffer, 1},
                                  &reactor, &pool, &env, &record);
    });
    CHECK(wait_read_pending_registered(read_fd, "C3 external storm registered"),
          "C3 external storm read registered");

    m::size_t blocker_started = 0;
    m::size_t blocker_release = 0;
    auto blocker = reactor_block_until(&blocker_started, &blocker_release);
    reactor.post(blocker.handle);
    CHECK(wait_until_at_least(&blocker_started, 1,
                              "C3 external storm reactor blocked"),
          "C3 external storm blocks reactor");

    external_cancel_storm_args args[publishers]{};
    pthread_t threads[publishers]{};
    for (m::size_t i = 0; i < publishers; ++i) {
      args[i].fd = &read_fd;
      args[i].iterations = iterations;
      CHECK(::pthread_create(&threads[i], nullptr, &external_cancel_read_storm,
                             &args[i]) == 0,
            "C3 external storm publisher create");
    }
    m::size_t requested = 0;
    m::size_t rejected = 0;
    for (m::size_t i = 0; i < publishers; ++i) {
      CHECK(::pthread_join(threads[i], nullptr) == 0,
            "C3 external storm publisher join");
      requested += args[i].requested;
      rejected += args[i].rejected;
    }
    CHECK(requested == publishers * iterations && rejected == 0,
          "C3 external storm publishes while operation pending");

    m::atomic_store(&blocker_release, m::size_t{1}, m::memory_order::release);
    CHECK(record.resumes.wait_for(1, "C3 external storm completion"),
          "C3 external storm completes");
    CHECK(record.ec() == ECANCELED && record.bytes() == 0,
          "C3 external storm returns one cancellation");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "C3 external storm registry release"),
          "C3 external storm releases registry");
    CHECK(
        wait_reactor_commands_empty(reactor, "C3 external storm command drain"),
        "C3 external storm drains command queue");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "C3 external storm releases live operation");
    ::usleep(20000);
    CHECK(record.resumes.load() == 1,
          "C3 external storm completes exactly once");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_external_cancel_storm_balances_operation\n");

  // R17 cancel_write(): a pending write-side operation on a full pipe can be
  // cancelled explicitly before the descriptor is closed.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R17 cancel_write pipe created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(pipe.second.get(), 'x', &filled,
                                    "R17 cancel_write fill pipe"),
          "R17 cancel_write filled pipe to EAGAIN");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.release()};
    public_read_record record;
    m::byte const payload[] = {m::byte{static_cast<unsigned char>('Y')}};

    CHECK(!write_fd.cancel_write(),
          "R17 cancel_write returns false with no pending write");

    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(&write_fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &reactor, &pool, &env, &record);
    });

    CHECK(
        wait_write_pending_registered(write_fd, "R17 cancel_write registered"),
        "R17 cancel_write operation registered");
    CHECK(write_fd.cancel_write(), "R17 cancel_write requested cancellation");
    CHECK(record.resumes.wait_for(1, "R17 cancel_write completion"),
          "R17 cancel_write resumed");
    CHECK(record.ec() == ECANCELED, "R17 cancel_write returns ECANCELED");
    CHECK(record.bytes() == 0, "R17 cancel_write returns zero bytes");
    CHECK(record.resumed_on_pool(),
          "R17 cancel_write resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R17 cancel_write registry release"),
          "R17 cancel_write releases registry entry");
    m::size_t drained_probe = 0;
    CHECK(drain_fd_exactly(pipe.first.get(), 1, &drained_probe,
                           "R17 cancel_write drain one byte"),
          "R17 cancel_write can drain peer after cancellation");
    char write_probe = 'w';
    CHECK(::write(write_fd.native_handle(), &write_probe, 1) == 1,
          "R17 cancel_write leaves native fd writable before close");
    CHECK(!write_fd.cancel_write(),
          "R17 cancel_write returns false after completion");

    write_fd.close();
    CHECK(write_fd.native_handle() == -1,
          "R17 cancel_write descriptor closes after resume");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_async_fd_cancel_write_then_close\n");

  // R17 cancel(): one descriptor may have independent read and write slots.
  // cancel() requests both, both continuations observe ECANCELED, and the
  // descriptor can be closed after both have resumed.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "R17 cancel both socketpair created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(sockets.first.get(), 'b', &filled,
                                    "R17 cancel both fill socket"),
          "R17 cancel both filled socket send buffer to EAGAIN");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor fd{reactor, sockets.first.release()};
    public_read_record read_record;
    public_read_record write_record;
    m::byte read_buffer[1]{};
    m::byte const payload[] = {m::byte{static_cast<unsigned char>('C')}};

    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&fd, ogi::mutable_buffer{read_buffer, 1},
                                  &reactor, &pool, &env, &read_record);
    });
    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(&fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &reactor, &pool, &env, &write_record);
    });

    CHECK(wait_read_pending_registered(fd, "R17 cancel both read registered"),
          "R17 cancel both read operation registered");
    CHECK(wait_write_pending_registered(fd, "R17 cancel both write registered"),
          "R17 cancel both write operation registered");
    CHECK(fd.cancel(), "R17 cancel both requested cancellation");

    CHECK(read_record.resumes.wait_for(1, "R17 cancel both read completion"),
          "R17 cancel both read resumed");
    CHECK(write_record.resumes.wait_for(1, "R17 cancel both write completion"),
          "R17 cancel both write resumed");
    CHECK(read_record.ec() == ECANCELED,
          "R17 cancel both read returns ECANCELED");
    CHECK(write_record.ec() == ECANCELED,
          "R17 cancel both write returns ECANCELED");
    CHECK(read_record.bytes() == 0, "R17 cancel both read returns zero bytes");
    CHECK(write_record.bytes() == 0,
          "R17 cancel both write returns zero bytes");
    CHECK(read_record.resumed_on_pool() && write_record.resumed_on_pool(),
          "R17 cancel both resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R17 cancel both registry release"),
          "R17 cancel both releases registry entries");
    CHECK(!fd.cancel(), "R17 cancel both returns false after completion");

    fd.close();
    CHECK(fd.native_handle() == -1,
          "R17 cancel both descriptor closes after both resumes");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_async_fd_cancel_both_then_close\n");

  // R17 readiness wait cancellation uses the same descriptor APIs as
  // read_some/write_some.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R17 cancel wait_readable pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.release()};
    public_wait_record record;

    ogi::spawn_detached(pool, env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &env, &record);
    });

    CHECK(wait_read_pending_registered(read_fd,
                                       "R17 cancel wait_readable registered"),
          "R17 cancel wait_readable operation registered");
    CHECK(read_fd.cancel_read(),
          "R17 cancel wait_readable requested cancellation");
    CHECK(record.resumes.wait_for(1, "R17 cancel wait_readable completion"),
          "R17 cancel wait_readable resumed");
    CHECK(record.ec() == ECANCELED,
          "R17 cancel wait_readable returns ECANCELED");
    CHECK(record.resumed_on_pool(),
          "R17 cancel wait_readable resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R17 cancel wait_readable registry release"),
          "R17 cancel wait_readable releases registry entry");

    read_fd.close();
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_async_fd_cancel_wait_readable_then_close\n");

  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R17 cancel wait_writable pipe created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(pipe.second.get(), 'v', &filled,
                                    "R17 cancel wait_writable fill pipe"),
          "R17 cancel wait_writable filled pipe to EAGAIN");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.release()};
    public_wait_record record;

    ogi::spawn_detached(pool, env, [&] {
      return run_public_wait_writable(&write_fd, &reactor, &pool, &env,
                                      &record);
    });

    CHECK(wait_write_pending_registered(write_fd,
                                        "R17 cancel wait_writable registered"),
          "R17 cancel wait_writable operation registered");
    CHECK(write_fd.cancel_write(),
          "R17 cancel wait_writable requested cancellation");
    CHECK(record.resumes.wait_for(1, "R17 cancel wait_writable completion"),
          "R17 cancel wait_writable resumed");
    CHECK(record.ec() == ECANCELED,
          "R17 cancel wait_writable returns ECANCELED");
    CHECK(record.resumed_on_pool(),
          "R17 cancel wait_writable resumed on compute executor");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R17 cancel wait_writable registry release"),
          "R17 cancel wait_writable releases registry entry");

    write_fd.close();
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_async_fd_cancel_wait_writable_then_close\n");

  // R17 await_suspend race: the descriptor slot is visible while setup is
  // paused, but cancel_read() must only defer the request.  No continuation may
  // run until setup is released and the operation publishes its start command.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R17 setup-race pipe created");
    int const read_native = pipe.first.get();

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.release()};
    public_wait_record record;
    m::detail::async_fd_setup_pause_hook hook;
    hook.fd = read_native;
    hook.filter = EVFILT_READ;
    m::atomic_store(&m::detail::async_fd_setup_pause_hook_ptr, &hook,
                    m::memory_order::release);

    ogi::spawn_detached(pool, env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &env, &record);
    });

    CHECK(wait_setup_pause_entered(hook, "R17 setup-race pause entered"),
          "R17 setup-race await_suspend reached published slot");
    CHECK(read_fd.cancel_read(),
          "R17 setup-race cancel_read accepted during await_suspend");
    ::usleep(20000);
    CHECK(record.resumes.load() == 0,
          "R17 setup-race did not resume while await_suspend paused");

    m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
    CHECK(record.resumes.wait_for(1, "R17 setup-race completion"),
          "R17 setup-race resumed after setup release");
    m::atomic_store(&m::detail::async_fd_setup_pause_hook_ptr,
                    static_cast<m::detail::async_fd_setup_pause_hook*>(nullptr),
                    m::memory_order::release);
    CHECK(record.ec() == ECANCELED,
          "R17 setup-race cancellation returns ECANCELED");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R17 setup-race registry release"),
          "R17 setup-race releases registry entry");

    read_fd.close();
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_async_fd_cancel_races_with_await_suspend\n");

  // R17 cancellation losing to readiness: cancel_read() can queue after kqueue
  // has produced an fd event, but readiness wins the race and the queued cancel
  // command becomes a no-op.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R17 cancel-loses pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.release()};
    public_wait_record record;

    ogi::spawn_detached(pool, env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &env, &record);
    });

    CHECK(wait_read_pending_registered(read_fd, "R17 cancel-loses registered"),
          "R17 cancel-loses operation registered");
    m::detail::io_reactor_event_pause_hook hook;
    hook.fd = read_fd.native_handle();
    hook.filter = EVFILT_READ;
    m::detail::io_reactor_test_access::set_event_pause_hook(reactor, &hook);

    char out = 'L';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "R17 cancel-loses write readiness byte");
    CHECK(wait_event_pause_entered(hook, "R17 cancel-loses event pause"),
          "R17 cancel-loses reactor paused on readiness event");
    CHECK(read_fd.cancel_read(),
          "R17 cancel-loses cancel_read requested while event paused");
    m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
    CHECK(wait_event_pause_exited(hook, "R17 cancel-loses event pause exited"),
          "R17 cancel-loses reactor left readiness pause");

    CHECK(record.resumes.wait_for(1, "R17 cancel-loses completion"),
          "R17 cancel-loses resumed");
    m::detail::io_reactor_test_access::set_event_pause_hook(reactor, nullptr);
    CHECK(record.ec() == 0, "R17 cancel-loses readiness wins with success");
    CHECK(record.resumes.load() == 1,
          "R17 cancel-loses posts exactly one continuation");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R17 cancel-loses registry release"),
          "R17 cancel-loses releases registry entry");
    char in = 0;
    CHECK(::read(read_fd.native_handle(), &in, 1) == 1 && in == out,
          "R17 cancel-loses wait_readable did not consume byte");

    read_fd.close();
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_async_fd_cancel_loses_to_readiness\n");

  // R18 duplicate read policy: a second read-side operation on the same
  // wrapper completes asynchronously with EALREADY/EBUSY and does not replace
  // the original pending kqueue udata.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R18 duplicate read pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.release()};
    public_read_record first_record;
    public_read_record second_record;
    m::byte first_buffer[1]{};
    m::byte second_buffer[1]{};

    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&read_fd,
                                  ogi::mutable_buffer{first_buffer, 1},
                                  &reactor, &pool, &env, &first_record);
    });

    CHECK(wait_read_pending_registered(read_fd,
                                       "R18 duplicate read first registered"),
          "R18 duplicate read first operation registered");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "R18 duplicate read initial registry"),
          "R18 duplicate read first operation reserved registry");

    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&read_fd,
                                  ogi::mutable_buffer{second_buffer, 1},
                                  &reactor, &pool, &env, &second_record);
    });

    CHECK(second_record.resumes.wait_for(1, "R18 duplicate read completion"),
          "R18 duplicate read second operation resumed");
    CHECK(duplicate_operation_errno(second_record.ec()),
          "R18 duplicate read returns EALREADY or EBUSY");
    CHECK(second_record.bytes() == 0, "R18 duplicate read returns zero bytes");
    CHECK(second_record.resumed_on_pool(),
          "R18 duplicate read resumes asynchronously on compute executor");
    CHECK(first_record.resumes.load() == 0,
          "R18 duplicate read leaves first operation pending");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "R18 duplicate read registry still first only"),
          "R18 duplicate read keeps first registry entry");

    CHECK(read_fd.cancel_read(),
          "R18 duplicate read cancels original read operation");
    CHECK(first_record.resumes.wait_for(1, "R18 duplicate read first cancel"),
          "R18 duplicate read first operation resumed after cancel");
    CHECK(first_record.ec() == ECANCELED,
          "R18 duplicate read first operation returns ECANCELED");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R18 duplicate read registry release"),
          "R18 duplicate read releases registry after first resume");

    read_fd.close();
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_duplicate_read_same_wrapper_ealready\n");

  // R18 duplicate write policy: same-direction write operations are rejected
  // per fd/filter while the first write-side operation remains pending.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R18 duplicate write pipe created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(pipe.second.get(), 'd', &filled,
                                    "R18 duplicate write fill pipe"),
          "R18 duplicate write filled pipe to EAGAIN");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.release()};
    public_read_record first_record;
    public_read_record second_record;
    m::byte const first_payload[] = {m::byte{static_cast<unsigned char>('A')}};
    m::byte const second_payload[] = {m::byte{static_cast<unsigned char>('B')}};

    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(
          &write_fd, ogi::const_buffer{first_payload, sizeof(first_payload)},
          &reactor, &pool, &env, &first_record);
    });

    CHECK(wait_write_pending_registered(write_fd,
                                        "R18 duplicate write first registered"),
          "R18 duplicate write first operation registered");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "R18 duplicate write initial registry"),
          "R18 duplicate write first operation reserved registry");

    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(
          &write_fd, ogi::const_buffer{second_payload, sizeof(second_payload)},
          &reactor, &pool, &env, &second_record);
    });

    CHECK(second_record.resumes.wait_for(1, "R18 duplicate write completion"),
          "R18 duplicate write second operation resumed");
    CHECK(duplicate_operation_errno(second_record.ec()),
          "R18 duplicate write returns EALREADY or EBUSY");
    CHECK(second_record.bytes() == 0, "R18 duplicate write returns zero bytes");
    CHECK(second_record.resumed_on_pool(),
          "R18 duplicate write resumes asynchronously on compute executor");
    CHECK(first_record.resumes.load() == 0,
          "R18 duplicate write leaves first operation pending");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "R18 duplicate write registry still first only"),
          "R18 duplicate write keeps first registry entry");

    CHECK(write_fd.cancel_write(),
          "R18 duplicate write cancels original write operation");
    CHECK(first_record.resumes.wait_for(1, "R18 duplicate write first cancel"),
          "R18 duplicate write first operation resumed after cancel");
    CHECK(first_record.ec() == ECANCELED,
          "R18 duplicate write first operation returns ECANCELED");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R18 duplicate write registry release"),
          "R18 duplicate write releases registry after first resume");

    write_fd.close();
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_duplicate_write_same_wrapper_ealready\n");

  // R18 duplicate wrappers: the active registry is keyed by native fd/filter
  // in the reactor, not by async_file_descriptor wrapper identity.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R18 duplicate wrappers pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor first_fd{reactor, pipe.first.get(),
                                        ogi::async_fd_ownership::borrowed};
    ogi::async_file_descriptor second_fd{reactor, pipe.first.get(),
                                         ogi::async_fd_ownership::borrowed};
    public_wait_record first_record;
    public_wait_record second_record;

    ogi::spawn_detached(pool, env, [&] {
      return run_public_wait_readable(&first_fd, &reactor, &pool, &env,
                                      &first_record);
    });

    CHECK(wait_read_pending_registered(
              first_fd, "R18 duplicate wrappers first registered"),
          "R18 duplicate wrappers first operation registered");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "R18 duplicate wrappers initial registry"),
          "R18 duplicate wrappers first operation reserved registry");

    ogi::spawn_detached(pool, env, [&] {
      return run_public_wait_readable(&second_fd, &reactor, &pool, &env,
                                      &second_record);
    });

    CHECK(second_record.resumes.wait_for(
              1, "R18 duplicate wrappers second completion"),
          "R18 duplicate wrappers second operation resumed");
    CHECK(duplicate_operation_errno(second_record.ec()),
          "R18 duplicate wrappers return EALREADY or EBUSY");
    CHECK(second_record.resumed_on_pool(),
          "R18 duplicate wrappers duplicate resumes on compute executor");
    CHECK(first_record.resumes.load() == 0,
          "R18 duplicate wrappers leave first operation pending");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "R18 duplicate wrappers registry still first only"),
          "R18 duplicate wrappers keep first registry entry");

    CHECK(first_fd.cancel_read(),
          "R18 duplicate wrappers cancel original read operation");
    CHECK(
        first_record.resumes.wait_for(1, "R18 duplicate wrappers first cancel"),
        "R18 duplicate wrappers first operation resumed after cancel");
    CHECK(first_record.ec() == ECANCELED,
          "R18 duplicate wrappers first operation returns ECANCELED");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R18 duplicate wrappers registry release"),
          "R18 duplicate wrappers release registry after first resume");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_duplicate_wrappers_same_native_fd_ealready\n");

  // R18 completed-but-not-resumed duplicate: completion cleanup may clear the
  // descriptor slot before user code runs, but the fd/filter registry remains
  // reserved until await_resume() releases it.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R18 completed-not-resumed pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env pool_env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                         stop.get_token(), nullptr};
    ogi::io_env reactor_env{ogi::executor_ref{reactor}, ogi::executor_ref{},
                            ogi::stop_token{}, nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.release()};
    public_wait_record first_record;
    public_wait_record second_record;
    m::size_t pool_block_started = 0;
    m::size_t pool_block_release = 0;

    auto blocker =
        reactor_block_until(&pool_block_started, &pool_block_release);
    pool.post(blocker.handle);
    CHECK(wait_until_at_least(&pool_block_started, 1,
                              "R18 completed-not-resumed pool blocker"),
          "R18 completed-not-resumed blocked compute executor");

    ogi::spawn_detached(reactor, pool_env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &pool_env,
                                      &first_record);
    });

    CHECK(wait_read_pending_registered(
              read_fd, "R18 completed-not-resumed first registered"),
          "R18 completed-not-resumed first operation registered");
    char out = 'H';
    CHECK(::write(pipe.second.get(), &out, 1) == 1,
          "R18 completed-not-resumed pipe write readiness byte");
    CHECK(wait_pending_slot_empty(
              read_fd, m::detail::io_operation_slot_key::read,
              "R18 completed-not-resumed descriptor slot cleared"),
          "R18 completed-not-resumed descriptor slot cleared by completion");
    CHECK(first_record.resumes.load() == 0,
          "R18 completed-not-resumed first continuation blocked on pool");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "R18 completed-not-resumed registry held"),
          "R18 completed-not-resumed keeps registry until await_resume");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 1,
          "R18 completed-not-resumed keeps descriptor live count held");

    ogi::spawn_detached(reactor, reactor_env, [&] {
      return run_public_wait_readable(&read_fd, &reactor, &pool, &reactor_env,
                                      &second_record);
    });

    CHECK(second_record.resumes.wait_for(
              1, "R18 completed-not-resumed duplicate completion"),
          "R18 completed-not-resumed duplicate resumed");
    CHECK(duplicate_operation_errno(second_record.ec()),
          "R18 completed-not-resumed duplicate returns EALREADY or EBUSY");
    CHECK(second_record.resumed_on_reactor(),
          "R18 completed-not-resumed duplicate used reactor internal target");
    CHECK(second_record.observed_tls_restored(),
          "R18 completed-not-resumed duplicate restored reactor io_env");
    CHECK(first_record.resumes.load() == 0,
          "R18 completed-not-resumed first continuation still blocked");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "R18 completed-not-resumed registry still held"),
          "R18 completed-not-resumed duplicate did not release first entry");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 1,
          "R18 completed-not-resumed duplicate leaves first live count held");

    m::atomic_store(&pool_block_release, m::size_t{1},
                    m::memory_order::release);
    CHECK(first_record.resumes.wait_for(
              1, "R18 completed-not-resumed first resume"),
          "R18 completed-not-resumed first continuation resumed");
    CHECK(first_record.ec() == 0,
          "R18 completed-not-resumed first operation returns success");
    CHECK(first_record.resumed_on_pool(),
          "R18 completed-not-resumed first operation resumes on pool");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R18 completed-not-resumed registry release"),
          "R18 completed-not-resumed releases registry after await_resume");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R18 completed-not-resumed releases live count after await_resume");

    char in = 0;
    CHECK(::read(read_fd.native_handle(), &in, 1) == 1 && in == out,
          "R18 completed-not-resumed wait_readable leaves byte readable");

    read_fd.close();
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_duplicate_completed_not_resumed_registry_held\n");

  // R18 opposite directions: one read and one write operation may be pending
  // simultaneously on the same native fd because EVFILT_READ and EVFILT_WRITE
  // are independent registry keys.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "R18 simultaneous read/write socketpair created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(sockets.first.get(), 's', &filled,
                                    "R18 simultaneous read/write fill"),
          "R18 simultaneous read/write filled send buffer to EAGAIN");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor fd{reactor, sockets.first.get(),
                                  ogi::async_fd_ownership::borrowed};
    public_read_record read_record;
    public_read_record write_record;
    m::byte read_buffer[1]{};
    m::byte const write_payload[] = {m::byte{static_cast<unsigned char>('O')}};

    ogi::spawn_detached(pool, env, [&] {
      return run_public_read_some(&fd, ogi::mutable_buffer{read_buffer, 1},
                                  &reactor, &pool, &env, &read_record);
    });
    ogi::spawn_detached(pool, env, [&] {
      return run_public_write_some(
          &fd, ogi::const_buffer{write_payload, sizeof(write_payload)},
          &reactor, &pool, &env, &write_record);
    });

    CHECK(wait_read_pending_registered(
              fd, "R18 simultaneous read/write read registered"),
          "R18 simultaneous read/write read operation registered");
    CHECK(wait_write_pending_registered(
              fd, "R18 simultaneous read/write write registered"),
          "R18 simultaneous read/write write operation registered");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 2, "R18 simultaneous read/write registry count"),
          "R18 simultaneous read/write holds read and write registry entries");

    char incoming = 'I';
    CHECK(::write(sockets.second.get(), &incoming, 1) == 1,
          "R18 simultaneous read/write peer writes read byte");

    bool saw_payload_before_wait = false;
    m::size_t drained_before_wait = 0;
    CHECK(drain_fd_until_would_block(
              sockets.second.get(), 'O', &saw_payload_before_wait,
              &drained_before_wait,
              "R18 simultaneous read/write drain peer receive buffer"),
          "R18 simultaneous read/write drained peer receive buffer");

    CHECK(read_record.resumes.wait_for(
              1, "R18 simultaneous read/write read completion"),
          "R18 simultaneous read/write read operation resumed");
    CHECK(write_record.resumes.wait_for(
              1, "R18 simultaneous read/write write completion"),
          "R18 simultaneous read/write write operation resumed");
    CHECK(read_record.ec() == 0 && read_record.bytes() == 1,
          "R18 simultaneous read/write read succeeds with one byte");
    CHECK(
        write_record.ec() == 0 && write_record.bytes() == sizeof(write_payload),
        "R18 simultaneous read/write write succeeds with byte count");
    CHECK(read_buffer[0] == m::byte{static_cast<unsigned char>('I')},
          "R18 simultaneous read/write read payload matches");
    CHECK(read_record.resumed_on_pool() && write_record.resumed_on_pool(),
          "R18 simultaneous read/write completions resume on compute pool");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R18 simultaneous read/write registry release"),
          "R18 simultaneous read/write releases both registry entries");

    bool saw_payload_after_wait = saw_payload_before_wait;
    if (!saw_payload_after_wait) {
      m::size_t drained_after_wait = 0;
      CHECK(drain_fd_until_would_block(
                sockets.second.get(), 'O', &saw_payload_after_wait,
                &drained_after_wait,
                "R18 simultaneous read/write drain write payload"),
            "R18 simultaneous read/write drained write payload");
    }
    CHECK(saw_payload_after_wait,
          "R18 simultaneous read/write payload reached peer");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_simultaneous_read_write_same_fd_independent\n");

  // Coroutine resume recorder helper.
  {
    ogi::thread_pool<> pool{1};
    ogi::test::with_owner_guard owner{pool};
    resume_record record;
    record.note_start();

    auto task = record_resume_on(pool, &record);
    ogi::test::resume_and_wait(task);

    CHECK(record.wait_for_resume("resume recorder"),
          "resume recorder observed resume");
    CHECK(record.observed_executor(), "resume recorder saw executor thread");
    CHECK(record.observed_executor_ref(),
          "resume recorder saw executor_ref thread");
    CHECK(record.changed_thread(), "resume recorder changed thread");
  }
  printf("PASS: reactor_helper_resume_recorder\n");

  // io_reactor executor skeleton: public posts run on the reactor thread.
  {
    static_assert(ogi::Executor<ogi::io_reactor>);
    ogi::io_reactor reactor;
    resume_record record;
    record.note_start();

    ogi::spawn_detached(reactor,
                        [&] { return record_resume_on(reactor, &record); });

    CHECK(record.wait_for_resume("io_reactor posted coroutine"),
          "io_reactor posted coroutine resumed");
    CHECK(record.observed_executor(),
          "io_reactor coroutine ran on reactor thread");
    CHECK(record.observed_executor_ref(),
          "io_reactor executor_ref saw reactor thread");
    CHECK(record.changed_thread(), "io_reactor coroutine changed thread");
    reactor.stop();
  }
  printf("PASS: reactor_executor_posted_coroutine\n");

  // io_reactor destroy queue: foreign enqueue wakes the reactor and drains.
  {
    ogi::io_reactor reactor;
    atomic_counter destroyed;
    destroy_probe_counter = &destroyed;

    auto probe = make_destroy_probe();
    reactor.enqueue_destroy(probe.release());

    CHECK(destroyed.wait_for(1, "io_reactor destroy queue"),
          "io_reactor destroy queue drained");
    destroy_probe_counter = nullptr;
    reactor.stop();
  }
  printf("PASS: reactor_executor_destroy_queue\n");

  // io_reactor synchronized stop: producers are joined before stop(), already
  // accepted work drains, stop() is idempotent, and try_post rejects after
  // stop.
  {
    constexpr m::size_t N = 128;
    ogi::io_reactor reactor;
    m::size_t counter = 0;
    m::size_t accepted = 0;
    m::size_t rejected = 0;
    reactor_producer_args args{&reactor, &counter, &accepted, &rejected, N};
    pthread_t producer{};
    CHECK(pthread_create(&producer, nullptr, &reactor_producer, &args) == 0,
          "io_reactor producer create");
    CHECK(pthread_join(producer, nullptr) == 0, "io_reactor producer join");
    CHECK(m::atomic_load(&accepted, m::memory_order::acquire) == N,
          "io_reactor producer accepted all");
    CHECK(m::atomic_load(&rejected, m::memory_order::acquire) == 0,
          "io_reactor producer rejected none");

    reactor.stop();
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == N,
          "io_reactor stop drains accepted work");
    reactor.stop();
    CHECK(!reactor.try_post(std::noop_coroutine()),
          "io_reactor try_post rejects after stop");
  }
  printf("PASS: reactor_executor_synchronized_stop\n");

  // io_reactor destruction uses the same serialized drain-stop contract when
  // external producers have been quiesced before the destructor runs.
  {
    constexpr m::size_t N = 128;
    m::size_t counter = 0;
    m::size_t accepted = 0;
    m::size_t rejected = 0;
    {
      ogi::io_reactor reactor;
      reactor_producer_args args{&reactor, &counter, &accepted, &rejected, N};
      pthread_t producer{};
      CHECK(pthread_create(&producer, nullptr, &reactor_producer, &args) == 0,
            "io_reactor destructor producer create");
      CHECK(pthread_join(producer, nullptr) == 0,
            "io_reactor destructor producer join");
      CHECK(m::atomic_load(&accepted, m::memory_order::acquire) == N,
            "io_reactor destructor producer accepted all");
      CHECK(m::atomic_load(&rejected, m::memory_order::acquire) == 0,
            "io_reactor destructor producer rejected none");
    }
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) == N,
          "io_reactor destructor drains accepted work");
  }
  printf("PASS: reactor_executor_destructor_quiesced_producers\n");

  CHECK(child_exits_by_signal(&child_io_reactor_post_after_stop,
                              "io_reactor post after stop"),
        "io_reactor post after stop traps");
  printf("PASS: reactor_executor_after_stop_death\n");

  // R20 surfaced options: default/legacy post capacity, small post capacity,
  // event batch size, debug pending limit, and an optional thread name are
  // accepted and observable.
  {
    constexpr m::size_t expected_default = m::size_t{64} << 20;
    ogi::io_reactor_options options;
    CHECK(options.post_queue_capacity == expected_default,
          "io_reactor options default post capacity");
    CHECK(ogi::io_reactor::default_post_queue_capacity == expected_default,
          "io_reactor default post capacity constant");
    CHECK(ogi::io_reactor::legacy_post_queue_capacity == (m::size_t{1} << 32),
          "io_reactor legacy post capacity constant");
    CHECK(ogi::io_reactor::legacy_queue_capacity ==
              ogi::io_reactor::legacy_post_queue_capacity,
          "io_reactor legacy queue capacity alias");
    CHECK(ogi::detail::max_executor_queue_capacity ==
              ogi::io_reactor::legacy_post_queue_capacity,
          "io_reactor max post capacity constant");

    ogi::io_reactor default_reactor;
    CHECK(default_reactor.post_queue_capacity() ==
              ogi::io_reactor::default_post_queue_capacity,
          "io_reactor default post capacity accessor");
    CHECK(default_reactor.queue_capacity() ==
              ogi::io_reactor::default_queue_capacity,
          "io_reactor default queue capacity alias accessor");
    CHECK(!default_reactor.speculative_io_enabled(),
          "io_reactor conservative speculative default");
    default_reactor.stop();
  }
  {
    ogi::io_reactor_options options;
    options.post_queue_capacity = ogi::io_reactor::legacy_post_queue_capacity;
    ogi::io_reactor reactor{options};
    CHECK(reactor.post_queue_capacity() ==
              ogi::io_reactor::legacy_post_queue_capacity,
          "io_reactor legacy post capacity option");
    CHECK(reactor.queue_capacity() == ogi::io_reactor::legacy_queue_capacity,
          "io_reactor legacy queue capacity alias option");
    reactor.stop();
  }
  {
    ogi::io_reactor_options options;
    options.post_queue_capacity =
        ogi::io_reactor::minimum_post_queue_capacity();
    options.event_batch_size = 1;
    options.debug_max_pending_operations = 3;
    options.thread_name = "ogi.r20";

    ogi::io_reactor reactor{options};
    CHECK(reactor.post_queue_capacity() == options.post_queue_capacity,
          "io_reactor post capacity accessor");
    CHECK(reactor.queue_capacity() == options.post_queue_capacity,
          "io_reactor queue capacity alias accessor");
    CHECK(reactor.event_batch_size() == options.event_batch_size,
          "io_reactor event batch size accessor");
    CHECK(reactor.debug_max_pending_operations() ==
              options.debug_max_pending_operations,
          "io_reactor debug max pending accessor");

    char observed_name[64]{};
    atomic_counter named;
    auto name_task =
        reactor_thread_name_coro(observed_name, sizeof(observed_name), &named);
    CHECK(reactor.try_post(name_task.handle),
          "io_reactor thread name probe posted");
    CHECK(named.wait_for(1, "io_reactor thread name probe"),
          "io_reactor thread name probe resumed");
    CHECK(::strcmp(observed_name, "ogi.r20") == 0,
          "io_reactor thread name option applied");
    reactor.stop();
  }
  printf("PASS: reactor_options_accessors_and_thread_name\n");

  // Phase 12 uses finite generation pools on kqueue too. Descriptor admission
  // is transactional, the sole operation slot reports typed pressure, and a
  // completed slot can be reused without disturbing registry ownership.
  {
    auto first_pipe = make_nonblocking_pipe();
    auto second_pipe = make_nonblocking_pipe();
    auto rejected_pipe = make_nonblocking_pipe();
    CHECK(first_pipe.valid() && second_pipe.valid() && rejected_pipe.valid(),
          "kqueue planned capacity pipes created");

    ogi::io_reactor_options options;
    options.post_queue_capacity =
        ogi::io_reactor::minimum_post_queue_capacity();
    options.event_batch_size = 1;
    options.descriptor_capacity = 2;
    options.operation_capacity = 1;
    ogi::io_reactor reactor{options};
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};

    auto read_fd = ogi::async_file_descriptor::try_adopt(
        reactor, first_pipe.first.release());
    auto write_fd = ogi::async_file_descriptor::try_adopt(
        reactor, second_pipe.second.release());
    CHECK(read_fd && write_fd, "kqueue exact descriptor capacity admitted");
    auto rejected = ogi::async_file_descriptor::try_adopt(
        reactor, rejected_pipe.first.get());
    CHECK(
        !rejected && rejected.error() == ogi::resource_errc::capacity_exhausted,
        "kqueue one-over descriptor admission typed");
    CHECK(::fcntl(rejected_pipe.first.get(), F_GETFD, 0) >= 0,
          "kqueue rejected owned descriptor remains caller-owned");
    auto original_read_fd = read_fd->native_handle();
    auto rejected_reset = read_fd->try_reset(reactor, rejected_pipe.first.get(),
                                             ogi::async_fd_ownership::owned);
    CHECK(
        !rejected_reset &&
            rejected_reset.error() == ogi::resource_errc::capacity_exhausted &&
            read_fd->native_handle() == original_read_fd,
        "kqueue transactional reset preserves incumbent at capacity");
    CHECK(::fcntl(rejected_pipe.first.get(), F_GETFD, 0) >= 0,
          "kqueue rejected reset preserves caller descriptor ownership");

    auto plan = reactor.resource_plan();
    CHECK(plan.event_records == 1 && plan.descriptor_states == 2 &&
              plan.operation_records == 1 &&
              plan.operation_record_bytes >=
                  sizeof(ogi::detail::native_io_operation_payload) &&
              plan.socket_operation_records == 1 &&
              plan.scatter_gather_vectors_per_operation ==
                  ogi::maximum_io_vectors_per_operation &&
              plan.socket_address_bytes_per_operation ==
                  sizeof(::sockaddr_storage) &&
              plan.duplicated_descriptors == 0 && plan.start_commands == 1 &&
              plan.cancellation_commands == 1 &&
              plan.backend_registry_entries == 1 &&
              plan.active_registry_slots == 2 &&
              plan.completion_records == 1,
          "kqueue reactor resource plan exposes derived capacities");
    auto descriptor = reactor.descriptor_pool_snapshot();
    CHECK(descriptor.current == 2 && descriptor.capacity == 2 &&
              descriptor.high_water == 2 && descriptor.rejections == 2,
          "kqueue descriptor pool exact and one-over snapshot");

    planned_wait_record first;
    planned_wait_record one_over;
    planned_wait_record reused;
    ogi::spawn_detached(pool, env, [&] {
      return run_planned_wait_readable(&*read_fd, &first);
    });
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 1, "kqueue planned first operation registered"),
          "kqueue exact operation capacity registered");
    auto operation = reactor.operation_pool_snapshot();
    auto registered = reactor.backend_registry_snapshot();
    CHECK(operation.current == 1 && operation.capacity == 1 &&
              operation.high_water == 1 && operation.rejections == 0 &&
              registered.current == 1 && registered.capacity == 1 &&
              registered.high_water == 1 && registered.rejections == 0,
          "kqueue operation and registry admissions occupied");

    ogi::spawn_detached(pool, env, [&] {
      return run_planned_wait_writable(&*write_fd, &one_over);
    });
    CHECK(one_over.resumes.wait_for(1, "kqueue planned operation rejection"),
          "kqueue one-over operation resumed");
    CHECK(one_over.ec() == EAGAIN &&
              one_over.resource() == ogi::resource_errc::capacity_exhausted &&
              one_over.resumes.load() == 1,
          "kqueue one-over operation result typed exactly once");
    operation = reactor.operation_pool_snapshot();
    CHECK(operation.current == 1 && operation.high_water == 1 &&
              operation.rejections == 1,
          "kqueue one-over preserves incumbent operation");

    char ready = 'k';
    CHECK(::write(first_pipe.second.get(), &ready, 1) == 1,
          "kqueue planned first operation made ready");
    CHECK(first.resumes.wait_for(1, "kqueue planned first completion"),
          "kqueue planned first operation completed");
    CHECK(first.ec() == 0 && first.resource() == ogi::resource_errc::none &&
              first.resumes.load() == 1,
          "kqueue planned first terminal result");

    ogi::spawn_detached(pool, env, [&] {
      return run_planned_wait_writable(&*write_fd, &reused);
    });
    CHECK(reused.resumes.wait_for(1, "kqueue planned reused completion"),
          "kqueue operation generation slot reused");
    CHECK(reused.ec() == 0 && reused.resource() == ogi::resource_errc::none &&
              reused.resumes.load() == 1,
          "kqueue reused operation terminal result");
    operation = reactor.operation_pool_snapshot();
    registered = reactor.backend_registry_snapshot();
    CHECK(operation.current == 0 && operation.capacity == 1 &&
              operation.high_water == 1 && operation.rejections == 1 &&
              registered.current == 0 && registered.high_water == 1 &&
              registered.rejections == 0,
          "kqueue operation and registry pools balanced");
    CHECK(reactor.duplicated_descriptor_snapshot() == ogi::resource_snapshot{},
          "kqueue needs no duplicated descriptor admissions");
    read_fd->reset();
    write_fd->reset();

    int blocking_raw[2] = {-1, -1};
    CHECK(::pipe(blocking_raw) == 0,
          "kqueue transactional validation pipe created");
    unique_fd blocking_read{blocking_raw[0]};
    unique_fd blocking_write{blocking_raw[1]};
    auto invalid_adoption = ogi::async_file_descriptor::try_adopt(
        reactor, blocking_read.get(), ogi::async_fd_ownership::owned);
    CHECK(!invalid_adoption &&
              invalid_adoption.error().resource ==
                  ogi::resource_errc::unsupported_resource &&
              invalid_adoption.error().system_error == EINVAL,
          "kqueue checked adoption reports native validation failure");
    CHECK(::fcntl(blocking_read.get(), F_GETFD, 0) >= 0,
          "kqueue failed validation returns descriptor ownership");

    descriptor = reactor.descriptor_pool_snapshot();
    CHECK(descriptor.current == 0 && descriptor.high_water == 2 &&
              descriptor.rejections == 2 && descriptor.failures == 1,
          "kqueue descriptor pool balanced");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_kqueue_planned_capacity_typed_reuse\n");

  // The exact caller-backed kqueue root supports repeated one-slot reuse after
  // a setup boundary. Coroutine-frame allocation is completed before the
  // measured interval; the operation/registration loop performs no global
  // allocation and leaves every admission counter balanced.
  {
#if defined(__SANITIZE_THREAD__)
    constexpr m::size_t iterations = 128;
#else
    constexpr m::size_t iterations = 512;
#endif
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "kqueue borrowed churn pipe created");

    ogi::io_reactor_options options;
    options.post_queue_capacity =
        ogi::io_reactor::minimum_post_queue_capacity();
    options.event_batch_size = 1;
    options.descriptor_capacity = 1;
    options.operation_capacity = 1;
    options.threads.stack_bytes = m::size_t{512} << 10;
    auto required = ogi::io_reactor::requirements(options);
    CHECK(required, "kqueue borrowed churn requirements");
    CHECK(required->external_kernel_admissions == 1,
          "kqueue borrowed churn registry admission planned");

    void* backing = nullptr;
    auto alignment = required->alignment < sizeof(void*) ? sizeof(void*)
                                                         : required->alignment;
    CHECK(::posix_memalign(&backing, alignment, required->backing_bytes) == 0,
          "kqueue borrowed churn backing allocated");
    {
      auto region = m::borrowed_region<ogi::io_reactor::storage_tag>::try_make(
          backing, required->backing_bytes, required->alignment,
          m::resource_provenance{0x1202});
      CHECK(region, "kqueue borrowed churn region made");
      auto prepared = ogi::io_reactor::try_prepare(*region, options);
      CHECK(prepared, "kqueue borrowed churn reactor prepared");
      CHECK(!prepared->uses_owned_backing(),
            "kqueue borrowed churn reactor keeps caller backing");
      auto write_fd = ogi::async_file_descriptor::try_borrowed(
          *prepared, pipe.second.get());
      CHECK(write_fd, "kqueue borrowed churn descriptor admitted");

      m::size_t blocker_started = 0;
      m::size_t blocker_release = 0;
      auto blocker = reactor_blocking_coro(&blocker_started, &blocker_release);
      prepared->post(blocker.handle);
      CHECK(wait_until_at_least(&blocker_started, 1,
                                "kqueue borrowed churn reactor blocked"),
            "kqueue borrowed churn blocks reactor before task creation");

      ogi::stop_source stop;
      ogi::io_env env{ogi::executor_ref{*prepared},
                      ogi::executor_ref{*prepared}, stop.get_token(), nullptr};
      planned_churn_record record;
      ogi::spawn_detached(*prepared, env, [&] {
        return run_planned_wait_writable_churn(&*write_fd, iterations, &record);
      });
      auto allocation_after_admission =
          freebsd_global_allocation_snapshot::take();
      m::atomic_store(&blocker_release, m::size_t{1}, m::memory_order::release);
      CHECK(record.done.wait_for(1, "kqueue borrowed operation churn"),
            "kqueue borrowed operation churn completed");
      CHECK(record.ec == 0 && record.resource == ogi::resource_errc::none &&
                record.completions.load() == iterations,
            "kqueue borrowed operation churn completes exactly once each");

      auto operation = prepared->operation_pool_snapshot();
      auto registered = prepared->backend_registry_snapshot();
      CHECK(operation.current == 0 && operation.capacity == 1 &&
                operation.high_water == 1 && operation.rejections == 0 &&
                registered.current == 0 && registered.capacity == 1 &&
                registered.high_water == 1 && registered.rejections == 0,
            "kqueue borrowed operation admissions remain finite and balanced");
      auto descriptor = prepared->descriptor_pool_snapshot();
      CHECK(descriptor.current == 1 && descriptor.capacity == 1 &&
                descriptor.high_water == 1 && descriptor.rejections == 0,
            "kqueue borrowed descriptor retained through churn");
      write_fd->reset();
      descriptor = prepared->descriptor_pool_snapshot();
      CHECK(descriptor.current == 0 && descriptor.high_water == 1,
            "kqueue borrowed descriptor release balanced");
      auto allocation_after_churn = freebsd_global_allocation_snapshot::take();
      CHECK(allocation_after_churn.allocations ==
                allocation_after_admission.allocations,
            "kqueue borrowed churn performs no global allocation");
      prepared->stop();
    }
    ::free(backing);
  }
  printf("PASS: reactor_kqueue_borrowed_long_churn_no_growth\n");

  // R20 small-capacity public post queue: when the single reactor thread is
  // blocked, a one-page public queue rejects an extra post, then normal stop()
  // still drains every accepted handle after the blocker is released.
  {
    ogi::io_reactor_options options;
    options.post_queue_capacity =
        ogi::io_reactor::minimum_post_queue_capacity();
    ogi::io_reactor reactor{options};

    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    m::size_t ran = 0;
    auto blocker = reactor_blocking_coro(&blocker_started, &unblock);
    CHECK(reactor.try_post(blocker.handle),
          "io_reactor small-capacity blocker accepted");
    CHECK(wait_until_at_least(&blocker_started, 1,
                              "io_reactor small-capacity blocker"),
          "io_reactor small-capacity blocker started");

    m::size_t accepted = 0;
    bool rejected = false;
    constexpr m::size_t max_fill_attempts = 1u << 20;
    for (m::size_t i = 0; i < max_fill_attempts; ++i) {
      auto c = reactor_increment_coro(&ran);
      if (reactor.try_post(c.handle)) {
        ++accepted;
      } else {
        c.handle.destroy();
        rejected = true;
        break;
      }
    }

    CHECK(rejected, "io_reactor small public post queue rejects extra handle");
    CHECK(accepted > 0, "io_reactor small public post queue accepted handles");
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    reactor.stop();
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == accepted,
          "io_reactor small-capacity stop drains accepted posts");
  }
  printf("PASS: reactor_small_capacity_post_rejection_and_stop\n");

  // One outstanding EVFILT_USER trigger covers an external publication burst.
  // Holding the reactor makes the count deterministic and verifies that every
  // accepted post is observed after the single coalesced notification.
  {
    ogi::io_reactor reactor;
    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    m::size_t completed = 0;
    auto blocker = reactor_blocking_coro(&blocker_started, &unblock);
    reactor.post(blocker.handle);
    CHECK(wait_until_at_least(&blocker_started, 1,
                              "kqueue wake burst blocker"),
          "kqueue wake burst reactor blocked");

    m::detail::reset_reactor_test_metrics();
    for (m::size_t i = 0; i < 64; ++i) {
      auto task = reactor_increment_coro(&completed);
      reactor.post(task.handle);
    }
    auto published = m::detail::read_reactor_test_metrics();
    CHECK(published.wake_requests == 64 && published.wake_syscalls <= 1,
          "kqueue wake burst covered by at most one syscall");
    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    CHECK(wait_until_at_least(&completed, 64, "kqueue wake burst completion"),
          "kqueue wake burst loses no work");
    reactor.stop();
  }
  printf("PASS: reactor_kqueue_wake_burst_coalescing\n");

  // R20 reactor-targeted completions use the internal ready list.  The public
  // post queue is filled to rejection while the reactor is paused on the last
  // handle of a drain budget.  A synthetic reactor-targeted completion is then
  // published through the command queue; if delivery used public post(), it
  // would hit the full queue, but the internal ready lane completes normally.
  {
    ogi::io_reactor_options options;
    options.post_queue_capacity =
        ogi::io_reactor::minimum_post_queue_capacity();
    options.event_batch_size = 1;
    ogi::io_reactor reactor{options};

    m::size_t setup_noops = 0;
    m::size_t blocker_started = 0;
    m::size_t unblock = 0;
    auto setup = reactor_budget_blocker_setup(&reactor, &setup_noops,
                                              &blocker_started, &unblock);
    CHECK(reactor.try_post(setup.handle),
          "io_reactor internal-ready full-queue setup posted");
    CHECK(wait_until_at_least(&blocker_started, 1,
                              "io_reactor internal-ready blocker"),
          "io_reactor internal-ready blocker started");
    CHECK(m::atomic_load(&setup_noops, m::memory_order::acquire) ==
              m::detail::io_reactor_test_access::post_drain_budget() - 2,
          "io_reactor internal-ready setup reached drain-budget blocker");

    m::size_t filler_ran = 0;
    m::size_t filler_accepted = 0;
    bool rejected = false;
    constexpr m::size_t max_fill_attempts = 1u << 20;
    for (m::size_t i = 0; i < max_fill_attempts; ++i) {
      auto c = reactor_increment_coro(&filler_ran);
      if (reactor.try_post(c.handle)) {
        ++filler_accepted;
      } else {
        c.handle.destroy();
        rejected = true;
        break;
      }
    }
    CHECK(rejected, "io_reactor internal-ready test filled public post queue");
    CHECK(filler_accepted > 0,
          "io_reactor internal-ready test accepted filler posts");

    synthetic_command_record record;
    auto task = run_synthetic_command(
        reactor, nullptr, synthetic_command_mode::start, true, &record);
    task.start();
    CHECK(wait_reactor_commands_non_empty(
              reactor, "io_reactor internal-ready command queued"),
          "io_reactor internal-ready command queued while public queue full");

    m::atomic_store(&unblock, m::size_t{1}, m::memory_order::release);
    CHECK(
        record.resumes.wait_for(1, "io_reactor internal-ready self completion"),
        "io_reactor internal-ready self completion resumed");
    CHECK(record.ec() == 0,
          "io_reactor internal-ready self completion succeeded");
    CHECK(record.resumed_on_reactor(),
          "io_reactor internal-ready self completion ran on reactor");
    CHECK(record.destroyed.wait_for(1, "io_reactor internal-ready op destroy"),
          "io_reactor internal-ready operation destroyed");

    reactor.stop();
    CHECK(m::atomic_load(&filler_ran, m::memory_order::acquire) ==
              filler_accepted,
          "io_reactor internal-ready stop drains filler posts");
  }
  printf("PASS: reactor_internal_ready_completion_not_public_post_limited\n");

  // R21 when_any composition: a CPU/test child wins while a reactor
  // read_some() is pending.  The winner's internal stop_source must bridge to
  // the losing I/O child's effective token, cancel the reactor operation, and
  // let when_any resume only after the loser has completed exactly once.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R21 read-vs-timer pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{2};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    r21_when_any_record record;

    ogi::spawn_detached(pool, env, [&] {
      return r21_when_any_read_vs_timer(&read_fd, &pool, &env, &record);
    });

    bool completed = record.parent_resumes.wait_for(
        1, "R21 when_any read-vs-timer parent completion");
    if (!completed) {
      (void)read_fd.cancel_read();
      (void)record.parent_resumes.wait_for(
          1, "R21 when_any read-vs-timer cleanup completion");
    }
    CHECK(completed, "R21 when_any read-vs-timer completed");
    CHECK(record.winner_index() == 1,
          "R21 when_any read-vs-timer CPU child wins");
    CHECK(record.winner_ec() == 0 && record.winner_value() == 2101,
          "R21 when_any read-vs-timer winner value");
    CHECK(record.timer_saw_pending(),
          "R21 when_any read-vs-timer observed losing read pending");
    CHECK(record.first.completions.load() == 1,
          "R21 when_any read-vs-timer losing read completed once");
    CHECK(record.first.ec() == ECANCELED,
          "R21 when_any read-vs-timer losing read cancelled");
    CHECK(record.first.stored_value() == 0,
          "R21 when_any read-vs-timer losing read zero bytes");
    CHECK(record.timer.completions.load() == 1,
          "R21 when_any read-vs-timer timer completed once");
    CHECK(record.parent_resumed_on_pool(),
          "R21 when_any read-vs-timer parent resumed on compute pool");
    CHECK(record.observed_tls_restored(),
          "R21 when_any read-vs-timer restored io_env TLS");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R21 read-vs-timer registry release"),
          "R21 when_any read-vs-timer releases registry");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R21 when_any read-vs-timer releases live operation count");
    CHECK(
        wait_reactor_commands_empty(reactor, "R21 read-vs-timer command drain"),
        "R21 when_any read-vs-timer command queues drain");
    ::usleep(20000);
    CHECK(record.first.completions.load() == 1,
          "R21 when_any read-vs-timer no second losing read completion");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_when_any_read_some_loser_cancelled_by_timer\n");

  // R21 when_any over two independent reactor waits: readiness on the first
  // descriptor wins and cancels the second descriptor through the same
  // parent-token bridge.  Both operation completions are observed exactly
  // once, and the two fd/filter registry entries are released.
  {
    auto first_pipe = make_nonblocking_pipe();
    auto second_pipe = make_nonblocking_pipe();
    CHECK(first_pipe.valid() && second_pipe.valid(),
          "R21 two-waits pipes created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{2};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor first_fd{reactor, first_pipe.first.get(),
                                        ogi::async_fd_ownership::borrowed};
    ogi::async_file_descriptor second_fd{reactor, second_pipe.first.get(),
                                         ogi::async_fd_ownership::borrowed};
    r21_when_any_record record;

    ogi::spawn_detached(pool, env, [&] {
      return r21_when_any_two_waits(&first_fd, &second_fd, &pool, &env,
                                    &record);
    });

    bool first_registered = wait_read_pending_registered(
        first_fd, "R21 two-waits first registered");
    bool second_registered = wait_read_pending_registered(
        second_fd, "R21 two-waits second registered");
    if (!first_registered || !second_registered) {
      (void)first_fd.cancel_read();
      (void)second_fd.cancel_read();
      (void)record.parent_resumes.wait_for(
          1, "R21 two-waits registration cleanup");
    }
    CHECK(first_registered, "R21 two-waits first operation registered");
    CHECK(second_registered, "R21 two-waits second operation registered");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 2, "R21 two-waits active registry count"),
          "R21 two-waits registered both fd/filter entries");

    char out = '2';
    CHECK(::write(first_pipe.second.get(), &out, 1) == 1,
          "R21 two-waits first pipe write readiness byte");

    bool completed =
        record.parent_resumes.wait_for(1, "R21 two-waits parent completion");
    if (!completed) {
      (void)first_fd.cancel_read();
      (void)second_fd.cancel_read();
      (void)record.parent_resumes.wait_for(1,
                                           "R21 two-waits cleanup completion");
    }
    CHECK(completed, "R21 two-waits when_any completed");
    CHECK(record.winner_index() == 0, "R21 two-waits first wait wins");
    CHECK(record.winner_ec() == 0 && record.winner_value() == 2102,
          "R21 two-waits winner result");
    CHECK(record.first.completions.load() == 1 && record.first.ec() == 0,
          "R21 two-waits winning wait completed once successfully");
    CHECK(record.second.completions.load() == 1 &&
              record.second.ec() == ECANCELED,
          "R21 two-waits losing wait cancelled once");
    CHECK(record.parent_resumed_on_pool(),
          "R21 two-waits parent resumed on compute pool");
    CHECK(record.observed_tls_restored(), "R21 two-waits restored io_env TLS");
    CHECK(wait_reactor_active_fd_filter_count(reactor, 0,
                                              "R21 two-waits registry release"),
          "R21 two-waits releases both registry entries");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R21 two-waits releases live operation counts");
    char in = 0;
    CHECK(::read(first_pipe.first.get(), &in, 1) == 1 && in == out,
          "R21 two-waits winning wait leaves byte readable");
    ::usleep(20000);
    CHECK(record.first.completions.load() == 1 &&
              record.second.completions.load() == 1,
          "R21 two-waits no duplicate I/O completions");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_when_any_two_reactor_waits_loser_cancelled\n");

  // R21 when_any parent-token bridge with real reactor operations: the parent
  // stop_source is requested while both child waits are still pending, before
  // either child can win through readiness.  The phase-24 bridge must cancel
  // both reactor operations through the children' effective stop tokens.
  {
    auto first_pipe = make_nonblocking_pipe();
    auto second_pipe = make_nonblocking_pipe();
    CHECK(first_pipe.valid() && second_pipe.valid(),
          "R21 parent-cancel when_any pipes created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{2};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor first_fd{reactor, first_pipe.first.get(),
                                        ogi::async_fd_ownership::borrowed};
    ogi::async_file_descriptor second_fd{reactor, second_pipe.first.get(),
                                         ogi::async_fd_ownership::borrowed};
    r21_when_any_record record;

    ogi::spawn_detached(pool, env, [&] {
      return r21_when_any_two_waits(&first_fd, &second_fd, &pool, &env,
                                    &record);
    });

    bool first_registered = wait_read_pending_registered(
        first_fd, "R21 parent-cancel when_any first registered");
    bool second_registered = wait_read_pending_registered(
        second_fd, "R21 parent-cancel when_any second registered");
    if (!first_registered || !second_registered) {
      (void)first_fd.cancel_read();
      (void)second_fd.cancel_read();
      (void)record.parent_resumes.wait_for(
          1, "R21 parent-cancel when_any registration cleanup");
    }
    CHECK(first_registered,
          "R21 parent-cancel when_any first operation registered");
    CHECK(second_registered,
          "R21 parent-cancel when_any second operation registered");
    CHECK(record.parent_resumes.load() == 0,
          "R21 parent-cancel when_any parent pending before stop");
    CHECK(record.first.completions.load() == 0 &&
              record.second.completions.load() == 0,
          "R21 parent-cancel when_any children pending before stop");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 2, "R21 parent-cancel when_any active registry count"),
          "R21 parent-cancel when_any registered both fd/filter entries");

    CHECK(stop.request_stop(),
          "R21 parent-cancel when_any request parent stop");
    bool completed = record.parent_resumes.wait_for(
        1, "R21 parent-cancel when_any parent completion");
    if (!completed) {
      (void)first_fd.cancel_read();
      (void)second_fd.cancel_read();
      (void)record.parent_resumes.wait_for(
          1, "R21 parent-cancel when_any cleanup completion");
    }
    CHECK(completed, "R21 parent-cancel when_any completed");
    auto const winner = record.winner_index();
    CHECK(winner == 0 || winner == 1,
          "R21 parent-cancel when_any winner index is valid");
    CHECK(record.winner_ec() == ECANCELED,
          "R21 parent-cancel when_any winner reports ECANCELED");
    CHECK(record.winner_value() == 0,
          "R21 parent-cancel when_any winner value is zero");
    CHECK(
        record.first.completions.load() == 1 && record.first.ec() == ECANCELED,
        "R21 parent-cancel when_any first child cancelled once");
    CHECK(record.second.completions.load() == 1 &&
              record.second.ec() == ECANCELED,
          "R21 parent-cancel when_any second child cancelled once");
    CHECK(record.parent_resumed_on_pool(),
          "R21 parent-cancel when_any parent resumed on compute pool");
    CHECK(record.observed_tls_restored(),
          "R21 parent-cancel when_any restored io_env TLS");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R21 parent-cancel when_any registry release"),
          "R21 parent-cancel when_any releases both registry entries");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R21 parent-cancel when_any releases live operation counts");
    CHECK(wait_reactor_commands_empty(
              reactor, "R21 parent-cancel when_any command drain"),
          "R21 parent-cancel when_any command queues drain");
    ::usleep(20000);
    CHECK(record.first.completions.load() == 1 &&
              record.second.completions.load() == 1,
          "R21 parent-cancel when_any no duplicate I/O completions");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_when_any_parent_cancel_two_pending_waits\n");

  // R21 direct parent cancellation: requesting the io_env parent token while
  // an io_trait task is suspended in a reactor read_some() cancels the pending
  // operation and the task exits cleanly with no live operation left behind.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R21 parent-cancel pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    r21_when_any_record record;

    ogi::spawn_detached(pool, env, [&] {
      return r21_parent_cancel_read_task(&read_fd, &pool, &env, &record);
    });

    bool registered = wait_read_pending_registered(
        read_fd, "R21 parent-cancel read registered");
    if (!registered) {
      (void)read_fd.cancel_read();
      (void)record.parent_resumes.wait_for(
          1, "R21 parent-cancel registration cleanup");
    }
    CHECK(registered, "R21 parent-cancel read operation registered");

    CHECK(stop.request_stop(), "R21 parent-cancel request_stop");
    bool completed =
        record.parent_resumes.wait_for(1, "R21 parent-cancel task completion");
    if (!completed) {
      (void)read_fd.cancel_read();
      (void)record.parent_resumes.wait_for(
          1, "R21 parent-cancel cleanup completion");
    }
    CHECK(completed, "R21 parent-cancel task completed");
    CHECK(record.first.completions.load() == 1,
          "R21 parent-cancel read completed once");
    CHECK(record.first.ec() == ECANCELED,
          "R21 parent-cancel read returns ECANCELED");
    CHECK(record.winner_ec() == ECANCELED,
          "R21 parent-cancel parent records ECANCELED");
    CHECK(record.parent_resumed_on_pool(),
          "R21 parent-cancel task resumed on compute pool");
    CHECK(record.observed_tls_restored(),
          "R21 parent-cancel restored io_env TLS");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R21 parent-cancel registry release"),
          "R21 parent-cancel releases registry entry");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R21 parent-cancel releases live operation count");
    ::usleep(20000);
    CHECK(record.first.completions.load() == 1,
          "R21 parent-cancel no duplicate I/O completion");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_parent_cancel_io_trait_task_cancels_read_some\n");

  // C7 destroy-time task cancellation: an owning task suspended in a reactor
  // read_some() has no external stop request.  Destroying the task while the
  // reactor and compute executor are still accepting must request the
  // promise-local source, cancel the descriptor operation with ECANCELED, join
  // final_suspend, and enqueue/drain frame destruction exactly once.  Run this
  // one in a subprocess so a regression cannot hang the whole suite in the
  // destroy-thread join path.
  CHECK(child_returns_success_with_timeout(&run_c7_destroy_time_io_cancel,
                                           "C7 destroy-time I/O cancel"),
        "C7 destroy-time subprocess completed");
  printf("PASS: reactor_task_destroy_cancels_pending_read_some\n");

  // C7 shutdown order: explicit task-owned cancellation/join happens before
  // stopping the reactor or compute executor.  This documents that stopping
  // the reactor first is not a supported bounded-latency task destruction
  // path; live tasks must be cancelled and joined while I/O cancellation
  // commands and completion posts can still make progress.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "C7 shutdown-order task pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source env_stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    env_stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    public_read_record record;
    m::size_t destroyed = 0;

    {
      ogi::test::task_completion done;
      auto task = [&] {
        ogi::test::with_owner_guard owner{pool};
        ogi::scoped_io_env scoped{env};
        return c7_read_some_counted_task(&read_fd, &reactor, &pool, &env,
                                         &record, &destroyed);
      }();
      done.arm(task);
      {
        ogi::scoped_io_env scoped{env};
        task.handle().resume();
      }

      bool registered = wait_read_pending_registered(
          read_fd, "C7 shutdown-order read_some registered");
      if (!registered) {
        (void)task.request_cancel();
        (void)read_fd.cancel_read();
        (void)record.resumes.wait_for(1,
                                      "C7 shutdown-order registration cleanup");
      }
      CHECK(registered, "C7 shutdown-order read_some operation registered");
      CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 1,
            "C7 shutdown-order live operation counted before cancel");

      CHECK(task.request_cancel(),
            "C7 shutdown-order request task-owned cancellation");
      bool completed = record.resumes.wait_for(
          1, "C7 shutdown-order cancellation completion");
      if (!completed) {
        (void)read_fd.cancel_read();
        (void)record.resumes.wait_for(
            1, "C7 shutdown-order descriptor-cancel cleanup");
      }
      CHECK(completed,
            "C7 shutdown-order task cancellation completed before stop");
      CHECK(record.ec() == ECANCELED,
            "C7 shutdown-order read_some returns ECANCELED");
      CHECK(record.resumed_on_pool(),
            "C7 shutdown-order continuation resumed on compute executor");
      CHECK(record.observed_tls_restored(),
            "C7 shutdown-order restored io_env TLS");
    }

    CHECK(wait_until_at_least(&destroyed, 1,
                              "C7 shutdown-order frame destruction"),
          "C7 shutdown-order frame destruction drained before stop");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "C7 shutdown-order frame destroyed exactly once before stop");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "C7 shutdown-order registry release"),
          "C7 shutdown-order releases fd/filter registry before stop");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "C7 shutdown-order no live operations before reactor stop");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_task_cancel_join_before_reactor_stop\n");

  // R22 descriptor churn and fd reuse: repeatedly create fresh pipe/socketpair
  // descriptors, register a read-side wait, attempt a duplicate wrapper on the
  // same native fd, complete or cancel the original operation, then close the
  // descriptors.  The next iteration intentionally gives the OS a chance to
  // reuse the same fd number; before signalling the new descriptor, a reactor
  // and single-worker compute-pool roundtrip asserts that no stale udata from
  // the old operation resumed the new coroutine.  read_some and write_some
  // churn below add syscall coverage, including a forced read_some EAGAIN
  // re-arm path.
  {
#if defined(__SANITIZE_THREAD__)
    constexpr m::size_t iterations = 12;
    constexpr m::size_t syscall_iterations = 6;
#else
    constexpr m::size_t iterations = 48;
    constexpr m::size_t syscall_iterations = 24;
#endif

    ogi::io_reactor reactor;
    // Keep the compute executor single-worker so the posted sentinel in
    // r22_reactor_and_pool_roundtrip is a real FIFO drain barrier for any
    // stale continuation posted before it.
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};

    int completion_previous_fd = -1;
    m::size_t completion_reuse_hits = 0;
    bool completion_ok = true;
    for (m::size_t i = 0; i < iterations; ++i) {
      if (!r22_completion_churn_once(reactor, pool, env, i,
                                     &completion_previous_fd,
                                     &completion_reuse_hits)) {
        completion_ok = false;
        break;
      }
    }
    CHECK(completion_ok, "R22 completion churn iterations passed");
    CHECK(completion_reuse_hits != 0,
          "R22 completion churn observed native fd reuse");
    CHECK(wait_reactor_commands_empty(reactor,
                                      "R22 completion churn command drain"),
          "R22 completion churn command queues drain");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R22 completion churn final registry empty"),
          "R22 completion churn leaves registry empty");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R22 completion churn leaves no live operations");

    int cancellation_previous_fd = -1;
    m::size_t cancellation_reuse_hits = 0;
    bool cancellation_ok = true;
    for (m::size_t i = 0; i < iterations; ++i) {
      if (!r22_cancellation_churn_once(reactor, pool, env, i,
                                       &cancellation_previous_fd,
                                       &cancellation_reuse_hits)) {
        cancellation_ok = false;
        break;
      }
    }
    CHECK(cancellation_ok, "R22 cancellation churn iterations passed");
    CHECK(cancellation_reuse_hits != 0,
          "R22 cancellation churn observed native fd reuse");
    CHECK(wait_reactor_commands_empty(reactor,
                                      "R22 cancellation churn command drain"),
          "R22 cancellation churn command queues drain");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R22 cancellation churn final registry empty"),
          "R22 cancellation churn leaves registry empty");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R22 cancellation churn leaves no live operations");

    int read_some_previous_fd = -1;
    m::size_t read_some_reuse_hits = 0;
    bool read_some_ok = true;
    for (m::size_t i = 0; i < syscall_iterations; ++i) {
      if (!r22_read_some_rearm_churn_once(reactor, pool, env, i,
                                          &read_some_previous_fd,
                                          &read_some_reuse_hits)) {
        read_some_ok = false;
        break;
      }
    }
    CHECK(read_some_ok, "R22 read_some rearm churn iterations passed");
    CHECK(read_some_reuse_hits != 0,
          "R22 read_some rearm churn observed native fd reuse");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R22 read_some rearm final registry empty"),
          "R22 read_some rearm churn leaves registry empty");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R22 read_some rearm churn leaves no live operations");

    int write_some_previous_fd = -1;
    m::size_t write_some_reuse_hits = 0;
    bool write_some_ok = true;
    for (m::size_t i = 0; i < syscall_iterations; ++i) {
      if (!r22_write_some_churn_once(reactor, pool, env, i,
                                     &write_some_previous_fd,
                                     &write_some_reuse_hits)) {
        write_some_ok = false;
        break;
      }
    }
    CHECK(write_some_ok, "R22 write_some churn iterations passed");
    CHECK(write_some_reuse_hits != 0,
          "R22 write_some churn observed native fd reuse");
    CHECK(wait_reactor_active_fd_filter_count(
              reactor, 0, "R22 write_some final registry empty"),
          "R22 write_some churn leaves registry empty");
    CHECK(m::detail::io_reactor_test_access::live_io_operations(reactor) == 0,
          "R22 write_some churn leaves no live operations");

    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_descriptor_churn_fd_reuse_duplicate_wrappers\n");

  // R23 shutdown order with an external completion target: the compute
  // executor referenced by io_env.compute_executor is non-owning and must stay
  // alive/accepting until the pending reactor operation is cancelled and its
  // continuation has resumed.  Only then is the descriptor closed, followed by
  // the reactor and finally the compute executor.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "R23 shutdown-order pipe created");

    ogi::thread_pool<> pool{1};
    ogi::io_reactor reactor;
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    using reactor_access = m::detail::io_reactor_test_access;
    public_wait_record record;

    {
      ogi::async_file_descriptor read_fd{reactor, pipe.first.release()};
      ogi::spawn_detached(pool, env, [&] {
        return run_public_wait_readable(&read_fd, &reactor, &pool, &env,
                                        &record);
      });

      bool registered = wait_read_pending_registered(
          read_fd, "R23 shutdown-order wait registered");
      if (!registered) {
        (void)stop.request_stop();
        (void)read_fd.cancel_read();
        (void)record.resumes.wait_for(
            1, "R23 shutdown-order registration cleanup");
      }
      CHECK(registered, "R23 shutdown-order operation registered");
      CHECK(reactor_access::live_io_operations(reactor) == 1,
            "R23 shutdown-order live operation counted");
      auto external_live =
          reactor_access::live_external_completion_io_operations(reactor);
      CHECK(external_live == 1,
            "R23 shutdown-order external completion operation counted");

      CHECK(stop.request_stop(), "R23 shutdown-order request task stop");
      bool completed = record.resumes.wait_for(
          1, "R23 shutdown-order cancellation completion");
      if (!completed) {
        (void)read_fd.cancel_read();
        (void)record.resumes.wait_for(
            1, "R23 shutdown-order descriptor-cancel cleanup");
      }
      CHECK(completed, "R23 shutdown-order task observed cancellation");
      CHECK(record.ec() == ECANCELED,
            "R23 shutdown-order wait returns ECANCELED");
      CHECK(record.resumed_on_pool(),
            "R23 shutdown-order continuation ran on compute executor");
      CHECK(record.observed_tls_restored(),
            "R23 shutdown-order restored io_env TLS");
      CHECK(wait_reactor_active_fd_filter_count(
                reactor, 0, "R23 shutdown-order registry release"),
            "R23 shutdown-order releases fd/filter registry");
      CHECK(reactor_access::live_io_operations(reactor) == 0,
            "R23 shutdown-order releases live operation count");
      external_live =
          reactor_access::live_external_completion_io_operations(reactor);
      CHECK(external_live == 0,
            "R23 shutdown-order releases external completion count");

      read_fd.close();
      CHECK(!read_fd && read_fd.native_handle() == -1,
            "R23 shutdown-order descriptor closed after completion");
    }

    CHECK(reactor_access::live_io_operations(reactor) == 0,
          "R23 shutdown-order no live operations before reactor stop");
    auto external_live =
        reactor_access::live_external_completion_io_operations(reactor);
    CHECK(external_live == 0,
          "R23 shutdown-order no external completions before reactor stop");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_shutdown_order_external_completion_targets\n");

  CHECK(child_exits_by_signal(&child_io_reactor_tiny_post_queue_capacity,
                              "io_reactor tiny post queue capacity"),
        "io_reactor tiny post queue capacity traps");
  CHECK(child_exits_by_signal(&child_io_reactor_oversize_post_queue_capacity,
                              "io_reactor oversize post queue capacity"),
        "io_reactor oversize post queue capacity traps");
  CHECK(child_exits_by_signal(&child_io_reactor_zero_event_batch_size,
                              "io_reactor zero event batch size"),
        "io_reactor zero event batch size traps");
  CHECK(child_exits_by_signal(&child_io_reactor_debug_pending_operation_limit,
                              "io_reactor debug pending operation limit"),
        "io_reactor debug pending operation limit traps");
  printf("PASS: reactor_options_death_checks\n");

  return EXIT_SUCCESS;
}

#elif defined(__linux__)

#include <coroutine>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/stream.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/thread_pool.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

static size_t linux_global_allocation_calls = 0;
static size_t linux_global_deallocation_calls = 0;

static void note_linux_global_allocation() noexcept {
  __atomic_fetch_add(&linux_global_allocation_calls, size_t{1},
                     __ATOMIC_RELAXED);
}

static void note_linux_global_deallocation() noexcept {
  __atomic_fetch_add(&linux_global_deallocation_calls, size_t{1},
                     __ATOMIC_RELAXED);
}

static void* allocate_linux_global(size_t bytes) {
  note_linux_global_allocation();
  auto* result = ::malloc(bytes == 0 ? size_t{1} : bytes);
  if (!result) ::abort();
  return result;
}

static void* allocate_linux_global_aligned(size_t bytes, size_t alignment) {
  note_linux_global_allocation();
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* result = nullptr;
  if (::posix_memalign(&result, alignment, bytes == 0 ? size_t{1} : bytes) != 0)
    ::abort();
  return result;
}

void* operator new(size_t bytes) { return allocate_linux_global(bytes); }
void* operator new[](size_t bytes) { return allocate_linux_global(bytes); }
void* operator new(size_t bytes, const std::nothrow_t&) noexcept {
  return allocate_linux_global(bytes);
}
void* operator new[](size_t bytes, const std::nothrow_t&) noexcept {
  return allocate_linux_global(bytes);
}
void* operator new(size_t bytes, std::align_val_t alignment) {
  return allocate_linux_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new[](size_t bytes, std::align_val_t alignment) {
  return allocate_linux_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new(size_t bytes, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  return allocate_linux_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new[](size_t bytes, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  return allocate_linux_global_aligned(bytes, static_cast<size_t>(alignment));
}

void operator delete(void* ptr) noexcept {
  note_linux_global_deallocation();
  ::free(ptr);
}
void operator delete[](void* ptr) noexcept {
  note_linux_global_deallocation();
  ::free(ptr);
}
void operator delete(void* ptr, size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, size_t) noexcept { ::operator delete[](ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept {
  ::operator delete(ptr);
}
void operator delete[](void* ptr, std::align_val_t) noexcept {
  ::operator delete[](ptr);
}
void operator delete(void* ptr, size_t, std::align_val_t) noexcept {
  ::operator delete(ptr);
}
void operator delete[](void* ptr, size_t, std::align_val_t) noexcept {
  ::operator delete[](ptr);
}

struct linux_global_allocation_snapshot {
  size_t allocations{};
  size_t deallocations{};

  static linux_global_allocation_snapshot take() noexcept {
    return {
        __atomic_load_n(&linux_global_allocation_calls, __ATOMIC_RELAXED),
        __atomic_load_n(&linux_global_deallocation_calls, __ATOMIC_RELAXED)};
  }

  bool operator==(const linux_global_allocation_snapshot&) const noexcept =
      default;
};

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

using linux_io_void_task = ogi::task<void, ogi::io_trait>;

static void complete_size_t(void* p) noexcept {
  auto* value = static_cast<m::size_t*>(p);
  m::atomic_store(value, m::size_t{1}, m::memory_order::release);
}

static bool wait_until_at_least(m::size_t* counter, m::size_t target,
                                char const* label) noexcept {
#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif

  for (m::size_t i = 0; i < attempts; ++i) {
    auto value = m::atomic_load(counter, m::memory_order::acquire);
    if (value >= target) return true;
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }

  auto value = m::atomic_load(counter, m::memory_order::acquire);
  fprintf(stderr, "TIMEOUT [%s]: counter=%zu target=%zu\n", label, value,
          target);
  return false;
}

class unique_fd {
  int fd_ = -1;

 public:
  unique_fd() noexcept = default;
  explicit unique_fd(int fd) noexcept : fd_{fd} {}
  unique_fd(unique_fd const&) = delete;
  unique_fd& operator=(unique_fd const&) = delete;
  unique_fd(unique_fd&& other) noexcept : fd_{m::exchange(other.fd_, -1)} {}
  unique_fd& operator=(unique_fd&& other) noexcept {
    if (this != &other) reset(m::exchange(other.fd_, -1));
    return *this;
  }
  ~unique_fd() noexcept { reset(); }

  int get() const noexcept { return fd_; }
  explicit operator bool() const noexcept { return fd_ >= 0; }
  int release() noexcept { return m::exchange(fd_, -1); }
  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) (void)::close(fd_);
    fd_ = fd;
  }
};

struct fd_pair {
  unique_fd first;
  unique_fd second;
  fd_pair() noexcept = default;
  fd_pair(int a, int b) noexcept : first{a}, second{b} {}
  bool valid() const noexcept { return first && second; }
};

static fd_pair make_nonblocking_pipe() noexcept {
  int fds[2] = {-1, -1};
  if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) return {};
  return fd_pair{fds[0], fds[1]};
}

static fd_pair make_nonblocking_socketpair() noexcept {
  int fds[2] = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                   fds) != 0)
    return {};
  return fd_pair{fds[0], fds[1]};
}

static bool fd_is_nonblocking(int fd) noexcept {
  int flags = ::fcntl(fd, F_GETFL, 0);
  return flags >= 0 && ((flags & O_NONBLOCK) != 0);
}

static bool would_block_errno(int ec) noexcept {
  return ec == EAGAIN || ec == EWOULDBLOCK;
}

static bool duplicate_operation_errno(int ec) noexcept {
  return ec == EALREADY || ec == EBUSY;
}

static bool fill_fd_until_would_block(int fd, char value, m::size_t* total_out,
                                      char const* label) noexcept {
  char chunk[4096];
  __builtin_memset(chunk, value, sizeof(chunk));
  m::size_t total = 0;
  constexpr m::size_t max_total = 16u * 1024u * 1024u;

  for (;;) {
    errno = 0;
    auto n = ::write(fd, chunk, sizeof(chunk));
    if (n > 0) {
      total += static_cast<m::size_t>(n);
      if (total > max_total) {
        fprintf(stderr, "FAIL: %s filled more than max_total\n", label);
        return false;
      }
      continue;
    }
    if (n == 0) {
      fprintf(stderr, "FAIL: %s write returned zero while filling\n", label);
      return false;
    }

    int ec = errno;
    if (ec == EINTR) continue;
    if (would_block_errno(ec)) {
      if (total_out) *total_out = total;
      return total != 0;
    }

    fprintf(stderr, "FAIL: %s fill write failed ec=%d\n", label, ec);
    return false;
  }
}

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

static bool drain_some_native_fd(int fd, char const* label) noexcept {
  char chunk[4096];
  for (;;) {
    errno = 0;
    auto n = ::read(fd, chunk, sizeof(chunk));
    if (n > 0) return true;
    if (n == 0) return false;
    int ec = errno;
    if (ec == EINTR) continue;
    fprintf(stderr, "FAIL: %s drain read failed ec=%d\n", label, ec);
    return false;
  }
}

static bool wait_pending_registered(
    ogi::async_file_descriptor& fd,
    ogi::detail::linux_io_operation_slot_key key, char const* label) noexcept {
  for (m::size_t i = 0; i < 50000; ++i) {
    if (ogi::detail::async_fd_test_access::pending_operation_registered(fd,
                                                                        key))
      return true;
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }
  fprintf(stderr, "TIMEOUT [%s]: pending operation not registered\n", label);
  return false;
}

static bool wait_read_registered(ogi::async_file_descriptor& fd,
                                 char const* label) noexcept {
  return wait_pending_registered(
      fd, ogi::detail::linux_io_operation_slot_key::read, label);
}

static bool wait_write_registered(ogi::async_file_descriptor& fd,
                                  char const* label) noexcept {
  return wait_pending_registered(
      fd, ogi::detail::linux_io_operation_slot_key::write, label);
}

struct linux_io_record {
  m::size_t done = 0;
  m::size_t completions = 0;
  m::size_t on_compute = 0;
  m::size_t saw_io_env = 0;
  int ec = -1;
  ogi::resource_errc resource = ogi::resource_errc::none;
  m::size_t bytes = static_cast<m::size_t>(-1);

  bool wait_done(char const* label) noexcept {
    return wait_until_at_least(&done, 1, label);
  }

  bool resumed_on_compute() const noexcept {
    return m::atomic_load(&on_compute, m::memory_order::acquire) == 1;
  }

  bool observed_io_env() const noexcept {
    return m::atomic_load(&saw_io_env, m::memory_order::acquire) == 1;
  }
};

struct linux_churn_record {
  m::size_t done = 0;
  m::size_t completions = 0;
  int ec = -1;
  ogi::resource_errc resource = ogi::resource_errc::none;

  bool wait_done(char const* label) noexcept {
    return wait_until_at_least(&done, 1, label);
  }
};

static bool wait_for_one_completion(linux_io_record* first,
                                    linux_io_record* second,
                                    char const* label) noexcept {
#if defined(__SANITIZE_THREAD__)
  constexpr m::size_t attempts = 300000;
#else
  constexpr m::size_t attempts = 50000;
#endif
  for (m::size_t i = 0; i < attempts; ++i) {
    auto completed = m::atomic_load(&first->done, m::memory_order::acquire) +
                     m::atomic_load(&second->done, m::memory_order::acquire);
    if (completed >= 1) return true;
    if (i < 64)
      ::sched_yield();
    else
      ::usleep(100);
  }
  fprintf(stderr, "TIMEOUT [%s]: neither operation completed\n", label);
  return false;
}

static void note_completion(ogi::thread_pool<>* pool,
                            linux_io_record* record) noexcept {
  if (!record) m::trap();
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
  if (pool && pool->running_in_this_thread())
    m::atomic_store(&record->on_compute, m::size_t{1},
                    m::memory_order::release);
  if (ogi::current_io_env())
    m::atomic_store(&record->saw_io_env, m::size_t{1},
                    m::memory_order::release);
}

static linux_io_void_task linux_wait_readable_task(
    ogi::async_file_descriptor* fd, ogi::thread_pool<>* pool,
    linux_io_record* record) {
  auto result = co_await fd->wait_readable();
  record->ec = result.ec;
  record->resource = result.resource;
  record->bytes = 0;
  note_completion(pool, record);
  co_await ogi::final_completion_awaiter{{&record->done, &complete_size_t}};
  co_return;
}

static linux_io_void_task linux_wait_writable_task(
    ogi::async_file_descriptor* fd, ogi::thread_pool<>* pool,
    linux_io_record* record) {
  auto result = co_await fd->wait_writable();
  record->ec = result.ec;
  record->resource = result.resource;
  record->bytes = 0;
  note_completion(pool, record);
  co_await ogi::final_completion_awaiter{{&record->done, &complete_size_t}};
  co_return;
}

static linux_io_void_task linux_read_some_task(ogi::async_file_descriptor* fd,
                                               ogi::mutable_buffer buffer,
                                               ogi::thread_pool<>* pool,
                                               linux_io_record* record) {
  auto result = co_await fd->read_some(buffer);
  record->ec = result.ec;
  record->resource = result.resource;
  record->bytes = result ? result.get<0>() : m::size_t{0};
  note_completion(pool, record);
  co_await ogi::final_completion_awaiter{{&record->done, &complete_size_t}};
  co_return;
}

static linux_io_void_task linux_write_some_task(ogi::async_file_descriptor* fd,
                                                ogi::const_buffer buffer,
                                                ogi::thread_pool<>* pool,
                                                linux_io_record* record) {
  auto result = co_await fd->write_some(buffer);
  record->ec = result.ec;
  record->resource = result.resource;
  record->bytes = result ? result.get<0>() : m::size_t{0};
  note_completion(pool, record);
  co_await ogi::final_completion_awaiter{{&record->done, &complete_size_t}};
  co_return;
}

static linux_io_void_task linux_reactor_local_read_some_task(
    ogi::async_file_descriptor* fd, ogi::mutable_buffer buffer,
    ogi::io_reactor* reactor, linux_io_record* record) {
  auto result = co_await fd->read_some(buffer);
  record->ec = result.ec;
  record->resource = result.resource;
  record->bytes = result ? result.get<0>() : m::size_t{0};
  m::atomic_fetch_add(&record->completions, m::size_t{1},
                      m::memory_order::release);
  if (reactor && reactor->running_in_this_thread())
    m::atomic_store(&record->on_compute, m::size_t{1},
                    m::memory_order::release);
  if (ogi::current_io_env())
    m::atomic_store(&record->saw_io_env, m::size_t{1},
                    m::memory_order::release);
  co_await ogi::final_completion_awaiter{{&record->done, &complete_size_t}};
  co_return;
}

static linux_io_void_task linux_wait_writable_churn_task(
    ogi::async_file_descriptor* fd, m::size_t iterations,
    linux_churn_record* record) {
  for (m::size_t i = 0; i < iterations; ++i) {
    auto result = co_await fd->wait_writable();
    if (!result) {
      record->ec = result.ec;
      record->resource = result.resource;
      co_await ogi::final_completion_awaiter{{&record->done, &complete_size_t}};
      co_return;
    }
    m::atomic_fetch_add(&record->completions, m::size_t{1},
                        m::memory_order::release);
  }
  record->ec = 0;
  record->resource = ogi::resource_errc::none;
  co_await ogi::final_completion_awaiter{{&record->done, &complete_size_t}};
  co_return;
}

struct linux_manual_task {
  struct promise_type {
    linux_manual_task get_return_object() noexcept {
      return {std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<> handle{};
};

static linux_manual_task linux_increment_task(m::size_t* counter) {
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
  co_return;
}

static linux_manual_task linux_block_reactor_task(m::size_t* started,
                                                  m::size_t* release) {
  m::atomic_store(started, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(release, m::memory_order::acquire) == 0)
    ::sched_yield();
  co_return;
}

struct external_cancel_storm_args {
  ogi::async_file_descriptor* fd = nullptr;
  m::size_t iterations = 0;
  m::size_t requested = 0;
  m::size_t rejected = 0;
};

static void* external_cancel_read_storm(void* raw) {
  auto* args = static_cast<external_cancel_storm_args*>(raw);
  for (m::size_t i = 0; i < args->iterations; ++i) {
    if (args->fd->cancel_read())
      ++args->requested;
    else
      ++args->rejected;
  }
  return nullptr;
}

static_assert(ogi::Executor<ogi::io_reactor_core>);
static_assert(ogi::Executor<ogi::io_reactor>);
static_assert(ogi::SharedExecutorCore<ogi::io_reactor_core>);
static_assert(ogi::SharedExecutorCore<ogi::io_reactor>);
static_assert(ogi::executor_core_traits<ogi::io_reactor_core>::enabled);
static_assert(ogi::executor_core_traits<ogi::io_reactor>::enabled);
static_assert(ogi::IoAwaitable<ogi::async_file_descriptor::readiness_awaiter>);
static_assert(ogi::IoAwaitable<ogi::async_file_descriptor::read_some_awaiter>);
static_assert(ogi::IoAwaitable<ogi::async_file_descriptor::write_some_awaiter>);
static_assert(ogi::AsyncReadStream<ogi::async_file_descriptor>);
static_assert(ogi::AsyncWriteStream<ogi::async_file_descriptor>);

static_assert(requires(ogi::io_reactor& reactor, int fd) {
  typename ogi::io_reactor_options;
  typename ogi::async_file_descriptor;
  ogi::io_reactor{ogi::io_reactor_options{}};
  ogi::async_file_descriptor{reactor, fd};
  ogi::async_file_descriptor::borrowed(reactor, fd);
  ogi::make_io_env(reactor.share());
});

int main() {
  // Linux helper coverage: nonblocking pipe/socketpair primitives.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux reactor pipe helper created");
    CHECK(fd_is_nonblocking(pipe.first.get()),
          "linux reactor pipe read nonblocking");
    CHECK(fd_is_nonblocking(pipe.second.get()),
          "linux reactor pipe write nonblocking");
  }
  printf("PASS: reactor_linux_helper_nonblocking_pipe\n");

  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "linux reactor socketpair helper created");
    CHECK(fd_is_nonblocking(sockets.first.get()),
          "linux reactor socket first nonblocking");
    CHECK(fd_is_nonblocking(sockets.second.get()),
          "linux reactor socket second nonblocking");
  }
  printf("PASS: reactor_linux_helper_nonblocking_socketpair\n");

  // io_reactor executor posts run on the reactor thread and stop drains work.
  {
    ogi::io_reactor reactor;
    m::size_t ran = 0;
    auto task = linux_increment_task(&ran);
    CHECK(reactor.try_post(task.handle), "linux reactor try_post accepted");
    CHECK(wait_until_at_least(&ran, 1, "linux reactor posted coroutine"),
          "linux reactor posted coroutine ran");
    reactor.stop();
    CHECK(!reactor.try_post(std::noop_coroutine()),
          "linux reactor try_post rejects after stop");
  }
  printf("PASS: reactor_linux_executor_post_stop\n");

  // Linux reactor options are accepted and observable.
  {
    ogi::io_reactor_options options;
    options.post_queue_capacity =
        ogi::io_reactor::minimum_post_queue_capacity();
    options.event_batch_size = 1;
    options.debug_max_pending_operations = 4;
    options.speculative_io = true;

    ogi::io_reactor reactor{options};
    CHECK(reactor.post_queue_capacity() == options.post_queue_capacity,
          "linux reactor post capacity accessor");
    CHECK(reactor.queue_capacity() == options.post_queue_capacity,
          "linux reactor queue capacity alias accessor");
    CHECK(reactor.event_batch_size() == options.event_batch_size,
          "linux reactor event batch accessor");
    CHECK(reactor.debug_max_pending_operations() ==
              options.debug_max_pending_operations,
          "linux reactor debug pending accessor");
    CHECK(reactor.speculative_io_enabled(),
          "linux reactor speculative policy accessor");
    reactor.stop();
  }
  printf("PASS: reactor_linux_options_accessors\n");

  // Phase 12 descriptor storage is a finite generation pool. Exact capacity
  // succeeds, one-over is typed and leaves an owned fd with the caller, and a
  // released slot can churn without growing backing.
  {
    auto first_pipe = make_nonblocking_pipe();
    auto second_pipe = make_nonblocking_pipe();
    auto third_pipe = make_nonblocking_pipe();
    CHECK(first_pipe.valid() && second_pipe.valid() && third_pipe.valid(),
          "linux planned descriptor pipes created");

    ogi::io_reactor_options options;
    options.descriptor_capacity = 2;
    options.operation_capacity = 1;
    ogi::io_reactor reactor{options};
    auto allocation_before = linux_global_allocation_snapshot::take();

    auto first = ogi::async_file_descriptor::try_adopt(
        reactor, first_pipe.first.release());
    auto second = ogi::async_file_descriptor::try_adopt(
        reactor, second_pipe.first.release());
    CHECK(first && second, "linux exact descriptor capacity admitted");

    auto plan = reactor.resource_plan();
    CHECK(plan.event_records == options.event_batch_size &&
              plan.descriptor_states == options.descriptor_capacity &&
              plan.operation_records == options.operation_capacity &&
              plan.operation_record_bytes >=
                  sizeof(ogi::detail::native_io_operation_payload) &&
              plan.socket_operation_records == options.operation_capacity &&
              plan.scatter_gather_vectors_per_operation ==
                  ogi::maximum_io_vectors_per_operation &&
              plan.socket_address_bytes_per_operation ==
                  sizeof(::sockaddr_storage) &&
              plan.duplicated_descriptors == options.operation_capacity &&
              plan.start_commands == 0 &&
              plan.cancellation_commands == options.operation_capacity &&
              plan.backend_registry_entries == options.operation_capacity &&
              plan.active_registry_slots ==
                  *ogi::detail::active_io_registry::slot_capacity(
                      options.operation_capacity) &&
              plan.completion_records == options.operation_capacity,
          "linux reactor resource plan exposes derived capacities");

    auto exact = reactor.descriptor_pool_snapshot();
    CHECK(exact.current == 2 && exact.capacity == 2 && exact.high_water == 2 &&
              exact.rejections == 0,
          "linux exact descriptor snapshot");

    auto rejected =
        ogi::async_file_descriptor::try_adopt(reactor, third_pipe.first.get());
    CHECK(
        !rejected && rejected.error() == ogi::resource_errc::capacity_exhausted,
        "linux one-over descriptor admission typed");
    CHECK(::fcntl(third_pipe.first.get(), F_GETFD, 0) >= 0,
          "linux rejected owned descriptor remains caller-owned");

    auto first_native = first->native_handle();
    auto rejected_reset = first->try_reset(reactor, third_pipe.first.get(),
                                           ogi::async_fd_ownership::owned);
    CHECK(
        !rejected_reset &&
            rejected_reset.error() == ogi::resource_errc::capacity_exhausted &&
            first->native_handle() == first_native,
        "linux transactional reset preserves incumbent at capacity");
    CHECK(::fcntl(third_pipe.first.get(), F_GETFD, 0) >= 0,
          "linux rejected reset preserves caller descriptor ownership");

    first->reset();
    auto reused = ogi::async_file_descriptor::try_adopt(
        reactor, third_pipe.first.release());
    CHECK(reused, "linux descriptor generation slot reused");
    for (m::size_t i = 0; i < 256; ++i) {
      auto churn = ogi::async_file_descriptor::try_borrowed(
          reactor, first_pipe.second.get());
      CHECK(!churn && churn.error() == ogi::resource_errc::capacity_exhausted,
            "linux full descriptor churn rejection typed");
    }
    second->reset();
    reused->reset();

    int blocking_raw[2] = {-1, -1};
    CHECK(::pipe(blocking_raw) == 0,
          "linux transactional validation pipe created");
    unique_fd blocking_read{blocking_raw[0]};
    unique_fd blocking_write{blocking_raw[1]};
    auto invalid_adoption = ogi::async_file_descriptor::try_adopt(
        reactor, blocking_read.get(), ogi::async_fd_ownership::owned);
    CHECK(!invalid_adoption &&
              invalid_adoption.error().resource ==
                  ogi::resource_errc::unsupported_resource &&
              invalid_adoption.error().system_error == EINVAL,
          "linux checked adoption reports native validation failure");
    CHECK(::fcntl(blocking_read.get(), F_GETFD, 0) >= 0,
          "linux failed validation returns descriptor ownership");

    for (m::size_t i = 0; i < 256; ++i) {
      auto churn = ogi::async_file_descriptor::try_borrowed(
          reactor, first_pipe.second.get());
      CHECK(churn, "linux descriptor sequential churn admitted");
      churn->reset();
    }
    auto drained = reactor.descriptor_pool_snapshot();
    CHECK(drained.current == 0 && drained.capacity == 2 &&
              drained.high_water == 2 && drained.rejections == 258 &&
              drained.failures == 1,
          "linux descriptor churn snapshot balanced");
    CHECK(linux_global_allocation_snapshot::take() == allocation_before,
          "linux descriptor admission/churn uses no global new/delete");
    reactor.stop();
  }
  printf("PASS: reactor_linux_planned_descriptor_capacity_ownership_churn\n");

  // One pending operation occupies the sole planned record. A concurrent
  // operation resumes locally with a typed resource failure and does not
  // disturb descriptor slots, refs, or the registered first operation.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux planned operation pipe created");

    ogi::io_reactor_options options;
    options.descriptor_capacity = 2;
    options.operation_capacity = 1;
    options.event_batch_size = 1;
    ogi::io_reactor reactor{options};
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.get(),
                                        ogi::async_fd_ownership::borrowed};
    linux_io_record first;
    linux_io_record rejected;
    linux_io_record reused;
    auto allocation_before = linux_global_allocation_snapshot::take();

    ogi::spawn_detached(pool, env, [&] {
      return linux_wait_readable_task(&read_fd, &pool, &first);
    });
    CHECK(wait_read_registered(read_fd,
                               "linux planned first operation registered"),
          "linux exact operation capacity registered");
    auto occupied = reactor.operation_pool_snapshot();
    CHECK(occupied.current == 1 && occupied.capacity == 1 &&
              occupied.high_water == 1 && occupied.rejections == 0,
          "linux occupied operation snapshot");
    auto duplicated = reactor.duplicated_descriptor_snapshot();
    auto registered = reactor.backend_registry_snapshot();
    CHECK(duplicated.current == 1 && duplicated.capacity == 1 &&
              duplicated.high_water == 1 && duplicated.rejections == 0 &&
              registered.current == 1 && registered.capacity == 1 &&
              registered.high_water == 1 && registered.rejections == 0,
          "linux duplicate and registry admission snapshots");

    ogi::spawn_detached(pool, env, [&] {
      return linux_wait_writable_task(&write_fd, &pool, &rejected);
    });
    CHECK(rejected.wait_done("linux planned operation rejection"),
          "linux one-over operation resumed");
    CHECK(rejected.ec == EAGAIN &&
              rejected.resource == ogi::resource_errc::capacity_exhausted &&
              rejected.completions == 1,
          "linux one-over operation result typed exactly once");
    auto one_over = reactor.operation_pool_snapshot();
    CHECK(one_over.current == 1 && one_over.high_water == 1 &&
              one_over.rejections == 1,
          "linux one-over operation snapshot preserves incumbent");

    char ready = 'p';
    CHECK(write_all_native_fd(pipe.second.get(), &ready, 1),
          "linux planned first operation made ready");
    CHECK(first.wait_done("linux planned first operation completion"),
          "linux planned first operation completed");
    CHECK(first.ec == 0 && first.resource == ogi::resource_errc::none &&
              first.completions == 1,
          "linux planned first operation terminal result");

    ogi::spawn_detached(pool, env, [&] {
      return linux_wait_writable_task(&write_fd, &pool, &reused);
    });
    CHECK(reused.wait_done("linux planned reused operation completion"),
          "linux operation generation slot reused");
    CHECK(reused.ec == 0 && reused.resource == ogi::resource_errc::none &&
              reused.completions == 1,
          "linux reused operation terminal result");
    auto drained = reactor.operation_pool_snapshot();
    CHECK(drained.current == 0 && drained.capacity == 1 &&
              drained.high_water == 1 && drained.rejections == 1,
          "linux operation pool snapshot balanced");
    duplicated = reactor.duplicated_descriptor_snapshot();
    registered = reactor.backend_registry_snapshot();
    CHECK(duplicated.current == 0 && duplicated.high_water == 1 &&
              duplicated.rejections == 0 && registered.current == 0 &&
              registered.high_water == 1 && registered.rejections == 0,
          "linux duplicate and registry admission balanced");
    read_fd.reset();
    write_fd.reset();
    CHECK(linux_global_allocation_snapshot::take() == allocation_before,
          "linux operation admission/churn uses no global new/delete");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_planned_operation_capacity_typed_reuse\n");

  // A caller-backed reactor can reuse one descriptor and one operation slot
  // for a long sequential workload without acquiring any new process backing.
  // The kernel duplicate and registry admissions are finite, observable, and
  // balanced after every one-shot readiness completion.
  {
#if defined(__SANITIZE_THREAD__)
    constexpr m::size_t iterations = 128;
#else
    constexpr m::size_t iterations = 512;
#endif
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux borrowed churn pipe created");

    ogi::io_reactor_options options;
    options.post_queue_capacity =
        ogi::io_reactor::minimum_post_queue_capacity();
    options.event_batch_size = 1;
    options.descriptor_capacity = 1;
    options.operation_capacity = 1;
    options.threads.stack_bytes = m::size_t{512} << 10;
    auto required = ogi::io_reactor::requirements(options);
    CHECK(required, "linux borrowed churn requirements");
    CHECK(required->external_kernel_admissions == 2,
          "linux borrowed churn external admissions planned");

    void* backing = nullptr;
    auto alignment = required->alignment < sizeof(void*) ? sizeof(void*)
                                                         : required->alignment;
    CHECK(::posix_memalign(&backing, alignment, required->backing_bytes) == 0,
          "linux borrowed churn backing allocated");
    {
      auto region = m::borrowed_region<ogi::io_reactor::storage_tag>::try_make(
          backing, required->backing_bytes, required->alignment,
          m::resource_provenance{0x1201});
      CHECK(region, "linux borrowed churn region made");
      auto prepared = ogi::io_reactor::try_prepare(*region, options);
      CHECK(prepared, "linux borrowed churn reactor prepared");
      CHECK(!prepared->uses_owned_backing(),
            "linux borrowed churn reactor keeps caller backing");

      ogi::thread_pool<> pool{1};
      ogi::stop_source stop;
      ogi::io_env env{ogi::executor_ref{*prepared}, ogi::executor_ref{pool},
                      stop.get_token(), nullptr};
      auto write_fd = ogi::async_file_descriptor::try_borrowed(
          *prepared, pipe.second.get());
      CHECK(write_fd, "linux borrowed churn descriptor admitted");

      m::size_t blocker_started = 0;
      m::size_t blocker_release = 0;
      auto blocker =
          linux_block_reactor_task(&blocker_started, &blocker_release);
      pool.post(blocker.handle);
      CHECK(wait_until_at_least(&blocker_started, 1,
                                "linux borrowed churn pool blocked"),
            "linux borrowed churn blocks pool before task creation");

      linux_churn_record record;
      ogi::spawn_detached(pool, env, [&] {
        return linux_wait_writable_churn_task(&*write_fd, iterations, &record);
      });
      auto allocation_after_admission =
          linux_global_allocation_snapshot::take();
      m::atomic_store(&blocker_release, m::size_t{1}, m::memory_order::release);
      CHECK(record.wait_done("linux borrowed operation churn"),
            "linux borrowed operation churn completed");
      auto completed_iterations =
          m::atomic_load(&record.completions, m::memory_order::acquire);
      if (record.ec != 0 || record.resource != ogi::resource_errc::none ||
          completed_iterations != iterations) {
        fprintf(stderr,
                "linux borrowed churn result: ec=%d resource=%u "
                "completions=%zu expected=%zu\n",
                record.ec, static_cast<unsigned>(record.resource),
                completed_iterations, iterations);
      }
      CHECK(record.ec == 0 && record.resource == ogi::resource_errc::none &&
                completed_iterations == iterations,
            "linux borrowed operation churn completes exactly once each");

      auto operation = prepared->operation_pool_snapshot();
      auto duplicated = prepared->duplicated_descriptor_snapshot();
      auto registered = prepared->backend_registry_snapshot();
      CHECK(operation.current == 0 && operation.capacity == 1 &&
                operation.high_water == 1 && operation.rejections == 0,
            "linux borrowed operation pool remains finite and balanced");
      CHECK(duplicated.current == 0 && duplicated.capacity == 1 &&
                duplicated.high_water == 1 && duplicated.rejections == 0 &&
                registered.current == 0 && registered.capacity == 1 &&
                registered.high_water == 1 && registered.rejections == 0,
            "linux borrowed kernel admissions remain finite and balanced");
      auto descriptor = prepared->descriptor_pool_snapshot();
      CHECK(descriptor.current == 1 && descriptor.capacity == 1 &&
                descriptor.high_water == 1 && descriptor.rejections == 0,
            "linux borrowed descriptor retained through churn");
      write_fd->reset();
      descriptor = prepared->descriptor_pool_snapshot();
      CHECK(descriptor.current == 0 && descriptor.high_water == 1,
            "linux borrowed descriptor release balanced");
      auto allocation_after_churn = linux_global_allocation_snapshot::take();
      CHECK(allocation_after_churn.allocations ==
                allocation_after_admission.allocations,
            "linux borrowed churn performs no global allocation");
      prepared->stop();
      pool.stop();
    }
    ::free(backing);
  }
  printf("PASS: reactor_linux_borrowed_long_churn_no_growth\n");

  // async_file_descriptor validates Linux-supported descriptor classes.
  {
    ogi::io_reactor reactor;
    ogi::async_file_descriptor invalid;
    CHECK(!invalid && invalid.validation_error() == EBADF,
          "linux async_fd default invalid");

    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux async_fd validation pipe created");
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    CHECK(read_fd.supported(), "linux async_fd nonblocking pipe supported");

    int blocking_fds[2] = {-1, -1};
    CHECK(::pipe(blocking_fds) == 0, "linux async_fd blocking pipe created");
    unique_fd blocking_read{blocking_fds[0]};
    unique_fd blocking_write{blocking_fds[1]};
    ogi::async_file_descriptor blocking_fd{reactor, blocking_read.get(),
                                           ogi::async_fd_ownership::borrowed};
    CHECK(!blocking_fd.supported() && blocking_fd.validation_error() == EINVAL,
          "linux async_fd blocking pipe rejected");

    char path[] = "/tmp/ogi_linux_reactor_XXXXXX";
    int regular_raw = ::mkstemp(path);
    CHECK(regular_raw >= 0, "linux async_fd regular file created");
    (void)::unlink(path);
    unique_fd regular_file{regular_raw};
    auto nb = ogi::async_file_descriptor::set_nonblocking(regular_file.get());
    CHECK(static_cast<bool>(nb), "linux async_fd regular file set nonblocking");
    ogi::async_file_descriptor regular_fd{reactor, regular_file.get(),
                                          ogi::async_fd_ownership::borrowed};
    CHECK(
        !regular_fd.supported() && regular_fd.validation_error() == EOPNOTSUPP,
        "linux async_fd regular file unsupported");

    reactor.stop();
  }
  printf("PASS: reactor_linux_async_fd_validation\n");

  // Opt-in speculative I/O resolves already-ready work before epoll
  // registration while retaining scheduled, reactor-affine completion.
  {
    auto pair = make_nonblocking_socketpair();
    CHECK(pair.valid(), "linux speculative ready socketpair created");
    char sent = 's';
    CHECK(write_all_native_fd(pair.second.get(), &sent, 1),
          "linux speculative ready primed");

    ogi::io_reactor_options options{};
    options.speculative_io = true;
    ogi::io_reactor reactor{options};
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{reactor},
                    {}, nullptr};
    ogi::async_file_descriptor fd{reactor, pair.first.get(),
                                  ogi::async_fd_ownership::borrowed};
    linux_io_record record;
    m::byte value{};
    ogi::detail::reset_reactor_test_metrics();
    ogi::spawn_detached(reactor, env, [&] {
      return linux_reactor_local_read_some_task(
          &fd, ogi::mutable_buffer{&value, 1}, &reactor, &record);
    });
    CHECK(record.wait_done("linux speculative ready completion"),
          "linux speculative ready completed");
    auto metrics = ogi::detail::read_reactor_test_metrics();
    CHECK(record.ec == 0 && record.bytes == 1 &&
              value == m::byte{static_cast<unsigned char>('s')},
          "linux speculative ready result");
    CHECK(record.resumed_on_compute() && record.observed_io_env(),
          "linux speculative ready affinity and environment");
    CHECK(metrics.speculative_attempts == 1 &&
              metrics.speculative_hits == 1 &&
              metrics.speculative_misses == 0 &&
              metrics.data_read_syscalls == 1 &&
              metrics.registry_add_records == 0 &&
              metrics.registry_modify_records == 0 &&
              metrics.registry_delete_records == 0 &&
              metrics.duplicate_syscalls == 1 &&
              metrics.duplicate_close_syscalls == 1 &&
              metrics.validation_syscalls == 2 &&
              metrics.completion_posts == 0,
          "linux speculative ready exact transaction");
    reactor.stop();
  }
  printf("PASS: reactor_linux_speculative_ready_exact_transaction\n");

  // A speculative miss registers once.  Level-triggered epoll keeps that
  // registration armed if a delivered readiness observation races another
  // consumer and returns EAGAIN, so no EPOLL_CTL_MOD transaction is needed.
  {
    auto pair = make_nonblocking_socketpair();
    CHECK(pair.valid(), "linux speculative miss socketpair created");
    ogi::io_reactor_options options{};
    options.speculative_io = true;
    ogi::io_reactor reactor{options};
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{reactor},
                    {}, nullptr};
    ogi::async_file_descriptor fd{reactor, pair.first.get(),
                                  ogi::async_fd_ownership::borrowed};
    linux_io_record record;
    m::byte value{};
    ogi::detail::reset_reactor_test_metrics();
    ogi::spawn_detached(reactor, env, [&] {
      return linux_reactor_local_read_some_task(
          &fd, ogi::mutable_buffer{&value, 1}, &reactor, &record);
    });
    CHECK(wait_read_registered(fd, "linux speculative miss registered"),
          "linux speculative miss registered once");
    auto pending = ogi::detail::read_reactor_test_metrics();
    CHECK(pending.speculative_attempts == 1 &&
              pending.speculative_misses == 1 &&
              pending.data_read_syscalls == 1 &&
              pending.registry_add_records == 1 &&
              pending.registry_modify_records == 0,
          "linux speculative miss admission transaction");
    char sent = 'm';
    CHECK(write_all_native_fd(pair.second.get(), &sent, 1),
          "linux speculative miss made ready");
    CHECK(record.wait_done("linux speculative miss completion"),
          "linux speculative miss completed");
    auto metrics = ogi::detail::read_reactor_test_metrics();
    CHECK(record.ec == 0 && record.bytes == 1 &&
              value == m::byte{static_cast<unsigned char>('m')},
          "linux speculative miss result");
    CHECK(metrics.speculative_attempts == 1 &&
              metrics.speculative_hits == 0 &&
              metrics.speculative_misses == 1 &&
              metrics.data_read_syscalls == 2 &&
              metrics.registry_add_records == 1 &&
              metrics.registry_modify_records == 0 &&
              metrics.registry_delete_records == 1 &&
              metrics.duplicate_syscalls == 1 &&
              metrics.duplicate_close_syscalls == 1 &&
              metrics.validation_syscalls == 2 &&
              metrics.completion_posts == 0,
          "linux speculative miss exact transaction");
    reactor.stop();
  }
  printf("PASS: reactor_linux_speculative_miss_exact_transaction\n");

  // Two different numeric descriptors for one open file description can both
  // receive the same readiness edge.  The first read consumes the byte and
  // the second observes EAGAIN; its level-triggered registration must remain
  // live without EPOLL_CTL_MOD and complete on the next byte.
  {
    auto pair = make_nonblocking_socketpair();
    CHECK(pair.valid(), "linux stale readiness socketpair created");
    int duplicated_raw = ::fcntl(pair.first.get(), F_DUPFD_CLOEXEC, 0);
    CHECK(duplicated_raw >= 0, "linux stale readiness fd duplicated");
    unique_fd duplicated{duplicated_raw};

    ogi::io_reactor_options options{};
    options.descriptor_capacity = 2;
    options.operation_capacity = 2;
    options.speculative_io = true;
    ogi::io_reactor reactor{options};
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{reactor},
                    {}, nullptr};
    ogi::async_file_descriptor first_fd{
        reactor, pair.first.get(), ogi::async_fd_ownership::borrowed};
    ogi::async_file_descriptor second_fd{
        reactor, duplicated.get(), ogi::async_fd_ownership::borrowed};
    linux_io_record first_record;
    linux_io_record second_record;
    m::byte first_value{};
    m::byte second_value{};
    ogi::detail::reset_reactor_test_metrics();
    ogi::spawn_detached(reactor, env, [&] {
      return linux_reactor_local_read_some_task(
          &first_fd, ogi::mutable_buffer{&first_value, 1}, &reactor,
          &first_record);
    });
    ogi::spawn_detached(reactor, env, [&] {
      return linux_reactor_local_read_some_task(
          &second_fd, ogi::mutable_buffer{&second_value, 1}, &reactor,
          &second_record);
    });
    CHECK(wait_read_registered(first_fd, "linux stale first registered") &&
              wait_read_registered(second_fd,
                                   "linux stale second registered"),
          "linux stale readiness both registered");
    char first_byte = 'a';
    CHECK(write_all_native_fd(pair.second.get(), &first_byte, 1),
          "linux stale readiness first byte");
    CHECK(wait_for_one_completion(&first_record, &second_record,
                                  "linux stale readiness first completion"),
          "linux stale readiness one operation completed");
    auto first_done =
        m::atomic_load(&first_record.done, m::memory_order::acquire);
    auto second_done =
        m::atomic_load(&second_record.done, m::memory_order::acquire);
    CHECK(first_done + second_done == 1,
          "linux stale readiness leaves exactly one pending");
    CHECK(first_done != 0
              ? wait_read_registered(second_fd,
                                     "linux stale second remains registered")
              : wait_read_registered(first_fd,
                                     "linux stale first remains registered"),
          "linux stale readiness loser stays registered");
    auto after_stale = ogi::detail::read_reactor_test_metrics();
    CHECK(after_stale.registry_add_records == 2 &&
              after_stale.registry_modify_records == 0,
          "linux stale readiness performs no rearm transaction");

    char second_byte = 'b';
    CHECK(write_all_native_fd(pair.second.get(), &second_byte, 1),
          "linux stale readiness second byte");
    CHECK(first_record.wait_done("linux stale first final") &&
              second_record.wait_done("linux stale second final"),
          "linux stale readiness both complete");
    auto metrics = ogi::detail::read_reactor_test_metrics();
    CHECK(first_record.ec == 0 && second_record.ec == 0 &&
              first_record.bytes == 1 && second_record.bytes == 1,
          "linux stale readiness results");
    CHECK(metrics.speculative_attempts == 2 &&
              metrics.speculative_misses == 2 &&
              metrics.registry_add_records == 2 &&
              metrics.registry_modify_records == 0 &&
              metrics.registry_delete_records == 2 &&
              metrics.completion_posts == 0,
          "linux stale readiness exact persistent registry counts");
    reactor.stop();
  }
  printf("PASS: reactor_linux_stale_readiness_needs_no_rearm\n");

  // An outstanding eventfd token represents an entire external burst.  Hold
  // the reactor thread so all publications occur before it can consume the
  // token, then require one write for 64 wake requests and exact progress.
  {
    ogi::io_reactor reactor;
    m::size_t entered = 0;
    m::size_t release = 0;
    m::size_t completed = 0;
    auto blocker = linux_block_reactor_task(&entered, &release);
    reactor.post(blocker.handle);
    CHECK(wait_until_at_least(&entered, 1, "linux wake burst blocker"),
          "linux wake burst reactor blocked");

    ogi::detail::reset_reactor_test_metrics();
    for (m::size_t i = 0; i < 64; ++i) {
      auto task = linux_increment_task(&completed);
      reactor.post(task.handle);
    }
    auto published = ogi::detail::read_reactor_test_metrics();
    CHECK(published.wake_requests == 64 && published.wake_syscalls <= 1,
          "linux wake burst covered by at most one syscall");
    m::atomic_store(&release, m::size_t{1}, m::memory_order::release);
    CHECK(wait_until_at_least(&completed, 64, "linux wake burst completion"),
          "linux wake burst loses no work");
    reactor.stop();
  }
  printf("PASS: reactor_linux_wake_burst_coalescing\n");

  // wait_readable completes on pipe readiness and resumes on compute.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux wait_readable pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    linux_io_record record;

    ogi::spawn_detached(pool, env, [&] {
      return linux_wait_readable_task(&read_fd, &pool, &record);
    });
    CHECK(wait_read_registered(read_fd, "linux wait_readable registered"),
          "linux wait_readable operation registered");
    char out = 'r';
    CHECK(write_all_native_fd(pipe.second.get(), &out, 1),
          "linux wait_readable pipe write");
    CHECK(record.wait_done("linux wait_readable completion"),
          "linux wait_readable completed");
    CHECK(record.ec == 0, "linux wait_readable ec success");
    CHECK(record.resumed_on_compute(),
          "linux wait_readable resumed on compute");
    CHECK(record.observed_io_env(), "linux wait_readable restored io_env");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_wait_readable_pipe_compute_resume\n");

  // read_some transfers bytes from a pipe through the Linux backend.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux read_some pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    linux_io_record record;
    m::byte buffer[3]{};

    ogi::spawn_detached(pool, env, [&] {
      return linux_read_some_task(&read_fd,
                                  ogi::mutable_buffer{buffer, sizeof(buffer)},
                                  &pool, &record);
    });
    CHECK(wait_read_registered(read_fd, "linux read_some registered"),
          "linux read_some operation registered");
    char out[3] = {'o', 'g', 'i'};
    CHECK(write_all_native_fd(pipe.second.get(), out, sizeof(out)),
          "linux read_some pipe write");
    CHECK(record.wait_done("linux read_some completion"),
          "linux read_some completed");
    CHECK(record.ec == 0 && record.bytes == sizeof(buffer),
          "linux read_some byte count");
    CHECK(buffer[0] == m::byte{static_cast<unsigned char>('o')} &&
              buffer[1] == m::byte{static_cast<unsigned char>('g')} &&
              buffer[2] == m::byte{static_cast<unsigned char>('i')},
          "linux read_some payload");
    CHECK(record.resumed_on_compute(), "linux read_some resumed on compute");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_read_some_pipe_bytes_compute_resume\n");

  // write_some transfers bytes to a socket peer through the Linux backend.
  {
    auto sockets = make_nonblocking_socketpair();
    CHECK(sockets.valid(), "linux write_some socketpair created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, sockets.first.get(),
                                        ogi::async_fd_ownership::borrowed};
    linux_io_record record;
    m::byte const payload[3] = {m::byte{static_cast<unsigned char>('l')},
                                m::byte{static_cast<unsigned char>('x')},
                                m::byte{static_cast<unsigned char>('!')}};

    ogi::spawn_detached(pool, env, [&] {
      return linux_write_some_task(&write_fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &pool, &record);
    });
    CHECK(record.wait_done("linux write_some completion"),
          "linux write_some completed");
    CHECK(record.ec == 0 && record.bytes == sizeof(payload),
          "linux write_some byte count");
    char in[3]{};
    CHECK(::read(sockets.second.get(), in, sizeof(in)) ==
                  static_cast<ssize_t>(sizeof(in)) &&
              in[0] == 'l' && in[1] == 'x' && in[2] == '!',
          "linux write_some peer received payload");
    CHECK(record.resumed_on_compute(), "linux write_some resumed on compute");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_write_some_socketpair_bytes_compute_resume\n");

  // wait_writable remains pending on a full pipe until the peer drains space.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux wait_writable pipe created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(pipe.second.get(), 'w', &filled,
                                    "linux wait_writable fill pipe"),
          "linux wait_writable pipe filled");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.get(),
                                        ogi::async_fd_ownership::borrowed};
    linux_io_record record;

    ogi::spawn_detached(pool, env, [&] {
      return linux_wait_writable_task(&write_fd, &pool, &record);
    });
    CHECK(wait_write_registered(write_fd, "linux wait_writable registered"),
          "linux wait_writable operation registered");
    CHECK(drain_some_native_fd(pipe.first.get(),
                               "linux wait_writable drain space"),
          "linux wait_writable peer drained space");
    CHECK(record.wait_done("linux wait_writable completion"),
          "linux wait_writable completed");
    CHECK(record.ec == 0, "linux wait_writable ec success");
    CHECK(record.resumed_on_compute(),
          "linux wait_writable resumed on compute");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_wait_writable_full_pipe_drain\n");

  // Descriptor cancellation completes pending read/write operations once.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux cancel_read pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    linux_io_record record;
    m::byte buffer[1]{};

    ogi::spawn_detached(pool, env, [&] {
      return linux_read_some_task(&read_fd, ogi::mutable_buffer{buffer, 1},
                                  &pool, &record);
    });
    CHECK(wait_read_registered(read_fd, "linux cancel_read registered"),
          "linux cancel_read operation registered");
    CHECK(read_fd.cancel_read(), "linux cancel_read requested");
    CHECK(record.wait_done("linux cancel_read completion"),
          "linux cancel_read completed");
    CHECK(record.ec == ECANCELED && record.bytes == 0,
          "linux cancel_read returns ECANCELED");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_cancel_read_some\n");

  // Backend-neutral counterpart of the kqueue C3 storm.  epoll releases a
  // duplicate publication immediately under its cancel-queue lock rather than
  // transferring a coalesced count, but it must provide the same public
  // exactly-once completion and balanced operation lifetime.
  {
    constexpr m::size_t publishers = 3;
#if defined(__SANITIZE_THREAD__)
    constexpr m::size_t iterations = 256;
#else
    constexpr m::size_t iterations = 2048;
#endif
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux external cancel storm pipe created");
    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    linux_io_record record;
    m::byte buffer[1]{};
    ogi::spawn_detached(pool, env, [&] {
      return linux_read_some_task(&read_fd, ogi::mutable_buffer{buffer, 1},
                                  &pool, &record);
    });
    CHECK(wait_read_registered(read_fd, "linux external storm registered"),
          "linux external storm read registered");

    m::size_t blocker_started = 0;
    m::size_t blocker_release = 0;
    auto blocker = linux_block_reactor_task(&blocker_started, &blocker_release);
    reactor.post(blocker.handle);
    CHECK(wait_until_at_least(&blocker_started, 1,
                              "linux external storm reactor blocked"),
          "linux external storm blocks reactor");

    external_cancel_storm_args args[publishers]{};
    pthread_t threads[publishers]{};
    for (m::size_t i = 0; i < publishers; ++i) {
      args[i].fd = &read_fd;
      args[i].iterations = iterations;
      CHECK(::pthread_create(&threads[i], nullptr, &external_cancel_read_storm,
                             &args[i]) == 0,
            "linux external storm publisher create");
    }
    m::size_t requested = 0;
    m::size_t rejected = 0;
    for (m::size_t i = 0; i < publishers; ++i) {
      CHECK(::pthread_join(threads[i], nullptr) == 0,
            "linux external storm publisher join");
      requested += args[i].requested;
      rejected += args[i].rejected;
    }
    CHECK(requested == publishers * iterations && rejected == 0,
          "linux external storm publishes while operation pending");

    m::atomic_store(&blocker_release, m::size_t{1}, m::memory_order::release);
    CHECK(record.wait_done("linux external storm completion"),
          "linux external storm completes");
    CHECK(record.ec == ECANCELED && record.bytes == 0,
          "linux external storm returns cancellation");
    ::usleep(20000);
    CHECK(m::atomic_load(&record.completions, m::memory_order::acquire) == 1,
          "linux external storm completes exactly once");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_external_cancel_storm_balances_operation\n");

  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux cancel_write pipe created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(pipe.second.get(), 'c', &filled,
                                    "linux cancel_write fill pipe"),
          "linux cancel_write pipe filled");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.get(),
                                        ogi::async_fd_ownership::borrowed};
    linux_io_record record;
    m::byte const payload[] = {m::byte{static_cast<unsigned char>('C')}};

    ogi::spawn_detached(pool, env, [&] {
      return linux_write_some_task(&write_fd,
                                   ogi::const_buffer{payload, sizeof(payload)},
                                   &pool, &record);
    });
    CHECK(wait_write_registered(write_fd, "linux cancel_write registered"),
          "linux cancel_write operation registered");
    CHECK(write_fd.cancel_write(), "linux cancel_write requested");
    CHECK(record.wait_done("linux cancel_write completion"),
          "linux cancel_write completed");
    CHECK(record.ec == ECANCELED && record.bytes == 0,
          "linux cancel_write returns ECANCELED");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_cancel_write_some\n");

  // Duplicate same-direction operations are rejected while the original lives.
  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux duplicate read pipe created");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor read_fd{reactor, pipe.first.get(),
                                       ogi::async_fd_ownership::borrowed};
    linux_io_record first;
    linux_io_record second;
    m::byte first_buffer[1]{};
    m::byte second_buffer[1]{};

    ogi::spawn_detached(pool, env, [&] {
      return linux_read_some_task(
          &read_fd, ogi::mutable_buffer{first_buffer, 1}, &pool, &first);
    });
    CHECK(wait_read_registered(read_fd, "linux duplicate read first"),
          "linux duplicate read first registered");

    ogi::spawn_detached(pool, env, [&] {
      return linux_read_some_task(
          &read_fd, ogi::mutable_buffer{second_buffer, 1}, &pool, &second);
    });
    CHECK(second.wait_done("linux duplicate read second"),
          "linux duplicate read second completed");
    CHECK(duplicate_operation_errno(second.ec) && second.bytes == 0,
          "linux duplicate read rejected");
    CHECK(m::atomic_load(&first.done, m::memory_order::acquire) == 0,
          "linux duplicate read first still pending");
    CHECK(read_fd.cancel_read(), "linux duplicate read cancels first");
    CHECK(first.wait_done("linux duplicate read first cancel"),
          "linux duplicate read first cancelled");
    CHECK(first.ec == ECANCELED, "linux duplicate read first ECANCELED");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_duplicate_read_same_wrapper_ealready\n");

  {
    auto pipe = make_nonblocking_pipe();
    CHECK(pipe.valid(), "linux duplicate write pipe created");
    m::size_t filled = 0;
    CHECK(fill_fd_until_would_block(pipe.second.get(), 'd', &filled,
                                    "linux duplicate write fill pipe"),
          "linux duplicate write pipe filled");

    ogi::io_reactor reactor;
    ogi::thread_pool<> pool{1};
    ogi::stop_source stop;
    ogi::io_env env{ogi::executor_ref{reactor}, ogi::executor_ref{pool},
                    stop.get_token(), nullptr};
    ogi::async_file_descriptor write_fd{reactor, pipe.second.get(),
                                        ogi::async_fd_ownership::borrowed};
    linux_io_record first;
    linux_io_record second;
    m::byte const first_payload[] = {m::byte{static_cast<unsigned char>('1')}};
    m::byte const second_payload[] = {m::byte{static_cast<unsigned char>('2')}};

    ogi::spawn_detached(pool, env, [&] {
      return linux_write_some_task(
          &write_fd, ogi::const_buffer{first_payload, sizeof(first_payload)},
          &pool, &first);
    });
    CHECK(wait_write_registered(write_fd, "linux duplicate write first"),
          "linux duplicate write first registered");

    ogi::spawn_detached(pool, env, [&] {
      return linux_write_some_task(
          &write_fd, ogi::const_buffer{second_payload, sizeof(second_payload)},
          &pool, &second);
    });
    CHECK(second.wait_done("linux duplicate write second"),
          "linux duplicate write second completed");
    CHECK(duplicate_operation_errno(second.ec) && second.bytes == 0,
          "linux duplicate write rejected");
    CHECK(m::atomic_load(&first.done, m::memory_order::acquire) == 0,
          "linux duplicate write first still pending");
    CHECK(write_fd.cancel_write(), "linux duplicate write cancels first");
    CHECK(first.wait_done("linux duplicate write first cancel"),
          "linux duplicate write first cancelled");
    CHECK(first.ec == ECANCELED, "linux duplicate write first ECANCELED");
    reactor.stop();
    pool.stop();
  }
  printf("PASS: reactor_linux_duplicate_write_same_wrapper_ealready\n");

  printf("PASS: coro_reactor_linux_backend\n");
  return EXIT_SUCCESS;
}

#else

#include <stdio.h>
#include <stdlib.h>

int main() {
  printf("PASS: coro_reactor_shell_skipped_non_freebsd\n");
  return EXIT_SUCCESS;
}

#endif
