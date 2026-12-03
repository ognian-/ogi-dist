#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/cache_line.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/mman.hpp>
#include <ogi/mpsc_queue.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>

namespace ogi::detail {

inline constexpr size_t destroy_drain_bound = 16;

// ── worker_destroy_queue ───────────────────────────────────────────
//
// Standalone two-lane destroy queue for work-stealing workers:
//   * fast lane: producer-local SPSC ring (final-suspend producer worker)
//   * waiter lane: rare MPSC ring (waiter/foreign-thread enqueue)
//
// Destroy queues are executor-internal lifetime infrastructure.  Enqueueing a
// final-suspended frame is valid only while the owning executor is alive and in
// the state documented by that executor.  try_enqueue_* returns false when a
// lane is full; enqueue_* compatibility wrappers wait for bounded consumer
// progress and then trap instead of spinning forever.  wait_enqueue_waiter() is
// an explicit unbounded blocking API only for the MPSC waiter lane, where a
// separate drainer can make progress.  The producer-local fast lane does not
// get a futex wait by default: final-suspend producers are commonly the same
// worker that drains it, so blocking there can self-deadlock.  External public
// enqueue_destroy() is now protected by each executor's submit gate; the
// worker/local queue itself is not a lifetime permit.  Drain-stop executors may
// allow documented executor-internal final-suspend enqueueing during their
// drain window; teardown drains published handles before unmapping the queues.
// The queue destructor's drain is cleanup, not a synchronization mechanism for
// racing producers.

template <unsigned CapShift = 12>
class worker_destroy_queue {
  static_assert(CapShift > 0, "capacity must be at least 2");

  static constexpr size_t cap = size_t{1} << CapShift;
  static constexpr size_t mask = cap - 1;

  struct slot {
    std::coroutine_handle<> handle;
  };

  byte* fast_mem_;
  size_t fast_mem_size_;
  bool owns_fast_mem_;
  resource_provenance provenance_;

  alignas(cache_line_size) size_t fast_tail_;  // SPSC producer-owned
  alignas(cache_line_size) size_t fast_head_;  // SPSC consumer-owned

  resource_counters fast_counters_;
  mpsc_queue<std::coroutine_handle<>, CapShift> waiter_lane_;

  slot* fast_slots() noexcept { return reinterpret_cast<slot*>(fast_mem_); }

  void initialize_fast_slots() noexcept {
    for (size_t i = 0; i < cap; ++i)
      ::new (static_cast<void*>(fast_slots() + i)) slot{};
  }

  size_t try_pop_fast_batch(std::coroutine_handle<>* output,
                            size_t maximum) noexcept {
    auto head = fast_head_;
    auto tail = atomic_load(&fast_tail_, memory_order::acquire);
    auto available = tail - head;
    auto count = available < maximum ? available : maximum;
    for (size_t i = 0; i < count; ++i)
      output[i] = fast_slots()[(head + i) & mask].handle;
    if (count != 0) {
      atomic_store(&fast_head_, head + count, memory_order::release);
      fast_counters_.release(count);
    }
    return count;
  }

 public:
  struct storage_tag {};

