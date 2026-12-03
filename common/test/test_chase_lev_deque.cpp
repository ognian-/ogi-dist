#include <coroutine>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <time.h>

#define OGI_TEST_CHASE_LEV_DEQUE_HOOKS 1

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/chase_lev_deque.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/test.hpp>
#include <ogi/type_traits.hpp>

namespace m = ogi;

// ── reusable Chase-Lev test helpers ────────────────────────────────

static long elapsed_ms_since(timespec start) noexcept {
  timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (now.tv_sec - start.tv_sec) * 1000 +
         (now.tv_nsec - start.tv_nsec) / 1000000;
}

static long wait_timeout_ms() noexcept {
#if defined(OGI_TSAN)
  return 30000;
#else
  return ogi::test::slow() ? 30000 : 5000;
#endif
}

static bool wait_until_equal(m::size_t* value, m::size_t target,
                             char const* label) noexcept {
  timespec start;
  clock_gettime(CLOCK_MONOTONIC, &start);
  for (;;) {
    auto current = m::atomic_load(value, m::memory_order::acquire);
    if (current == target) return true;
    if (elapsed_ms_since(start) > wait_timeout_ms()) {
      fprintf(stderr, "TIMEOUT [%s]: value=%zu target=%zu\n", label, current,
              target);
      return false;
    }
    sched_yield();
  }
}

static bool wait_until_changed(m::size_t* value, m::size_t old_value,
                               char const* label) noexcept {
  timespec start;
  clock_gettime(CLOCK_MONOTONIC, &start);
  for (;;) {
    auto current = m::atomic_load(value, m::memory_order::acquire);
    if (current != old_value) return true;
    if (elapsed_ms_since(start) > wait_timeout_ms()) {
      fprintf(stderr, "TIMEOUT [%s]: value stayed at %zu\n", label, old_value);
      return false;
    }
    sched_yield();
  }
}

static m::size_t scaled_count(m::size_t fast, m::size_t slow) noexcept {
  return ogi::test::slow() ? slow : fast;
}

struct atomic_once_counter {
  m::size_t value = 0;

  void reset() noexcept {
    m::atomic_store(&value, m::size_t{0}, m::memory_order::release);
  }

  bool mark() noexcept {
    return m::atomic_fetch_add(&value, m::size_t{1},
                               m::memory_order::acq_rel) == 0;
  }

  m::size_t load(
      m::memory_order order = m::memory_order::acquire) const noexcept {
    return m::atomic_load(&value, order);
  }
};

struct atomic_latch {
  m::size_t count;

  explicit atomic_latch(m::size_t initial) noexcept : count{initial} {}

  void count_down() noexcept {
    m::atomic_fetch_sub(&count, m::size_t{1}, m::memory_order::release);
  }

  bool wait(char const* label) noexcept {
    return wait_until_equal(&count, m::size_t{0}, label);
  }

  bool arrive_and_wait(char const* label) noexcept {
    count_down();
    return wait(label);
  }
};

struct spin_barrier {
  m::size_t const parties;
  m::size_t arrived = 0;
  m::size_t generation = 0;

  explicit spin_barrier(m::size_t party_count) noexcept
      : parties{party_count} {}

  bool arrive_and_wait(char const* label) noexcept {
    auto gen = m::atomic_load(&generation, m::memory_order::acquire);
    auto n =
        m::atomic_fetch_add(&arrived, m::size_t{1}, m::memory_order::acq_rel) +
        1;
    if (n == parties) {
      m::atomic_store(&arrived, m::size_t{0}, m::memory_order::relaxed);
      m::atomic_fetch_add(&generation, m::size_t{1}, m::memory_order::release);
      return true;
    }
    return wait_until_changed(&generation, gen, label);
  }
};

struct manual_task {
  struct promise_type {
    m::size_t id = 0;
    atomic_once_counter* resume_counters = nullptr;

    promise_type() noexcept = default;
    promise_type(m::size_t task_id, atomic_once_counter* counters) noexcept
        : id{task_id}, resume_counters{counters} {}

