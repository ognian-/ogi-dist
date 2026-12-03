#define OGI_QUEUE_TEST_HOOKS
#define OGI_FUTEX_TEST_HOOKS
#include <ogi/queue.hpp>

#include <time.h>

#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/memory.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/test.hpp>

namespace m = ogi;

namespace {

constexpr m::size_t queue_storage_bytes = m::size_t{1} << 16;
using int_queue = m::queue<int, 12>;

struct wait_hook_state {
  m::size_t before = 0;
  m::size_t release = 1;
  m::size_t after = 0;
  int rc = 0;
  m::uint32_t observed = 0;
  m::uint32_t seq_at_wait = 0;
};

void before_wait_hook(void* p) noexcept {
  auto* state = static_cast<wait_hook_state*>(p);
  m::atomic_fetch_add(&state->before, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
}

void after_wait_hook(void* p, int rc, m::uint32_t observed,
                     m::uint32_t seq_at_wait) noexcept {
  auto* state = static_cast<wait_hook_state*>(p);
  m::atomic_store(&state->rc, rc, m::memory_order::release);
  m::atomic_store(&state->observed, observed, m::memory_order::release);
  m::atomic_store(&state->seq_at_wait, seq_at_wait, m::memory_order::release);
  m::atomic_fetch_add(&state->after, m::size_t{1}, m::memory_order::release);
}

void sleep_ms(long ms) noexcept {
  ::timespec ts{.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
  while (::nanosleep(&ts, &ts) != 0) {
  }
}

template <class Pred>
void bounded_wait(Pred&& pred) noexcept {
  m::detail::bounded_spin_until(ogi::forward<Pred>(pred), m::size_t{1} << 29);
}

void clear_test_hooks() noexcept {
  int_queue::set_test_wait_hooks(nullptr, nullptr, nullptr);
  int_queue::set_test_capacity_wait_hooks(nullptr, nullptr, nullptr, nullptr);
  int_queue::set_test_operation_enter_hook(nullptr, nullptr);
  int_queue::set_test_before_consumer_registration_hook(nullptr, nullptr);
}

void test_capacity_calculation_and_basic_push_pop() {
  constexpr auto exact_eight_bytes = int_queue::slot_bytes * 8;
  CHECK(int_queue::slot_capacity_for_bytes(exact_eight_bytes) == 8);
  CHECK(int_queue::slot_capacity_for_bytes(exact_eight_bytes +
                                           int_queue::slot_bytes * 7) == 8);
  CHECK(int_queue::storage_bytes_for_slots(9) == int_queue::slot_bytes * 16);

  m::mapped_region<32> region{exact_eight_bytes};
  int_queue q{region.as_span().data, exact_eight_bytes};
  CHECK(q.capacity() == 8);
  CHECK(q.storage_bytes() == exact_eight_bytes);
  CHECK(q.size() == 0);

  int out = -1;
  CHECK(!q.try_pop(out));
  CHECK(q.try_push(7));
  CHECK(q.size() == 1);
  CHECK(q.try_pop(out));
  CHECK(out == 7);
  CHECK(q.empty());
}

void test_planned_requirements_typed_pressure_and_batches() {
  constexpr auto bytes = int_queue::slot_bytes * 8;
  auto required = int_queue::requirements(8);
  CHECK(required);
  CHECK(required->backing_bytes == bytes);
  CHECK(required->slot_count == 8);
  CHECK(required->bound == m::resource_bound::exact);

  alignas(64) unsigned char storage[bytes];
  for (auto& byte : storage) byte = 0xa5;
  using tag = m::queue_storage_tag<int, 12>;
  auto region = m::borrowed_region<tag>::try_make(
      storage, sizeof(storage), required->alignment, {0x7171});
  CHECK(region);
  auto short_region = m::one_byte_short(*region);
  CHECK(short_region);
  auto rejected_prepare = int_queue::try_prepare(*short_region, 8);
  CHECK(!rejected_prepare);
  CHECK(rejected_prepare.error() == m::resource_errc::insufficient_bytes);
  CHECK(storage[0] == 0xa5 && storage[sizeof(storage) - 1] == 0xa5);

  auto prepared = int_queue::try_prepare(*region, 8);
  CHECK(prepared);
  int_queue q{*prepared};
  CHECK(q.provenance() == region->provenance());
  int input[8]{0, 1, 2, 3, 4, 5, 6, 7};
  auto admitted = q.try_push_batch(input, 8);
  CHECK(admitted);
  CHECK(*admitted == 8);
  auto full = q.try_push_result(8);
  CHECK(!full);
  CHECK(full.error() == m::resource_errc::capacity_exhausted);

  auto full_snapshot = q.snapshot();
  CHECK(full_snapshot.current == 8);
  CHECK(full_snapshot.capacity == 8);
  CHECK(full_snapshot.high_water == 8);
  CHECK(full_snapshot.rejections == 1);
  CHECK(full_snapshot.mappings == 0);

  int output[8]{};
  CHECK(q.try_pop_batch(output, 8) == 8);
  for (int i = 0; i < 8; ++i) CHECK(output[i] == i);
  auto empty_snapshot = q.snapshot();
  CHECK(empty_snapshot.current == 0);
  CHECK(empty_snapshot.high_water == 8);
  CHECK(q.empty());
}

m::size_t fast_path_operation_enters = 0;

void count_fast_path_operation(void*, bool) noexcept {
  m::atomic_fetch_add(&fast_path_operation_enters, m::size_t{1},
                      m::memory_order::relaxed);
}

void test_waiter_gated_fast_paths_and_batch_epochs() {
  constexpr auto bytes = int_queue::slot_bytes * 64;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};

  fast_path_operation_enters = 0;
  int_queue::set_test_operation_enter_hook(&count_fast_path_operation, nullptr);
  int out = -1;
  CHECK(!q.try_pop(out));
  CHECK(fast_path_operation_enters == 0);

  m::detail::reset_futex_test_counters();
  auto work_epoch = q.test_work_epoch();
  auto capacity_epoch = q.capacity_epoch();
  CHECK(q.try_push(7));
  CHECK(q.try_pop(out));
  CHECK(out == 7);
  CHECK(q.test_work_epoch() == work_epoch + 2);
  CHECK(q.capacity_epoch() == capacity_epoch + 1);
  auto scalar_futex = m::detail::read_futex_test_counters();
  CHECK(scalar_futex.wake_ones == 0 && scalar_futex.wake_alls == 0);

  int input[16]{};
  int output[16]{};
  for (int i = 0; i < 16; ++i) input[i] = i;
  work_epoch = q.test_work_epoch();
  capacity_epoch = q.capacity_epoch();
  m::detail::reset_futex_test_counters();
  auto pushed = q.try_push_batch(input, 16);
  CHECK(pushed && *pushed == 16);
  CHECK(q.test_work_epoch() == work_epoch + 1);
  CHECK(q.try_pop_batch(output, 16) == 16);
  CHECK(q.test_work_epoch() == work_epoch + 2);
  CHECK(q.capacity_epoch() == capacity_epoch + 1);
  for (int i = 0; i < 16; ++i) CHECK(output[i] == i);
  auto batch_futex = m::detail::read_futex_test_counters();
  CHECK(batch_futex.wake_ones == 0 && batch_futex.wake_alls == 0);

  q.notify_consumer_waiters();
  q.notify_capacity_waiters();
  auto notify_futex = m::detail::read_futex_test_counters();
  CHECK(notify_futex.wake_ones == 0 && notify_futex.wake_alls == 0);
  int_queue::set_test_operation_enter_hook(nullptr, nullptr);
}

void test_exact_capacity_and_reserved_boundary() {
  constexpr auto bytes = int_queue::slot_bytes * 8;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};

  for (int i = 0; i < 8; ++i) CHECK(q.try_push(i));
  CHECK(q.size() == 8);
  CHECK(!q.try_push(8));
  CHECK(q.size() == 8);

  int out = -1;
  for (int i = 0; i < 8; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == i);
  }
  CHECK(q.empty());

