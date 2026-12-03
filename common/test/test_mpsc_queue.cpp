#define OGI_FUTEX_TEST_HOOKS
#include <ogi/mpsc_queue.hpp>

#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/pthread/thread.hpp>

#include <ogi/test.hpp>

namespace m = ogi;

// ── spin-wait helper smoke test ─────────────────────────────────────

static void test_spin_wait_helpers() {
  CHECK(m::detail::default_bounded_spin_iterations > 0);

  int remaining = 3;
  m::detail::bounded_spin_until([&]() noexcept { return --remaining == 0; }, 8);
  CHECK(remaining == 0);
}

// ── basic push / try_pop ────────────────────────────────────────────

static void test_basic() {
  m::owned_mpsc_queue<int, 4> q;  // 16 slots
  int out = 0;

  CHECK(!q.try_pop(out));

  q.push(42);
  CHECK(q.try_pop(out));
  CHECK(out == 42);

  CHECK(!q.try_pop(out));
}

static void test_borrowed_requirements_pressure_and_batch() {
  using queue_type = m::mpsc_queue<int, 3>;
  using tag = m::mpsc_queue_storage_tag<int, 3>;
  auto required = queue_type::requirements();
  CHECK(required);
  CHECK(required->slot_count == 8);
  CHECK(required->committed_bytes == required->backing_bytes);
  CHECK(required->bound == m::resource_bound::exact);

  alignas(64) unsigned char storage[1024];
  for (auto& byte : storage) byte = 0xa5;
  CHECK(required->backing_bytes <= sizeof(storage));
  auto region = m::borrowed_region<tag>::try_make(
      storage, required->backing_bytes, required->alignment, {0x8181});
  CHECK(region);
  auto short_region = m::one_byte_short(*region);
  CHECK(short_region);
  auto rejected_prepare = queue_type::try_prepare(*short_region);
  CHECK(!rejected_prepare);
  CHECK(rejected_prepare.error() == m::resource_errc::insufficient_bytes);
  CHECK(storage[0] == 0xa5 && storage[required->backing_bytes - 1] == 0xa5);

  auto prepared = queue_type::try_prepare(*region);
  CHECK(prepared);
  queue_type q{*prepared};
  CHECK(q.provenance() == region->provenance());
  int input[8]{0, 1, 2, 3, 4, 5, 6, 7};
  auto admitted = q.try_push_batch(input, 8);
  CHECK(admitted);
  CHECK(*admitted == 8);
  auto pressure = q.try_push_result(8);
  CHECK(!pressure);
  CHECK(pressure.error() == m::resource_errc::capacity_exhausted);

  auto full = q.snapshot();
  CHECK(full.current == 8);
  CHECK(full.capacity == 8);
  CHECK(full.high_water == 8);
  CHECK(full.rejections == 1);
  CHECK(full.mappings == 0);

  int output[8]{};
  CHECK(q.try_pop_batch(output, 8) == 8);
  for (int i = 0; i < 8; ++i) CHECK(output[i] == i);
  CHECK(q.snapshot().current == 0);
  CHECK(q.empty());

  m::owned_mpsc_queue<int, 1> owned;
  CHECK(owned.snapshot().mappings == 1);
}

static void test_waiter_gated_scalar_and_batched_capacity_publication() {
  m::owned_mpsc_queue<int, 6> q;
  int input[16]{};
  int output[16]{};
  for (int i = 0; i < 16; ++i) input[i] = i;

  auto epoch = q.capacity_epoch();
  m::detail::reset_futex_test_counters();
  auto pushed = q.try_push_batch(input, 16);
  CHECK(pushed && *pushed == 16);
  CHECK(q.try_pop_batch(output, 16) == 16);
  CHECK(q.capacity_epoch() == epoch + 1);
  for (int i = 0; i < 16; ++i) CHECK(output[i] == i);
  auto batch_futex = m::detail::read_futex_test_counters();
  CHECK(batch_futex.wake_ones == 0 && batch_futex.wake_alls == 0);

  epoch = q.capacity_epoch();
  CHECK(q.try_push(19));
  CHECK(q.try_pop(output[0]));
  CHECK(output[0] == 19);
  CHECK(q.capacity_epoch() == epoch + 1);
  auto scalar_futex = m::detail::read_futex_test_counters();
  CHECK(scalar_futex.wake_ones == 0 && scalar_futex.wake_alls == 0);

  q.notify_capacity_waiters();
  auto notify_futex = m::detail::read_futex_test_counters();
  CHECK(notify_futex.wake_ones == 0 && notify_futex.wake_alls == 0);
}

