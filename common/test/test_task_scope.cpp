#define OGI_TASK_SCOPE_TEST_HOOKS 1
#include <ogi/coro/task_scope.hpp>

#include <coroutine>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/test.hpp>

namespace m = ogi;

namespace {

using traits = m::planned_hybrid_trait;
using scope_type = m::task_scope<traits>;

alignas(4096) m::byte frame_backing[1024 * 1024];
alignas(4096) m::byte scope_backing[64 * 1024];

struct manual_executor {
  static constexpr m::size_t queue_capacity = 64;

  std::coroutine_handle<> queue[queue_capacity]{};
  std::coroutine_handle<> destroy_queue[queue_capacity]{};
  m::size_t queue_head{};
  m::size_t queue_tail{};
  m::size_t destroy_head{};
  m::size_t destroy_tail{};
  bool reject{};

  [[nodiscard]] bool try_post(std::coroutine_handle<> h) noexcept {
    if (reject || queue_tail == queue_capacity) return false;
    queue[queue_tail++] = h;
    return true;
  }

  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) m::trap();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return h;
  }

  [[nodiscard]] bool running_in_this_thread() const noexcept { return true; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (destroy_tail == queue_capacity) m::trap();
    destroy_queue[destroy_tail++] = h;
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    enqueue_destroy(h);
  }

  [[nodiscard]] m::size_t drain_destroy(m::size_t maximum) noexcept {
    m::size_t count{};
    while (destroy_head != destroy_tail && count != maximum) {
      auto h = destroy_queue[destroy_head++];
      h.destroy();
      ++count;
    }
    return count;
  }

  [[nodiscard]] bool run_one() noexcept {
    if (queue_head == queue_tail) return false;
    auto h = queue[queue_head++];
    h.resume();
    return true;
  }

  void run_all() noexcept {
    while (run_one()) {
    }
  }
};

struct fixture {
  m::frame_domain_ref domain;

  fixture() noexcept {
    m::frame_class_options classes[] = {{4096, 64, 4096}};
    m::frame_domain_options options{};
    options.classes = classes;
    options.class_count = 1;
    options.reservation_capacity = 8;
    auto required = m::frame_domain::requirements(options);
    CHECK(required.has_value());
    CHECK(required->backing_bytes <= sizeof(frame_backing));
    auto region = m::borrowed_region<m::frame_domain_storage_tag>::try_make(
        frame_backing, required->backing_bytes, 4096,
        m::resource_provenance{0x1501});
    CHECK(region.has_value());
    auto prepared = m::frame_domain::try_prepare(*region, options);
    CHECK(prepared.has_value());
    domain = *prepared;
  }

  [[nodiscard]] scope_type make_scope(manual_executor& executor,
                                      m::size_t capacity) noexcept {
    auto required = scope_type::requirements(capacity);
    CHECK(required.has_value());
    CHECK(required->backing_bytes <= sizeof(scope_backing));
    auto region =
        m::borrowed_region<typename scope_type::storage_tag>::try_make(
            scope_backing, required->backing_bytes, required->alignment,
            m::resource_provenance{0x1502});
    CHECK(region.has_value());
    auto reservation = domain.try_reserve(capacity, 4096);
    CHECK(reservation.has_value());
    auto prepared = scope_type::try_prepare(*region, m::executor_ref{executor},
                                            m::move(*reservation), capacity);
    CHECK(prepared.has_value());
    return m::move(*prepared);
  }
};

m::task<int, traits> immediate_child(m::size_t* ran, int value) {
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return value;
}

m::task<void, traits> cancellation_child(m::size_t* cancelled,
                                         m::size_t* completed) {
  if (co_await m::cancel_point{})
    m::atomic_fetch_add(cancelled, m::size_t{1}, m::memory_order::release);
  m::atomic_fetch_add(completed, m::size_t{1}, m::memory_order::release);
  co_return;
}

struct manual_gate {
  std::coroutine_handle<> suspended{};

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) noexcept { suspended = h; }
  void await_resume() const noexcept {}
};

m::task<void, traits> gated_child(manual_gate* gate, m::size_t* cancelled,
                                  m::size_t* completed) {
  co_await *gate;
  if (co_await m::cancel_point{})
    m::atomic_fetch_add(cancelled, m::size_t{1}, m::memory_order::release);
  m::atomic_fetch_add(completed, m::size_t{1}, m::memory_order::release);
  co_return;
}

::timespec deadline_after_ms(long milliseconds) noexcept {
  ::timespec result{};
  CHECK(::clock_gettime(CLOCK_MONOTONIC, &result) == 0);
  result.tv_nsec += milliseconds * 1'000'000L;
  if (result.tv_nsec >= 1'000'000'000L) {
    ++result.tv_sec;
    result.tv_nsec -= 1'000'000'000L;
  }
  return result;
}