  // A complete second generation proves the one-over rejection did not alter
  // any sequence or consume the argument.
  for (int i = 10; i < 18; ++i) CHECK(q.try_push(i));
  for (int i = 10; i < 18; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == i);
  }

  for (int i = 0; i < 6; ++i) CHECK(q.try_push_reserved(2, 20 + i));
  CHECK(!q.try_push_reserved(2, 26));
  CHECK(q.try_push_reserved(0, 26));
  CHECK(q.try_push_reserved(0, 27));
  CHECK(!q.try_push_reserved(0, 28));
  CHECK(!q.try_push_reserved(8, 28));
  for (int i = 20; i < 28; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == i);
  }
  CHECK(q.empty());
}

void test_continuously_nonempty_generations() {
  constexpr auto bytes = int_queue::slot_bytes * 8;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};

  constexpr int resident = 4;
  constexpr int cycles = 100 * 8;
  for (int value = 0; value < resident; ++value) CHECK(q.try_push(value));

  int expected = 0;
  int next = resident;
  int out = -1;
  for (int i = 0; i < cycles; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == expected++);
    CHECK(q.size() == resident - 1);
    CHECK(q.try_push(next++));
    CHECK(q.size() == resident);
  }
  for (int i = 0; i < resident; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == expected++);
  }
  CHECK(expected == next);
  CHECK(q.empty());
  CHECK(q.test_tail_ticket() == static_cast<m::size_t>(cycles + resident));
}

