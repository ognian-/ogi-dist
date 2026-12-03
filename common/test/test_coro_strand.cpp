#include <coroutine>
#include <stdio.h>
#include <stdlib.h>

#define OGI_CORO_STRAND_TEST_HOOKS 1
#define OGI_MPSC_QUEUE_TEST_HOOKS 1

#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/strand.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/mpsc_queue.hpp>
#include <ogi/pthread/barrier.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/thread_pool.hpp>

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

// ── helpers ─────────────────────────────────────────────────────

static void spin_until(m::size_t* counter, m::size_t target) {
  while (m::atomic_load(counter, m::memory_order::acquire) < target) {
  }
}

// ── compile-time checks ─────────────────────────────────────────

struct manual_executor {
  m::uint32_t lock_word = 0;
  m::size_t accepting = 1;
  std::coroutine_handle<> posted{};
  m::size_t post_count = 0;

  void lock() noexcept {
    while (m::atomic_exchange(&lock_word, m::uint32_t{1},
                              m::memory_order::acq_rel) != 0) {
      m::detail::cpu_relax();
    }
  }

  void unlock() noexcept {
    m::atomic_store(&lock_word, m::uint32_t{0}, m::memory_order::release);
  }

  bool try_post(std::coroutine_handle<> h) noexcept {
    if (m::atomic_load(&accepting, m::memory_order::acquire) == 0) return false;
    post(h);
    return true;
  }

  void post(std::coroutine_handle<> h) noexcept {
    lock();
    if (posted) m::trap();
    posted = h;
    ++post_count;
    unlock();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept { return false; }
  void enqueue_destroy(std::coroutine_handle<>) noexcept {}
  m::size_t drain_destroy(m::size_t) noexcept { return 0; }

  std::coroutine_handle<> take_posted() noexcept {
    lock();
    auto h = posted;
    posted = {};
    unlock();
    return h;
  }

  bool run_posted() noexcept {
    auto h = take_posted();
    if (h) h.resume();
    return static_cast<bool>(h);
  }

  void set_accepting(bool value) noexcept {
    m::atomic_store(&accepting, value ? m::size_t{1} : m::size_t{0},
                    m::memory_order::release);
  }
};

struct rejecting_executor {
  m::size_t try_count = 0;

  bool try_post(std::coroutine_handle<>) noexcept {
    ++try_count;
    return false;
  }

  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) m::trap();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept { return false; }
  void enqueue_destroy(std::coroutine_handle<>) noexcept {}
  m::size_t drain_destroy(m::size_t) noexcept { return 0; }
};

struct fair_executor {
  static constexpr m::size_t capacity = 16;
  std::coroutine_handle<> queue[capacity]{};
  m::size_t head{};
  m::size_t tail{};
  m::size_t post_count{};
  bool running{};

  bool try_post(std::coroutine_handle<> h) noexcept {
    if (tail - head == capacity) return false;
    queue[tail % capacity] = h;
    ++tail;
    ++post_count;
    return true;
  }
  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) m::trap();
  }
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    if (running) return h;
    post(h);
    return std::noop_coroutine();
  }
  bool running_in_this_thread() const noexcept { return running; }
  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (h) h.destroy();
  }
  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    enqueue_destroy(h);
  }
  m::size_t drain_destroy(m::size_t) noexcept { return 0; }
  bool run_one() noexcept {
    if (head == tail) return false;
    auto h = queue[head % capacity];
    ++head;
    running = true;
    h.resume();
    running = false;
    return true;
  }
};