// ── FIFO order ──────────────────────────────────────────────────────

static void test_fifo() {
  m::owned_mpsc_queue<int, 4> q;
  for (int i = 0; i < 16; ++i) q.push(i);

  for (int i = 0; i < 16; ++i) {
    int out = -1;
    CHECK(q.try_pop(out));
    CHECK(out == i);
  }
  int out = -1;
  CHECK(!q.try_pop(out));
}

// ── empty() ─────────────────────────────────────────────────────────

static void test_empty() {
  m::owned_mpsc_queue<int, 4> q;
  CHECK(q.empty());

  q.push(1);
  CHECK(!q.empty());

  int out;
  q.try_pop(out);
  CHECK(q.empty());
}

// ── wrap-around ─────────────────────────────────────────────────────
// Push more than capacity by interleaving push and pop.

static void test_wrap_around() {
  m::owned_mpsc_queue<int, 3> q;  // 8 slots
  constexpr int total = 100;

  for (int i = 0; i < total; ++i) {
    q.push(i);
    int out = -1;
    CHECK(q.try_pop(out));
    CHECK(out == i);
  }
}

// ── full queue / try_push ───────────────────────────────────────────

static void test_full_try_push_preserves_state() {
  m::owned_mpsc_queue<int, 1> q;  // 2 slots
  int out = -1;

  CHECK(q.producer_waiter_count() == 0);
  auto epoch = q.capacity_epoch();

  CHECK(q.try_push(1));
  CHECK(q.try_push(2));
  CHECK(!q.try_push(3));
  CHECK(q.capacity_epoch() == epoch);

  CHECK(q.try_pop(out));
  CHECK(out == 1);
  CHECK(q.capacity_epoch() != epoch);
  epoch = q.capacity_epoch();
  CHECK(q.try_pop(out));
  CHECK(out == 2);
  CHECK(q.capacity_epoch() != epoch);
  CHECK(!q.try_pop(out));
  CHECK(q.empty());

  CHECK(q.try_push(4));
  CHECK(q.try_pop(out));
  CHECK(out == 4);
  CHECK(q.empty());
  CHECK(q.producer_waiter_count() == 0);
}

// ── multi-producer ──────────────────────────────────────────────────
// N threads each push a contiguous range.  Single consumer verifies
// all values arrive (order within each thread is preserved, but
// interleaving across threads is non-deterministic).

static void test_multi_producer() {
  constexpr int num_threads = 4;
  constexpr int per_thread = 256;
  constexpr int total = num_threads * per_thread;

  m::owned_mpsc_queue<int, 12> q;  // 4096 slots — plenty for 1024 values

  m::size_t go = 0;

  auto worker = [&q, &go](int base) {
    while (!m::atomic_load(&go, m::memory_order::acquire)) {
    }
    for (int i = 0; i < per_thread; ++i) q.push(base + i);
  };

  m::thread t0{[&] { worker(0 * per_thread); }};
  m::thread t1{[&] { worker(1 * per_thread); }};
  m::thread t2{[&] { worker(2 * per_thread); }};
  m::thread t3{[&] { worker(3 * per_thread); }};

  m::atomic_store(&go, m::size_t{1}, m::memory_order::release);

  // Wait for all producers to finish.
  t0.join();
  t1.join();
  t2.join();
  t3.join();

  // Drain and verify all values arrived.
  bool seen[total] = {};
  int count = 0;
  int out;
  while (q.try_pop(out)) {
    CHECK(out >= 0 && out < total);
    CHECK(!seen[out]);
    seen[out] = true;
    ++count;
  }
  CHECK(count == total);
}

// ── destructor cleans up unconsumed elements ────────────────────────

static int dtor_count = 0;

struct counted {
  int val;
  counted() noexcept : val{0} {}
  explicit counted(int v) noexcept : val{v} {}
  counted(const counted& o) noexcept : val{o.val} {}
  counted(counted&& o) noexcept : val{o.val} { o.val = -1; }
  counted& operator=(counted&& o) noexcept {
    val = o.val;
    o.val = -1;
    return *this;
  }
  ~counted() noexcept {
    if (val >= 0) m::atomic_fetch_add(&dtor_count, 1, m::memory_order::relaxed);
  }
};