    manual_task get_return_object() noexcept {
      return manual_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { ogi::trap(); }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  handle_type handle{};

  manual_task() noexcept = default;
  explicit manual_task(handle_type h) noexcept : handle{h} {}

  manual_task(manual_task&& other) noexcept : handle{other.handle} {
    other.handle = {};
  }

  manual_task& operator=(manual_task&& other) noexcept {
    if (this != &other) {
      if (handle) handle.destroy();
      handle = other.handle;
      other.handle = {};
    }
    return *this;
  }

  ~manual_task() {
    if (handle) handle.destroy();
  }

  manual_task(const manual_task&) = delete;
  manual_task& operator=(const manual_task&) = delete;

  std::coroutine_handle<> raw() const noexcept { return handle; }
  m::size_t id() const noexcept { return handle.promise().id; }

  static m::size_t id_from(std::coroutine_handle<> h) noexcept {
    return handle_type::from_address(h.address()).promise().id;
  }
};

static manual_task make_manual_task(
    m::size_t id, atomic_once_counter* resume_counters = nullptr) {
  if (resume_counters) CHECK(resume_counters[id].mark());
  co_return;
}

static void resume_raw(std::coroutine_handle<> h) noexcept {
  if (h) h.resume();
}

// ── raw deque tests ────────────────────────────────────────────────

static void test_capacity_accessors() {
  CHECK(ogi::default_work_deque_capacity == 1024);
  CHECK(ogi::legacy_work_deque_capacity == (m::size_t{1} << 16));
  constexpr ogi::chase_lev_deque_options planned_defaults{};
  CHECK(planned_defaults.max_capacity == ogi::default_work_deque_capacity);
  auto planned_requirement = ogi::chase_lev_deque::requirements({});
  CHECK(planned_requirement);
  CHECK(planned_requirement->object_count == 1);
  CHECK(planned_requirement->slot_count == ogi::default_work_deque_capacity);
  ogi::owned_chase_lev_deque defaulted;
  CHECK(defaulted.capacity() == ogi::owned_chase_lev_deque::default_capacity);
  CHECK(defaulted.initial_capacity() ==
        ogi::owned_chase_lev_deque::default_capacity);
  CHECK(defaulted.max_capacity() ==
        ogi::owned_chase_lev_deque::default_max_capacity);
  CHECK(defaulted.empty());

  ogi::owned_chase_lev_deque bounded{8, 16};
  CHECK(bounded.capacity() == 8);
  CHECK(bounded.initial_capacity() == 8);
  CHECK(bounded.max_capacity() == 16);
  CHECK(bounded.empty());
}

static void test_planned_generations_and_typed_exhaustion() {
  constexpr ogi::chase_lev_deque_options options{4, 16};
  auto required = ogi::chase_lev_deque::requirements(options);
  CHECK(required);
  CHECK(required->object_count == 3);
  CHECK(required->slot_count == 4 + 8 + 16);
  CHECK(required->bound == m::resource_bound::exact);

  alignas(64) unsigned char storage[1024];
  for (auto& byte : storage) byte = 0xa5;
  CHECK(required->backing_bytes <= sizeof(storage));
  auto region = m::borrowed_region<ogi::chase_lev_deque_storage_tag>::try_make(
      storage, required->backing_bytes, required->alignment, {0xc1a5e});
  CHECK(region);
  auto short_region = m::one_byte_short(*region);
  CHECK(short_region);
  auto rejected_prepare =
      ogi::chase_lev_deque::try_prepare(*short_region, options);
  CHECK(!rejected_prepare);
  CHECK(rejected_prepare.error() == m::resource_errc::insufficient_bytes);
  CHECK(storage[0] == 0xa5 && storage[required->backing_bytes - 1] == 0xa5);

  auto prepared = ogi::chase_lev_deque::try_prepare(*region, options);
  CHECK(prepared);
  ogi::chase_lev_deque deque{*prepared};
  CHECK(deque.provenance() == region->provenance());
  manual_task tasks[17];
  for (m::size_t i = 0; i < 16; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(deque.try_push_result(tasks[i].raw()));
  }
  CHECK(deque.capacity() == 16);
  tasks[16] = make_manual_task(16);
  auto pressure = deque.try_push_result(tasks[16].raw());
  CHECK(!pressure);
  CHECK(pressure.error() == m::resource_errc::capacity_exhausted);

  auto full = deque.snapshot();
  CHECK(full.current == 16);
  CHECK(full.capacity == 16);
  CHECK(full.high_water == 16);
  CHECK(full.rejections == 1);
  CHECK(full.mappings == 0);

  for (m::size_t i = 16; i > 0; --i) CHECK(deque.pop() == tasks[i - 1].raw());
  CHECK(deque.empty());
  CHECK(deque.snapshot().current == 0);

  auto unbounded = ogi::chase_lev_deque::requirements({4, 0});
  CHECK(!unbounded);
  CHECK(unbounded.error() == m::resource_errc::policy_mismatch);

  ogi::owned_chase_lev_deque owned{4, 8};
  CHECK(owned.snapshot().mappings == 1);
}

static void test_owner_pop_lifo_order() {
  ogi::owned_chase_lev_deque deque{8, 8};
  manual_task tasks[6];
  for (m::size_t i = 0; i < 6; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(tasks[i].id() == i);
    CHECK(deque.try_push(tasks[i].raw()));
  }

  CHECK(!deque.empty());
  for (m::size_t i = 6; i > 0; --i) {
    auto h = deque.pop();
    CHECK(h == tasks[i - 1].raw());
    CHECK(manual_task::id_from(h) == i - 1);
  }
  CHECK(deque.empty());
  CHECK(!deque.pop());
  CHECK(!deque.steal());
}

static void test_thief_steal_fifo_order() {
  ogi::owned_chase_lev_deque deque{8, 8};
  manual_task tasks[6];
  for (m::size_t i = 0; i < 6; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(deque.try_push(tasks[i].raw()));
  }

  CHECK(!deque.empty());
  for (m::size_t i = 0; i < 6; ++i) {
    auto h = deque.steal();
    CHECK(h == tasks[i].raw());
    CHECK(manual_task::id_from(h) == i);
  }
  CHECK(deque.empty());
  CHECK(!deque.steal());
  CHECK(!deque.pop());
}

static void test_empty_pop_and_steal_do_not_underflow() {
  ogi::owned_chase_lev_deque deque{4, 4};

  // Starts at top == bottom == 0.  Repeated empty operations must not decrement
  // bottom_ through zero or make later pushes look spuriously full.
  for (m::size_t i = 0; i < 64; ++i) {
    CHECK(!deque.pop());
    CHECK(!deque.steal());
    CHECK(deque.empty());
  }

  auto t0 = make_manual_task(0);
  CHECK(deque.try_push(t0.raw()));
  CHECK(deque.pop() == t0.raw());
  CHECK(deque.empty());

  for (m::size_t i = 0; i < 64; ++i) {
    CHECK(!deque.pop());
    CHECK(!deque.steal());
    CHECK(deque.empty());
  }

  auto t1 = make_manual_task(1);
  CHECK(deque.try_push(t1.raw()));
  CHECK(deque.steal() == t1.raw());
  CHECK(deque.empty());

  for (m::size_t i = 0; i < 64; ++i) {
    CHECK(!deque.steal());
    CHECK(!deque.pop());
    CHECK(deque.empty());
  }
}

static void test_bounded_full_rejects_without_overwrite() {
  ogi::owned_chase_lev_deque deque{4, 4};
  auto t0 = make_manual_task(0);
  auto t1 = make_manual_task(1);
  auto t2 = make_manual_task(2);
  auto t3 = make_manual_task(3);
  auto rejected = make_manual_task(4);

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
  CHECK(deque.empty());
}

static void test_grow_initial_capacity_plus_one_succeeds() {
  ogi::owned_chase_lev_deque deque{4};
  manual_task tasks[5];

  CHECK(deque.capacity() == 4);
  CHECK(deque.initial_capacity() == 4);
  CHECK(deque.max_capacity() == 0);
  for (m::size_t i = 0; i < 5; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(deque.try_push(tasks[i].raw()));
  }

  CHECK(deque.capacity() == 8);
  for (m::size_t i = 5; i > 0; --i) {
    auto h = deque.pop();
    CHECK(h == tasks[i - 1].raw());
    CHECK(manual_task::id_from(h) == i - 1);
  }
  CHECK(deque.empty());
}

static void test_repeated_growth_preserves_lifo_and_fifo_order() {
  constexpr m::size_t count = 33;

  {
    ogi::owned_chase_lev_deque deque{2};
    manual_task tasks[count];
    for (m::size_t i = 0; i < count; ++i) {
      tasks[i] = make_manual_task(i);
      CHECK(deque.try_push(tasks[i].raw()));
    }

    CHECK(deque.capacity() == 64);
    for (m::size_t i = count; i > 0; --i) {
      auto h = deque.pop();
      CHECK(h == tasks[i - 1].raw());
      CHECK(manual_task::id_from(h) == i - 1);
    }
    CHECK(deque.empty());
  }

  {
    ogi::owned_chase_lev_deque deque{2};
    manual_task tasks[count];
    for (m::size_t i = 0; i < count; ++i) {
      tasks[i] = make_manual_task(i);
      CHECK(deque.try_push(tasks[i].raw()));
    }

    CHECK(deque.capacity() == 64);
    for (m::size_t i = 0; i < count; ++i) {
      auto h = deque.steal();
      CHECK(h == tasks[i].raw());
      CHECK(manual_task::id_from(h) == i);
    }
    CHECK(deque.empty());
  }
}

static void test_grow_stops_at_configured_max_without_overwrite() {
  ogi::owned_chase_lev_deque deque{4, 8};
  manual_task tasks[9];

  for (m::size_t i = 0; i < 8; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(deque.try_push(tasks[i].raw()));
  }
  CHECK(deque.capacity() == 8);

  tasks[8] = make_manual_task(8);
  CHECK(!deque.try_push(tasks[8].raw()));
  CHECK(deque.capacity() == 8);

  for (m::size_t i = 8; i > 0; --i) {
    auto h = deque.pop();
    CHECK(h == tasks[i - 1].raw());
    CHECK(manual_task::id_from(h) == i - 1);
  }
  CHECK(deque.empty());
}

static void test_stolen_and_popped_handles_resume_once() {
  ogi::owned_chase_lev_deque deque{4, 4};
  atomic_once_counter resumes[4];
  manual_task tasks[4];
  for (m::size_t i = 0; i < 4; ++i) {
    tasks[i] = make_manual_task(i, resumes);
    CHECK(deque.try_push(tasks[i].raw()));
  }

  auto s0 = deque.steal();
  auto p3 = deque.pop();
  auto s1 = deque.steal();
  auto p2 = deque.pop();

  CHECK(s0 == tasks[0].raw());
  CHECK(p3 == tasks[3].raw());
  CHECK(s1 == tasks[1].raw());
  CHECK(p2 == tasks[2].raw());
  CHECK(deque.empty());

  resume_raw(s0);
  resume_raw(p3);
  resume_raw(s1);
  resume_raw(p2);

  for (m::size_t i = 0; i < 4; ++i) CHECK(resumes[i].load() == 1);
}

// ── multi-thief fixed-capacity smoke test ──────────────────────────

struct thief_args {
  ogi::owned_chase_lev_deque* deque;
  spin_barrier* start;
  atomic_latch* done;
  atomic_once_counter* seen;
  m::size_t* stolen_total;
  m::size_t* stop;
  m::size_t task_count;
};

static void* steal_until_empty(void* p) {
  auto* args = static_cast<thief_args*>(p);
  CHECK(args->start->arrive_and_wait("multi_thief_start"));

  for (;;) {
    if (m::atomic_load(args->stop, m::memory_order::acquire) != 0) break;

    auto h = args->deque->steal();
    if (h) {
      auto id = manual_task::id_from(h);
      CHECK(id < args->task_count);
      if (id < args->task_count) CHECK(args->seen[id].mark());
      auto after = m::atomic_fetch_add(args->stolen_total, m::size_t{1},
                                       m::memory_order::acq_rel) +
                   1;
      if (after >= args->task_count) break;
      continue;
    }

    if (m::atomic_load(args->stolen_total, m::memory_order::acquire) >=
        args->task_count)
      break;
    if (m::atomic_load(args->stop, m::memory_order::acquire) != 0) break;
    sched_yield();
  }

  args->done->count_down();
  return nullptr;
}

static void test_multiple_thieves_steal_each_handle_once() {
  constexpr m::size_t max_task_count = 1024;
  constexpr m::size_t thief_count = 4;
  auto const task_count = scaled_count(128, max_task_count);

  ogi::owned_chase_lev_deque deque{task_count, task_count};
  manual_task tasks[max_task_count];
  atomic_once_counter seen[max_task_count];
  for (m::size_t i = 0; i < task_count; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(deque.try_push(tasks[i].raw()));
  }

  pthread_t threads[thief_count];
  thief_args args[thief_count];
  spin_barrier start{thief_count + 1};
  atomic_latch done{thief_count};
  m::size_t stolen_total = 0;
  m::size_t stop = 0;

  for (m::size_t i = 0; i < thief_count; ++i) {
    args[i] = thief_args{&deque,        &start, &done,     seen,
                         &stolen_total, &stop,  task_count};
    int rc = pthread_create(&threads[i], nullptr, &steal_until_empty, &args[i]);
    if (rc != 0) {
      CHECK(false);
      ogi::trap();
    }
  }

  CHECK(start.arrive_and_wait("multi_thief_main_start"));
  bool completed = done.wait("multi_thief_done");
  CHECK(completed);
  if (!completed) {
    // If a buggy deque loses a handle, thieves may see an empty deque forever
    // with stolen_total below task_count.  Stop them before joining so this
    // regression test reports a CHECK failure instead of hanging the process.
    m::atomic_store(&stop, m::size_t{1}, m::memory_order::release);
    CHECK(done.wait("multi_thief_stop"));
  }

  for (m::size_t i = 0; i < thief_count; ++i) {
    CHECK(pthread_join(threads[i], nullptr) == 0);
  }

  CHECK(m::atomic_load(&stolen_total, m::memory_order::acquire) == task_count);
  for (m::size_t i = 0; i < task_count; ++i) CHECK(seen[i].load() == 1);
  CHECK(deque.empty());
  CHECK(!deque.steal());
  CHECK(!deque.pop());
}

// ── last-element owner-pop / thief-steal race tests ────────────────

struct last_element_race_args {
  ogi::owned_chase_lev_deque* deque;
  spin_barrier* start;
  spin_barrier* done;
  void** thief_results;
  m::size_t thief_index;
  m::size_t iterations;
};

static void* race_last_element_stealer(void* p) {
  auto* args = static_cast<last_element_race_args*>(p);

  for (m::size_t i = 0; i < args->iterations; ++i) {
    CHECK(args->start->arrive_and_wait("last_element_thief_start"));
    auto h = args->deque->steal();
    m::atomic_store(args->thief_results + args->thief_index,
                    h ? h.address() : nullptr, m::memory_order::release);
    CHECK(args->done->arrive_and_wait("last_element_thief_done"));
  }

  return nullptr;
}

static void run_last_element_race(m::size_t thief_count, m::size_t iterations) {
  constexpr m::size_t max_thief_count = 4;
  CHECK(thief_count > 0);
  CHECK(thief_count <= max_thief_count);
  if (thief_count == 0 || thief_count > max_thief_count) return;

  ogi::owned_chase_lev_deque deque{1, 1};
  pthread_t threads[max_thief_count];
  last_element_race_args args[max_thief_count];
  void* thief_results[max_thief_count] = {};
  spin_barrier start{thief_count + 1};
  spin_barrier done{thief_count + 1};

  for (m::size_t i = 0; i < thief_count; ++i) {
    args[i] = last_element_race_args{&deque,        &start, &done,
                                     thief_results, i,      iterations};
    int rc = pthread_create(&threads[i], nullptr, &race_last_element_stealer,
                            &args[i]);
    if (rc != 0) {
      CHECK(false);
      ogi::trap();
    }
  }

  for (m::size_t i = 0; i < iterations; ++i) {
    for (m::size_t j = 0; j < thief_count; ++j) {
      m::atomic_store(thief_results + j, static_cast<void*>(nullptr),
                      m::memory_order::release);
    }

    auto task = make_manual_task(i);
    auto expected = task.raw().address();
    CHECK(deque.try_push(task.raw()));

    CHECK(start.arrive_and_wait("last_element_owner_start"));
    if ((i & 1) != 0) sched_yield();
    auto owner_h = deque.pop();
    CHECK(done.arrive_and_wait("last_element_owner_done"));

    m::size_t winners = 0;
    if (owner_h) {
      CHECK(owner_h.address() == expected);
      ++winners;
    }

    for (m::size_t j = 0; j < thief_count; ++j) {
      auto* thief_result =
          m::atomic_load(thief_results + j, m::memory_order::acquire);
      if (!thief_result) continue;
      CHECK(thief_result == expected);
      ++winners;
    }

    // Exactly one participant may win ownership of the only slot: never both
    // owner and thief, never two thieves, and never nobody.
    CHECK(winners == 1);
    CHECK(deque.empty());
    CHECK(!deque.pop());
    CHECK(!deque.steal());
  }

  for (m::size_t i = 0; i < thief_count; ++i) {
    CHECK(pthread_join(threads[i], nullptr) == 0);
  }

  // Outcome-path coverage is forced by the hook-based tests below; this
  // repeated stress test checks only the per-iteration exactly-one-winner
  // invariant under normal scheduling.
}

static void test_last_element_pop_steal_race_one_thief() {
#if defined(OGI_TSAN)
  auto const iterations = scaled_count(512, 2048);
#else
  auto const iterations = scaled_count(4096, 32768);
#endif
  run_last_element_race(1, iterations);
}

static void test_last_element_pop_steal_race_many_thieves() {
#if defined(OGI_TSAN)
  auto const iterations = scaled_count(256, 1024);
#else
  auto const iterations = scaled_count(2048, 16384);
#endif
  run_last_element_race(4, iterations);
}

struct deterministic_last_element_context {
  m::size_t thief_paused = 0;
  m::size_t owner_paused = 0;
  m::size_t release_thief = 0;
  m::size_t thief_done = 0;
};

static void pause_thief_before_cas(void* p) noexcept {
  auto* ctx = static_cast<deterministic_last_element_context*>(p);
  m::atomic_store(&ctx->thief_paused, m::size_t{1}, m::memory_order::release);
  CHECK(wait_until_equal(&ctx->release_thief, m::size_t{1},
                         "forced_last_element_release_thief"));
}

static void owner_releases_thief_before_cas(void* p) noexcept {
  auto* ctx = static_cast<deterministic_last_element_context*>(p);
  m::atomic_store(&ctx->owner_paused, m::size_t{1}, m::memory_order::release);
  m::atomic_store(&ctx->release_thief, m::size_t{1}, m::memory_order::release);
  CHECK(wait_until_equal(&ctx->thief_done, m::size_t{1},
                         "forced_last_element_thief_done"));
}

struct chase_lev_hook_scope {
  ogi::detail::chase_lev_deque_test_hooks hooks;