struct chain_task {
  struct promise_type {
    chain_task get_return_object() noexcept {
      return chain_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };
  std::coroutine_handle<promise_type> handle{};
  explicit chain_task(std::coroutine_handle<promise_type> h) noexcept
      : handle{h} {}
  chain_task(chain_task const&) = delete;
  chain_task& operator=(chain_task const&) = delete;
  chain_task(chain_task&& other) noexcept
      : handle{m::exchange(other.handle, {})} {}
  ~chain_task() {
    if (handle) handle.destroy();
  }
  std::coroutine_handle<> release() noexcept { return m::exchange(handle, {}); }
};

struct strand_chain_state {
  ogi::strand<fair_executor>* serial{};
  m::size_t target{};
  m::size_t completed{};
  m::size_t feed_requested{};
  m::size_t feed_published{};
};

static chain_task make_strand_chain_step(strand_chain_state* state) {
  auto const completed = m::atomic_fetch_add(&state->completed, m::size_t{1},
                                             m::memory_order::acq_rel) +
                         1;
  if (completed != state->target) {
    m::atomic_store(&state->feed_requested, completed,
                    m::memory_order::release);
    m::detail::bounded_spin_until([&] {
      return m::atomic_load(&state->feed_published, m::memory_order::acquire) >=
             completed;
    });
  }
  co_return;
}

static chain_task record_unrelated_progress(strand_chain_state* state,
                                            m::size_t* observed) {
  *observed = m::atomic_load(&state->completed, m::memory_order::acquire);
  co_return;
}

struct strand_count_task {
  struct promise_type {
    strand_count_task get_return_object() noexcept {
      return strand_count_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  handle_type handle{};

  explicit strand_count_task(handle_type h) noexcept : handle{h} {}
  strand_count_task(strand_count_task const&) = delete;
  strand_count_task& operator=(strand_count_task const&) = delete;

  strand_count_task(strand_count_task&& other) noexcept : handle{other.handle} {
    other.handle = {};
  }

  strand_count_task& operator=(strand_count_task&& other) noexcept {
    if (this != &other) {
      if (handle) handle.destroy();
      handle = other.handle;
      other.handle = {};
    }
    return *this;
  }

  ~strand_count_task() noexcept {
    if (handle) handle.destroy();
  }
};

static strand_count_task make_strand_count_task(m::size_t* ran) {
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return;
}

using tiny_strand_pending_queue =
    m::owned_mpsc_queue<std::coroutine_handle<>, 1>;

static void record_strand_before_wait(void* arg) noexcept {
  auto* counter = static_cast<m::size_t*>(arg);
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

static void set_tiny_strand_wait_hook(m::size_t* counter) noexcept {
  tiny_strand_pending_queue::set_test_wait_hooks(
      nullptr, &record_strand_before_wait, nullptr, counter);
}

static void clear_tiny_strand_wait_hook() noexcept {
  tiny_strand_pending_queue::set_test_wait_hooks(nullptr, nullptr, nullptr,
                                                 nullptr);
}

struct strand_pause_wait_hook_state {
  m::size_t before_wait = 0;
  m::size_t after_wait = 0;
  m::size_t release_after_wait = 0;
};

static void record_pause_before_wait(void* arg) noexcept {
  auto* state = static_cast<strand_pause_wait_hook_state*>(arg);
  m::atomic_fetch_add(&state->before_wait, m::size_t{1},
                      m::memory_order::release);
}

static void pause_after_wait(void* arg, int, m::uint32_t,
                             m::uint32_t) noexcept {
  auto* state = static_cast<strand_pause_wait_hook_state*>(arg);
  m::atomic_fetch_add(&state->after_wait, m::size_t{1},
                      m::memory_order::release);
  m::detail::bounded_spin_until([state] noexcept {
    return m::atomic_load(&state->release_after_wait,
                          m::memory_order::acquire) != 0;
  });
}

static void set_tiny_strand_pause_wait_hook(
    strand_pause_wait_hook_state* state) noexcept {
  tiny_strand_pending_queue::set_test_wait_hooks(
      nullptr, &record_pause_before_wait, &pause_after_wait, state);
}

using tiny_manual_strand = ogi::strand<manual_executor, 1>;

struct wait_post_thread_args {
  tiny_manual_strand* strand;
  std::coroutine_handle<> handle;
  m::size_t* result;
  m::size_t* done;
};

static void run_wait_post_thread(wait_post_thread_args* args) noexcept {
  auto const accepted = args->strand->wait_post(args->handle);
  m::atomic_store(args->result, accepted ? m::size_t{1} : m::size_t{2},
                  m::memory_order::release);
  m::atomic_store(args->done, m::size_t{1}, m::memory_order::release);
}

struct strand_close_thread_args {
  tiny_manual_strand* strand;
  m::size_t* done;
};

static void run_strand_close_thread(strand_close_thread_args* args) noexcept {
  args->strand->close();
  m::atomic_store(args->done, m::size_t{1}, m::memory_order::release);
}

static_assert(ogi::Executor<manual_executor>);
static_assert(ogi::Executor<fair_executor>);
static_assert(ogi::Executor<ogi::strand<ogi::thread_pool<>>>);
static_assert(ogi::Executor<ogi::strand<ogi::work_stealing_executor<>>>);

// ── main ────────────────────────────────────────────────────────

int main() {
  // Exercise the low-level borrowed pending queue independently from the
  // aggregate borrowed strand-core coverage in test_executor_plan.
  {
    using queue_type = ogi::detail::strand_queue<1>;
    using tag = ogi::detail::strand_queue_storage_tag<1>;
    auto required = queue_type::requirements();
    CHECK(required, "strand queue requirements");
    alignas(64) unsigned char storage[1024];
    for (auto& byte : storage) byte = 0xa5;
    CHECK(required->backing_bytes <= sizeof(storage),
          "strand queue test backing");
    auto region = m::borrowed_region<tag>::try_make(
        storage, required->backing_bytes, required->alignment, {0x57a9d});
    CHECK(region, "strand queue borrowed region");
    auto short_region = m::one_byte_short(*region);
    CHECK(short_region, "strand queue short region");
    auto short_prepare = queue_type::try_prepare(*short_region);
    CHECK(!short_prepare, "strand queue short prepare rejects");
    CHECK(short_prepare.error() == m::resource_errc::insufficient_bytes,
          "strand queue short prepare error");
    CHECK(storage[0] == 0xa5 && storage[required->backing_bytes - 1] == 0xa5,
          "strand queue short prepare does not mutate");
    auto prepared = queue_type::try_prepare(*region);
    CHECK(prepared, "strand queue exact prepare");
    queue_type queue{*prepared};
    CHECK(queue.provenance() == region->provenance(),
          "strand queue provenance");
    CHECK(queue.try_admit(std::noop_coroutine()),
          "strand queue first admission");
    CHECK(queue.try_admit(std::noop_coroutine()),
          "strand queue second admission");
    auto pressure = queue.try_admit(std::noop_coroutine());
    CHECK(!pressure, "strand queue pressure rejection");
    CHECK(pressure.error() == m::resource_errc::capacity_exhausted,
          "strand queue typed pressure");
    auto snapshot = queue.snapshot();
    CHECK(snapshot.current == 2, "strand queue current telemetry");
    CHECK(snapshot.high_water == 2, "strand queue high-water telemetry");
    CHECK(snapshot.rejections == 1, "strand queue rejection telemetry");
    CHECK(snapshot.mappings == 0, "strand queue borrowed no mappings");
    std::coroutine_handle<> handle;
    CHECK(queue.try_pop(handle), "strand queue first drain");
    CHECK(queue.try_pop(handle), "strand queue second drain");
    CHECK(queue.snapshot().current == 0,
          "strand queue current returns to zero");

    ogi::detail::owned_strand_queue<1> owned;
    CHECK(owned.snapshot().mappings == 1,
          "strand queue owned adapter records mapping");
  }
  printf("PASS: strand_queue_planned_storage\n");

  // 1. serialisation — 100 tasks, no concurrent execution
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::strand<ogi::work_stealing_executor<>> s{exec};
    m::size_t in_strand = 0;
    m::size_t done = 0;
    m::size_t error = 0;
    constexpr int N = 100;

    for (int i = 0; i < N; ++i) {
      ogi::spawn_detached(s, [&] {
        return [](ogi::strand<ogi::work_stealing_executor<>>& s,
                  m::size_t* in_flag, m::size_t* err,
                  m::size_t* dc) -> ogi::task<void, ogi::cpu_trait> {
          co_await s.schedule();
          // CAS 0→1 must succeed — no concurrent entry.
          m::size_t expected = 0;
          if (!m::atomic_compare_exchange_strong(
                  in_flag, &expected, m::size_t{1}, m::memory_order::acquire,
                  m::memory_order::relaxed)) {
            m::atomic_store(err, m::size_t{1}, m::memory_order::relaxed);
          }
          // Brief work.
          for (int j = 0; j < 1000; ++j) asm volatile("" : : : "memory");
          m::atomic_store(in_flag, m::size_t{0}, m::memory_order::release);
          m::atomic_fetch_add(dc, m::size_t{1}, m::memory_order::relaxed);
        }(s, &in_strand, &error, &done);
      });
    }
    spin_until(&done, N);
    CHECK(m::atomic_load(&error, m::memory_order::acquire) == 0,
          "serialisation no overlap");
  }
  printf("PASS: serialisation\n");

  // 2. FIFO ordering
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::strand<ogi::work_stealing_executor<>> s{exec};
    m::size_t seq = 0;
    m::size_t done = 0;
    m::size_t error = 0;
    constexpr int N = 100;

    for (int i = 0; i < N; ++i) {
      ogi::spawn_detached(s, [&, i] {
        return [](ogi::strand<ogi::work_stealing_executor<>>& s, int my_idx,
                  m::size_t* sq, m::size_t* err,
                  m::size_t* dc) -> ogi::task<void, ogi::cpu_trait> {
          co_await s.schedule();
          auto got =
              m::atomic_fetch_add(sq, m::size_t{1}, m::memory_order::relaxed);
          if (got != static_cast<m::size_t>(my_idx))
            m::atomic_store(err, m::size_t{1}, m::memory_order::relaxed);
          m::atomic_fetch_add(dc, m::size_t{1}, m::memory_order::relaxed);
        }(s, i, &seq, &error, &done);
      });
    }
    spin_until(&done, N);
    CHECK(m::atomic_load(&error, m::memory_order::acquire) == 0,
          "fifo ordering");
    CHECK(m::atomic_load(&seq, m::memory_order::acquire) ==
              static_cast<m::size_t>(N),
          "fifo all ran");
  }
  printf("PASS: fifo_ordering\n");