void test_counter_and_generation_wrap() {
  constexpr auto bytes = int_queue::slot_bytes * 8;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};

  constexpr m::size_t first = ~m::size_t{0} - 3;
  q.test_seed_empty(first);
  for (int i = 0; i < 6; ++i) CHECK(q.try_push(100 + i));
  CHECK(q.test_tail_ticket() == 2);
  CHECK(q.size() == 6);

  int out = -1;
  for (int i = 0; i < 6; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == 100 + i);
  }
  CHECK(q.empty());
  CHECK(q.test_head_ticket() == 2);
  CHECK(q.test_reclaim_ticket() == 2);

  // Continue beyond another complete slot generation after the counter wrap.
  for (int i = 0; i < 24; ++i) {
    CHECK(q.try_push(200 + i));
    CHECK(q.try_pop(out));
    CHECK(out == 200 + i);
  }
  CHECK(q.empty());
}

struct constructor_error {};

struct constructor_probe {
  int value = -1;

  constructor_probe() noexcept = default;
  constructor_probe(int v, bool fail) : value{v} {
    if (fail) throw constructor_error{};
  }
  constructor_probe(constructor_probe const&) = delete;
  constructor_probe(constructor_probe&& other) noexcept : value{other.value} {
    other.value = -1;
  }
  constructor_probe& operator=(constructor_probe&& other) noexcept {
    value = other.value;
    other.value = -1;
    return *this;
  }
};

void test_constructor_failure_publishes_tombstone() {
  using probe_queue = m::queue<constructor_probe, 12>;
  constexpr auto bytes = probe_queue::slot_bytes * 8;
  m::mapped_region<32> region{bytes};
  probe_queue q{region.as_span().data, bytes};

  bool caught = false;
  try {
    (void)q.try_emplace(1, true);
  } catch (constructor_error const&) {
    caught = true;
  }
  CHECK(caught);
  CHECK(q.size() == 1);
  CHECK(q.try_emplace(2, false));

  constructor_probe out;
  CHECK(q.try_pop(out));
  CHECK(out.value == 2);
  CHECK(q.empty());
  CHECK(q.size() == 0);
}

struct publication_pause_state {
  m::size_t entered = 0;
  m::size_t release = 0;
};

struct publication_probe {
  int value = -1;

  publication_probe() noexcept = default;
  publication_probe(int v, publication_pause_state* pause) noexcept : value{v} {
    if (!pause) return;
    m::atomic_store(&pause->entered, m::size_t{1}, m::memory_order::release);
    while (m::atomic_load(&pause->release, m::memory_order::acquire) == 0)
      m::detail::cpu_relax();
  }
  publication_probe(publication_probe const&) = delete;
  publication_probe(publication_probe&& other) noexcept : value{other.value} {
    other.value = -1;
  }
  publication_probe& operator=(publication_probe&& other) noexcept {
    value = other.value;
    other.value = -1;
    return *this;
  }
};