  struct prepared_storage {
    byte* fast_data{};
    size_t fast_bytes{};
    typename mpsc_queue<std::coroutine_handle<>, CapShift>::prepared_storage
        waiter{};
    resource_provenance provenance{};
  };

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements() noexcept {
    if (cap > resource_detail::max_size / sizeof(slot))
      return unexpected{resource_errc::arithmetic_overflow};
    resource_requirements fast{};
    fast.backing_bytes = cap * sizeof(slot);
    fast.committed_bytes = fast.backing_bytes;
    fast.object_count = 1;
    fast.slot_count = cap;
    fast.alignment = alignof(slot);
    auto waiter = mpsc_queue<std::coroutine_handle<>, CapShift>::requirements();
    if (!waiter) return unexpected{waiter.error()};
    return fast.try_compose(*waiter);
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(borrowed_region<storage_tag> region) noexcept {
    using lane_type = mpsc_queue<std::coroutine_handle<>, CapShift>;
    auto required = requirements();
    auto lane_required = lane_type::requirements();
    if (!required) return unexpected{required.error()};
    if (!lane_required) return unexpected{lane_required.error()};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment)
      return unexpected{resource_errc::invalid_alignment};

    auto fast_bytes = cap * sizeof(slot);
    size_t lane_offset{};
    if (!resource_detail::checked_align_up(fast_bytes, lane_required->alignment,
                                           lane_offset))
      return unexpected{resource_errc::arithmetic_overflow};
    auto lane_region = borrowed_region<
        mpsc_queue_storage_tag<std::coroutine_handle<>, CapShift>>::
        try_make(region.data() + lane_offset, lane_required->backing_bytes,
                 lane_required->alignment, region.provenance());
    if (!lane_region) return unexpected{lane_region.error()};
    auto waiter = lane_type::try_prepare(*lane_region);
    if (!waiter) return unexpected{waiter.error()};
    return prepared_storage{region.data(), fast_bytes, *waiter,
                            region.provenance()};
  }

  explicit worker_destroy_queue(prepared_storage prepared) noexcept
      : fast_mem_{prepared.fast_data},
        fast_mem_size_{prepared.fast_bytes},
        owns_fast_mem_{false},
        provenance_{prepared.provenance},
        fast_tail_{0},
        fast_head_{0},
        fast_counters_{cap},
        waiter_lane_{prepared.waiter} {
    if (fast_mem_ == nullptr || fast_mem_size_ != cap * sizeof(slot) ||
        (reinterpret_cast<uintptr_t>(fast_mem_) & (alignof(slot) - 1)) != 0)
      trap();
    initialize_fast_slots();
  }

 protected:
  struct owned_storage_t {};

  explicit worker_destroy_queue(owned_storage_t) noexcept
      : fast_mem_{nullptr},
        fast_mem_size_{cap * sizeof(slot)},
        owns_fast_mem_{true},
        provenance_{},
        fast_tail_{0},
        fast_head_{0},
        fast_counters_{cap},
        waiter_lane_{typename mpsc_queue<std::coroutine_handle<>,
                                         CapShift>::owned_storage_t{}} {
    fast_mem_ = reinterpret_cast<byte*>(mmap<capi::trap_policy>(
        nullptr, fast_mem_size_, {prot::read, prot::write},
        {map_flag::private_, map_flag::anon}, -1, 0));
    initialize_fast_slots();
    fast_counters_.record_mapping();
  }

 public:
  ~worker_destroy_queue() noexcept {
    // Cleanup draining is not waiter quiescence.  If an explicit blocking
    // waiter-lane producer is in the capacity wait path, draining here could
    // wake it and race the producer returning/publishing while this object is
    // being destroyed.
    if (waiter_lane_.producer_waiter_count() != 0) trap();
    while (drain_destroy(destroy_drain_bound) != 0) {
      detail::cpu_relax();
    }
    if (owns_fast_mem_) munmap<capi::ignore_policy>(fast_mem_, fast_mem_size_);
  }

  worker_destroy_queue(const worker_destroy_queue&) = delete;
  worker_destroy_queue& operator=(const worker_destroy_queue&) = delete;

  bool try_enqueue_fast(std::coroutine_handle<> h) noexcept {
    return static_cast<bool>(try_enqueue_fast_result(h));
  }

  [[nodiscard]] expected<void, resource_errc> try_enqueue_fast_result(
      std::coroutine_handle<> h) noexcept {
    if (!fast_counters_.try_acquire())
      return unexpected{resource_errc::capacity_exhausted};
    auto tail = fast_tail_;
    if (tail - atomic_load(&fast_head_, memory_order::acquire) >= cap) {
      fast_counters_.release();
      fast_counters_.record_rejection();
      return unexpected{resource_errc::capacity_exhausted};
    }
    fast_slots()[tail & mask].handle = h;
    atomic_store(&fast_tail_, tail + 1, memory_order::release);
    return {};
  }