  // 3. dispatch inline from within strand
  {
    ogi::work_stealing_executor<> exec{4};
    ogi::strand<ogi::work_stealing_executor<>> s{exec};
    m::size_t dispatched = 0;
    m::size_t in_strand_check = 0;
    m::size_t done = 0;

    ogi::spawn_detached(s, [&] {
      return [](ogi::strand<ogi::work_stealing_executor<>>& s, m::size_t* disp,
                m::size_t* in_check,
                m::size_t* dc) -> ogi::task<void, ogi::cpu_trait> {
        co_await s.schedule();

        // Verify we are within the strand.
        if (s.running_in_this_thread())
          m::atomic_store(in_check, m::size_t{1}, m::memory_order::relaxed);

        // Create a lazy coroutine and dispatch its handle.  Under
        // the handle-return concept, dispatch on the strand from
        // within the strand returns the inner handle for symmetric
        // transfer; in this non-awaiter site we resume it explicitly.
        auto inner = [](m::size_t* flag) -> ogi::task<void, ogi::inline_trait> {
          m::atomic_store(flag, m::size_t{1}, m::memory_order::release);
          co_return;
        }(disp);
        auto resumed = s.dispatch(inner.handle());
        if (resumed != std::noop_coroutine()) resumed.resume();

        m::atomic_store(dc, m::size_t{1}, m::memory_order::release);
      }(s, &dispatched, &in_strand_check, &done);
    });

    spin_until(&done, 1);
    CHECK(m::atomic_load(&in_strand_check, m::memory_order::acquire) == 1,
          "dispatch_inline running_in_this_thread");
    CHECK(m::atomic_load(&dispatched, m::memory_order::acquire) == 1,
          "dispatch_inline inner ran");
  }
  printf("PASS: dispatch_inline\n");