void test_out_of_order_publication_passes_consumer_baton() {
  using probe_queue = m::queue<publication_probe, 12>;
  constexpr auto bytes = probe_queue::slot_bytes * 4;
  m::mapped_region<32> region{bytes};
  probe_queue q{region.as_span().data, bytes};

  wait_hook_state wait_state{};
  probe_queue::set_test_wait_hooks(&before_wait_hook, &after_wait_hook,
                                   &wait_state);

  publication_probe out0;
  publication_probe out1;
  m::thread consumer0{[&] { q.pop(out0); }};
  m::thread consumer1{[&] { q.pop(out1); }};
  bounded_wait([&]() noexcept { return q.consumer_waiter_count() == 2; });

  // Ticket zero remains reserved but unpublished while ticket one publishes.
  // Its wake is consumed by a waiter that still cannot pass ticket zero and
  // parks again. Publishing ticket zero wakes only one consumer; after it
  // returns with value 1, the pop-side baton must wake the other for value 2.
  publication_pause_state pause;
  m::size_t first_published = 0;
  m::thread first_producer{[&] {
    if (q.try_emplace(1, &pause))
      m::atomic_store(&first_published, m::size_t{1}, m::memory_order::release);
  }};
  bounded_wait([&]() noexcept {
    return m::atomic_load(&pause.entered, m::memory_order::acquire) == 1;
  });
  CHECK(q.try_emplace(2, nullptr));
  bounded_wait([&]() noexcept {
    return m::atomic_load(&wait_state.after, m::memory_order::acquire) >= 1 &&
           q.consumer_waiter_count() == 2;
  });

  m::atomic_store(&pause.release, m::size_t{1}, m::memory_order::release);
  first_producer.join();
  consumer0.join();
  consumer1.join();
  probe_queue::set_test_wait_hooks(nullptr, nullptr, nullptr);

  CHECK(m::atomic_load(&first_published, m::memory_order::acquire) == 1);
  CHECK(out0.value + out1.value == 3);
  CHECK(out0.value * out1.value == 2);
  CHECK(q.empty());
  CHECK(q.consumer_waiter_count() == 0);
}

struct tracked_value {
  int value = -1;
  m::size_t* live = nullptr;

  tracked_value() noexcept = default;
  tracked_value(int v, m::size_t* count) noexcept : value{v}, live{count} {
    m::atomic_fetch_add(live, m::size_t{1}, m::memory_order::relaxed);
  }
  tracked_value(tracked_value const&) = delete;
  tracked_value(tracked_value&& other) noexcept
      : value{other.value}, live{m::exchange(other.live, nullptr)} {}
  tracked_value& operator=(tracked_value&& other) noexcept {
    if (live) m::atomic_fetch_sub(live, m::size_t{1}, m::memory_order::relaxed);
    value = other.value;
    live = m::exchange(other.live, nullptr);
    return *this;
  }
  ~tracked_value() noexcept {
    if (live) m::atomic_fetch_sub(live, m::size_t{1}, m::memory_order::relaxed);
  }
};

void test_nontrivial_lifetime_and_destructor_cleanup() {
  using tracked_queue = m::queue<tracked_value, 12>;
  constexpr auto bytes = tracked_queue::slot_bytes * 8;
  m::mapped_region<32> region{bytes};
  m::size_t live = 0;
  tracked_value out;
  {
    tracked_queue q{region.as_span().data, bytes};
    CHECK(q.try_emplace(1, &live));
    CHECK(q.try_emplace(2, &live));
    CHECK(q.try_emplace(3, &live));
    CHECK(m::atomic_load(&live, m::memory_order::relaxed) == 3);
    CHECK(q.try_pop(out));
    CHECK(out.value == 1);
    CHECK(m::atomic_load(&live, m::memory_order::relaxed) == 3);
  }
  CHECK(m::atomic_load(&live, m::memory_order::relaxed) == 1);
  out = tracked_value{};
  CHECK(m::atomic_load(&live, m::memory_order::relaxed) == 0);
}

void test_blocking_pop_wakes_parked_consumer() {
  m::mapped_region<32> region{queue_storage_bytes};
  int_queue q{region.as_span().data, queue_storage_bytes};

  wait_hook_state state{};
  int_queue::set_test_wait_hooks(&before_wait_hook, &after_wait_hook, &state);

  int out = -1;
  m::thread consumer{[&] { q.pop(out); }};

  bounded_wait([&]() noexcept {
    return m::atomic_load(&state.before, m::memory_order::acquire) >= 1;
  });
  sleep_ms(20);
  q.push_or_trap(42);
  consumer.join();
  clear_test_hooks();

  CHECK(out == 42);
  CHECK(m::atomic_load(&state.after, m::memory_order::acquire) >= 1);
  CHECK(m::atomic_load(&state.seq_at_wait, m::memory_order::acquire) ==
        m::atomic_load(&state.observed, m::memory_order::acquire));
  CHECK(m::atomic_load(&state.rc, m::memory_order::acquire) == 0);
  CHECK(q.consumer_waiter_count() == 0);
}