  chase_lev_hook_scope(
      void (*before_owner_last_cas)(void*) noexcept,
      void (*before_thief_cas)(void*) noexcept, void* context,
      void (*before_thief_array_load)(void*) noexcept = nullptr,
      void (*before_thief_bottom_load)(void*) noexcept = nullptr,
      void (*before_thief_slot_load)(void*) noexcept = nullptr,
      void (*before_grow_array_publish)(void*) noexcept = nullptr) noexcept
      : hooks{before_owner_last_cas,
              before_thief_cas,
              context,
              before_thief_array_load,
              before_thief_bottom_load,
              before_thief_slot_load,
              before_grow_array_publish} {
    m::atomic_store(&ogi::detail::chase_lev_deque_active_test_hooks, &hooks,
                    m::memory_order::release);
  }

  ~chase_lev_hook_scope() noexcept {
    m::atomic_store(
        &ogi::detail::chase_lev_deque_active_test_hooks,
        static_cast<ogi::detail::chase_lev_deque_test_hooks*>(nullptr),
        m::memory_order::release);
  }

  chase_lev_hook_scope(const chase_lev_hook_scope&) = delete;
  chase_lev_hook_scope& operator=(const chase_lev_hook_scope&) = delete;
};

struct steal_once_args {
  ogi::owned_chase_lev_deque* deque;
  void** result;
  m::size_t* done;
};

static void* steal_once_thread(void* p) {
  auto* args = static_cast<steal_once_args*>(p);
  auto h = args->deque->steal();
  m::atomic_store(args->result, h ? h.address() : nullptr,
                  m::memory_order::release);
  if (args->done) {
    m::atomic_store(args->done, m::size_t{1}, m::memory_order::release);
  }
  return nullptr;
}

static m::size_t forced_last_element_iterations() noexcept {
#if defined(OGI_TSAN)
  return scaled_count(8, 64);
#else
  return scaled_count(32, 256);
#endif
}

static void test_last_element_hook_forces_owner_win() {
  auto const iterations = forced_last_element_iterations();
  m::size_t owner_wins = 0;
  m::size_t thief_losses = 0;

  for (m::size_t i = 0; i < iterations; ++i) {
    ogi::owned_chase_lev_deque deque{1, 1};
    auto task = make_manual_task(i);
    auto* expected = task.raw().address();
    CHECK(deque.try_push(task.raw()));

    deterministic_last_element_context ctx{};
    void* thief_result = nullptr;
    steal_once_args args{&deque, &thief_result, &ctx.thief_done};
    chase_lev_hook_scope hooks{nullptr, pause_thief_before_cas, &ctx};

    pthread_t thief;
    int rc = pthread_create(&thief, nullptr, &steal_once_thread, &args);
    if (rc != 0) {
      CHECK(false);
      ogi::trap();
    }

    CHECK(wait_until_equal(&ctx.thief_paused, m::size_t{1},
                           "forced_owner_win_thief_paused"));

    auto owner_h = deque.pop();
    if (owner_h) {
      CHECK(owner_h.address() == expected);
      ++owner_wins;
    }

    m::atomic_store(&ctx.release_thief, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(thief, nullptr) == 0);

    auto* thief_h = m::atomic_load(&thief_result, m::memory_order::acquire);
    CHECK(thief_h == nullptr);
    if (!thief_h) ++thief_losses;
    CHECK(deque.empty());
  }

  CHECK(owner_wins == iterations);
  CHECK(thief_losses == iterations);
  CHECK(owner_wins > 0);
}

static void test_last_element_hook_forces_thief_win_owner_cas_loss() {
  auto const iterations = forced_last_element_iterations();
  m::size_t thief_wins = 0;
  m::size_t owner_losses = 0;

  for (m::size_t i = 0; i < iterations; ++i) {
    ogi::owned_chase_lev_deque deque{1, 1};
    auto task = make_manual_task(i);
    auto* expected = task.raw().address();
    CHECK(deque.try_push(task.raw()));

    deterministic_last_element_context ctx{};
    void* thief_result = nullptr;
    steal_once_args args{&deque, &thief_result, &ctx.thief_done};
    chase_lev_hook_scope hooks{owner_releases_thief_before_cas,
                               pause_thief_before_cas, &ctx};

    pthread_t thief;
    int rc = pthread_create(&thief, nullptr, &steal_once_thread, &args);
    if (rc != 0) {
      CHECK(false);
      ogi::trap();
    }

    CHECK(wait_until_equal(&ctx.thief_paused, m::size_t{1},
                           "forced_thief_win_thief_paused"));

    auto owner_h = deque.pop();
    if (!owner_h) ++owner_losses;

    // If a regression prevents pop() from reaching the last-element CAS hook,
    // do not strand the paused thief before reporting the failed invariant.
    if (m::atomic_load(&ctx.release_thief, m::memory_order::acquire) == 0) {
      m::atomic_store(&ctx.release_thief, m::size_t{1},
                      m::memory_order::release);
    }

    CHECK(pthread_join(thief, nullptr) == 0);
    CHECK(m::atomic_load(&ctx.owner_paused, m::memory_order::acquire) == 1);

    auto* thief_h = m::atomic_load(&thief_result, m::memory_order::acquire);
    CHECK(thief_h == expected);
    if (thief_h == expected) ++thief_wins;
    CHECK(deque.empty());
  }

  CHECK(thief_wins == iterations);
  CHECK(owner_losses == iterations);
  CHECK(thief_wins > 0);
}

// ── grow / stale-array stress tests ────────────────────────────────

static void pause_thief_before_slot_load(void* p) noexcept {
  auto* ctx = static_cast<deterministic_last_element_context*>(p);
  m::atomic_store(&ctx->thief_paused, m::size_t{1}, m::memory_order::release);
  CHECK(wait_until_equal(&ctx->release_thief, m::size_t{1},
                         "forced_stale_array_release_thief"));
}

static void test_stale_array_old_tuple_survives_owner_grow() {
  ogi::owned_chase_lev_deque deque{2};
  manual_task tasks[3];
  for (m::size_t i = 0; i < 2; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(deque.try_push(tasks[i].raw()));
  }
  CHECK(deque.capacity() == 2);

  deterministic_last_element_context ctx{};
  void* thief_result = nullptr;
  steal_once_args args{&deque, &thief_result, &ctx.thief_done};

  {
    chase_lev_hook_scope hooks{nullptr, nullptr, &ctx,
                               nullptr, nullptr, pause_thief_before_slot_load};

    pthread_t thief;
    int rc = pthread_create(&thief, nullptr, &steal_once_thread, &args);
    if (rc != 0) {
      CHECK(false);
      ogi::trap();
    }

    CHECK(wait_until_equal(&ctx.thief_paused, m::size_t{1},
                           "stale_old_tuple_thief_paused"));

    // The thief has captured the old top/bottom/array tuple and the old array
    // pointer, but has not dereferenced the slot or advanced top_.  This owner
    // push must grow while retaining the old array so the paused thief can
    // still read index 0 safely after the grow.
    tasks[2] = make_manual_task(2);
    CHECK(deque.try_push(tasks[2].raw()));
    CHECK(deque.capacity() == 4);

    m::atomic_store(&ctx.release_thief, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(thief, nullptr) == 0);
  }

  auto* thief_h = m::atomic_load(&thief_result, m::memory_order::acquire);
  CHECK(thief_h == tasks[0].raw().address());

  auto h1 = deque.steal();
  CHECK(h1 == tasks[1].raw());
  CHECK(manual_task::id_from(h1) == 1);
  auto h2 = deque.steal();
  CHECK(h2 == tasks[2].raw());
  CHECK(manual_task::id_from(h2) == 2);
  CHECK(deque.empty());
}

struct post_grow_array_context {
  m::size_t grow_paused = 0;
  m::size_t release_grow = 0;
  m::size_t owner_done = 0;
  m::size_t enable_thief_pause = 0;
  m::size_t thief_paused = 0;
  m::size_t release_thief = 0;
};

static void pause_owner_before_grow_array_publish(void* p) noexcept {
  auto* ctx = static_cast<post_grow_array_context*>(p);
  m::atomic_store(&ctx->grow_paused, m::size_t{1}, m::memory_order::release);
  CHECK(wait_until_equal(&ctx->release_grow, m::size_t{1},
                         "post_grow_release_owner"));
}

static void pause_thief_before_bottom_if_enabled(void* p) noexcept {
  auto* ctx = static_cast<post_grow_array_context*>(p);
  if (m::atomic_load(&ctx->enable_thief_pause, m::memory_order::acquire) == 0) {
    return;
  }

  m::atomic_store(&ctx->thief_paused, m::size_t{1}, m::memory_order::release);
  CHECK(wait_until_equal(&ctx->release_thief, m::size_t{1},
                         "post_grow_release_thief"));
}

struct push_once_args {
  ogi::owned_chase_lev_deque* deque;
  std::coroutine_handle<> handle;
  m::size_t* done;
};

static void* push_once_thread(void* p) {
  auto* args = static_cast<push_once_args*>(p);
  CHECK(args->deque->try_push(args->handle));
  if (args->done) {
    m::atomic_store(args->done, m::size_t{1}, m::memory_order::release);
  }
  return nullptr;
}

static void test_post_grow_thief_reads_new_array_for_new_index() {
  ogi::owned_chase_lev_deque deque{2};
  manual_task tasks[3];
  for (m::size_t i = 0; i < 3; ++i) tasks[i] = make_manual_task(i);

  CHECK(deque.try_push(tasks[0].raw()));
  CHECK(deque.try_push(tasks[1].raw()));
  CHECK(deque.capacity() == 2);

  post_grow_array_context ctx{};
  void* thief_result = nullptr;
  steal_once_args thief_args{&deque, &thief_result, nullptr};
  push_once_args owner_args{&deque, tasks[2].raw(), &ctx.owner_done};

  {
    chase_lev_hook_scope hooks{nullptr,
                               nullptr,
                               &ctx,
                               nullptr,
                               pause_thief_before_bottom_if_enabled,
                               nullptr,
                               pause_owner_before_grow_array_publish};

    pthread_t owner;
    int rc = pthread_create(&owner, nullptr, &push_once_thread, &owner_args);
    if (rc != 0) {
      CHECK(false);
      ogi::trap();
    }

    CHECK(wait_until_equal(&ctx.grow_paused, m::size_t{1},
                           "post_grow_owner_paused"));

    // The owner has copied the full old array but has not published the grown
    // array or the new bottom.  Steal the old active interval, then start a
    // thief that captures top == 2 before bottom is allowed to observe the new
    // post-grow element at index 2.
    auto old0 = deque.steal();
    CHECK(old0 == tasks[0].raw());
    CHECK(manual_task::id_from(old0) == 0);
    auto old1 = deque.steal();
    CHECK(old1 == tasks[1].raw());
    CHECK(manual_task::id_from(old1) == 1);
    CHECK(deque.empty());

    m::atomic_store(&ctx.enable_thief_pause, m::size_t{1},
                    m::memory_order::release);

    pthread_t thief;
    rc = pthread_create(&thief, nullptr, &steal_once_thread, &thief_args);
    if (rc != 0) {
      CHECK(false);
      ogi::trap();
    }

    CHECK(wait_until_equal(&ctx.thief_paused, m::size_t{1},
                           "post_grow_thief_before_bottom"));

    m::atomic_store(&ctx.release_grow, m::size_t{1}, m::memory_order::release);
    CHECK(wait_until_equal(&ctx.owner_done, m::size_t{1},
                           "post_grow_owner_done"));
    CHECK(pthread_join(owner, nullptr) == 0);
    CHECK(deque.capacity() == 4);

    m::atomic_store(&ctx.release_thief, m::size_t{1}, m::memory_order::release);
    CHECK(pthread_join(thief, nullptr) == 0);
  }

  auto* thief_h = m::atomic_load(&thief_result, m::memory_order::acquire);
  CHECK(thief_h == tasks[2].raw().address());
  CHECK(deque.empty());
}

struct grow_steal_stress_args {
  ogi::owned_chase_lev_deque* deque;
  spin_barrier* start;
  atomic_latch* done;
  atomic_once_counter* seen;
  m::size_t* stolen_total;
  m::size_t* stop;
  m::size_t task_count;
  m::size_t throttle_until_capacity;
  m::size_t throttle_after_stolen;
};

static void* grow_steal_pressure_thief(void* p) {
  auto* args = static_cast<grow_steal_stress_args*>(p);
  CHECK(args->start->arrive_and_wait("grow_steal_stress_start"));

  for (;;) {
    if (m::atomic_load(args->stop, m::memory_order::acquire) != 0) break;

    auto const stolen_so_far =
        m::atomic_load(args->stolen_total, m::memory_order::acquire);
    if (args->throttle_until_capacity != 0 &&
        stolen_so_far >= args->throttle_after_stolen &&
        args->deque->capacity() < args->throttle_until_capacity) {
      // Keep thief threads alive but slow enough that the owner must grow while
      // they are running, instead of letting them drain the deque as fast as it
      // is filled.
      sched_yield();
      continue;
    }

    auto h = args->deque->steal();
    if (h) {
      auto id = manual_task::id_from(h);
      CHECK(id < args->task_count);
      if (id < args->task_count) CHECK(args->seen[id].mark());
      auto after = m::atomic_fetch_add(args->stolen_total, m::size_t{1},
                                       m::memory_order::acq_rel) +
                   1;
      if ((after & 7) == 0) sched_yield();
      if (after >= args->task_count) break;
      continue;
    }

    if (m::atomic_load(args->stolen_total, m::memory_order::acquire) >=
        args->task_count)
      break;
    sched_yield();
  }

  args->done->count_down();
  return nullptr;
}

static void test_grow_steal_stress_each_handle_once() {
#if defined(OGI_TSAN)
  constexpr m::size_t max_task_count = 4096;
  auto const task_count = scaled_count(1024, max_task_count);
#else
  constexpr m::size_t max_task_count = 32768;
  auto const task_count = scaled_count(4096, max_task_count);
#endif
  constexpr m::size_t prefill_count = 64;
  constexpr m::size_t thief_count = 4;
  static_assert(prefill_count < max_task_count);

  ogi::owned_chase_lev_deque deque{2};
  manual_task tasks[max_task_count];
  atomic_once_counter seen[max_task_count];

  // Force several owner-only grows first, then let thieves steal continuously
  // while the owner keeps pushing enough work to keep growing/reusing slots
  // under pressure.
  for (m::size_t i = 0; i < prefill_count; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(deque.try_push(tasks[i].raw()));
  }
  auto const capacity_after_prefill = deque.capacity();
  CHECK(capacity_after_prefill >= prefill_count);
  auto const target_concurrent_growth_capacity = capacity_after_prefill * 4;
  CHECK(target_concurrent_growth_capacity < task_count);

  pthread_t threads[thief_count];
  grow_steal_stress_args args[thief_count];
  spin_barrier start{thief_count + 1};
  atomic_latch done{thief_count};
  m::size_t stolen_total = 0;
  m::size_t stop = 0;

  for (m::size_t i = 0; i < thief_count; ++i) {
    args[i] = grow_steal_stress_args{
        &deque,         &start, &done,      seen,
        &stolen_total,  &stop,  task_count, target_concurrent_growth_capacity,
        thief_count * 2};
    int rc = pthread_create(&threads[i], nullptr, &grow_steal_pressure_thief,
                            &args[i]);
    if (rc != 0) {
      CHECK(false);
      ogi::trap();
    }
  }

  CHECK(start.arrive_and_wait("grow_steal_stress_owner_start"));
  for (m::size_t i = prefill_count; i < task_count; ++i) {
    tasks[i] = make_manual_task(i);
    CHECK(deque.try_push(tasks[i].raw()));
    if ((i & 63) == 0) sched_yield();
  }

  bool completed = done.wait("grow_steal_stress_done");
  CHECK(completed);
  if (!completed) {
    m::atomic_store(&stop, m::size_t{1}, m::memory_order::release);
    CHECK(done.wait("grow_steal_stress_stop"));
  }

  for (m::size_t i = 0; i < thief_count; ++i) {
    CHECK(pthread_join(threads[i], nullptr) == 0);
  }

  CHECK(deque.capacity() > capacity_after_prefill);
  CHECK(deque.capacity() >= target_concurrent_growth_capacity);
  CHECK(m::atomic_load(&stolen_total, m::memory_order::acquire) == task_count);
  for (m::size_t i = 0; i < task_count; ++i) CHECK(seen[i].load() == 1);
  CHECK(deque.empty());
}

static void test_small_capacity_slot_reuse_many_index_cycles() {
#if defined(OGI_TSAN)
  auto const iterations = scaled_count(1024, 4096);
#else
  auto const iterations = scaled_count(8192, 65536);
#endif

  ogi::owned_chase_lev_deque deque{2, 2};
  for (m::size_t i = 0; i < iterations; ++i) {
    auto first = make_manual_task(2 * i);
    auto second = make_manual_task(2 * i + 1);

    CHECK(deque.try_push(first.raw()));
    CHECK(deque.try_push(second.raw()));

    auto stolen = deque.steal();
    CHECK(stolen == first.raw());
    CHECK(manual_task::id_from(stolen) == 2 * i);

    auto popped = deque.pop();
    CHECK(popped == second.raw());
    CHECK(manual_task::id_from(popped) == 2 * i + 1);

    CHECK(deque.empty());
  }
  CHECK(deque.capacity() == 2);
}

int main(int argc, char** argv) {
  ogi::test::parse_args(argc, argv);

  test_capacity_accessors();
  test_planned_generations_and_typed_exhaustion();
  test_owner_pop_lifo_order();
  test_thief_steal_fifo_order();
  test_empty_pop_and_steal_do_not_underflow();
  test_bounded_full_rejects_without_overwrite();
  test_grow_initial_capacity_plus_one_succeeds();
  test_repeated_growth_preserves_lifo_and_fifo_order();
  test_grow_stops_at_configured_max_without_overwrite();
  test_stolen_and_popped_handles_resume_once();
  test_multiple_thieves_steal_each_handle_once();
  test_last_element_hook_forces_owner_win();
  test_last_element_hook_forces_thief_win_owner_cas_loss();
  test_stale_array_old_tuple_survives_owner_grow();
  test_post_grow_thief_reads_new_array_for_new_index();
  test_grow_steal_stress_each_handle_once();
  test_small_capacity_slot_reuse_many_index_cycles();
  test_last_element_pop_steal_race_one_thief();
  test_last_element_pop_steal_race_many_thieves();

  return ogi::test::report("test_chase_lev_deque");
}
