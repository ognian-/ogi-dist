#pragma once

#include <ogi/atomic.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// Per-reactor, allocation-free syscall and transaction telemetry.  A reactor
// records these counters only when its plan explicitly enables event metrics.
struct io_reactor_metrics {
  size_t wake_requests{};
  size_t wake_syscalls{};
  size_t wake_drain_syscalls{};
  size_t backend_wait_syscalls{};
  size_t registry_change_syscalls{};
  size_t registry_add_records{};
  size_t registry_modify_records{};
  size_t registry_delete_records{};
  size_t duplicate_syscalls{};
  size_t duplicate_close_syscalls{};
  size_t validation_syscalls{};
  size_t data_read_syscalls{};
  size_t data_write_syscalls{};
  size_t completion_posts{};
  size_t registry_probes{};
  size_t speculative_attempts{};
  size_t speculative_hits{};
  size_t speculative_misses{};

  constexpr bool operator==(const io_reactor_metrics&) const noexcept =
      default;
};

namespace detail {

// Test/benchmark-only boundary counters for Phase 19 transaction evidence.
// Production builds compile every note call to an empty constexpr function.
// Native tracing remains the terminal authority when a supported runner is
// available; these counters attribute calls to one reactor operation without
// counting the peer workload that makes a descriptor ready.
enum class reactor_test_call : uint8_t {
  wake_request,
  wake_syscall,
  wake_drain_syscall,
  backend_wait_syscall,
  registry_change_syscall,
  registry_add_record,
  registry_modify_record,
  registry_delete_record,
  duplicate_syscall,
  duplicate_close_syscall,
  validation_syscall,
  data_read_syscall,
  data_write_syscall,
  completion_post,
  registry_probe,
  speculative_attempt,
  speculative_hit,
  speculative_miss,
  count,
};

using reactor_test_metrics = io_reactor_metrics;

inline size_t* reactor_metric_address(io_reactor_metrics& value,
                                      reactor_test_call call) noexcept {
  switch (call) {
    case reactor_test_call::wake_request:
      return &value.wake_requests;
    case reactor_test_call::wake_syscall:
      return &value.wake_syscalls;
    case reactor_test_call::wake_drain_syscall:
      return &value.wake_drain_syscalls;
    case reactor_test_call::backend_wait_syscall:
      return &value.backend_wait_syscalls;
    case reactor_test_call::registry_change_syscall:
      return &value.registry_change_syscalls;
    case reactor_test_call::registry_add_record:
      return &value.registry_add_records;
    case reactor_test_call::registry_modify_record:
      return &value.registry_modify_records;
    case reactor_test_call::registry_delete_record:
      return &value.registry_delete_records;
    case reactor_test_call::duplicate_syscall:
      return &value.duplicate_syscalls;
    case reactor_test_call::duplicate_close_syscall:
      return &value.duplicate_close_syscalls;
    case reactor_test_call::validation_syscall:
      return &value.validation_syscalls;
    case reactor_test_call::data_read_syscall:
      return &value.data_read_syscalls;
    case reactor_test_call::data_write_syscall:
      return &value.data_write_syscalls;
    case reactor_test_call::completion_post:
      return &value.completion_posts;
    case reactor_test_call::registry_probe:
      return &value.registry_probes;
    case reactor_test_call::speculative_attempt:
      return &value.speculative_attempts;
    case reactor_test_call::speculative_hit:
      return &value.speculative_hits;
    case reactor_test_call::speculative_miss:
      return &value.speculative_misses;
    case reactor_test_call::count:
      break;
  }
  trap();
}

class reactor_metric_counters {
  static constexpr size_t field_count =
      static_cast<size_t>(reactor_test_call::count);

  size_t values_[field_count]{};
  bool enabled_{};

  static void saturating_add(size_t* value, size_t count) noexcept {
    auto observed = atomic_load(value, memory_order::relaxed);
    for (;;) {
      auto desired = count > static_cast<size_t>(-1) - observed
                         ? static_cast<size_t>(-1)
                         : observed + count;
      if (atomic_compare_exchange_weak(value, &observed, desired,
                                       memory_order::relaxed,
                                       memory_order::relaxed))
        return;
    }
  }

 public:
  explicit constexpr reactor_metric_counters(bool enabled = false) noexcept
      : enabled_{enabled} {}

  reactor_metric_counters(const reactor_metric_counters&) = delete;
  reactor_metric_counters& operator=(const reactor_metric_counters&) = delete;

  void note(reactor_test_call call, size_t count = 1) noexcept {
    if (!enabled_) return;
    auto const index = static_cast<size_t>(call);
    if (index >= field_count) trap();
    saturating_add(&values_[index], count);
  }

  [[nodiscard]] io_reactor_metrics snapshot() const noexcept {
    io_reactor_metrics result{};
    for (size_t i = 0; i < field_count; ++i) {
      auto const call = static_cast<reactor_test_call>(i);
      *reactor_metric_address(result, call) =
          atomic_load(&values_[i], memory_order::acquire);
    }
    return result;
  }

  [[nodiscard]] constexpr bool enabled() const noexcept { return enabled_; }
};

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
inline reactor_test_metrics reactor_test_metrics_state{};

inline size_t* reactor_test_metric_address(reactor_test_call call) noexcept {
  return reactor_metric_address(reactor_test_metrics_state, call);
}

inline void note_reactor_test_call(reactor_test_call call,
                                   size_t count = 1) noexcept {
  atomic_fetch_add(reactor_test_metric_address(call), count,
                   memory_order::relaxed);
}

inline void reset_reactor_test_metrics() noexcept {
  constexpr size_t fields = static_cast<size_t>(reactor_test_call::count);
  for (size_t i = 0; i < fields; ++i) {
    auto const call = static_cast<reactor_test_call>(i);
    atomic_store(reactor_test_metric_address(call), size_t{},
                 memory_order::relaxed);
  }
}

inline reactor_test_metrics read_reactor_test_metrics() noexcept {
  reactor_test_metrics result{};
  constexpr size_t fields = static_cast<size_t>(reactor_test_call::count);
  for (size_t i = 0; i < fields; ++i) {
    auto const call = static_cast<reactor_test_call>(i);
    *reactor_metric_address(result, call) =
        atomic_load(reactor_test_metric_address(call), memory_order::relaxed);
  }
  return result;
}
#else
inline constexpr void note_reactor_test_call(reactor_test_call,
                                              size_t = 1) noexcept {}
#endif

}  // namespace detail
}  // namespace ogi
