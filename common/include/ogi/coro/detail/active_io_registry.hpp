#pragma once

#include <ogi/coro/detail/reactor_metrics.hpp>
#include <ogi/coro/detail/reactor_slot_pool.hpp>
#include <ogi/expected.hpp>
#include <ogi/resource.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>

namespace ogi::detail {

// Fixed, caller-backed fd/direction ownership table.  An entry carries the
// operation-pool generation as well as its key, so a stale release can never
// erase the ownership of a later operation that reused the same pool slot.
struct active_io_registry_entry {
  int fd;
  size_t operation_index;
  size_t operation_generation;
  uint8_t direction;
  uint8_t occupied;
};

class active_io_registry {
  active_io_registry_entry* entries_{};
  size_t capacity_{};
  size_t mask_{};
  uint8_t hash_shift_{64};
  size_t maximum_live_{};
  size_t live_{};
  reactor_metric_counters* runtime_metrics_{};
  mutable spinlock lock_{};

  class lock_scope {
    spinlock& lock_;

   public:
    explicit lock_scope(spinlock& lock) noexcept : lock_{lock} { lock_.lock(); }
    lock_scope(lock_scope const&) = delete;
    lock_scope& operator=(lock_scope const&) = delete;
    ~lock_scope() noexcept { lock_.unlock(); }
  };

  static constexpr bool is_power_of_two(size_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
  }

  static uint8_t shift_for_capacity(size_t capacity) noexcept {
    uint8_t shift = 64;
    while (capacity > 1) {
      --shift;
      capacity >>= 1;
    }
    return shift;
  }

  static uint64_t hash_key(int fd, uint8_t direction) noexcept {
    // Descriptor numbers commonly form short adjacent or every-other-number
    // runs. Fibonacci multiply-shift hashing selects the mixed high bits for
    // the planned power-of-two table instead of preserving that low-bit
    // structure. The direction offset keeps read and write ownership
    // independent without requiring random state or initialization.
    uint64_t value = static_cast<uint32_t>(fd);
    value += static_cast<uint64_t>(direction) * uint64_t{0xa0761d6478bd642f};
    return value * uint64_t{0x9e3779b97f4a7c15};
  }

  size_t home(int fd, uint8_t direction) const noexcept {
    return static_cast<size_t>(hash_key(fd, direction) >> hash_shift_);
  }

  size_t home(active_io_registry_entry const& entry) const noexcept {
    return home(entry.fd, entry.direction);
  }

  size_t distance(size_t home_index, size_t index) const noexcept {
    return (index - home_index) & mask_;
  }

  void note_probe() const noexcept {
    if (runtime_metrics_)
      runtime_metrics_->note(reactor_test_call::registry_probe);
    note_reactor_test_call(reactor_test_call::registry_probe);
  }

 public:
  active_io_registry() noexcept = default;

  active_io_registry(active_io_registry_entry* entries, size_t capacity,
                     size_t maximum_live,
                     reactor_metric_counters* runtime_metrics = nullptr) noexcept
      : entries_{entries},
        capacity_{capacity},
        mask_{capacity - 1},
        hash_shift_{shift_for_capacity(capacity)},
        maximum_live_{maximum_live},
        runtime_metrics_{runtime_metrics} {
    if (!entries_ || maximum_live_ == 0 || !is_power_of_two(capacity_) ||
        capacity_ < maximum_live_ || capacity_ - maximum_live_ < maximum_live_)
      trap();
    for (size_t i = 0; i < capacity_; ++i) entries_[i] = {};
  }

  active_io_registry(active_io_registry const&) = delete;
  active_io_registry& operator=(active_io_registry const&) = delete;

  ~active_io_registry() noexcept {
    if (live_ != 0) trap();
  }