  // 4. two strands on one pool — independent serialisation,
  //    concurrent with each other
  {
    // Declared before the executor so it outlives every worker that returns
    // from wait(), including sanitizer bookkeeping at the call boundary.
    ogi::barrier first_task_barrier{3};
    ogi::work_stealing_executor<> exec{4};
    ogi::strand<ogi::work_stealing_executor<>> sa{exec};
    ogi::strand<ogi::work_stealing_executor<>> sb{exec};

    m::size_t in_a = 0, in_b = 0;
    m::size_t err_a = 0, err_b = 0;
    m::size_t done_a = 0, done_b = 0;
    m::size_t max_concurrent = 0;
    constexpr int N = 50;

    auto launcher = [](ogi::strand<ogi::work_stealing_executor<>>& s,
                       m::size_t* in_flag, m::size_t* other_flag,
                       m::size_t* err, m::size_t* dc, m::size_t* max_conc,
                       ogi::barrier* overlap_barrier) {
      for (int i = 0; i < N; ++i) {
        ogi::spawn_detached(s, [&, i] {
          return [](ogi::strand<ogi::work_stealing_executor<>>& s,
                    m::size_t* in_flag, m::size_t* other_flag, m::size_t* err,
                    m::size_t* dc, m::size_t* max_conc,
                    ogi::barrier* overlap_barrier,
                    bool force_overlap) -> ogi::task<void, ogi::cpu_trait> {
            co_await s.schedule();
            // Verify exclusive access within this strand.
            m::size_t expected = 0;
            if (!m::atomic_compare_exchange_strong(
                    in_flag, &expected, m::size_t{1}, m::memory_order::acquire,
                    m::memory_order::relaxed))
              m::atomic_store(err, m::size_t{1}, m::memory_order::relaxed);

            // Make the concurrency assertion independent of host load.  The
            // first task in each strand waits until the other strand has
            // entered; distinct base workers must therefore make both drains
            // live.
            if (force_overlap) (void)overlap_barrier->wait();

            // Track cross-strand concurrency.
            auto other = m::atomic_load(other_flag, m::memory_order::relaxed);
            auto conc = m::size_t{1} + other;
            m::size_t old_max =
                m::atomic_load(max_conc, m::memory_order::relaxed);
            while (conc > old_max) {
              if (m::atomic_compare_exchange_strong(max_conc, &old_max, conc,
                                                    m::memory_order::relaxed,
                                                    m::memory_order::relaxed))
                break;
            }

            // Substantial work so strands overlap.
            for (int j = 0; j < 100000; ++j) asm volatile("" : : : "memory");

            m::atomic_store(in_flag, m::size_t{0}, m::memory_order::release);
            m::atomic_fetch_add(dc, m::size_t{1}, m::memory_order::relaxed);
          }(s, in_flag, other_flag, err, dc, max_conc, overlap_barrier, i == 0);
        });
      }
    };

    launcher(sa, &in_a, &in_b, &err_a, &done_a, &max_concurrent,
             &first_task_barrier);
    launcher(sb, &in_b, &in_a, &err_b, &done_b, &max_concurrent,
             &first_task_barrier);
    (void)first_task_barrier.wait();

    spin_until(&done_a, N);
    spin_until(&done_b, N);
    CHECK(m::atomic_load(&err_a, m::memory_order::acquire) == 0,
          "two_strands strand_a no overlap");
    CHECK(m::atomic_load(&err_b, m::memory_order::acquire) == 0,
          "two_strands strand_b no overlap");
    CHECK(m::atomic_load(&max_concurrent, m::memory_order::acquire) >= 2,
          "two_strands concurrent");
  }
  printf("PASS: two_strands\n");