  bool try_enqueue_waiter(std::coroutine_handle<> h) noexcept {
    return waiter_lane_.try_push(h);
  }

  [[nodiscard]] expected<void, resource_errc> try_enqueue_waiter_result(
      std::coroutine_handle<> h) noexcept {
    return waiter_lane_.try_push_result(h);
  }

  // Explicit unbounded wait for the MPSC waiter lane.  Callers must guarantee
  // queue lifetime and independent destroy-drain progress; final-suspend paths
  // must keep using enqueue_fast()/enqueue_waiter() or try_* policy instead of
  // blocking here.
  void wait_enqueue_waiter(std::coroutine_handle<> h) noexcept {
    waiter_lane_.wait_push(h);
  }

  // Compatibility wrappers: wait for bounded consumer progress, then trap
  // instead of spinning forever if a destroy storm fills either lane.  The fast
  // lane deliberately has no unbounded wait wrapper because its normal producer
  // is the worker that drains it.
  void enqueue_fast(std::coroutine_handle<> h) noexcept {
    detail::bounded_spinner spin;
    while (!try_enqueue_fast(h)) spin.relax_or_trap();
  }

  void enqueue_waiter(std::coroutine_handle<> h) noexcept {
    detail::bounded_spinner spin;
    while (!try_enqueue_waiter(h)) spin.relax_or_trap();
  }

  // Executor-shape alias for the producer-local lane.  Later R6 waiter paths
  // call enqueue_waiter() explicitly when they cannot use the fast lane.
  bool try_enqueue_destroy(std::coroutine_handle<> h) noexcept {
    return try_enqueue_fast(h);
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept { enqueue_fast(h); }

  size_t drain_destroy(size_t n) noexcept {
    size_t drained = 0;
    std::coroutine_handle<> handles[destroy_drain_bound];
    while (drained < n) {
      auto const remaining = n - drained;
      auto const maximum =
          remaining < destroy_drain_bound ? remaining : destroy_drain_bound;
      auto const count = try_pop_fast_batch(handles, maximum);
      for (size_t i = 0; i < count; ++i)
        if (handles[i]) handles[i].destroy();
      drained += count;
      if (count != maximum) break;
    }
    while (drained < n) {
      auto const remaining = n - drained;
      auto const maximum =
          remaining < destroy_drain_bound ? remaining : destroy_drain_bound;
      auto const count = waiter_lane_.try_pop_batch(handles, maximum);
      for (size_t i = 0; i < count; ++i)
        if (handles[i]) handles[i].destroy();
      drained += count;
      if (count != maximum) break;
    }
    return drained;
  }

  [[nodiscard]] resource_snapshot fast_snapshot() const noexcept {
    return fast_counters_.snapshot();
  }
  [[nodiscard]] resource_snapshot waiter_snapshot() const noexcept {
    return waiter_lane_.snapshot();
  }
  [[nodiscard]] resource_provenance provenance() const noexcept {
    return provenance_;
  }
};

template <unsigned CapShift = 12>
class owned_worker_destroy_queue : public worker_destroy_queue<CapShift> {
  using base_type = worker_destroy_queue<CapShift>;

 public:
  owned_worker_destroy_queue() noexcept
      : base_type{typename base_type::owned_storage_t{}} {}
};

// Shared-queue executors use one MPSC destroy lane for the executor.  External
// public enqueue_destroy() paths are protected by the executor's submit gate;
// executor-internal final-suspend enqueueing uses that executor's documented
// internal destroy gate.  Public/handle drains and stop-time final drains must
// still be serialized by the per-core destroy_drain_lock before entering this
// queue.  try_enqueue_destroy() returns false when the lane is full;
// enqueue_destroy() is the compatibility bounded-spin/trap wrapper.
// wait_enqueue_destroy() is an explicit unbounded blocking API for callers that
// can guarantee queue lifetime and independent drain progress; executor
// final-suspend paths must not switch to it by default.

template <unsigned CapShift = 12>
class shared_destroy_queue {
  mpsc_queue<std::coroutine_handle<>, CapShift> lane_;
  spinlock drain_lock_;

