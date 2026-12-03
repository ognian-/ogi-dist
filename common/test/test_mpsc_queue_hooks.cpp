#define OGI_MPSC_QUEUE_TEST_HOOKS
#define OGI_FUTEX_TEST_HOOKS
#include <ogi/mpsc_queue.hpp>

#include <ogi/coro/detail/destroy_queue.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/test.hpp>

namespace m = ogi;

namespace {

struct hook_state {
  int after_full = 0;
  int before = 0;
  int after = 0;
};

struct wait_state {
  m::size_t before = 0;
  m::size_t proceed = 0;
  m::size_t after = 0;
  m::size_t returned = 0;
  int rc = 0;
  m::uint32_t observed = 0;
  m::uint32_t seq_at_wait = 0;
};

struct lost_wake_state {
  m::size_t before = 0;
  m::size_t popped = 0;
  m::size_t after = 0;
  m::size_t returned = 0;
  int rc = 0;
  m::uint32_t observed = 0;
  m::uint32_t seq_at_wait = 0;
};

struct registration_state {
  m::size_t entered = 0;
  m::size_t release = 0;
  m::size_t returned = 0;
};

struct multi_wait_state {
  m::size_t before = 0;
  m::size_t release = 0;
  m::size_t returned = 0;
};

void after_full_hook(void* p) noexcept {
  ++static_cast<hook_state*>(p)->after_full;
}

void before_wait_hook(void* p) noexcept {
  ++static_cast<hook_state*>(p)->before;
}

void after_wait_hook(void* p, int, m::uint32_t, m::uint32_t) noexcept {
  ++static_cast<hook_state*>(p)->after;
}

void wait_before_hook(void* p) noexcept {
  auto* state = static_cast<wait_state*>(p);
  m::atomic_store(&state->before, m::size_t{1}, m::memory_order::release);
  while (!m::atomic_load(&state->proceed, m::memory_order::acquire))
    m::detail::cpu_relax();
}

void wait_after_hook(void* p, int rc, m::uint32_t observed,
                     m::uint32_t seq_at_wait) noexcept {
  auto* state = static_cast<wait_state*>(p);
  state->rc = rc;
  state->observed = observed;
  state->seq_at_wait = seq_at_wait;
  m::atomic_store(&state->after, m::size_t{1}, m::memory_order::release);
}

void lost_wake_before_hook(void* p) noexcept {
  auto* state = static_cast<lost_wake_state*>(p);
  m::atomic_store(&state->before, m::size_t{1}, m::memory_order::release);
  while (!m::atomic_load(&state->popped, m::memory_order::acquire))
    m::detail::cpu_relax();
}

void lost_wake_after_hook(void* p, int rc, m::uint32_t observed,
                          m::uint32_t seq_at_wait) noexcept {
  auto* state = static_cast<lost_wake_state*>(p);
  state->rc = rc;
  state->observed = observed;
  state->seq_at_wait = seq_at_wait;
  m::atomic_store(&state->after, m::size_t{1}, m::memory_order::release);
}

void registration_hook(void* p) noexcept {
  auto* state = static_cast<registration_state*>(p);
  m::atomic_store(&state->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
}

void multi_wait_before_hook(void* p) noexcept {
  auto* state = static_cast<multi_wait_state*>(p);
  m::atomic_fetch_add(&state->before, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
}

void test_hook_api_compiles_and_try_ops_stay_non_waiting() {
  using queue_type = m::owned_mpsc_queue<int, 1>;

  hook_state state{};
  queue_type::set_test_wait_hooks(&before_wait_hook, &after_wait_hook, &state);
  queue_type::set_test_wait_hooks(&after_full_hook, &before_wait_hook,
                                  &after_wait_hook, &state);

  queue_type q;
  CHECK(q.try_push(7));
  int out = -1;
  CHECK(q.try_pop(out));
  CHECK(out == 7);

  CHECK(state.after_full == 0);
  CHECK(state.before == 0);
  CHECK(state.after == 0);

  queue_type::set_test_wait_hooks(nullptr, nullptr, nullptr);
}

void test_wait_capacity_change_returns_after_pop() {
  using queue_type = m::owned_mpsc_queue<int, 1>;

  wait_state state{};
  queue_type::set_test_wait_hooks(&wait_before_hook, &wait_after_hook, &state);

  queue_type q;
  CHECK(q.try_push(1));
  CHECK(q.try_push(2));
  CHECK(!q.try_push(3));
  auto const epoch = q.capacity_epoch();

  m::thread waiter{[&] {
    q.wait_capacity_change(epoch);
    m::atomic_store(&state.returned, m::size_t{1}, m::memory_order::release);
  }};

  while (!m::atomic_load(&state.before, m::memory_order::acquire))
    m::detail::cpu_relax();
  CHECK(q.producer_waiter_count() == 1);
  m::atomic_store(&state.proceed, m::size_t{1}, m::memory_order::release);

  int out = -1;
  CHECK(q.try_pop(out));
  CHECK(out == 1);

  waiter.join();

  CHECK(m::atomic_load(&state.returned, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&state.after, m::memory_order::acquire) == 1);
  CHECK(state.rc == 0);
  CHECK(state.observed == epoch);
  CHECK(q.capacity_epoch() != epoch);
  CHECK(q.producer_waiter_count() == 0);

  queue_type::set_test_wait_hooks(nullptr, nullptr, nullptr);
}

void test_wait_capacity_change_does_not_lose_stale_epoch_wake() {
  using queue_type = m::owned_mpsc_queue<int, 1>;

  lost_wake_state state{};
  queue_type::set_test_wait_hooks(&lost_wake_before_hook, &lost_wake_after_hook,
                                  &state);

  queue_type q;
  CHECK(q.try_push(10));
  CHECK(q.try_push(20));
  CHECK(!q.try_push(30));
  auto const epoch = q.capacity_epoch();
  m::detail::reset_futex_test_counters();

  m::thread waiter{[&] {
    q.wait_capacity_change(epoch);
    m::atomic_store(&state.returned, m::size_t{1}, m::memory_order::release);
  }};

  while (!m::atomic_load(&state.before, m::memory_order::acquire))
    m::detail::cpu_relax();
  CHECK(q.producer_waiter_count() == 1);

  int out = -1;
  CHECK(q.try_pop(out));
  CHECK(out == 10);
  m::atomic_store(&state.popped, m::size_t{1}, m::memory_order::release);

  waiter.join();

  CHECK(m::atomic_load(&state.returned, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&state.after, m::memory_order::acquire) == 1);
  CHECK(state.rc == 0);
  CHECK(state.observed == epoch);
  CHECK(state.seq_at_wait != epoch);
  CHECK(q.capacity_epoch() != epoch);
  CHECK(q.producer_waiter_count() == 0);
  auto futex = m::detail::read_futex_test_counters();
  CHECK(futex.wake_ones == 1);

  queue_type::set_test_wait_hooks(nullptr, nullptr, nullptr);
}

void test_notify_capacity_waiters_wakes_without_pop() {
  using queue_type = m::owned_mpsc_queue<int, 1>;

  wait_state state{};
  queue_type::set_test_wait_hooks(&wait_before_hook, &wait_after_hook, &state);

  queue_type q;
  CHECK(q.try_push(11));
  CHECK(q.try_push(22));
  CHECK(!q.try_push(33));
  auto const epoch = q.capacity_epoch();
  m::detail::reset_futex_test_counters();

  m::thread waiter{[&] {
    q.wait_capacity_change(epoch);
    m::atomic_store(&state.returned, m::size_t{1}, m::memory_order::release);
  }};

  while (!m::atomic_load(&state.before, m::memory_order::acquire))
    m::detail::cpu_relax();
  CHECK(q.producer_waiter_count() == 1);
  m::atomic_store(&state.proceed, m::size_t{1}, m::memory_order::release);

  q.notify_capacity_waiters();
  waiter.join();

  CHECK(m::atomic_load(&state.returned, m::memory_order::acquire) == 1);
  CHECK(m::atomic_load(&state.after, m::memory_order::acquire) == 1);
  CHECK(state.rc == 0);
  CHECK(state.observed == epoch);
  CHECK(q.capacity_epoch() != epoch);
  CHECK(q.producer_waiter_count() == 0);
  auto futex = m::detail::read_futex_test_counters();
  CHECK(futex.wake_alls == 1);

  // notify_capacity_waiters() is a future close-path wake only; it must not
  // make capacity appear or consume queued elements by itself.
  CHECK(!q.try_push(33));
  int out = -1;
  CHECK(q.try_pop(out));
  CHECK(out == 11);
  CHECK(q.try_pop(out));
  CHECK(out == 22);
  CHECK(!q.try_pop(out));

  queue_type::set_test_wait_hooks(nullptr, nullptr, nullptr);
}

void test_capacity_publish_before_registration_needs_no_wake() {
  using queue_type = m::owned_mpsc_queue<int, 1>;
  registration_state state;
  queue_type::set_test_before_registration_hook(&registration_hook, &state);
  queue_type q;
  CHECK(q.try_push(1));
  CHECK(q.try_push(2));
  auto const epoch = q.capacity_epoch();
  m::detail::reset_futex_test_counters();

  m::thread waiter{[&] {
    q.wait_capacity_change(epoch);
    m::atomic_store(&state.returned, m::size_t{1}, m::memory_order::release);
  }};
  while (m::atomic_load(&state.entered, m::memory_order::acquire) == 0)
    m::detail::cpu_relax();
  CHECK(q.producer_waiter_count() == 0);
  int out = -1;
  CHECK(q.try_pop(out));
  CHECK(out == 1);
  auto after_publish = m::detail::read_futex_test_counters();
  CHECK(after_publish.wake_ones == 0 && after_publish.wake_alls == 0);

  m::atomic_store(&state.release, m::size_t{1}, m::memory_order::release);
  waiter.join();
  queue_type::set_test_before_registration_hook(nullptr, nullptr);
  auto final_counts = m::detail::read_futex_test_counters();
  CHECK(state.returned == 1);
  CHECK(final_counts.waits == 0 && final_counts.wake_ones == 0 &&
        final_counts.wake_alls == 0);
  CHECK(q.producer_waiter_count() == 0);
}

void test_batch_pop_wakes_all_capacity_waiters_once() {
  using queue_type = m::owned_mpsc_queue<int, 1>;
  multi_wait_state state;
  queue_type::set_test_wait_hooks(&multi_wait_before_hook, nullptr, &state);
  queue_type q;
  CHECK(q.try_push(1));
  CHECK(q.try_push(2));
  auto const epoch = q.capacity_epoch();

  m::thread first{[&] {
    q.wait_capacity_change(epoch);
    m::atomic_fetch_add(&state.returned, m::size_t{1},
                        m::memory_order::release);
  }};
  m::thread second{[&] {
    q.wait_capacity_change(epoch);
    m::atomic_fetch_add(&state.returned, m::size_t{1},
                        m::memory_order::release);
  }};
  m::detail::bounded_spin_until([&] {
    return q.producer_waiter_count() == 2 &&
           m::atomic_load(&state.before, m::memory_order::acquire) == 2;
  });

  m::detail::reset_futex_test_counters();
  m::atomic_store(&state.release, m::size_t{1}, m::memory_order::release);
  int output[2]{};
  CHECK(q.try_pop_batch(output, 2) == 2);
  first.join();
  second.join();
  queue_type::set_test_wait_hooks(nullptr, nullptr, nullptr);

  CHECK(output[0] == 1 && output[1] == 2);
  CHECK(m::atomic_load(&state.returned, m::memory_order::acquire) == 2);
  auto const futex = m::detail::read_futex_test_counters();
  CHECK(futex.wake_alls == 1 && futex.wake_ones == 0);
  CHECK(q.producer_waiter_count() == 0);
}

void test_destroy_queues_compile_with_mpsc_hooks_enabled() {
  m::detail::owned_shared_destroy_queue<1> shared;
  CHECK(shared.try_enqueue_destroy({}));
  CHECK(shared.drain_destroy(1) == 1);

  m::detail::owned_worker_destroy_queue<1> worker;
  CHECK(worker.try_enqueue_waiter({}));
  CHECK(worker.drain_destroy(1) == 1);
}

}  // namespace

int main() {
  test_hook_api_compiles_and_try_ops_stay_non_waiting();
  test_wait_capacity_change_returns_after_pop();
  test_wait_capacity_change_does_not_lose_stale_epoch_wake();
  test_notify_capacity_waiters_wakes_without_pop();
  test_capacity_publish_before_registration_needs_no_wake();
  test_batch_pop_wakes_all_capacity_waiters_once();
  test_destroy_queues_compile_with_mpsc_hooks_enabled();
  return m::test::report("test_mpsc_queue_hooks");
}