  [[nodiscard]] static constexpr expected<size_t, resource_errc> slot_capacity(
      size_t maximum_live) noexcept {
    if (maximum_live == 0) return unexpected{resource_errc::insufficient_slots};
    if (maximum_live > static_cast<size_t>(-1) / 2)
      return unexpected{resource_errc::arithmetic_overflow};
    auto required = maximum_live * 2;
    size_t capacity = 1;
    while (capacity < required) {
      if (capacity > static_cast<size_t>(-1) / 2)
        return unexpected{resource_errc::arithmetic_overflow};
      capacity *= 2;
    }
    return capacity;
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t maximum_live) noexcept {
    auto capacity = slot_capacity(maximum_live);
    if (!capacity) return unexpected{capacity.error()};
    size_t bytes{};
    if (!resource_detail::checked_multiply(
            *capacity, sizeof(active_io_registry_entry), bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    resource_requirements result{};
    result.backing_bytes = bytes;
    result.metadata_bytes = bytes;
    result.object_count = *capacity;
    result.slot_count = *capacity;
    result.alignment = alignof(active_io_registry_entry);
    result.bound = resource_bound::exact;
    return result;
  }

  [[nodiscard]] bool try_reserve(int fd, uint8_t direction,
                                 reactor_slot_lease lease) noexcept {
    if (fd < 0 || direction == 0 || !lease) trap();
    lock_scope guard{lock_};
    if (live_ >= maximum_live_) trap();

    auto index = home(fd, direction);
    for (size_t scanned = 0; scanned < capacity_; ++scanned) {
      note_probe();
      auto& entry = entries_[index];
      if (entry.occupied == 0) {
        entry = {fd, lease.index, lease.generation, direction, uint8_t{1}};
        ++live_;
        return true;
      }
      if (entry.fd == fd && entry.direction == direction) return false;
      index = (index + 1) & mask_;
    }
    trap();
  }

  [[nodiscard]] bool try_release(int fd, uint8_t direction,
                                 reactor_slot_lease lease) noexcept {
    if (fd < 0 || direction == 0 || !lease) return false;
    lock_scope guard{lock_};
    auto index = home(fd, direction);
    for (size_t scanned = 0; scanned < capacity_; ++scanned) {
      note_probe();
      auto& entry = entries_[index];
      if (entry.occupied == 0) return false;
      if (entry.fd == fd && entry.direction == direction) {
        if (entry.operation_index != lease.index ||
            entry.operation_generation != lease.generation)
          return false;

        // Backward-shift deletion keeps every probe chain searchable without
        // tombstones, so long-running churn cannot degrade into a full-table
        // scan after the live set has returned to a small size.
        auto hole = index;
        auto next = (hole + 1) & mask_;
        while (entries_[next].occupied != 0) {
          note_probe();
          auto next_home = home(entries_[next]);
          if (distance(next_home, next) > distance(next_home, hole)) {
            entries_[hole] = entries_[next];
            hole = next;
          }
          next = (next + 1) & mask_;
        }
        entries_[hole] = {};
        if (live_ == 0) trap();
        --live_;
        return true;
      }
      index = (index + 1) & mask_;
    }
    return false;
  }

  void release(int fd, uint8_t direction, reactor_slot_lease lease) noexcept {
    if (!try_release(fd, direction, lease)) trap();
  }

  [[nodiscard]] bool contains(int fd, uint8_t direction) const noexcept {
    if (fd < 0 || direction == 0) trap();
    lock_scope guard{lock_};
    auto index = home(fd, direction);
    for (size_t scanned = 0; scanned < capacity_; ++scanned) {
      note_probe();
      auto const& entry = entries_[index];
      if (entry.occupied == 0) return false;
      if (entry.fd == fd && entry.direction == direction) return true;
      index = (index + 1) & mask_;
    }
    return false;
  }

  [[nodiscard]] size_t size() const noexcept {
    lock_scope guard{lock_};
    return live_;
  }

  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] size_t maximum_live() const noexcept { return maximum_live_; }
};

}  // namespace ogi::detail