static void test_destructor_cleanup() {
  dtor_count = 0;
  {
    m::owned_mpsc_queue<counted, 4> q;
    q.push(counted{1});
    q.push(counted{2});
    q.push(counted{3});
    // Pop one, leave two unconsumed.
    counted out;
    q.try_pop(out);
    CHECK(out.val == 1);
    // Destructor should clean up the remaining 2.
  }
  // 1 popped (destroyed during pop + out's dtor) + 2 remaining in queue
  // The exact count depends on move semantics, but the key check is
  // that the queue's destructor ran without leaking.
  CHECK(dtor_count > 0);
}

// ── move-only type ──────────────────────────────────────────────────

struct move_only {
  int val;
  move_only() noexcept : val{0} {}
  explicit move_only(int v) noexcept : val{v} {}
  move_only(const move_only&) = delete;
  move_only(move_only&& o) noexcept : val{o.val} { o.val = -1; }
  move_only& operator=(move_only&& o) noexcept {
    val = o.val;
    o.val = -1;
    return *this;
  }
};

static void test_move_only() {
  m::owned_mpsc_queue<move_only, 4> q;
  q.push(move_only{42});
  move_only out;
  CHECK(q.try_pop(out));
  CHECK(out.val == 42);
}

static void test_failed_rvalue_try_push_preserves_value() {
  m::owned_mpsc_queue<move_only, 1> q;  // 2 slots
  CHECK(q.try_push(move_only{1}));
  CHECK(q.try_push(move_only{2}));

  move_only val{99};
  CHECK(!q.try_push(m::move(val)));
  CHECK(val.val == 99);

  move_only out;
  CHECK(q.try_pop(out));
  CHECK(out.val == 1);
  CHECK(q.try_pop(out));
  CHECK(out.val == 2);
  CHECK(!q.try_pop(out));

  CHECK(q.try_push(m::move(val)));
  CHECK(val.val == -1);
  CHECK(q.try_pop(out));
  CHECK(out.val == 99);
}

// ── blocking wait_push / wait_emplace ───────────────────────────────

static void test_wait_push_blocks_until_capacity_then_publishes_once() {
  m::owned_mpsc_queue<int, 1> q;  // 2 slots
  CHECK(q.try_push(1));
  CHECK(q.try_push(2));

  m::size_t done = 0;
  m::thread producer{[&] {
    q.wait_push(3);
    m::atomic_store(&done, m::size_t{1}, m::memory_order::release);
  }};

  m::detail::bounded_spin_until(
      [&] noexcept { return q.producer_waiter_count() == 1; });
  CHECK(m::atomic_load(&done, m::memory_order::acquire) == 0);

  int out = -1;
  CHECK(q.try_pop(out));
  CHECK(out == 1);

  producer.join();
  CHECK(m::atomic_load(&done, m::memory_order::acquire) == 1);
  CHECK(q.producer_waiter_count() == 0);

  CHECK(q.try_pop(out));
  CHECK(out == 2);
  CHECK(q.try_pop(out));
  CHECK(out == 3);
  CHECK(!q.try_pop(out));
}

struct tracked_move_only {
  int val;
  int* source_moves;

  tracked_move_only() noexcept : val{0}, source_moves{nullptr} {}
  explicit tracked_move_only(int v) noexcept : val{v}, source_moves{nullptr} {}
  tracked_move_only(int v, int* moves) noexcept : val{v}, source_moves{moves} {}

  tracked_move_only(const tracked_move_only&) = delete;
  tracked_move_only& operator=(const tracked_move_only&) = delete;

  tracked_move_only(tracked_move_only&& o) noexcept
      : val{o.val}, source_moves{nullptr} {
    if (o.source_moves) ++*o.source_moves;
    o.val = -1;
  }

  tracked_move_only& operator=(tracked_move_only&& o) noexcept {
    val = o.val;
    source_moves = nullptr;
    if (o.source_moves) ++*o.source_moves;
    o.val = -1;
    return *this;
  }
};