void test_publish_racing_with_wait_does_not_poll() {
  m::mapped_region<32> region{queue_storage_bytes};
  int_queue q{region.as_span().data, queue_storage_bytes};

  wait_hook_state state{};
  state.release = 0;
  int_queue::set_test_wait_hooks(&before_wait_hook, &after_wait_hook, &state);

  m::thread producer{[&] {
    bounded_wait([&]() noexcept {
      return m::atomic_load(&state.before, m::memory_order::acquire) >= 1;
    });
    q.push_or_trap(99);
    m::atomic_store(&state.release, m::size_t{1}, m::memory_order::release);
  }};

  int out = -1;
  q.pop(out);
  producer.join();
  clear_test_hooks();

  CHECK(out == 99);
  CHECK(m::atomic_load(&state.after, m::memory_order::acquire) >= 1);
  CHECK(m::atomic_load(&state.seq_at_wait, m::memory_order::acquire) !=
        m::atomic_load(&state.observed, m::memory_order::acquire));
}

struct registration_pause_state {
  m::size_t entered{};
  m::size_t release{};
};

void pause_before_waiter_registration(void* object) noexcept {
  auto* state = static_cast<registration_pause_state*>(object);
  m::atomic_store(&state->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
}

void test_publish_before_waiter_registration_needs_no_wake() {
  m::mapped_region<32> region{queue_storage_bytes};
  int_queue q{region.as_span().data, queue_storage_bytes};
  registration_pause_state state;
  int_queue::set_test_before_consumer_registration_hook(
      &pause_before_waiter_registration, &state);
  m::detail::reset_futex_test_counters();

  int out = -1;
  m::thread consumer{[&] { q.pop(out); }};
  bounded_wait([&] noexcept {
    return m::atomic_load(&state.entered, m::memory_order::acquire) == 1;
  });
  CHECK(q.consumer_waiter_count() == 0);
  q.push_or_trap(123);
  auto after_publish = m::detail::read_futex_test_counters();
  CHECK(after_publish.wake_ones == 0 && after_publish.wake_alls == 0);
  m::atomic_store(&state.release, m::size_t{1}, m::memory_order::release);
  consumer.join();
  clear_test_hooks();

  auto final_counts = m::detail::read_futex_test_counters();
  CHECK(out == 123);
  CHECK(final_counts.waits == 0 && final_counts.wake_ones == 0 &&
        final_counts.wake_alls == 0);
  CHECK(q.consumer_waiter_count() == 0);
}

void test_wait_push_blocks_until_reclaim() {
  constexpr auto bytes = int_queue::slot_bytes * 4;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};
  for (int i = 0; i < 4; ++i) CHECK(q.try_push(i));

  // Hold the producer after waiter registration but before the kernel wait.
  // Capacity publication therefore spends its wake before the syscall; the
  // changed sequence must make that syscall return without parking.
  wait_hook_state wait_state{};
  wait_state.release = 0;
  int_queue::set_test_capacity_wait_hooks(nullptr, &before_wait_hook,
                                          &after_wait_hook, &wait_state);

  m::size_t done = 0;
  m::thread producer{[&] {
    q.wait_push(4);
    m::atomic_store(&done, m::size_t{1}, m::memory_order::release);
  }};
  bounded_wait([&]() noexcept {
    return q.producer_waiter_count() == 1 &&
           m::atomic_load(&wait_state.before, m::memory_order::acquire) == 1;
  });
  CHECK(m::atomic_load(&done, m::memory_order::acquire) == 0);

  int out = -1;
  CHECK(q.try_pop(out));
  CHECK(out == 0);
  m::atomic_store(&wait_state.release, m::size_t{1}, m::memory_order::release);
  producer.join();
  clear_test_hooks();
  CHECK(m::atomic_load(&done, m::memory_order::acquire) == 1);
  CHECK(q.producer_waiter_count() == 0);
  CHECK(m::atomic_load(&wait_state.after, m::memory_order::acquire) >= 1);
  CHECK(m::atomic_load(&wait_state.seq_at_wait, m::memory_order::acquire) !=
        m::atomic_load(&wait_state.observed, m::memory_order::acquire));
  for (int i = 1; i < 5; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == i);
  }
  CHECK(q.empty());
}

