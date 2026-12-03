#pragma once

#include <ogi/expected.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>

namespace ogi::detail {

struct reactor_slot_pool_options {
  size_t capacity{};
  size_t slot_bytes{};
  size_t slot_alignment{1};
};

struct reactor_slot_lease {
  void* data{};
  size_t index{};
  size_t generation{};

  [[nodiscard]] constexpr explicit operator bool() const noexcept {
    return data != nullptr && generation != 0;
  }
};

struct reactor_slot_pool_record {
  size_t next{};
  size_t generation{};
  uint8_t occupied{};
};

// Fixed-shape, caller-backed object-slot pool used by reactor descriptor and
// operation state. The pool owns no object lifetime: callers placement-create
// an object after a successful lease and destroy it before returning the exact
// {address, generation} pair. A generation changes on every admission so a
// stale release cannot free a subsequently reused address.
template <class StorageTag>
class reactor_slot_pool {
 public:
  struct prepared_storage {
    reactor_slot_pool_record* records{};
    byte* slots{};
    size_t capacity{};
    size_t slot_bytes{};
    size_t slot_stride{};
    size_t slot_alignment{1};
    resource_provenance provenance{};
  };

 private:
  static constexpr size_t no_slot = static_cast<size_t>(-1);

  reactor_slot_pool_record* records_{};
  byte* slots_{};
  size_t capacity_{};
  size_t slot_bytes_{};
  size_t slot_stride_{};
  size_t slot_alignment_{1};
  resource_provenance provenance_{};
  size_t free_head_{no_slot};
  spinlock lock_{};
  resource_counters counters_{};

  class lock_scope {
    spinlock& lock_;

   public:
    explicit lock_scope(spinlock& lock) noexcept : lock_{lock} { lock_.lock(); }
    lock_scope(const lock_scope&) = delete;
    lock_scope& operator=(const lock_scope&) = delete;
    ~lock_scope() noexcept { lock_.unlock(); }
  };

  [[nodiscard]] static constexpr expected<resource_layout<2>, resource_errc>
  make_layout(reactor_slot_pool_options options) noexcept {
    if (options.capacity == 0)
      return unexpected{resource_errc::insufficient_slots};
    if (options.slot_bytes == 0)
      return unexpected{resource_errc::insufficient_bytes};
    if (!resource_detail::valid_alignment(options.slot_alignment))
      return unexpected{resource_errc::invalid_alignment};

    size_t record_bytes{};
    size_t slot_stride{};
    size_t slot_bytes{};
    if (!resource_detail::checked_multiply(sizeof(reactor_slot_pool_record),
                                           options.capacity, record_bytes) ||
        !resource_detail::checked_align_up(
            options.slot_bytes, options.slot_alignment, slot_stride) ||
        !resource_detail::checked_multiply(slot_stride, options.capacity,
                                           slot_bytes))
      return unexpected{resource_errc::arithmetic_overflow};

    resource_layout<2> layout{};
    auto records =
        layout.try_append(1, resource_memory_kind::metadata, record_bytes,
                          alignof(reactor_slot_pool_record));
    if (!records) return unexpected{records.error()};
    auto slots = layout.try_append(2, resource_memory_kind::committed,
                                   slot_bytes, options.slot_alignment);
    if (!slots) return unexpected{slots.error()};
    auto counts = layout.try_add_counts(options.capacity, options.capacity, 0,
                                        0, resource_bound::exact);
    if (!counts) return unexpected{counts.error()};
    return layout;
  }

  [[nodiscard]] expected<size_t, resource_errc> index_of(
      const void* data) const noexcept {
    if (!data || !slots_ || slot_stride_ == 0)
      return unexpected{resource_errc::invalid_deallocation};
    auto begin = reinterpret_cast<uintptr_t>(slots_);
    auto address = reinterpret_cast<uintptr_t>(data);
    size_t extent{};
    size_t end{};
    if (!resource_detail::checked_multiply(slot_stride_, capacity_, extent) ||
        !resource_detail::checked_add(static_cast<size_t>(begin), extent, end))
      return unexpected{resource_errc::arithmetic_overflow};
    if (address < begin || address >= end)
      return unexpected{resource_errc::invalid_deallocation};
    auto offset = static_cast<size_t>(address - begin);
    if (offset % slot_stride_ != 0)
      return unexpected{resource_errc::invalid_deallocation};
    auto index = offset / slot_stride_;
    if (index >= capacity_)
      return unexpected{resource_errc::invalid_deallocation};
    return index;
  }

 public:
  reactor_slot_pool() noexcept = default;

  explicit reactor_slot_pool(const prepared_storage& prepared) noexcept
      : records_{prepared.records},
        slots_{prepared.slots},
        capacity_{prepared.capacity},
        slot_bytes_{prepared.slot_bytes},
        slot_stride_{prepared.slot_stride},
        slot_alignment_{prepared.slot_alignment},
        provenance_{prepared.provenance},
        free_head_{prepared.capacity == 0 ? no_slot : 0},
        counters_{prepared.capacity} {}