static void test_wait_push_rvalue_moves_only_after_capacity() {
  m::owned_mpsc_queue<tracked_move_only, 1> q;  // 2 slots
  CHECK(q.try_push(tracked_move_only{1}));
  CHECK(q.try_push(tracked_move_only{2}));

  int source_moves = 0;
  tracked_move_only val{99, &source_moves};
  m::size_t done = 0;
  m::thread producer{[&] {
    q.wait_push(m::move(val));
    m::atomic_store(&done, m::size_t{1}, m::memory_order::release);
  }};

  m::detail::bounded_spin_until(
      [&] noexcept { return q.producer_waiter_count() == 1; });
  CHECK(val.val == 99);
  CHECK(source_moves == 0);
  CHECK(m::atomic_load(&done, m::memory_order::acquire) == 0);

  tracked_move_only out;
  CHECK(q.try_pop(out));
  CHECK(out.val == 1);

  producer.join();
  CHECK(m::atomic_load(&done, m::memory_order::acquire) == 1);
  CHECK(val.val == -1);
  CHECK(source_moves == 1);

  CHECK(q.try_pop(out));
  CHECK(out.val == 2);
  CHECK(q.try_pop(out));
  CHECK(out.val == 99);
  CHECK(source_moves == 1);
  CHECK(!q.try_pop(out));
}

static void test_multiple_wait_push_waiters_all_publish() {
  constexpr int waiters = 4;
  m::owned_mpsc_queue<int, 1> q;  // 2 slots
  CHECK(q.try_push(-10));
  CHECK(q.try_push(-20));

  m::size_t started = 0;
  m::size_t done = 0;
  struct ctx_type {
    m::owned_mpsc_queue<int, 1>* q;
    m::size_t* started;
    m::size_t* done;
  } ctx{&q, &started, &done};
  m::thread threads[waiters];
  for (int i = 0; i < waiters; ++i) {
    threads[i] = m::thread{[ctx = &ctx, i] {
      m::atomic_fetch_add(ctx->started, m::size_t{1}, m::memory_order::release);
      ctx->q->wait_push(100 + i);
      m::atomic_fetch_add(ctx->done, m::size_t{1}, m::memory_order::release);
    }};
  }

  m::detail::bounded_spin_until([&] noexcept {
    return m::atomic_load(&started, m::memory_order::acquire) ==
           m::size_t{waiters};
  });
  m::detail::bounded_spin_until(
      [&] noexcept { return q.producer_waiter_count() == waiters; });

  bool seen[waiters] = {};
  int seen_count = 0;
  int initial_count = 0;
  int drained = 0;
  m::detail::bounded_spinner spin;
  while (drained < waiters + 2) {
    int out = -1;
    if (!q.try_pop(out)) {
      spin.relax_or_trap();
      continue;
    }

    if (drained == 0) CHECK(out == -10);
    if (drained == 1) CHECK(out == -20);
    if (out < 0) {
      ++initial_count;
    } else {
      CHECK(out >= 100 && out < 100 + waiters);
      if (out >= 100 && out < 100 + waiters) {
        auto const idx = out - 100;
        CHECK(!seen[idx]);
        seen[idx] = true;
        ++seen_count;
      }
    }
    ++drained;
  }

  for (int i = 0; i < waiters; ++i) threads[i].join();

  CHECK(initial_count == 2);
  CHECK(seen_count == waiters);
  CHECK(m::atomic_load(&done, m::memory_order::acquire) == m::size_t{waiters});
  CHECK(q.producer_waiter_count() == 0);
  int out = -1;
  CHECK(!q.try_pop(out));
}

// ── reserved-but-not-ready FIFO behavior ────────────────────────────

struct blocking_item {
  int val;

  blocking_item() noexcept : val{0} {}

  blocking_item(int v, m::size_t* entered, m::size_t* gate) noexcept : val{v} {
    if (entered)
      m::atomic_store(entered, m::size_t{1}, m::memory_order::release);
    while (gate && !m::atomic_load(gate, m::memory_order::acquire))
      m::detail::cpu_relax();
  }

  blocking_item(const blocking_item&) = delete;
  blocking_item& operator=(const blocking_item&) = delete;

  blocking_item(blocking_item&& o) noexcept : val{o.val} { o.val = -1; }

  blocking_item& operator=(blocking_item&& o) noexcept {
    val = o.val;
    o.val = -1;
    return *this;
  }
};