void test_exact_and_short_prepare() {
  fixture f;
  manual_executor executor;
  auto required = scope_type::requirements(2);
  CHECK(required.has_value());
  CHECK(required->slot_count == 2);
  CHECK(required->object_count == 3);

  auto reservation = f.domain.try_reserve(2, 4096);
  CHECK(reservation.has_value());
  auto short_region =
      m::borrowed_region<typename scope_type::storage_tag>::try_make(
          scope_backing, required->backing_bytes - 1, required->alignment);
  CHECK(short_region.has_value());
  auto short_result = scope_type::try_prepare(
      *short_region, m::executor_ref{executor}, m::move(*reservation), 2);
  CHECK(!short_result.has_value());
  CHECK(short_result.error() == m::resource_errc::insufficient_bytes);
  CHECK(reservation->valid());
  CHECK(reservation->remaining() == 2);

  auto exact_region =
      m::borrowed_region<typename scope_type::storage_tag>::try_make(
          scope_backing, required->backing_bytes, required->alignment);
  CHECK(exact_region.has_value());
  auto exact = scope_type::try_prepare(*exact_region, m::executor_ref{executor},
                                       m::move(*reservation), 2);
  CHECK(exact.has_value());
  CHECK(exact->capacity() == 2);
  CHECK(exact->try_join());
}

void test_lazy_capacity_and_completion() {
  fixture f;
  manual_executor executor;
  auto scope = f.make_scope(executor, 2);
  m::size_t factory_calls{};
  m::size_t ran{};

  auto spawn = [&](int value) {
    return scope.try_spawn([&]() {
      ++factory_calls;
      return immediate_child(&ran, value);
    });
  };
  CHECK(spawn(1).has_value());
  CHECK(spawn(2).has_value());
  auto rejected = spawn(3);
  CHECK(!rejected.has_value());
  CHECK(rejected.error() == m::resource_errc::capacity_exhausted);
  CHECK(factory_calls == 2);
  CHECK(scope.snapshot().current == 2);
  CHECK(!scope.try_join());

  executor.run_all();
  scope.join();
  CHECK(ran == 2);
  CHECK(scope.successful_spawns() == 2);
  CHECK(scope.completions() == 2);
  auto snapshot = scope.snapshot();
  CHECK(snapshot.current == 0);
  CHECK(snapshot.high_water == 2);
  CHECK(snapshot.rejections == 1);
  CHECK(executor.drain_destroy(8) == 2);
}

void test_queue_rejection_starts_nothing() {
  fixture f;
  manual_executor executor;
  executor.reject = true;
  auto scope = f.make_scope(executor, 1);
  m::size_t ran{};
  auto result = scope.try_spawn([&] { return immediate_child(&ran, 1); });
  CHECK(!result.has_value());
  CHECK(result.error() == m::resource_errc::base_rejected);
  CHECK(ran == 0);
  CHECK(scope.snapshot().current == 0);
  CHECK(scope.successful_spawns() == 0);
  CHECK(scope.try_join());
}

void test_throwing_factory_rolls_back_admission() {
#if defined(__cpp_exceptions)
  fixture f;
  manual_executor executor;
  auto scope = f.make_scope(executor, 1);
  m::size_t factory_calls{};
  m::size_t ran{};
  bool caught{};
  try {
    (void)scope.try_spawn([&]() -> m::task<int, traits> {
      ++factory_calls;
      throw 17;
    });
  } catch (int value) {
    caught = value == 17;
  }
  CHECK(caught);
  CHECK(factory_calls == 1);
  CHECK(scope.snapshot().current == 0);

  auto admitted = scope.try_spawn([&] { return immediate_child(&ran, 9); });
  CHECK(admitted.has_value());
  executor.run_all();
  scope.join();
  CHECK(ran == 1);
  CHECK(executor.drain_destroy(8) == 1);
#endif
}

void test_cancellation_propagates() {
  fixture f;
  manual_executor executor;
  auto scope = f.make_scope(executor, 2);
  m::size_t cancelled{};
  m::size_t completed{};
  CHECK(
      scope
          .try_spawn([&] { return cancellation_child(&cancelled, &completed); })
          .has_value());
  CHECK(
      scope
          .try_spawn([&] { return cancellation_child(&cancelled, &completed); })
          .has_value());
  CHECK(scope.request_cancel());
  executor.run_all();
  scope.join();
  CHECK(cancelled == 2);
  CHECK(completed == 2);
  CHECK(executor.drain_destroy(8) == 2);
}

void test_deadline_preserves_outstanding_scope() {
  fixture f;
  manual_executor executor;
  auto scope = f.make_scope(executor, 1);
  manual_gate gate;
  m::size_t cancelled{};
  m::size_t completed{};
  CHECK(
      scope
          .try_spawn([&] { return gated_child(&gate, &cancelled, &completed); })
          .has_value());
  CHECK(executor.run_one());
  CHECK(gate.suspended);

  auto status = scope.join_until(deadline_after_ms(5));
  CHECK(status == m::task_scope_join_status::deadline_reached);
  CHECK(scope.snapshot().current == 1);
  CHECK(scope.request_cancel());
  gate.suspended.resume();
  scope.join();
  CHECK(cancelled == 1);
  CHECK(completed == 1);
  CHECK(executor.drain_destroy(8) == 1);
}

