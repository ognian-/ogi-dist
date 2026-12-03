#include <coroutine>
#include <stdio.h>
#include <stdlib.h>

#define OGI_MPSC_QUEUE_TEST_HOOKS 1

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/destroy_queue.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/mpsc_queue.hpp>
#include <ogi/pthread/thread.hpp>

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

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

using tiny_destroy_lane = m::owned_mpsc_queue<std::coroutine_handle<>, 1>;

static void record_before_wait(void* arg) noexcept {
  auto* counter = static_cast<m::size_t*>(arg);
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

static void set_tiny_destroy_lane_wait_hook(m::size_t* counter) noexcept {
  tiny_destroy_lane::set_test_wait_hooks(nullptr, &record_before_wait, nullptr,
                                         counter);
}

static void clear_tiny_destroy_lane_wait_hook() noexcept {
  tiny_destroy_lane::set_test_wait_hooks(nullptr, nullptr, nullptr, nullptr);
}

int main() {
  // Planned destroy lanes borrow one validated region and expose typed pressure
  // plus per-lane mandatory telemetry without mapping.
  {
    using queue_type = ogi::detail::worker_destroy_queue<1>;
    auto required = queue_type::requirements();
    CHECK(required, "worker destroy requirements");
    alignas(64) unsigned char storage[1024];
    for (auto& byte : storage) byte = 0xa5;
    CHECK(required->backing_bytes <= sizeof(storage),
          "worker destroy test backing");
    auto region = m::borrowed_region<queue_type::storage_tag>::try_make(
        storage, required->backing_bytes, required->alignment, {0xd351});
    CHECK(region, "worker destroy borrowed region");
    auto short_region = m::one_byte_short(*region);
    CHECK(short_region, "worker destroy short region");
    auto short_prepare = queue_type::try_prepare(*short_region);
    CHECK(!short_prepare, "worker destroy short prepare rejects");
    CHECK(short_prepare.error() == m::resource_errc::insufficient_bytes,
          "worker destroy short prepare error");
    CHECK(storage[0] == 0xa5 && storage[required->backing_bytes - 1] == 0xa5,
          "worker destroy short prepare does not mutate");
    auto prepared = queue_type::try_prepare(*region);
    CHECK(prepared, "worker destroy exact prepare");
    queue_type q{*prepared};
    CHECK(q.provenance() == region->provenance(), "worker destroy provenance");

    m::size_t destroyed = 0;
    auto a = make_counted();
    auto b = make_counted();
    auto c = make_counted();
    a.handle.promise().destroyed = &destroyed;
    b.handle.promise().destroyed = &destroyed;
    c.handle.promise().destroyed = &destroyed;
    CHECK(q.try_enqueue_fast_result(a.handle),
          "worker destroy planned first admission");
    CHECK(q.try_enqueue_fast_result(b.handle),
          "worker destroy planned second admission");
    auto pressure = q.try_enqueue_fast_result(c.handle);
    CHECK(!pressure, "worker destroy planned pressure rejection");
    CHECK(pressure.error() == m::resource_errc::capacity_exhausted,
          "worker destroy planned typed pressure");
    auto snapshot = q.fast_snapshot();
    CHECK(snapshot.current == 2, "worker destroy planned current");
    CHECK(snapshot.high_water == 2, "worker destroy planned high water");
    CHECK(snapshot.rejections == 1, "worker destroy planned rejections");
    CHECK(snapshot.mappings == 0, "worker destroy planned no mappings");
    CHECK(q.drain_destroy(2) == 2, "worker destroy planned drain");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 2,
          "worker destroy planned exact destruction");
    c.handle.destroy();
  }
  printf("PASS: worker_destroy_queue_planned_storage\n");

  {
    using queue_type = ogi::detail::shared_destroy_queue<1>;
    auto required = queue_type::requirements();
    CHECK(required, "shared destroy requirements");
    alignas(64) unsigned char storage[1024];
    for (auto& byte : storage) byte = 0xa5;
    CHECK(required->backing_bytes <= sizeof(storage),
          "shared destroy test backing");
    auto region = m::borrowed_region<queue_type::storage_tag>::try_make(
        storage, required->backing_bytes, required->alignment, {0xd352});
    CHECK(region, "shared destroy borrowed region");
    auto short_region = m::one_byte_short(*region);
    CHECK(short_region, "shared destroy short region");
    auto short_prepare = queue_type::try_prepare(*short_region);
    CHECK(!short_prepare, "shared destroy short prepare rejects");
    CHECK(storage[0] == 0xa5 && storage[required->backing_bytes - 1] == 0xa5,
          "shared destroy short prepare does not mutate");
    auto prepared = queue_type::try_prepare(*region);
    CHECK(prepared, "shared destroy exact prepare");
    queue_type q{*prepared};
    CHECK(q.provenance() == region->provenance(), "shared destroy provenance");
    CHECK(q.snapshot().mappings == 0, "shared destroy planned no mappings");
  }
  printf("PASS: shared_destroy_queue_planned_storage\n");

  // 1. worker queue drains fast-lane frames exactly once.
  {
    ogi::detail::owned_worker_destroy_queue<4> q;
    CHECK(q.fast_snapshot().mappings == 1,
          "owned worker fast lane records mapping");
    CHECK(q.waiter_snapshot().mappings == 1,
          "owned worker waiter lane records mapping");
    m::size_t destroyed = 0;
    auto a = make_counted();
    auto b = make_counted();
    a.handle.promise().destroyed = &destroyed;
    b.handle.promise().destroyed = &destroyed;

    q.enqueue_fast(a.handle);
    q.enqueue_fast(b.handle);
    CHECK(q.drain_destroy(1) == 1, "bounded fast drain count");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "bounded fast drain destroyed one");
    CHECK(q.drain_destroy(16) == 1, "fast drain remainder count");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 2,
          "fast drain destroyed remainder");
  }
  printf("PASS: worker_fast_lane\n");

  // 2. waiter lane is drained after the fast lane.
  {
    ogi::detail::owned_worker_destroy_queue<4> q;
    m::size_t destroyed = 0;
    auto fast = make_counted();
    auto waiter = make_counted();
    fast.handle.promise().destroyed = &destroyed;
    waiter.handle.promise().destroyed = &destroyed;

    q.enqueue_waiter(waiter.handle);
    q.enqueue_fast(fast.handle);
    CHECK(q.drain_destroy(1) == 1, "fast lane priority count");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "fast lane priority destroyed one");
    CHECK(q.drain_destroy(1) == 1, "waiter lane count");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 2,
          "waiter lane destroyed one");
    CHECK(q.drain_destroy(1) == 0, "worker queue empty");
  }
  printf("PASS: worker_waiter_lane\n");

  // 3. shared destroy queue drains through its MPSC lane.
  {
    ogi::detail::owned_shared_destroy_queue<4> q;
    CHECK(q.snapshot().mappings == 1,
          "owned shared destroy lane records mapping");
    m::size_t destroyed = 0;
    auto a = make_counted();
    auto b = make_counted();
    auto c = make_counted();
    a.handle.promise().destroyed = &destroyed;
    b.handle.promise().destroyed = &destroyed;
    c.handle.promise().destroyed = &destroyed;

    q.enqueue_destroy(a.handle);
    q.enqueue_destroy(b.handle);
    q.enqueue_destroy(c.handle);
    CHECK(q.drain_destroy(2) == 2, "shared bounded drain count");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 2,
          "shared bounded destroyed two");
    CHECK(q.drain_destroy(2) == 1, "shared drain remainder count");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 3,
          "shared destroyed remainder");
  }
  printf("PASS: shared_destroy_queue\n");

  // 4. worker fast lane exposes full-queue rejection without consuming input.
  {
    ogi::detail::owned_worker_destroy_queue<1> q;  // 2 slots
    m::size_t destroyed = 0;
    auto a = make_counted();
    auto b = make_counted();
    auto c = make_counted();
    a.handle.promise().destroyed = &destroyed;
    b.handle.promise().destroyed = &destroyed;
    c.handle.promise().destroyed = &destroyed;

    CHECK(q.try_enqueue_fast(a.handle), "fast try first accepted");
    CHECK(q.try_enqueue_fast(b.handle), "fast try second accepted");
    CHECK(!q.try_enqueue_fast(c.handle), "fast try full rejected");
    CHECK(q.drain_destroy(16) == 2, "fast try drain full queue");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 2,
          "fast try destroyed only accepted handles");
    CHECK(q.try_enqueue_fast(c.handle), "fast try accepted after drain");
    CHECK(q.drain_destroy(16) == 1, "fast try drain retry");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 3,
          "fast try destroyed retried handle");
  }
  printf("PASS: worker_fast_full_rejection\n");

  // 5. worker waiter lane exposes MPSC full-queue rejection.
  {
    ogi::detail::owned_worker_destroy_queue<1> q;  // 2 slots
    m::size_t destroyed = 0;
    auto a = make_counted();
    auto b = make_counted();
    auto c = make_counted();
    a.handle.promise().destroyed = &destroyed;
    b.handle.promise().destroyed = &destroyed;
    c.handle.promise().destroyed = &destroyed;

    CHECK(q.try_enqueue_waiter(a.handle), "waiter try first accepted");
    CHECK(q.try_enqueue_waiter(b.handle), "waiter try second accepted");
    CHECK(!q.try_enqueue_waiter(c.handle), "waiter try full rejected");
    CHECK(q.drain_destroy(16) == 2, "waiter try drain full queue");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 2,
          "waiter try destroyed only accepted handles");
    CHECK(q.try_enqueue_waiter(c.handle), "waiter try accepted after drain");
    CHECK(q.drain_destroy(16) == 1, "waiter try drain retry");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 3,
          "waiter try destroyed retried handle");
  }
  printf("PASS: worker_waiter_full_rejection\n");

  // 6. shared destroy queue exposes MPSC full-queue rejection.
  {
    ogi::detail::owned_shared_destroy_queue<1> q;  // 2 slots
    m::size_t destroyed = 0;
    auto a = make_counted();
    auto b = make_counted();
    auto c = make_counted();
    a.handle.promise().destroyed = &destroyed;
    b.handle.promise().destroyed = &destroyed;
    c.handle.promise().destroyed = &destroyed;

    CHECK(q.try_enqueue_destroy(a.handle), "shared try first accepted");
    CHECK(q.try_enqueue_destroy(b.handle), "shared try second accepted");
    CHECK(!q.try_enqueue_destroy(c.handle), "shared try full rejected");
    CHECK(q.drain_destroy(16) == 2, "shared try drain full queue");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 2,
          "shared try destroyed only accepted handles");
    CHECK(q.try_enqueue_destroy(c.handle), "shared try accepted after drain");
    CHECK(q.drain_destroy(16) == 1, "shared try drain retry");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 3,
          "shared try destroyed retried handle");
  }
  printf("PASS: shared_full_rejection\n");

  // 7. shared destroy queue blocks explicitly on its MPSC lane until a
  // separate drainer publishes capacity, then accepts and destroys once.
  {
    ogi::detail::owned_shared_destroy_queue<1> q;  // 2 slots
    m::size_t destroyed = 0;
    m::size_t before_wait = 0;
    m::size_t done = 0;
    auto a = make_counted();
    auto b = make_counted();
    auto c = make_counted();
    a.handle.promise().destroyed = &destroyed;
    b.handle.promise().destroyed = &destroyed;
    c.handle.promise().destroyed = &destroyed;

    CHECK(q.try_enqueue_destroy(a.handle), "shared wait fill first");
    CHECK(q.try_enqueue_destroy(b.handle), "shared wait fill second");
    set_tiny_destroy_lane_wait_hook(&before_wait);

    m::thread producer{[&] {
      q.wait_enqueue_destroy(c.handle);
      m::atomic_store(&done, m::size_t{1}, m::memory_order::release);
    }};

    m::detail::bounded_spin_until([&] noexcept {
      return m::atomic_load(&before_wait, m::memory_order::acquire) >= 1;
    });
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == 0,
          "shared wait blocks while full");
    CHECK(q.drain_destroy(1) == 1, "shared wait drain one for capacity");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "shared wait destroyed one before accepting waiter");

    producer.join();
    clear_tiny_destroy_lane_wait_hook();
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == 1,
          "shared wait producer completed");
    CHECK(q.drain_destroy(16) == 2, "shared wait drains original and waiter");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 3,
          "shared wait destroyed accepted handle exactly once");
  }
  printf("PASS: shared_wait_enqueue_destroy\n");

  // 8. worker destroy queue exposes blocking backpressure only for its MPSC
  // waiter lane; the fast lane remains bounded/trapping only.
  {
    ogi::detail::owned_worker_destroy_queue<1> q;  // 2 waiter slots
    m::size_t destroyed = 0;
    m::size_t before_wait = 0;
    m::size_t done = 0;
    auto a = make_counted();
    auto b = make_counted();
    auto c = make_counted();
    a.handle.promise().destroyed = &destroyed;
    b.handle.promise().destroyed = &destroyed;
    c.handle.promise().destroyed = &destroyed;

    CHECK(q.try_enqueue_waiter(a.handle), "worker waiter wait fill first");
    CHECK(q.try_enqueue_waiter(b.handle), "worker waiter wait fill second");
    set_tiny_destroy_lane_wait_hook(&before_wait);

    m::thread producer{[&] {
      q.wait_enqueue_waiter(c.handle);
      m::atomic_store(&done, m::size_t{1}, m::memory_order::release);
    }};

    m::detail::bounded_spin_until([&] noexcept {
      return m::atomic_load(&before_wait, m::memory_order::acquire) >= 1;
    });
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == 0,
          "worker waiter wait blocks while full");
    CHECK(q.drain_destroy(1) == 1, "worker waiter wait drain one for capacity");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 1,
          "worker waiter wait destroyed one before accepting waiter");

    producer.join();
    clear_tiny_destroy_lane_wait_hook();
    CHECK(m::atomic_load(&done, m::memory_order::acquire) == 1,
          "worker waiter wait producer completed");
    CHECK(q.drain_destroy(16) == 2,
          "worker waiter wait drains original and waiter");
    CHECK(m::atomic_load(&destroyed, m::memory_order::acquire) == 3,
          "worker waiter wait destroyed accepted handle exactly once");
  }
  printf("PASS: worker_wait_enqueue_waiter\n");

  return EXIT_SUCCESS;
}