  // 5. bounded strand queue rejects instead of busy-waiting forever.
  {
    manual_executor base;
    ogi::strand<manual_executor, 1> s{base};  // 2 slots
    auto h = std::noop_coroutine();

    CHECK(s.try_post(h), "small_queue first post accepted");
    CHECK(s.try_post(h), "small_queue second post accepted");
    auto pressure = s.try_post_result(h);
    CHECK(!pressure, "small_queue full try_post_result rejected");
    CHECK(pressure.error() == m::resource_errc::capacity_exhausted,
          "small_queue full typed capacity result");
    auto full = s.pending_snapshot();
    CHECK(full.current == 2, "small_queue full current");
    CHECK(full.high_water == 2, "small_queue full high water");
    CHECK(full.rejections == 1, "small_queue full rejection count");
    CHECK(full.mappings == 0, "small_queue pending queue borrows root backing");
    CHECK(s.uses_owned_backing(), "small_queue strand owns root backing");
    CHECK(base.post_count == 1, "small_queue drain scheduled once");

    base.run_posted();
    CHECK(!base.posted, "small_queue drain suspended after emptying queue");

    CHECK(s.try_post(h), "small_queue accepts after drain");
    CHECK(base.post_count == 2, "small_queue drain rescheduled");
    base.run_posted();
  }
  printf("PASS: small_queue_rejection\n");

  // 6. wait_post blocks on strand queue capacity and accepts after the drain
  // publishes consumer progress.
  {
    manual_executor base;
    ogi::strand<manual_executor, 1> s{base};  // 2 slots
    m::size_t ran = 0;
    m::size_t before_wait = 0;
    m::size_t wait_done = 0;
    m::size_t wait_result = 0;
    auto a = make_strand_count_task(&ran);
    auto b = make_strand_count_task(&ran);
    auto c = make_strand_count_task(&ran);

    CHECK(s.try_post(a.handle), "wait_post fill first accepted");
    CHECK(s.try_post(b.handle), "wait_post fill second accepted");
    set_tiny_strand_wait_hook(&before_wait);

    wait_post_thread_args wait_args{&s, c.handle, &wait_result, &wait_done};
    m::thread producer{[args = &wait_args] { run_wait_post_thread(args); }};

    m::detail::bounded_spin_until([&] noexcept {
      return m::atomic_load(&before_wait, m::memory_order::acquire) >= 1;
    });
    CHECK(m::atomic_load(&wait_done, m::memory_order::acquire) == 0,
          "wait_post blocks while full");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 0,
          "wait_post did not run before capacity");

