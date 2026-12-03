#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/cache_line.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/mman.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

struct thread_inbox_storage_tag {};

// ── thread_inbox ─────────────────────────────────────────────────
//
// Bounded MPSC circular buffer for targeted thread-to-thread posting.
// Any producer may push; only the owning thread may pop.
// Flag-per-slot pattern (same as ogi::queue). Canonical construction borrows a
// prepared region; owned_thread_inbox is the explicit mapping adapter.
// Capacity must be a non-zero power of two.

class thread_inbox {
 public:
  static constexpr size_t default_capacity = 1024;
  static constexpr size_t legacy_capacity = 4096;

 private:
  static constexpr uint8_t EMPTY = 0;
  static constexpr uint8_t READY = 1;

  struct slot {
    uint8_t flag;
    std::coroutine_handle<> handle;
  };

  slot* buf_;
  size_t capacity_;
  size_t mask_;
  bool owns_buf_;
  resource_provenance provenance_;
  alignas(cache_line_size) size_t write_;  // producers CAS here
  alignas(cache_line_size) size_t read_;  // owner-only but atomically published
  resource_counters counters_;

  static constexpr bool is_power_of_two(size_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
  }

  static size_t checked_capacity(size_t capacity) noexcept {
    if (!is_power_of_two(capacity)) trap();
    if (capacity > ~size_t{0} / sizeof(slot)) trap();
    return capacity;
  }

 public:
  struct prepared_storage {
    slot* data{};
    size_t capacity{};
    size_t bytes{};
    resource_provenance provenance{};
  };

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t capacity) noexcept {
    if (!is_power_of_two(capacity))
      return unexpected{resource_errc::insufficient_slots};
    if (capacity > resource_detail::max_size / sizeof(slot))
      return unexpected{resource_errc::arithmetic_overflow};
    auto bytes = capacity * sizeof(slot);
    resource_requirements result{};
    result.backing_bytes = bytes;
    result.committed_bytes = bytes;
    result.object_count = 1;
    result.slot_count = capacity;
    result.alignment = alignof(slot);
    return result;
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(borrowed_region<thread_inbox_storage_tag> region,
              size_t capacity) noexcept {
    auto required = requirements(capacity);
    if (!required) return unexpected{required.error()};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};
    return prepared_storage{reinterpret_cast<slot*>(region.data()), capacity,
                            required->backing_bytes, region.provenance()};
  }

  explicit thread_inbox(prepared_storage prepared) noexcept
      : buf_{prepared.data},
        capacity_{prepared.capacity},
        mask_{capacity_ - 1},
        owns_buf_{false},
        provenance_{prepared.provenance},
        write_{0},
        read_{0},
        counters_{capacity_} {
    auto required = requirements(capacity_);
    if (!required || buf_ == nullptr ||
        prepared.bytes != required->backing_bytes ||
        (reinterpret_cast<uintptr_t>(buf_) & (required->alignment - 1)) != 0)
      trap();
    for (size_t i = 0; i < capacity_; ++i) {
      ::new (static_cast<void*>(buf_ + i)) slot{};
      atomic_store(&buf_[i].flag, EMPTY, memory_order::relaxed);
      buf_[i].handle = {};
    }
  }

 protected:
  struct owned_storage_t {};

  explicit thread_inbox(owned_storage_t, size_t capacity) noexcept
      : buf_{nullptr},
        capacity_{checked_capacity(capacity)},
        mask_{capacity_ - 1},
        owns_buf_{true},
        provenance_{},
        write_{0},
        read_{0},
        counters_{capacity_} {
    auto bytes = capacity_ * sizeof(slot);
    buf_ = static_cast<slot*>(
        mmap<capi::trap_policy>(nullptr, bytes, {prot::read, prot::write},
                                {map_flag::private_, map_flag::anon}, -1, 0));
    for (size_t i = 0; i < capacity_; ++i) {
      ::new (static_cast<void*>(buf_ + i)) slot{};
      atomic_store(&buf_[i].flag, EMPTY, memory_order::relaxed);
      buf_[i].handle = {};
    }
    counters_.record_mapping();
  }

 public:
  ~thread_inbox() noexcept {
    if (owns_buf_) munmap<capi::ignore_policy>(buf_, capacity_ * sizeof(slot));
  }

  thread_inbox(const thread_inbox&) = delete;
  thread_inbox& operator=(const thread_inbox&) = delete;

  // ── any producer ──────────────────────────────────────────────

  bool push(std::coroutine_handle<> h) noexcept {
    return static_cast<bool>(try_push(h));
  }

  [[nodiscard]] expected<void, resource_errc> try_push(
      std::coroutine_handle<> h) noexcept {
    if (!counters_.try_acquire())
      return unexpected{resource_errc::capacity_exhausted};
    for (;;) {
      auto w = atomic_load(&write_, memory_order::acquire);
      auto r = atomic_load(&read_, memory_order::acquire);
      if (w - r >= capacity_) {
        counters_.release();
        counters_.record_rejection();
        return unexpected{resource_errc::capacity_exhausted};
      }

      if (atomic_compare_exchange_weak(&write_, &w, w + 1,
                                       memory_order::acq_rel,
                                       memory_order::acquire)) {
        auto& slot = buf_[w & mask_];
        slot.handle = h;
        atomic_store(&slot.flag, READY, memory_order::release);
        return {};
      }

      detail::cpu_relax();
    }
  }

  // ── owner only ────────────────────────────────────────────────

  bool pop(std::coroutine_handle<>& out) noexcept {
    auto r = atomic_load(&read_, memory_order::relaxed);
    auto& s = buf_[r & mask_];

    if (atomic_load(&s.flag, memory_order::acquire) != READY) return false;

    out = s.handle;
    atomic_store(&s.flag, EMPTY, memory_order::relaxed);
    atomic_store(&read_, r + 1, memory_order::release);
    counters_.release();
    return true;
  }

  bool empty() const noexcept {
    auto w = atomic_load(&write_, memory_order::relaxed);
    auto r = atomic_load(&read_, memory_order::relaxed);
    return w == r;
  }

  size_t capacity() const noexcept { return capacity_; }
  resource_snapshot snapshot() const noexcept { return counters_.snapshot(); }
  resource_provenance provenance() const noexcept { return provenance_; }
};

class owned_thread_inbox : public thread_inbox {
 public:
  owned_thread_inbox() noexcept
      : thread_inbox{owned_storage_t{}, default_capacity} {}

  explicit owned_thread_inbox(size_t capacity) noexcept
      : thread_inbox{owned_storage_t{}, capacity} {}
};

}  // namespace ogi