void test_batch_reclaim_wakes_all_capacity_waiters_once() {
  constexpr auto bytes = int_queue::slot_bytes * 4;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};
  for (int i = 0; i < 4; ++i) CHECK(q.try_push(i));

  wait_hook_state wait_state{};
  wait_state.release = 0;
  int_queue::set_test_capacity_wait_hooks(nullptr, &before_wait_hook, nullptr,
                                          &wait_state);
  m::size_t returned = 0;
  m::thread first{[&] {
    q.wait_push(4);
    m::atomic_fetch_add(&returned, m::size_t{1}, m::memory_order::release);
  }};
  m::thread second{[&] {
    q.wait_push(5);
    m::atomic_fetch_add(&returned, m::size_t{1}, m::memory_order::release);
  }};
  bounded_wait([&]() noexcept {
    return q.producer_waiter_count() == 2 &&
           m::atomic_load(&wait_state.before, m::memory_order::acquire) == 2;
  });

  m::detail::reset_futex_test_counters();
  m::atomic_store(&wait_state.release, m::size_t{1}, m::memory_order::release);
  int output[4]{};
  CHECK(q.try_pop_batch(output, 2) == 2);
  first.join();
  second.join();
  clear_test_hooks();

  CHECK(output[0] == 0 && output[1] == 1);
  CHECK(m::atomic_load(&returned, m::memory_order::acquire) == 2);
  auto const futex = m::detail::read_futex_test_counters();
  CHECK(futex.wake_alls == 1 && futex.wake_ones == 0);
  CHECK(q.producer_waiter_count() == 0);
  CHECK(q.try_pop_batch(output, 4) == 4);
  CHECK(output[0] == 2 && output[1] == 3);
  CHECK(output[2] != output[3] && output[2] + output[3] == 9);
}

struct two_consumer_stop_state {
  int_queue* queue = nullptr;
  m::size_t* work_started = nullptr;
  m::size_t* release_work = nullptr;
  m::size_t* stopped = nullptr;
};

void run_two_consumer_stop_worker(two_consumer_stop_state* state) noexcept {
  for (;;) {
    int value = -1;
    state->queue->pop(value);
    if (value == 0) {
      m::atomic_fetch_add(state->stopped, m::size_t{1},
                          m::memory_order::release);
      return;
    }
    m::atomic_store(state->work_started, m::size_t{1},
                    m::memory_order::release);
    while (m::atomic_load(state->release_work, m::memory_order::acquire) == 0)
      m::detail::cpu_relax();
  }
}

void test_two_consumer_stop_publication() {
  constexpr auto bytes = int_queue::slot_bytes * 8;
  for (int round = 0; round < 512; ++round) {
    m::mapped_region<32> region{bytes};
    int_queue q{region.as_span().data, bytes};
    m::size_t work_started = 0;
    m::size_t release_work = 0;
    m::size_t stopped = 0;
    two_consumer_stop_state state{&q, &work_started, &release_work, &stopped};
    m::thread first{[state = &state] { run_two_consumer_stop_worker(state); }};
    m::thread second{[state = &state] { run_two_consumer_stop_worker(state); }};
    q.push_or_trap(1);
    bounded_wait([&]() noexcept {
      return m::atomic_load(&work_started, m::memory_order::acquire) == 1;
    });
    m::atomic_store(&release_work, m::size_t{1}, m::memory_order::release);
    q.push_or_trap(0);
    q.push_or_trap(0);
    first.join();
    second.join();
    CHECK(m::atomic_load(&stopped, m::memory_order::acquire) == 2);
    CHECK(q.empty());
  }
}

struct operation_pause_state {
  m::size_t entered = 0;
  m::size_t release = 0;
};

