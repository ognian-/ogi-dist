#include <ogi/coro/detail/active_io_registry.hpp>

#include <stdio.h>
#include <stdlib.h>

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

static bool metrics_equal_sequence(m::io_reactor_metrics const& value,
                                   m::size_t first) noexcept {
  return value.wake_requests == first + 0 &&
         value.wake_syscalls == first + 1 &&
         value.wake_drain_syscalls == first + 2 &&
         value.backend_wait_syscalls == first + 3 &&
         value.registry_change_syscalls == first + 4 &&
         value.registry_add_records == first + 5 &&
         value.registry_modify_records == first + 6 &&
         value.registry_delete_records == first + 7 &&
         value.duplicate_syscalls == first + 8 &&
         value.duplicate_close_syscalls == first + 9 &&
         value.validation_syscalls == first + 10 &&
         value.data_read_syscalls == first + 11 &&
         value.data_write_syscalls == first + 12 &&
         value.completion_posts == first + 13 &&
         value.registry_probes == first + 14 &&
         value.speculative_attempts == first + 15 &&
         value.speculative_hits == first + 16 &&
         value.speculative_misses == first + 17;
}

static bool reactor_metric_mapping_round_trip() noexcept {
  constexpr auto fields =
      static_cast<m::size_t>(m::detail::reactor_test_call::count);

  m::detail::reactor_metric_counters counters{true};
  for (m::size_t i = 0; i < fields; ++i)
    counters.note(static_cast<m::detail::reactor_test_call>(i), i + 1);
  if (!metrics_equal_sequence(counters.snapshot(), 1)) return false;

  m::detail::reactor_metric_counters disabled{false};
  for (m::size_t i = 0; i < fields; ++i)
    disabled.note(static_cast<m::detail::reactor_test_call>(i), i + 1);
  if (disabled.snapshot() != m::io_reactor_metrics{}) return false;

  m::detail::reset_reactor_test_metrics();
  for (m::size_t i = 0; i < fields; ++i)
    m::detail::note_reactor_test_call(
        static_cast<m::detail::reactor_test_call>(i), i + 1);
  if (!metrics_equal_sequence(m::detail::read_reactor_test_metrics(), 1))
    return false;
  m::detail::reset_reactor_test_metrics();
  return m::detail::read_reactor_test_metrics() == m::io_reactor_metrics{};
}

static bool bounded_sequential_churn(m::size_t maximum_live,
                                     m::uint8_t direction) {
  using entry = m::detail::active_io_registry_entry;
  using registry = m::detail::active_io_registry;
  constexpr m::size_t rounds = 100;
  entry storage[128]{};
  m::detail::reactor_slot_lease leases[64]{};
  auto capacity = registry::slot_capacity(maximum_live);
  if (!capacity || *capacity > 128 || maximum_live > 64) return false;
  registry active{storage, *capacity, maximum_live};

  for (m::size_t i = 0; i < maximum_live; ++i) {
    leases[i] = {reinterpret_cast<void*>(i + 1), i, i + 1};
    if (!active.try_reserve(static_cast<int>(5 + i * 2), direction, leases[i]))
      return false;
  }

  m::detail::reset_reactor_test_metrics();
  for (m::size_t round = 0; round < rounds; ++round) {
    for (m::size_t i = 0; i < maximum_live; ++i) {
      auto fd = static_cast<int>(5 + i * 2);
      active.release(fd, direction, leases[i]);
      leases[i].generation += maximum_live;
      if (!active.try_reserve(fd, direction, leases[i])) return false;
    }
  }
  auto probes = m::detail::read_reactor_test_metrics().registry_probes;
  auto transactions = rounds * maximum_live;
  bool bounded = probes <= transactions * 6;
  for (m::size_t i = 0; i < maximum_live; ++i)
    active.release(static_cast<int>(5 + i * 2), direction, leases[i]);
  return bounded;
}

int main() {
  using entry = m::detail::active_io_registry_entry;
  using registry = m::detail::active_io_registry;

  CHECK(reactor_metric_mapping_round_trip(),
        "reactor metrics map every event without cross-member arithmetic");

  CHECK(!registry::slot_capacity(0) && registry::slot_capacity(0).error() ==
                                           m::resource_errc::insufficient_slots,
        "zero live capacity rejected");
  CHECK(*registry::slot_capacity(1) == 2 && *registry::slot_capacity(3) == 8 &&
            *registry::slot_capacity(8) == 16,
        "table capacity is power-of-two at half load");
  auto required = registry::requirements(8);
  CHECK(required && required->backing_bytes == sizeof(entry) * 16 &&
            required->metadata_bytes == required->backing_bytes &&
            required->object_count == 16 && required->slot_count == 16 &&
            required->bound == m::resource_bound::exact,
        "registry requirements exact");

  entry storage[16]{};
  registry active{storage, 16, 8};
  m::detail::reactor_slot_lease first{reinterpret_cast<void*>(1), 3, 1};
  m::detail::reactor_slot_lease next{reinterpret_cast<void*>(2), 3, 2};
  m::detail::reactor_slot_lease other{reinterpret_cast<void*>(3), 4, 1};

  CHECK(active.try_reserve(10, 1, first), "first key admitted");
  CHECK(!active.try_reserve(10, 1, other), "duplicate key rejected");
  CHECK(active.try_reserve(10, 2, other), "opposite direction independent");
  CHECK(active.size() == 2 && active.contains(10, 1) && active.contains(10, 2),
        "live keys observable");
  CHECK(!active.try_release(10, 1, next),
        "wrong generation cannot release live key");
  CHECK(active.contains(10, 1) && active.size() == 2,
        "wrong generation leaves ownership intact");
  active.release(10, 1, first);
  CHECK(active.try_reserve(10, 1, next), "reused generation admitted");
  CHECK(!active.try_release(10, 1, first),
        "stale generation cannot erase reused key");
  CHECK(active.contains(10, 1), "reused generation survives stale release");
  active.release(10, 1, next);
  active.release(10, 2, other);
  CHECK(active.size() == 0, "basic releases balance");

  CHECK(bounded_sequential_churn(16, 1) && bounded_sequential_churn(16, 2) &&
            bounded_sequential_churn(64, 1) && bounded_sequential_churn(64, 2),
        "sequential descriptor churn remains within six probes");

  for (m::size_t round = 0; round < 100000; ++round) {
    m::detail::reactor_slot_lease leases[8]{};
    for (m::size_t i = 0; i < 8; ++i) {
      leases[i] = {reinterpret_cast<void*>(i + 1), i, round * 8 + i + 1};
      CHECK(active.try_reserve(static_cast<int>(100 + i),
                               static_cast<m::uint8_t>((i & 1) + 1), leases[i]),
            "churn reserve");
    }
    for (m::size_t i = 0; i < 8; i += 2)
      active.release(static_cast<int>(100 + i),
                     static_cast<m::uint8_t>((i & 1) + 1), leases[i]);
    for (m::size_t i = 1; i < 8; i += 2)
      active.release(static_cast<int>(100 + i),
                     static_cast<m::uint8_t>((i & 1) + 1), leases[i]);
    CHECK(active.size() == 0, "churn returns to empty");
  }

  printf("PASS: planned generation-indexed active I/O registry\n");
  return EXIT_SUCCESS;
}