    CHECK(base.run_posted(), "wait_post initial drain scheduled");
    producer.join();
    clear_tiny_strand_wait_hook();

    while (base.run_posted()) {
    }

    CHECK(m::atomic_load(&wait_done, m::memory_order::acquire) == 1,
          "wait_post producer completed");
    CHECK(m::atomic_load(&wait_result, m::memory_order::acquire) == 1,
          "wait_post accepted after capacity");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 3,
          "wait_post accepted handle executed once");
  }
  printf("PASS: wait_post_accepts_after_capacity\n");

  // 7. close wakes a foreign wait_post producer.  The handle that was waiting
  // remains owned by the caller and is not executed.
  {
    manual_executor base;
    ogi::strand<manual_executor, 1> s{base};  // 2 slots
    m::size_t ran = 0;
    m::size_t before_wait = 0;
    m::size_t wait_done = 0;
    m::size_t wait_result = 0;
    m::size_t close_done = 0;
    auto a = make_strand_count_task(&ran);
    auto b = make_strand_count_task(&ran);
    auto c = make_strand_count_task(&ran);

    CHECK(s.try_post(a.handle), "wait_post close fill first accepted");
    CHECK(s.try_post(b.handle), "wait_post close fill second accepted");
    set_tiny_strand_wait_hook(&before_wait);

    wait_post_thread_args wait_args{&s, c.handle, &wait_result, &wait_done};
    m::thread producer{[args = &wait_args] { run_wait_post_thread(args); }};

    m::detail::bounded_spin_until([&] noexcept {
      return m::atomic_load(&before_wait, m::memory_order::acquire) >= 1;
    });

    strand_close_thread_args close_args{&s, &close_done};
    m::thread closer{[args = &close_args] { run_strand_close_thread(args); }};

    m::detail::bounded_spin_until([&] noexcept {
      return m::detail::strand_test_access::submit_gate_closed(s);
    });

    CHECK(base.run_posted(), "wait_post close drains accepted work");
    producer.join();
    closer.join();
    clear_tiny_strand_wait_hook();

    CHECK(m::atomic_load(&wait_done, m::memory_order::acquire) == 1,
          "wait_post close producer completed");
    CHECK(m::atomic_load(&wait_result, m::memory_order::acquire) == 2,
          "wait_post close rejected waiting handle");
    CHECK(m::atomic_load(&close_done, m::memory_order::acquire) == 1,
          "wait_post close completed");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 2,
          "wait_post close did not run rejected handle");
  }
  printf("PASS: wait_post_close_wakes\n");

  // 8. If a woken capacity waiter reaches idle and then sees base scheduling
  // rejection, it wakes the remaining waiters that are still asleep on the old
  // capacity epoch.
  {
    manual_executor base;
    ogi::strand<manual_executor, 1> s{base};  // 2 slots
    m::size_t ran = 0;
    m::size_t result0 = 0, result1 = 0, result2 = 0;
    m::size_t done0 = 0, done1 = 0, done2 = 0;
    strand_pause_wait_hook_state hook_state;
    auto a = make_strand_count_task(&ran);
    auto b = make_strand_count_task(&ran);
    auto c = make_strand_count_task(&ran);
    auto d = make_strand_count_task(&ran);
    auto e = make_strand_count_task(&ran);

    CHECK(s.try_post(a.handle), "wait_post base reject wake fill first");
    CHECK(s.try_post(b.handle), "wait_post base reject wake fill second");
    set_tiny_strand_pause_wait_hook(&hook_state);

    wait_post_thread_args args0{&s, c.handle, &result0, &done0};
    wait_post_thread_args args1{&s, d.handle, &result1, &done1};
    wait_post_thread_args args2{&s, e.handle, &result2, &done2};
    m::thread producer0{[args = &args0] { run_wait_post_thread(args); }};
    m::thread producer1{[args = &args1] { run_wait_post_thread(args); }};
    m::thread producer2{[args = &args2] { run_wait_post_thread(args); }};

    m::detail::bounded_spin_until([&] noexcept {
      return m::atomic_load(&hook_state.before_wait,
                            m::memory_order::acquire) >= 3;
    });

    CHECK(base.run_posted(), "wait_post base reject wake initial drain");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 2,
          "wait_post base reject wake drained initial work");

    m::detail::bounded_spin_until([&] noexcept {
      return m::atomic_load(&hook_state.after_wait, m::memory_order::acquire) >=
             2;
    });

    base.set_accepting(false);
    m::atomic_store(&hook_state.release_after_wait, m::size_t{1},
                    m::memory_order::release);

    m::detail::bounded_spin_until([&] noexcept {
      return m::atomic_load(&done0, m::memory_order::acquire) != 0 &&
             m::atomic_load(&done1, m::memory_order::acquire) != 0 &&
             m::atomic_load(&done2, m::memory_order::acquire) != 0;
    });

    producer0.join();
    producer1.join();
    producer2.join();
    clear_tiny_strand_wait_hook();

    CHECK(m::atomic_load(&result0, m::memory_order::acquire) == 2,
          "wait_post base reject wake result0 false");
    CHECK(m::atomic_load(&result1, m::memory_order::acquire) == 2,
          "wait_post base reject wake result1 false");
    CHECK(m::atomic_load(&result2, m::memory_order::acquire) == 2,
          "wait_post base reject wake result2 false");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 2,
          "wait_post base reject wake kept waiting handles owned");
  }
  printf("PASS: wait_post_base_rejection_wakes_waiters\n");

  // 9. wait_post reports base drain-schedule rejection without consuming the
  // handle.
  {
    rejecting_executor base;
    ogi::strand<rejecting_executor, 1> s{base};
    m::size_t ran = 0;
    auto task = make_strand_count_task(&ran);
    auto typed_task = make_strand_count_task(&ran);

    auto typed = s.try_post_result(typed_task.handle);
    CHECK(!typed, "try_post_result base rejection returns error");
    CHECK(typed.error() == m::resource_errc::base_rejected,
          "try_post_result base rejection typed result");

    CHECK(!s.wait_post(task.handle), "wait_post base rejection returns false");
    CHECK(base.try_count == 2, "base rejection tried once per operation");
    CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 0,
          "wait_post base rejection did not run handle");
  }
  printf("PASS: wait_post_base_rejected\n");

  // 10. Continuous in-strand publication yields after the configured batch,
  // so an unrelated runnable already queued on the base cannot be starved.
  {
    ogi::strand_options invalid{};
    invalid.maximum_drain_batch = 0;
    auto invalid_requirements =
        ogi::strand<fair_executor>::requirements(invalid);
    CHECK(!invalid_requirements,
          "zero strand drain batch rejected by requirements");
    CHECK(invalid_requirements.error() == m::resource_errc::insufficient_slots,
          "zero strand drain batch typed error");

    fair_executor base;
    ogi::strand_options options{};
    options.maximum_drain_batch = 4;
    ogi::strand<fair_executor> serial{base, options};
    CHECK(serial.maximum_drain_batch() == 4,
          "strand exposes configured drain batch");
    strand_chain_state state{&serial, 20, 0, 0, 0};
    m::size_t unrelated_after = ~m::size_t{0};
    auto first = make_strand_chain_step(&state);
    auto unrelated = record_unrelated_progress(&state, &unrelated_after);
    m::thread feeder{[&] {
      for (m::size_t request = 1; request < state.target; ++request) {
        m::detail::bounded_spin_until([&] {
          return m::atomic_load(&state.feed_requested,
                                m::memory_order::acquire) >= request;
        });
        auto next = make_strand_chain_step(&state);
        serial.post(next.release());
        m::atomic_store(&state.feed_published, request,
                        m::memory_order::release);
      }
    }};
    serial.post(first.release());
    base.post(unrelated.release());

    CHECK(base.run_one(), "strand first bounded drain ran");
    CHECK(state.completed == 4, "strand yielded at exact batch");
    CHECK(base.run_one(), "unrelated base work ran after batch");
    CHECK(unrelated_after == 4,
          "unrelated runnable progressed within configured batch");
    while (base.run_one()) {
    }
    feeder.join();
    CHECK(state.completed == 20, "bounded strand completed continuous feed");
  }
  printf("PASS: bounded_drain_fairness\n");

  return EXIT_SUCCESS;
}