bool live_scope_destructor_traps() {
  auto pid = ::fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    fixture f;
    manual_executor executor;
    manual_gate gate;
    m::size_t cancelled{};
    m::size_t completed{};
    {
      auto scope = f.make_scope(executor, 1);
      auto spawned = scope.try_spawn(
          [&] { return gated_child(&gate, &cancelled, &completed); });
      if (!spawned) ::_exit(2);
      if (!executor.run_one() || !gate.suspended) ::_exit(3);
    }
    ::_exit(0);
  }
  int status{};
  CHECK(::waitpid(pid, &status, 0) == pid);
  return WIFSIGNALED(status) &&
         (WTERMSIG(status) == SIGILL || WTERMSIG(status) == SIGTRAP ||
          WTERMSIG(status) == SIGABRT);
}

struct completion_pause {
  scope_type* scope{};
  fixture* prepared{};
  manual_executor* executor{};
  m::size_t entered{}, release{}, reconstructing{}, reconstructed{};
};
completion_pause* active_pause{};

void pause_completion() noexcept {
  auto& pause = *active_pause;
  m::atomic_store(&pause.entered, m::size_t{1}, m::memory_order::release);
  while (!m::atomic_load(&pause.release, m::memory_order::acquire))
    ::sched_yield();
}
bool wait_flag(m::size_t* flag) noexcept {
  auto deadline = deadline_after_ms(5000);
  while (!m::atomic_load(flag, m::memory_order::acquire)) {
    ::timespec now{};
    if (::clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
        now.tv_sec > deadline.tv_sec ||
        (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
      return false;
    ::sched_yield();
  }
  return true;
}
void* finish_paused_child(void* context) {
  static_cast<completion_pause*>(context)->executor->run_all();
  return nullptr;
}
void* reconstruct_paused_scope(void* context) {
  auto& pause = *static_cast<completion_pause*>(context);
  m::atomic_store(&pause.reconstructing, m::size_t{1}, m::memory_order::release);
  pause.scope->join();
  *pause.scope = scope_type{};
  *pause.scope = pause.prepared->make_scope(*pause.executor, 1);
  m::atomic_store(&pause.reconstructed, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

void test_completion_tail_guards_same_region_reconstruction(bool cancel) {
  fixture f;
  manual_executor executor;
  auto scope = f.make_scope(executor, 1);
  m::size_t cancelled{}, completed{};
  CHECK(scope.try_spawn([&] {
    return cancellation_child(&cancelled, &completed);
  }).has_value());
  if (cancel) CHECK(scope.request_cancel());
  completion_pause pause{&scope, &f, &executor};
  active_pause = &pause;
  m::task_scope_detail::completion_pause_hook = &pause_completion;
  pthread_t worker{}, rebuilder{};
  CHECK(::pthread_create(&worker, nullptr, &finish_paused_child, &pause) == 0);
  CHECK(wait_flag(&pause.entered));
  // The child body is complete, but the callback still has state accesses.
  CHECK(scope.snapshot().current == 0);
  CHECK(::pthread_create(&rebuilder, nullptr, &reconstruct_paused_scope, &pause) == 0);
  CHECK(wait_flag(&pause.reconstructing));
  ::timespec observation{0, 10'000'000};
  while (::nanosleep(&observation, &observation) != 0 && errno == EINTR) {}
  CHECK(m::atomic_load(&pause.reconstructed, m::memory_order::acquire) == 0);
  m::atomic_store(&pause.release, m::size_t{1}, m::memory_order::release);
  CHECK(::pthread_join(worker, nullptr) == 0);
  CHECK(::pthread_join(rebuilder, nullptr) == 0);
  m::task_scope_detail::completion_pause_hook = nullptr;
  active_pause = nullptr;
  CHECK(pause.reconstructed == 1);
  // No old callback may increment the newly constructed scope's epoch.
  auto* state = reinterpret_cast<m::task_scope_detail::state<traits>*>(scope_backing);
  CHECK(m::atomic_load(&state->completion_epoch, m::memory_order::acquire) == 0);
  CHECK(scope.snapshot().current == 0 && scope.completions() == 0);
  CHECK(completed == 1 && cancelled == m::size_t(cancel));
  CHECK(executor.drain_destroy(8) == 1);
  m::size_t ran{};
  CHECK(scope.try_spawn([&] { return immediate_child(&ran, 7); }).has_value());
  executor.run_all();
  scope.join();
  CHECK(ran == 1 && scope.completions() == 1);
  CHECK(executor.drain_destroy(8) == 1);
}

}  // namespace

int main() {
  test_exact_and_short_prepare();
  test_lazy_capacity_and_completion();
  test_queue_rejection_starts_nothing();
  test_throwing_factory_rolls_back_admission();
  test_cancellation_propagates();
  test_deadline_preserves_outstanding_scope();
  test_completion_tail_guards_same_region_reconstruction(false);
  test_completion_tail_guards_same_region_reconstruction(true);
  CHECK(live_scope_destructor_traps());
  return m::test::report("test_task_scope");
}
