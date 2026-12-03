#include <ogi/coro/task.hpp>

#include <coroutine>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/spinlock.hpp>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

namespace m = ogi;

using ogi::cpu_trait;
using ogi::hybrid_trait;
using ogi::inline_trait;
using ogi::task;

struct manual_async_trait {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::shared_queue;
  static constexpr ogi::priority_t priority = 1;
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::none;
  static constexpr ogi::context_kind context = ogi::context_kind::tls_only;
  static constexpr ogi::error_kind error_mode = ogi::error_kind::fail_fast;
  using frame_provider = ogi::hosted_cache_aligned_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};
static_assert(ogi::validate_coro_trait_dag<manual_async_trait>());
static_assert(ogi::coro_continuation_policy<manual_async_trait>() ==
              ogi::continuation_policy::scheduled);

using dispatch_async_trait =
    ogi::dispatch_continuation_trait<manual_async_trait>;
using scheduled_async_trait =
    ogi::scheduled_continuation_trait<dispatch_async_trait>;

struct priority_dispatch_trait : dispatch_async_trait {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::work_stealing;
  static constexpr ogi::priority_t priority = 2;
};
static_assert(ogi::validate_coro_trait_dag<priority_dispatch_trait>());

struct cancel_dispatch_trait : dispatch_async_trait {
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::stop_token;
  static constexpr ogi::context_kind context = ogi::context_kind::io_env;
};
static_assert(ogi::validate_coro_trait_dag<cancel_dispatch_trait>());

struct manual_executor {
  static constexpr m::size_t cap = 8;

  std::coroutine_handle<> destroy_q[cap]{};
  mutable m::spinlock destroy_lock;
  m::size_t destroy_head = 0;
  m::size_t destroy_tail = 0;
  m::size_t final_destroy_enqueues = 0;

  void post(std::coroutine_handle<>) { m::trap(); }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return h;
  }

  bool running_in_this_thread() const noexcept { return true; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    destroy_lock.lock();
    auto idx = destroy_tail;
    if (idx >= cap) m::trap();
    destroy_q[idx] = h;
    ++destroy_tail;
    destroy_lock.unlock();
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    m::atomic_fetch_add(&final_destroy_enqueues, m::size_t{1},
                        m::memory_order::release);
    enqueue_destroy(h);
  }

  m::size_t drain_destroy(m::size_t n) noexcept {
    m::size_t drained = 0;
    while (drained < n) {
      std::coroutine_handle<> h{};
      destroy_lock.lock();
      if (destroy_head == destroy_tail) {
        destroy_lock.unlock();
        break;
      }
      h = destroy_q[destroy_head];
      destroy_q[destroy_head] = {};
      ++destroy_head;
      ++drained;
      destroy_lock.unlock();
      if (h) h.destroy();
    }
    return drained;
  }

  m::size_t queued_destroy_count() const noexcept {
    destroy_lock.lock();
    auto count = destroy_tail - destroy_head;
    destroy_lock.unlock();
    return count;
  }
};

struct routing_executor {
  static constexpr m::size_t cap = 16;

  std::coroutine_handle<> work[cap]{};
  std::coroutine_handle<> destroy[cap]{};
  m::size_t work_head{};
  m::size_t work_tail{};
  m::size_t destroy_head{};
  m::size_t destroy_tail{};
  m::size_t posts{};
  m::size_t dispatches{};
  bool running{};

  bool try_post(std::coroutine_handle<> h) noexcept {
    if (work_tail - work_head == cap) return false;
    work[work_tail % cap] = h;
    ++work_tail;
    ++posts;
    return true;
  }

  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) m::trap();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    ++dispatches;
    if (running) return h;
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept { return running; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (!h) return;
    if (destroy_tail - destroy_head == cap) m::trap();
    destroy[destroy_tail % cap] = h;
    ++destroy_tail;
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    enqueue_destroy(h);
  }

  m::size_t drain_destroy(m::size_t maximum) noexcept {
    m::size_t count = 0;
    while (count != maximum && destroy_head != destroy_tail) {
      auto h = destroy[destroy_head % cap];
      ++destroy_head;
      h.destroy();
      ++count;
    }
    return count;
  }

  bool pump_one() noexcept {
    if (work_head == work_tail) return false;
    auto h = work[work_head % cap];
    ++work_head;
    {
      m::detail::current_owner_guard owner{m::executor_ref{*this}};
      running = true;
      h.resume();
      running = false;
    }
    drain_destroy(cap);
    return true;
  }
};