 public:
  struct storage_tag {};
  using prepared_storage =
      typename mpsc_queue<std::coroutine_handle<>, CapShift>::prepared_storage;

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements() noexcept {
    return mpsc_queue<std::coroutine_handle<>, CapShift>::requirements();
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(borrowed_region<storage_tag> region) noexcept {
    using lane_tag = mpsc_queue_storage_tag<std::coroutine_handle<>, CapShift>;
    auto tagged = borrowed_region<lane_tag>::try_make(
        region.data(), region.size(), region.alignment(), region.provenance());
    if (!tagged) return unexpected{tagged.error()};
    return mpsc_queue<std::coroutine_handle<>, CapShift>::try_prepare(*tagged);
  }

  explicit shared_destroy_queue(prepared_storage prepared) noexcept
      : lane_{prepared}, drain_lock_{} {}

 protected:
  struct owned_storage_t {};

  explicit shared_destroy_queue(owned_storage_t) noexcept
      : lane_{typename mpsc_queue<std::coroutine_handle<>,
                                  CapShift>::owned_storage_t{}},
        drain_lock_{} {}

 public:
  shared_destroy_queue(const shared_destroy_queue&) = delete;
  shared_destroy_queue& operator=(const shared_destroy_queue&) = delete;

  ~shared_destroy_queue() noexcept {
    // Cleanup draining is not waiter quiescence.  If an explicit blocking
    // producer is in the capacity wait path, draining here could wake it and
    // race the producer returning/publishing while this object is being
    // destroyed.
    if (lane_.producer_waiter_count() != 0) trap();
    while (drain_destroy(destroy_drain_bound) != 0) {
      detail::cpu_relax();
    }
  }

  bool try_enqueue_destroy(std::coroutine_handle<> h) noexcept {
    return lane_.try_push(h);
  }

  [[nodiscard]] expected<void, resource_errc> try_enqueue_destroy_result(
      std::coroutine_handle<> h) noexcept {
    return lane_.try_push_result(h);
  }

  // Explicit unbounded wait for callers with independent destroy-drain
  // progress.  This is intentionally separate from enqueue_destroy(), whose
  // compatibility semantics remain bounded/trapping.
  void wait_enqueue_destroy(std::coroutine_handle<> h) noexcept {
    lane_.wait_push(h);
  }

  // Compatibility wrapper: bounded wait for the single destroy consumer rather
  // than an unbounded MPSC push spin when the lane is full.
  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    detail::bounded_spinner spin;
    while (!try_enqueue_destroy(h)) spin.relax_or_trap();
  }

  size_t drain_destroy(size_t n) noexcept {
    drain_lock_.lock();
    size_t drained = 0;
    std::coroutine_handle<> handles[destroy_drain_bound];
    while (drained < n) {
      auto const remaining = n - drained;
      auto const maximum =
          remaining < destroy_drain_bound ? remaining : destroy_drain_bound;
      auto const count = lane_.try_pop_batch(handles, maximum);
      for (size_t i = 0; i < count; ++i)
        if (handles[i]) handles[i].destroy();
      drained += count;
      if (count != maximum) break;
    }
    drain_lock_.unlock();
    return drained;
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return lane_.snapshot();
  }
  [[nodiscard]] resource_provenance provenance() const noexcept {
    return lane_.provenance();
  }
};

template <unsigned CapShift = 12>
class owned_shared_destroy_queue : public shared_destroy_queue<CapShift> {
  using base_type = shared_destroy_queue<CapShift>;

 public:
  owned_shared_destroy_queue() noexcept
      : base_type{typename base_type::owned_storage_t{}} {}
};

}  // namespace ogi::detail