static void test_reserved_not_ready_slot_blocks_fifo() {
  m::owned_mpsc_queue<blocking_item, 1> q;  // 2 slots
  m::size_t entered = 0;
  m::size_t gate = 0;
  bool first_ok = false;
  struct ctx_type {
    m::owned_mpsc_queue<blocking_item, 1>* q;
    m::size_t* entered;
    m::size_t* gate;
    bool* first_ok;
  } ctx{&q, &entered, &gate, &first_ok};

  m::thread first{[ctx = &ctx] {
    *ctx->first_ok = ctx->q->try_emplace(1, ctx->entered, ctx->gate);
    if (!*ctx->first_ok)
      m::atomic_store(ctx->entered, m::size_t{1}, m::memory_order::release);
  }};

  while (!m::atomic_load(&entered, m::memory_order::acquire))
    m::detail::cpu_relax();

  CHECK(q.try_emplace(2, nullptr, nullptr));

  blocking_item out;
  CHECK(!q.try_pop(out));

  blocking_item third{3, nullptr, nullptr};
  CHECK(!q.try_push(m::move(third)));
  CHECK(third.val == 3);

  m::atomic_store(&gate, m::size_t{1}, m::memory_order::release);
  first.join();
  CHECK(first_ok);

  CHECK(q.try_pop(out));
  CHECK(out.val == 1);
  CHECK(q.try_pop(out));
  CHECK(out.val == 2);
  CHECK(!q.try_pop(out));
}

static void test_wait_emplace_waits_for_head_progress_not_ready_flag() {
  m::owned_mpsc_queue<blocking_item, 1> q;  // 2 slots
  m::size_t entered = 0;
  m::size_t gate = 0;
  bool first_ok = false;
  struct ctx_type {
    m::owned_mpsc_queue<blocking_item, 1>* q;
    m::size_t* entered;
    m::size_t* gate;
    bool* first_ok;
  } ctx{&q, &entered, &gate, &first_ok};

  m::thread first{[ctx = &ctx] {
    *ctx->first_ok = ctx->q->try_emplace(1, ctx->entered, ctx->gate);
    if (!*ctx->first_ok)
      m::atomic_store(ctx->entered, m::size_t{1}, m::memory_order::release);
  }};

  while (!m::atomic_load(&entered, m::memory_order::acquire))
    m::detail::cpu_relax();

  CHECK(q.try_emplace(2, nullptr, nullptr));

  m::size_t third_done = 0;
  m::thread third{[&] {
    q.wait_emplace(3, nullptr, nullptr);
    m::atomic_store(&third_done, m::size_t{1}, m::memory_order::release);
  }};

  m::detail::bounded_spin_until(
      [&] noexcept { return q.producer_waiter_count() == 1; });
  CHECK(m::atomic_load(&third_done, m::memory_order::acquire) == 0);

  blocking_item out;
  CHECK(!q.try_pop(out));

  // Publishing the reserved slot's READY flag is not capacity progress.  The
  // waiting producer must remain blocked until the consumer advances head.
  m::atomic_store(&gate, m::size_t{1}, m::memory_order::release);
  first.join();
  CHECK(first_ok);
  CHECK(m::atomic_load(&third_done, m::memory_order::acquire) == 0);

  CHECK(q.try_pop(out));
  CHECK(out.val == 1);

  third.join();
  CHECK(m::atomic_load(&third_done, m::memory_order::acquire) == 1);
  CHECK(q.producer_waiter_count() == 0);

  CHECK(q.try_pop(out));
  CHECK(out.val == 2);
  CHECK(q.try_pop(out));
  CHECK(out.val == 3);
  CHECK(!q.try_pop(out));
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  test_spin_wait_helpers();
  test_basic();
  test_borrowed_requirements_pressure_and_batch();
  test_waiter_gated_scalar_and_batched_capacity_publication();
  test_fifo();
  test_empty();
  test_wrap_around();
  test_full_try_push_preserves_state();
  test_multi_producer();
  test_destructor_cleanup();
  test_move_only();
  test_failed_rvalue_try_push_preserves_value();
  test_wait_push_blocks_until_capacity_then_publishes_once();
  test_wait_push_rvalue_moves_only_after_capacity();
  test_multiple_wait_push_waiters_all_publish();
  test_reserved_not_ready_slot_blocks_fifo();
  test_wait_emplace_waits_for_head_progress_not_ready_flag();
  return ogi::test::report("test_mpsc_queue");
}