static_assert(m::Executor<routing_executor>);

struct destroy_probe {
  m::size_t* destroyed = nullptr;
  bool active = true;

  explicit destroy_probe(m::size_t* d = nullptr) noexcept : destroyed{d} {}
  destroy_probe(const destroy_probe&) = delete;
  destroy_probe& operator=(const destroy_probe&) = delete;
  destroy_probe(destroy_probe&& other) noexcept
      : destroyed{other.destroyed}, active{other.active} {
    other.active = false;
  }
  destroy_probe& operator=(destroy_probe&&) = delete;

  ~destroy_probe() noexcept {
    if (active && destroyed)
      m::atomic_fetch_add(destroyed, m::size_t{1}, m::memory_order::release);
  }
};

struct suspend_slot {
  std::coroutine_handle<> h{};
  m::size_t suspended = 0;
};

struct suspend_once {
  suspend_slot* slot;

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) const noexcept {
    slot->h = h;
    m::atomic_store(&slot->suspended, m::size_t{1}, m::memory_order::release);
  }
  void await_resume() const noexcept {}
};

struct sleeper_registration_state {
  m::size_t entered{};
  m::size_t release{};
};

void pause_after_sleeper_registration(void* object) noexcept {
  auto* state = static_cast<sleeper_registration_state*>(object);
  m::atomic_store(&state->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
}

using manual_void_task = task<void, manual_async_trait>;

// ── test coroutines ──────────────────────────────────────────

task<int, inline_trait> returns_42() { co_return 42; }

task<void, inline_trait> returns_void() { co_return; }

task<int, inline_trait> inner_7() { co_return 7; }

task<int, inline_trait> outer_awaits_inner() {
  int v = co_await inner_7();
  co_return v + 3;
}

task<int, inline_trait> leaf() { co_return 1; }

task<int, inline_trait> middle() {
  int v = co_await leaf();
  co_return v * 10;
}

task<int, inline_trait> top() {
  int v = co_await middle();
  co_return v + 5;
}

task<void, inline_trait> never_started_destroy_probe(destroy_probe probe) {
  (void)probe;
  co_return;
}

task<destroy_probe, inline_trait> completed_inline_destroy_probe(
    m::size_t* destroyed) {
  co_return destroy_probe{destroyed};
}

task<destroy_probe, manual_async_trait> completed_async_destroy_probe(
    m::size_t* destroyed) {
  co_return destroy_probe{destroyed};
}

manual_void_task in_flight_destroy_probe(suspend_slot* slot, m::size_t* resumed,
                                         destroy_probe probe) {
  (void)probe;
  co_await suspend_once{slot};
  m::atomic_store(resumed, m::size_t{1}, m::memory_order::release);
  co_return;
}

manual_void_task final_completion_probe() { co_return; }

template <class T>
m::task<int, T> routed_child(routing_executor* expected_executor,
                             m::size_t* child_affinity, m::size_t* destroyed) {
  destroy_probe lifetime{destroyed};
  m::atomic_store(
      child_affinity,
      expected_executor->running_in_this_thread() ? m::size_t{1} : m::size_t{0},
      m::memory_order::release);
  co_return 41;
}

template <typename ParentTraits, typename ChildTraits>
m::task<void, ParentTraits> routed_parent(routing_executor* child_executor,
                                          routing_executor* parent_executor,
                                          m::size_t* child_affinity,
                                          m::size_t* parent_affinity,
                                          m::size_t* destroyed,
                                          m::size_t* result, m::size_t* done) {
  auto value = co_await routed_child<ChildTraits>(child_executor,
                                                  child_affinity, destroyed);
  m::atomic_store(result, static_cast<m::size_t>(value),
                  m::memory_order::release);
  m::atomic_store(
      parent_affinity,
      parent_executor->running_in_this_thread() ? m::size_t{1} : m::size_t{0},
      m::memory_order::release);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

m::task<int, cancel_dispatch_trait> routed_cancel_child(
    routing_executor* expected_executor, m::size_t* child_affinity,
    m::size_t* destroyed) {
  destroy_probe lifetime{destroyed};
  m::atomic_store(
      child_affinity,
      expected_executor->running_in_this_thread() ? m::size_t{1} : m::size_t{0},
      m::memory_order::release);
  if (co_await m::cancel_point{}) co_return -1;
  co_return 41;
}

m::task<void, cancel_dispatch_trait> routed_cancel_parent(
    routing_executor* child_executor, routing_executor* parent_executor,
    m::size_t* child_affinity, m::size_t* parent_affinity, m::size_t* destroyed,
    int* result, m::size_t* done) {
  auto value =
      co_await routed_cancel_child(child_executor, child_affinity, destroyed);
  m::atomic_store(result, value, m::memory_order::release);
  m::atomic_store(
      parent_affinity,
      parent_executor->running_in_this_thread() ? m::size_t{1} : m::size_t{0},
      m::memory_order::release);
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

struct final_completion_order {
  manual_executor* executor;
  m::size_t callbacks{};
  m::size_t saw_transferred_owner{};

  static void complete(void* object) noexcept {
    auto* state = static_cast<final_completion_order*>(object);
    if (m::atomic_load(&state->executor->final_destroy_enqueues,
                       m::memory_order::acquire) == 1)
      m::atomic_store(&state->saw_transferred_owner, m::size_t{1},
                      m::memory_order::release);
    m::atomic_fetch_add(&state->callbacks, m::size_t{1},
                        m::memory_order::release);
  }
};

struct destroy_thread_args {
  m::joining_task<void, manual_async_trait>* task;
  m::size_t* entered;
  m::size_t* returned;
};

static void* destroy_task_thread(void* p) {
  auto* args = static_cast<destroy_thread_args*>(p);
  m::atomic_store(args->entered, m::size_t{1}, m::memory_order::release);
  delete args->task;
  m::atomic_store(args->returned, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

// ── promise size checks ─────────────────────────────────────

static_assert(sizeof(task<int, cpu_trait>::promise_type) <
              sizeof(task<int, hybrid_trait>::promise_type));

// ── main ─────────────────────────────────────────────────────

int main() {
  // 1. manual drive — co_return value, extract from promise
  {
    auto t = returns_42();
    t.handle().resume();
    CHECK(t.handle().done(), "manual done");
    CHECK(t.handle().promise().result() == 42, "manual value");
  }
  printf("PASS: manual_drive\n");

  // 2. void lifecycle — co_return, verify done
  {
    auto t = returns_void();
    t.handle().resume();
    CHECK(t.handle().done(), "void done");
  }
  printf("PASS: void_lifecycle\n");

  // 3. symmetric transfer — parent co_awaits child
  {
    auto t = outer_awaits_inner();
    t.handle().resume();
    CHECK(t.handle().done(), "transfer done");
    CHECK(t.handle().promise().result() == 10, "transfer value");
  }
  printf("PASS: symmetric_transfer\n");

  // 4. two-deep chain — outer → middle → inner
  {
    auto t = top();
    t.handle().resume();
    CHECK(t.handle().done(), "chain done");
    CHECK(t.handle().promise().result() == 15, "chain value");
  }
  printf("PASS: two_deep_chain\n");

  // 5. promise size — compile-time (static_assert above)
  printf("PASS: promise_size\n");

  // 6. never-started destruction is immediate frame destruction.  It must not
  //    wait for executor progress or enqueue through the inline destroy owner.
  {
    m::size_t destroyed = 0;
    m::detail::inline_owner().reset_destroyed_count();
    {
      auto t = never_started_destroy_probe(destroy_probe{&destroyed});
      CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 0,
            "never started not destroyed before scope exit");
    }
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "never started destroyed immediately");
    CHECK(m::detail::inline_owner().destroyed_count() == 0,
          "never started did not enqueue destroy");
  }
  printf("PASS: never_started_destroy\n");

  // 7. completed inline tasks are enqueued to the inline destroy owner when
  //    the owning task object is destroyed after final suspend.
  {
    m::size_t destroyed = 0;
    m::detail::inline_owner().reset_destroyed_count();
    {
      auto t = completed_inline_destroy_probe(&destroyed);
      t.handle().resume();
      CHECK(t.handle().done(), "completed inline done");
      CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 0,
            "completed inline frame still alive before task destruction");
    }
    CHECK(m::detail::inline_owner().destroyed_count() == 1,
          "completed inline enqueue destroy");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "completed inline frame destroyed");
  }
  printf("PASS: completed_inline_destroy\n");

  // 8. completed async roots with no waiter enqueue at final_suspend.  The
  //    task object may then be destroyed before the owner drains that queue.
  {
    manual_executor exec;
    m::size_t destroyed = 0;
    {
      m::detail::current_owner_guard owner{m::executor_ref{exec}};
      auto t = completed_async_destroy_probe(&destroyed);
      t.handle().resume();
      CHECK(t.handle().done(), "completed async done");
      CHECK(exec.queued_destroy_count() == 1,
            "completed async final suspend enqueued destroy");
      CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 0,
            "completed async frame not drained yet");
    }
    CHECK(exec.queued_destroy_count() == 1,
          "completed async task dtor did not double enqueue");
    CHECK(exec.drain_destroy(8) == 1, "completed async drain one");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "completed async frame destroyed by owner drain");
  }
  printf("PASS: completed_async_destroy\n");

  // 9. A final-completion observer runs only after done publication and
  //    no-waiter destruction ownership transfer.
  {
    manual_executor exec;
    final_completion_order order{&exec};
    manual_void_task t;
    {
      m::detail::current_owner_guard owner{m::executor_ref{exec}};
      t = final_completion_probe();
    }
    t.set_final_completion({&order, &final_completion_order::complete});
    auto handle = t.release();
    handle.resume();
    CHECK(m::atomic_load(&order.callbacks, m::memory_order::acquire) == 1,
          "final completion fired once");
    CHECK(m::atomic_load(&order.saw_transferred_owner,
                         m::memory_order::acquire) == 1,
          "final completion follows destroy ownership transfer");
    CHECK(exec.drain_destroy(1) == 1, "final completion probe frame drained");
  }
  printf("PASS: final_completion_after_owner_transfer\n");

  // 10. Ordinary task destruction never waits: destroying a live started task
  //    fails fast instead of silently becoming an unbounded join.
  {
    auto pid = ::fork();
    CHECK(pid >= 0, "live task destructor fork");
    if (pid == 0) {
      manual_executor exec;
      suspend_slot slot;
      m::size_t resumed = 0;
      m::size_t destroyed = 0;
      {
        m::detail::current_owner_guard owner{m::executor_ref{exec}};
        auto t =
            in_flight_destroy_probe(&slot, &resumed, destroy_probe{&destroyed});
        t.handle().resume();
      }
      _exit(EXIT_SUCCESS);
    }
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid, "live task destructor waitpid");
    CHECK(WIFSIGNALED(status) &&
              (WTERMSIG(status) == SIGILL || WTERMSIG(status) == SIGTRAP ||
               WTERMSIG(status) == SIGABRT),
          "live task destructor traps");
  }
  printf("PASS: in_flight_destroy_traps\n");

  // 11. The explicitly named joining_task compatibility owner retains the
  //     old cooperative cancel/join behavior when a caller deliberately asks
  //     for it. The test guarantees progress after the join waiter installs.
  {
    manual_executor exec;
    suspend_slot slot;
    m::size_t resumed = 0;
    m::size_t destroyed = 0;
    m::size_t destroy_entered = 0;
    m::size_t destroy_returned = 0;

    m::joining_task<void, manual_async_trait>* t = nullptr;
    {
      m::detail::current_owner_guard owner{m::executor_ref{exec}};
      t = new m::joining_task<void, manual_async_trait>{
          in_flight_destroy_probe(&slot, &resumed, destroy_probe{&destroyed})};
    }

    auto h = t->get().handle();
    h.resume();
    m::detail::bounded_spin_until([&] {
      return m::atomic_load(&slot.suspended, m::memory_order::acquire) == 1;
    });
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 0,
          "in-flight frame alive while suspended");

    destroy_thread_args args{t, &destroy_entered, &destroy_returned};
    pthread_t destroyer{};
    CHECK(pthread_create(&destroyer, nullptr, &destroy_task_thread, &args) == 0,
          "destroy thread create");
    m::detail::bounded_spin_until([&] {
      return m::atomic_load(&destroy_entered, m::memory_order::acquire) == 1;
    });
    m::detail::bounded_spin_until([&] {
      return (m::atomic_load(&h.promise().final_state.word,
                             m::memory_order::acquire) &
              m::uint32_t{1}) != 0;
    });
    CHECK(m::atomic_load(&destroy_returned, m::memory_order::acquire) == 0,
          "in-flight destruction is waiting");

    h.resume();
    CHECK(pthread_join(destroyer, nullptr) == 0, "destroy thread join");
    CHECK(m::atomic_load(&resumed, m::memory_order::acquire) == 1,
          "in-flight coroutine resumed to completion");
    CHECK(m::atomic_load(&destroy_returned, m::memory_order::acquire) == 1,
          "in-flight destruction returned after completion");
    CHECK(exec.queued_destroy_count() == 1,
          "in-flight waiter enqueued destroy after join");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 0,
          "in-flight frame not drained before explicit drain");
    CHECK(exec.drain_destroy(8) == 1, "in-flight drain one");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "in-flight frame destroyed by owner drain");
  }
  printf("PASS: explicit_joining_task_destroy\n");

  // 12. The named dispatch policy symmetric-transfers a homogeneous
  //     same-executor edge. Completion publication is visible before parent
  //     resume, the child frame is reclaimed on its owner without queueing,
  //     and the async waiter never causes a futex wake.
  {
    routing_executor exec;
    m::size_t child_affinity = 0;
    m::size_t parent_affinity = 0;
    m::size_t destroyed = 0;
    m::size_t result = 0;
    m::size_t done = 0;
    m::spawn_detached(exec, [&] {
      return routed_parent<dispatch_async_trait, dispatch_async_trait>(
          &exec, &exec, &child_affinity, &parent_affinity, &destroyed, &result,
          &done);
    });
    m::detail::reset_futex_test_counters();
    CHECK(exec.pump_one(), "same executor root pumped");
    auto futex = m::detail::read_futex_test_counters();
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == 1,
          "same executor completed in one resume");
    CHECK(m::atomic_load(&result, m::memory_order::acquire) == 41,
          "same executor result visible");
    CHECK(child_affinity == 1 && parent_affinity == 1,
          "same executor affinity");
    CHECK(destroyed == 1, "same executor child destroyed before parent done");
    CHECK(exec.posts == 1, "same executor continuation not posted");
    CHECK(exec.dispatches == 1, "same executor continuation dispatched");
    CHECK(futex.wake_ones == 0 && futex.wake_alls == 0,
          "same executor async edge did not wake futex");
  }
  printf("PASS: same_executor_dispatch_visibility_destroy\n");

  // 13. A genuine cross-executor edge retains one post to the parent's owner.
  //     The child frame remains owned by the child executor and is reclaimed
  //     there after the parent consumes the result.
  {
    routing_executor parent;
    routing_executor child;
    m::size_t child_affinity = 0;
    m::size_t parent_affinity = 0;
    m::size_t destroyed = 0;
    m::size_t result = 0;
    m::size_t done = 0;
    std::coroutine_handle<> root;
    {
      m::detail::current_owner_guard owner{m::executor_ref{parent}};
      auto task = routed_parent<dispatch_async_trait, dispatch_async_trait>(
          &child, &parent, &child_affinity, &parent_affinity, &destroyed,
          &result, &done);
      root = task.release();
    }
    child.post(root);
    m::detail::reset_futex_test_counters();
    CHECK(child.pump_one(), "cross executor child pumped");
    CHECK(done == 0 && parent.posts == 1,
          "cross executor continuation stayed scheduled");
    CHECK(parent.pump_one(), "cross executor parent pumped");
    child.drain_destroy(routing_executor::cap);
    auto futex = m::detail::read_futex_test_counters();
    CHECK(done == 1 && result == 41, "cross executor result visible");
    CHECK(child_affinity == 1 && parent_affinity == 1,
          "cross executor affinity");
    CHECK(destroyed == 1, "cross executor child destroyed by owner");
    CHECK(parent.posts == 1 && parent.dispatches == 0,
          "cross executor used exactly one post");
    CHECK(futex.wake_ones == 0 && futex.wake_alls == 0,
          "cross executor async edge did not wake futex");
  }
  printf("PASS: cross_executor_post_visibility_destroy\n");

  // 14. An explicit scheduled trait and any priority-bearing transition stay
  //     observably scheduled even when both tasks share an executor identity.
  {
    auto check_scheduled = []<typename ParentTraits, typename ChildTraits>() {
      routing_executor exec;
      m::size_t child_affinity = 0;
      m::size_t parent_affinity = 0;
      m::size_t destroyed = 0;
      m::size_t result = 0;
      m::size_t done = 0;
      m::spawn_detached(exec, [&] {
        return routed_parent<ParentTraits, ChildTraits>(
            &exec, &exec, &child_affinity, &parent_affinity, &destroyed,
            &result, &done);
      });
      if (!exec.pump_one()) return false;
      if (done != 0 || exec.posts != 2) return false;
      if (!exec.pump_one()) return false;
      return done == 1 && result == 41 && destroyed == 1 &&
             exec.dispatches == 0;
    };
    CHECK((check_scheduled.template
           operator()<scheduled_async_trait, scheduled_async_trait>()),
          "explicit scheduled policy");
    CHECK((check_scheduled.template
           operator()<priority_dispatch_trait, dispatch_async_trait>()),
          "priority transition scheduled");
  }
  printf("PASS: explicit_and_priority_continuations_scheduled\n");

  // 15. Parent cancellation is bridged into the awaited child independently
  //     of whether continuation placement dispatches or posts.
  {
    auto run_case = [](bool cross_executor) {
      routing_executor parent;
      routing_executor child;
      auto* child_executor = cross_executor ? &child : &parent;
      m::size_t child_affinity = 0;
      m::size_t parent_affinity = 0;
      m::size_t destroyed = 0;
      int result = 0;
      m::size_t done = 0;
      m::stop_source source;
      source.request_stop();
      std::coroutine_handle<> root;
      {
        m::detail::current_owner_guard owner{m::executor_ref{parent}};
        auto task =
            routed_cancel_parent(child_executor, &parent, &child_affinity,
                                 &parent_affinity, &destroyed, &result, &done);
        task.set_parent_token(source.get_token());
        root = task.release();
      }
      child_executor->post(root);
      if (!child_executor->pump_one()) return false;
      if (cross_executor && !parent.pump_one()) return false;
      child_executor->drain_destroy(routing_executor::cap);
      return done == 1 && result == -1 && child_affinity == 1 &&
             parent_affinity == 1 && destroyed == 1 &&
             (cross_executor ? parent.posts == 1 && parent.dispatches == 0
                             : parent.posts == 1 && parent.dispatches == 1);
    };
    CHECK(run_case(false), "same executor cancellation bridge");
    CHECK(run_case(true), "cross executor cancellation bridge");
  }
  printf("PASS: same_and_cross_executor_cancellation\n");

  // 16. Force completion after the blocking joiner publishes sleeper-present
  //     but before it enters the native wait. Final suspend performs exactly
  //     one wake; the late wait observes the changed word and cannot sleep.
  {
    manual_executor exec;
    suspend_slot slot;
    m::size_t resumed = 0;
    m::size_t destroyed = 0;
    m::size_t destroy_entered = 0;
    m::size_t destroy_returned = 0;
    sleeper_registration_state sleeper;
    m::detail::task_wait_test_hooks hooks{&pause_after_sleeper_registration,
                                          &sleeper};
    m::atomic_store(&m::detail::active_task_wait_test_hooks, &hooks,
                    m::memory_order::release);

    m::joining_task<void, manual_async_trait>* t = nullptr;
    {
      m::detail::current_owner_guard owner{m::executor_ref{exec}};
      t = new m::joining_task<void, manual_async_trait>{
          in_flight_destroy_probe(&slot, &resumed, destroy_probe{&destroyed})};
    }
    auto h = t->get().handle();
    h.resume();
    destroy_thread_args args{t, &destroy_entered, &destroy_returned};
    m::detail::reset_futex_test_counters();
    pthread_t destroyer{};
    CHECK(pthread_create(&destroyer, nullptr, &destroy_task_thread, &args) == 0,
          "sleeper race destroy thread create");
    m::detail::bounded_spin_until([&] {
      return m::atomic_load(&sleeper.entered, m::memory_order::acquire) == 1;
    });
    CHECK(m::atomic_load(&h.promise().final_state.word,
                         m::memory_order::acquire) == 5,
          "sleeper-present state published");
    h.resume();
    auto before_wait = m::detail::read_futex_test_counters();
    CHECK(before_wait.wake_ones == 1 && before_wait.waits == 0,
          "completion gated one wake on sleeper presence");
    m::atomic_store(&sleeper.release, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(destroyer, nullptr) == 0,
          "sleeper race destroy thread join");
    m::atomic_store(&m::detail::active_task_wait_test_hooks,
                    static_cast<m::detail::task_wait_test_hooks*>(nullptr),
                    m::memory_order::release);
    auto after_wait = m::detail::read_futex_test_counters();
    CHECK(after_wait.wake_ones == 1 && after_wait.waits == 1,
          "sleeper race one wake and one mismatch wait attempt");
    CHECK(m::atomic_load(&destroy_returned, m::memory_order::acquire) == 1,
          "sleeper race join returned");
    CHECK(m::atomic_load(&h.promise().final_state.word,
                         m::memory_order::acquire) == 3,
          "sleeper bit cleared after join");
    CHECK(exec.drain_destroy(8) == 1, "sleeper race frame drain");
    CHECK(destroyed == 1, "sleeper race frame destroyed");
  }
  printf("PASS: sleeper_present_completion_before_wait\n");

  return EXIT_SUCCESS;
}