  reactor_slot_pool(const reactor_slot_pool&) = delete;
  reactor_slot_pool& operator=(const reactor_slot_pool&) = delete;

  ~reactor_slot_pool() noexcept {
    if (counters_.snapshot().current != 0) trap();
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(reactor_slot_pool_options options) noexcept {
    auto layout = make_layout(options);
    if (!layout) return unexpected{layout.error()};
    return layout->requirements();
  }

  [[nodiscard]] static expected<prepared_storage, resource_errc> try_prepare(
      borrowed_region<StorageTag> region,
      reactor_slot_pool_options options) noexcept {
    auto layout = make_layout(options);
    if (!layout) return unexpected{layout.error()};
    auto bound = layout->try_bind(region);
    if (!bound) return unexpected{bound.error()};

    auto* records =
        reinterpret_cast<reactor_slot_pool_record*>((*bound)[0].data());
    auto* slots = (*bound)[1].data();
    if ((reinterpret_cast<uintptr_t>(records) &
         (alignof(reactor_slot_pool_record) - 1)) != 0 ||
        (reinterpret_cast<uintptr_t>(slots) & (options.slot_alignment - 1)) !=
            0)
      return unexpected{resource_errc::invalid_alignment};

    size_t stride{};
    if (!resource_detail::checked_align_up(options.slot_bytes,
                                           options.slot_alignment, stride))
      return unexpected{resource_errc::arithmetic_overflow};

    // Every byte/layout check precedes the first lifetime start so rejected
    // preparation is read-only even when the supplied region is nonzero.
    for (size_t i = 0; i < options.capacity; ++i) {
      ::new (static_cast<void*>(records + i)) reactor_slot_pool_record{
          i + 1 == options.capacity ? no_slot : i + 1, 0, 0};
    }

    return prepared_storage{records,
                            slots,
                            options.capacity,
                            options.slot_bytes,
                            stride,
                            options.slot_alignment,
                            region.provenance()};
  }

  [[nodiscard]] expected<reactor_slot_lease, resource_errc> try_acquire(
      size_t object_bytes, size_t object_alignment) noexcept {
    if (object_bytes == 0 || object_bytes > slot_bytes_) {
      counters_.record_failure();
      return unexpected{resource_errc::insufficient_bytes};
    }
    if (!resource_detail::valid_alignment(object_alignment) ||
        object_alignment > slot_alignment_) {
      counters_.record_failure();
      return unexpected{resource_errc::invalid_alignment};
    }

    lock_scope guard{lock_};
    if (free_head_ == no_slot) {
      counters_.record_rejection();
      return unexpected{resource_errc::capacity_exhausted};
    }
    auto index = free_head_;
    auto& record = records_[index];
    if (record.occupied != 0) trap();
    free_head_ = record.next;
    record.next = no_slot;
    ++record.generation;
    if (record.generation == 0) ++record.generation;
    record.occupied = 1;
    if (!counters_.try_acquire()) trap();
    return reactor_slot_lease{slots_ + index * slot_stride_, index,
                              record.generation};
  }

  [[nodiscard]] expected<void, resource_errc> try_release(
      const reactor_slot_lease& lease) noexcept {
    auto index = index_of(lease.data);
    if (!index || *index != lease.index || lease.generation == 0) {
      counters_.record_failure();
      return unexpected{resource_errc::invalid_deallocation};
    }

    lock_scope guard{lock_};
    auto& record = records_[*index];
    if (record.occupied == 0 || record.generation != lease.generation) {
      counters_.record_failure();
      return unexpected{resource_errc::invalid_deallocation};
    }
    record.occupied = 0;
    record.next = free_head_;
    free_head_ = *index;
    counters_.release();
    return {};
  }

  void release(const reactor_slot_lease& lease) noexcept {
    auto result = try_release(lease);
    if (!result) trap();
  }

  [[nodiscard]] void* try_resolve(size_t index, size_t generation) noexcept {
    if (index >= capacity_ || generation == 0) return nullptr;
    lock_scope guard{lock_};
    auto& record = records_[index];
    if (record.occupied == 0 || record.generation != generation) return nullptr;
    return slots_ + index * slot_stride_;
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return counters_.snapshot();
  }
  void record_failure() noexcept { counters_.record_failure(); }
  [[nodiscard]] constexpr size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] constexpr size_t slot_bytes() const noexcept {
    return slot_bytes_;
  }
  [[nodiscard]] constexpr size_t slot_alignment() const noexcept {
    return slot_alignment_;
  }
  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return provenance_;
  }
};

}  // namespace ogi::detail