void pause_consumer_after_enter(void* raw, bool consumer) noexcept {
  if (!consumer) return;
  auto* state = static_cast<operation_pause_state*>(raw);
  m::atomic_store(&state->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
}

struct reset_thread_state {
  int_queue* queue = nullptr;
  m::size_t* started = nullptr;
  m::size_t* done = nullptr;
  m::size_t* result = nullptr;
};

void run_reset_thread(reset_thread_state* state) noexcept {
  m::atomic_store(state->started, m::size_t{1}, m::memory_order::release);
  auto const result = state->queue->try_reset();
  m::atomic_store(state->result, result ? m::size_t{1} : m::size_t{2},
                  m::memory_order::release);
  m::atomic_store(state->done, m::size_t{1}, m::memory_order::release);
}

void test_reset_freezes_and_waits_for_active_consumer() {
  constexpr auto bytes = int_queue::slot_bytes * 8;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};
  CHECK(q.try_push(77));

  operation_pause_state pause;
  int_queue::set_test_operation_enter_hook(&pause_consumer_after_enter, &pause);
  int out = -1;
  m::size_t consumer_done = 0;
  m::thread consumer{[&] {
    if (q.try_pop(out))
      m::atomic_store(&consumer_done, m::size_t{1}, m::memory_order::release);
  }};
  bounded_wait([&]() noexcept {
    return m::atomic_load(&pause.entered, m::memory_order::acquire) == 1;
  });

  m::size_t reset_started = 0;
  m::size_t reset_done = 0;
  m::size_t reset_result = 0;
  reset_thread_state reset_state{&q, &reset_started, &reset_done,
                                 &reset_result};
  m::thread resetter{[state = &reset_state] { run_reset_thread(state); }};
  bounded_wait([&]() noexcept {
    return m::atomic_load(&reset_started, m::memory_order::acquire) == 1 &&
           q.test_is_frozen();
  });
  sleep_ms(20);
  CHECK(m::atomic_load(&reset_done, m::memory_order::acquire) == 0);

  m::atomic_store(&pause.release, m::size_t{1}, m::memory_order::release);
  consumer.join();
  resetter.join();
  clear_test_hooks();

  CHECK(out == 77);
  CHECK(m::atomic_load(&consumer_done, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&reset_result, m::memory_order::acquire) == 1);
  CHECK(q.empty());
  CHECK(q.test_tail_ticket() == 0);
  CHECK(q.test_head_ticket() == 0);
  CHECK(q.test_reclaim_ticket() == 0);
}

void test_reset_is_optional_and_non_destructive_when_nonempty() {
  m::mapped_region<32> region{queue_storage_bytes};
  int_queue q{region.as_span().data, queue_storage_bytes};
  CHECK(q.try_push(1));
  CHECK(!q.try_reset());
  CHECK(q.size() == 1);
  int out = -1;
  CHECK(q.try_pop(out));
  CHECK(out == 1);

  // Touch more than page zero before the explicit empty reset/madvise path.
  auto const values = int_queue::page_bytes / int_queue::slot_bytes + 16;
  for (m::size_t i = 0; i < values; ++i) CHECK(q.try_push(static_cast<int>(i)));
  for (m::size_t i = 0; i < values; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == static_cast<int>(i));
  }
  CHECK(q.try_reset());
  CHECK(q.test_tail_ticket() == 0);
  CHECK(q.try_push(9));
  CHECK(q.try_pop(out));
  CHECK(out == 9);
}

struct mpmc_stress_state {
  int_queue* queue = nullptr;
  m::size_t* seen = nullptr;
  m::size_t* go = nullptr;
  m::size_t* consumed = nullptr;
  m::size_t* error = nullptr;
  int values_per_producer = 0;
  int total = 0;
};

