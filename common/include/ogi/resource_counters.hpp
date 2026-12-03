#pragma once

#include <ogi/atomic.hpp>
#include <ogi/cache_line.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// A snapshot is a series of acquire loads, not a globally atomic transaction.
// Each field is individually current at some point during snapshot().
struct resource_snapshot {
  size_t current{};
  size_t capacity{};
  size_t high_water{};
  size_t rejections{};
  size_t failures{};
  size_t fallbacks{};
  size_t mappings{};
  size_t syscalls{};

  constexpr bool operator==(const resource_snapshot&) const noexcept = default;
};

// Mandatory admission/runtime telemetry.  Counters saturate rather than wrap;
// updates and reads allocate nothing.  Capacity admission is linearized by the
// current_ compare/exchange and high-water publication may lag that point until
// the successful admitting thread completes update_high_water().
class alignas(cache_line_size) resource_counters {
  size_t current_{};
  size_t capacity_{};
  size_t high_water_{};
  size_t rejections_{};
  size_t failures_{};
  size_t fallbacks_{};
  size_t mappings_{};
  size_t syscalls_{};

  static void saturating_add(size_t* value, size_t delta) noexcept {
    auto observed = atomic_load(value, memory_order::relaxed);
    for (;;) {
      auto desired = observed;
      if (delta > static_cast<size_t>(-1) - desired)
        desired = static_cast<size_t>(-1);
      else
        desired += delta;
      if (atomic_compare_exchange_weak(value, &observed, desired,
                                       memory_order::relaxed,
                                       memory_order::relaxed))
        return;
    }
  }

  void update_high_water(size_t candidate) noexcept {
    auto observed = atomic_load(&high_water_, memory_order::relaxed);
    while (observed < candidate &&
           !atomic_compare_exchange_weak(&high_water_, &observed, candidate,
                                         memory_order::relaxed,
                                         memory_order::relaxed)) {
    }
  }

 public:
  explicit constexpr resource_counters(size_t capacity = 0) noexcept
      : capacity_{capacity} {}

  resource_counters(const resource_counters&) = delete;
  resource_counters& operator=(const resource_counters&) = delete;

  [[nodiscard]] bool try_acquire(size_t count = 1) noexcept {
    auto current = atomic_load(&current_, memory_order::relaxed);
    for (;;) {
      if (count > capacity_ - current) {
        saturating_add(&rejections_, 1);
        return false;
      }
      auto desired = current + count;
      if (atomic_compare_exchange_weak(&current_, &current, desired,
                                       memory_order::acq_rel,
                                       memory_order::relaxed)) {
        update_high_water(desired);
        return true;
      }
    }
  }

  void release(size_t count = 1) noexcept {
    auto current = atomic_load(&current_, memory_order::relaxed);
    for (;;) {
      if (count > current) trap();
      if (atomic_compare_exchange_weak(&current_, &current, current - count,
                                       memory_order::release,
                                       memory_order::relaxed))
        return;
    }
  }

  void record_rejection(size_t count = 1) noexcept {
    saturating_add(&rejections_, count);
  }
  void record_failure(size_t count = 1) noexcept {
    saturating_add(&failures_, count);
  }
  void record_fallback(size_t count = 1) noexcept {
    saturating_add(&fallbacks_, count);
  }
  void record_mapping(size_t count = 1) noexcept {
    saturating_add(&mappings_, count);
  }
  void record_syscall(size_t count = 1) noexcept {
    saturating_add(&syscalls_, count);
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return {
        atomic_load(&current_, memory_order::acquire),
        capacity_,
        atomic_load(&high_water_, memory_order::acquire),
        atomic_load(&rejections_, memory_order::acquire),
        atomic_load(&failures_, memory_order::acquire),
        atomic_load(&fallbacks_, memory_order::acquire),
        atomic_load(&mappings_, memory_order::acquire),
        atomic_load(&syscalls_, memory_order::acquire),
    };
  }
};

static_assert(sizeof(resource_counters) == cache_line_size);

// Containers may opt in to detailed counters.  The disabled specialization
// carries no counter state and its operations contain no atomic access.
template <bool Enabled>
class optional_resource_counters;

template <>
class optional_resource_counters<true> {
  resource_counters counters_;

 public:
  explicit constexpr optional_resource_counters(size_t capacity = 0) noexcept
      : counters_{capacity} {}

  [[nodiscard]] bool try_acquire(size_t count = 1) noexcept {
    return counters_.try_acquire(count);
  }
  void release(size_t count = 1) noexcept { counters_.release(count); }
  void record_rejection(size_t count = 1) noexcept {
    counters_.record_rejection(count);
  }
  void record_failure(size_t count = 1) noexcept {
    counters_.record_failure(count);
  }
  void record_fallback(size_t count = 1) noexcept {
    counters_.record_fallback(count);
  }
  void record_mapping(size_t count = 1) noexcept {
    counters_.record_mapping(count);
  }
  void record_syscall(size_t count = 1) noexcept {
    counters_.record_syscall(count);
  }
  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return counters_.snapshot();
  }
};

template <>
class optional_resource_counters<false> {
 public:
  explicit constexpr optional_resource_counters(size_t = 0) noexcept {}

  [[nodiscard]] static constexpr bool try_acquire(size_t = 1) noexcept {
    return true;
  }
  static constexpr void release(size_t = 1) noexcept {}
  static constexpr void record_rejection(size_t = 1) noexcept {}
  static constexpr void record_failure(size_t = 1) noexcept {}
  static constexpr void record_fallback(size_t = 1) noexcept {}
  static constexpr void record_mapping(size_t = 1) noexcept {}
  static constexpr void record_syscall(size_t = 1) noexcept {}
  [[nodiscard]] static constexpr resource_snapshot snapshot() noexcept {
    return {};
  }
};

static_assert(sizeof(optional_resource_counters<false>) == 1);

}  // namespace ogi