void run_mpmc_producer(mpmc_stress_state* state, int producer_index) {
  while (m::atomic_load(state->go, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
  auto const base = producer_index * state->values_per_producer;
  for (int i = 0; i < state->values_per_producer; ++i)
    state->queue->wait_push(base + i);
}

void run_mpmc_consumer(mpmc_stress_state* state) noexcept {
  while (m::atomic_load(state->go, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
  for (;;) {
    if (m::atomic_load(state->consumed, m::memory_order::acquire) >=
        static_cast<m::size_t>(state->total))
      return;
    int value = -1;
    if (!state->queue->try_pop(value)) {
      m::detail::cpu_relax();
      continue;
    }
    if (value < 0 || value >= state->total) {
      m::atomic_store(state->error, m::size_t{1}, m::memory_order::release);
    } else if (m::atomic_fetch_add(&state->seen[value], m::size_t{1},
                                   m::memory_order::acq_rel) != 0) {
      m::atomic_store(state->error, m::size_t{2}, m::memory_order::release);
    }
    m::atomic_fetch_add(state->consumed, m::size_t{1},
                        m::memory_order::release);
  }
}

void test_bare_mpmc_stress() {
  constexpr int producer_count = 4;
  constexpr int consumer_count = 4;
#if defined(OGI_TSAN)
  constexpr int values_per_producer = 4000;
#else
  constexpr int values_per_producer = 20000;
#endif
  constexpr int total = producer_count * values_per_producer;
  constexpr auto bytes = int_queue::slot_bytes * 64;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};
  m::mapped_region<32> seen_region{static_cast<m::size_t>(total) *
                                   sizeof(m::size_t)};
  auto* seen = reinterpret_cast<m::size_t*>(seen_region.as_span().data);

  m::size_t go = 0;
  m::size_t consumed = 0;
  m::size_t error = 0;
  mpmc_stress_state state{
      &q, seen, &go, &consumed, &error, values_per_producer, total};

  m::thread p0{[state = &state] { run_mpmc_producer(state, 0); }};
  m::thread p1{[state = &state] { run_mpmc_producer(state, 1); }};
  m::thread p2{[state = &state] { run_mpmc_producer(state, 2); }};
  m::thread p3{[state = &state] { run_mpmc_producer(state, 3); }};
  m::thread c0{[state = &state] { run_mpmc_consumer(state); }};
  m::thread c1{[state = &state] { run_mpmc_consumer(state); }};
  m::thread c2{[state = &state] { run_mpmc_consumer(state); }};
  m::thread c3{[state = &state] { run_mpmc_consumer(state); }};
  m::atomic_store(&go, m::size_t{1}, m::memory_order::release);

  p0.join();
  p1.join();
  p2.join();
  p3.join();
  c0.join();
  c1.join();
  c2.join();
  c3.join();

  CHECK(m::atomic_load(&error, m::memory_order::acquire) == 0);
  CHECK(m::atomic_load(&consumed, m::memory_order::acquire) ==
        static_cast<m::size_t>(total));
  for (int i = 0; i < total; ++i) CHECK(seen[i] == 1);
  CHECK(q.empty());
  CHECK(q.producer_waiter_count() == 0);
  CHECK(q.consumer_waiter_count() == 0);
}

void test_production_capacity_soak() {
  constexpr m::size_t bytes = m::size_t{64} << 20;
  m::mapped_region<32> region{bytes};
  int_queue q{region.as_span().data, bytes};

#if defined(OGI_ASAN) || defined(OGI_TSAN)
  auto const iterations = m::size_t{1} << 16;
#else
  // Cross the old 64 MiB monotone-log wall while one item always remains live.
  auto const iterations = q.capacity() + 1024;
#endif

  CHECK(q.try_push(0));
  CHECK(q.try_push(1));
  int expected = 0;
  int next = 2;
  int out = -1;
  for (m::size_t i = 0; i < iterations; ++i) {
    CHECK(q.try_pop(out));
    CHECK(out == expected++);
    CHECK(!q.empty());
    CHECK(q.try_push(next++));
  }
  CHECK(q.try_pop(out));
  CHECK(out == expected++);
  CHECK(q.try_pop(out));
  CHECK(out == expected++);
  CHECK(expected == next);
  CHECK(q.empty());
}

}  // namespace

int main() {
  test_capacity_calculation_and_basic_push_pop();
  test_planned_requirements_typed_pressure_and_batches();
  test_waiter_gated_fast_paths_and_batch_epochs();
  test_exact_capacity_and_reserved_boundary();
  test_continuously_nonempty_generations();
  test_counter_and_generation_wrap();
  test_constructor_failure_publishes_tombstone();
  test_out_of_order_publication_passes_consumer_baton();
  test_nontrivial_lifetime_and_destructor_cleanup();
  test_blocking_pop_wakes_parked_consumer();
  test_publish_racing_with_wait_does_not_poll();
  test_publish_before_waiter_registration_needs_no_wake();
  test_wait_push_blocks_until_reclaim();
  test_batch_reclaim_wakes_all_capacity_waiters_once();
  test_two_consumer_stop_publication();
  test_reset_freezes_and_waits_for_active_consumer();
  test_reset_is_optional_and_non_destructive_when_nonempty();
  test_bare_mpmc_stress();
  test_production_capacity_soak();
  return m::test::report("test_queue");
}
