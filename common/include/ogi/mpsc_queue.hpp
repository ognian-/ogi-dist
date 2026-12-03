#pragma once

#include <ogi/atomic.hpp>
#include <ogi/cache_line.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/mman.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

namespace detail {
template <unsigned CapShift>
class worker_destroy_queue;
template <unsigned CapShift>
class shared_destroy_queue;
}  // namespace detail

template <class T, unsigned CapShift>
struct mpsc_queue_storage_tag {};

// MPSC (multiple-producer, single-consumer) bounded ring queue.
//
// Producers reserve ordered slots with a CAS on a shared tail index, but
// only after comparing the reserved-tail distance to the consumer's public
// head.  The single consumer advances a private head index and publishes
// progress after emptying each slot.  Per-slot flags provide the
// producer→consumer handoff barrier; consumers never skip a not-ready
// reserved slot.
//
// Canonical construction uses a checked caller-owned region sized to exactly
// (1 << CapShift) elements. owned_mpsc_queue is the explicit anonymous-mapping
// compatibility adapter. Both paths initialize every slot flag.
//
// CapShift is the log2 of the element count (must be > 0).

template <class T, unsigned CapShift>
class mpsc_queue {
  template <unsigned>
  friend class detail::worker_destroy_queue;
  template <unsigned>
  friend class detail::shared_destroy_queue;
  static_assert(CapShift > 0, "capacity must be at least 2");
  static_assert(CapShift < sizeof(size_t) * 8, "capacity shift exceeds size_t");

  static constexpr size_t cap = size_t{1} << CapShift;
  static constexpr size_t mask = cap - 1;

  static constexpr uint8_t EMPTY = 0;
  static constexpr uint8_t READY = 1;

#ifdef OGI_MPSC_QUEUE_TEST_HOOKS
  // Header-only test instrumentation used by future futex-backed producer
  // wait tests to force precise pre-wait and post-wait race windows.  The hook
  // surface is compiled only when OGI_MPSC_QUEUE_TEST_HOOKS is explicitly
  // enabled before including this header.
 public:
  using test_after_full_hook_t = void (*)(void*) noexcept;
  using test_before_wait_hook_t = void (*)(void*) noexcept;
  using test_after_wait_hook_t = void (*)(void*, int, uint32_t,
                                          uint32_t) noexcept;

  static void set_test_wait_hooks(test_before_wait_hook_t before,
                                  test_after_wait_hook_t after,
                                  void* arg) noexcept {
    set_test_wait_hooks(nullptr, before, after, arg);
  }

  static void set_test_wait_hooks(test_after_full_hook_t after_full,
                                  test_before_wait_hook_t before,
                                  test_after_wait_hook_t after,
                                  void* arg) noexcept {
    test_after_full_hook_ = after_full;
    test_before_wait_hook_ = before;
    test_after_wait_hook_ = after;
    test_wait_hook_arg_ = arg;
  }

  static void set_test_before_registration_hook(test_before_wait_hook_t hook,
                                                void* arg) noexcept {
    test_before_registration_hook_ = hook;
    test_before_registration_arg_ = arg;
  }

 private:
  inline static test_after_full_hook_t test_after_full_hook_ = nullptr;
  inline static test_before_wait_hook_t test_before_wait_hook_ = nullptr;
  inline static test_after_wait_hook_t test_after_wait_hook_ = nullptr;
  inline static void* test_wait_hook_arg_ = nullptr;
  inline static test_before_wait_hook_t test_before_registration_hook_ =
      nullptr;
  inline static void* test_before_registration_arg_ = nullptr;
#endif

  struct slot {
    uint8_t flag;
    alignas(T) char storage[sizeof(T)];
  };

  // ── data ────────────────────────────────────────────────────────

  byte* mem_;
  size_t mem_size_;
  bool owns_mem_;
  resource_provenance provenance_;

  alignas(cache_line_size) size_t tail_;         // producers reserve with CAS
  alignas(cache_line_size) size_t head_;         // single consumer private
  alignas(cache_line_size) size_t head_public_;  // published after slot empty

  // Producer capacity wait state.  capacity_seq_ advances when the single
  // consumer publishes head progress (or a higher-level close path calls
  // notify_capacity_waiters()).  producer_waiters_ tracks threads currently
  // inside wait_capacity_change() so destruction can fail fast instead of
  // unmapping a futex word out from under a blocked producer.
  alignas(cache_line_size) uint32_t capacity_seq_;
  alignas(cache_line_size) uint32_t producer_waiters_;

  resource_counters counters_;

  // ── helpers ─────────────────────────────────────────────────────

  slot* slot_at(size_t idx) noexcept {
    return reinterpret_cast<slot*>(mem_) + (idx & mask);
  }

  T* element_of(slot* s) noexcept {
    return launder(reinterpret_cast<T*>(s->storage));
  }

#ifdef OGI_MPSC_QUEUE_TEST_HOOKS
  static void test_after_full_check() noexcept {
    if (test_after_full_hook_) test_after_full_hook_(test_wait_hook_arg_);
  }

  static int test_wait_word_equal(uint32_t* word, uint32_t observed) noexcept {
    if (test_before_wait_hook_) test_before_wait_hook_(test_wait_hook_arg_);
    auto seq_at_wait = atomic_load(word, memory_order::acquire);
    auto rc = detail::wait_word_equal(word, observed);
    if (test_after_wait_hook_)
      test_after_wait_hook_(test_wait_hook_arg_, rc, observed, seq_at_wait);
    return rc;
  }
#endif

  bool try_reserve(size_t& idx) noexcept {
    if (!counters_.try_acquire()) return false;
    for (;;) {
      auto head = atomic_load(&head_public_, memory_order::acquire);
      auto tail = atomic_load(&tail_, memory_order::acquire);

      if (tail - head >= cap) {
        counters_.release();
        counters_.record_rejection();
        return false;
      }

      auto desired = tail + 1;
      if (atomic_compare_exchange_weak(&tail_, &tail, desired,
                                       memory_order::acq_rel,
                                       memory_order::relaxed)) {
        idx = tail;
        return true;
      }

      detail::cpu_relax();
    }
  }

  bool try_reserve_batch(size_t count, size_t& first) noexcept {
    if (count == 0) {
      first = atomic_load(&tail_, memory_order::acquire);
      return true;
    }
    if (count > cap || !counters_.try_acquire(count)) return false;
    for (;;) {
      auto head = atomic_load(&head_public_, memory_order::acquire);
      auto tail = atomic_load(&tail_, memory_order::acquire);
      if (tail - head > cap - count) {
        counters_.release(count);
        counters_.record_rejection();
        return false;
      }
      if (atomic_compare_exchange_weak(&tail_, &tail, tail + count,
                                       memory_order::acq_rel,
                                       memory_order::relaxed)) {
        first = tail;
        return true;
      }
      detail::cpu_relax();
    }
  }

  template <class... Args>
  bool try_emplace_reserved(size_t idx, Args&&... args) noexcept {
    auto* s = slot_at(idx);
    ::new (static_cast<void*>(s->storage)) T(ogi::forward<Args>(args)...);
    atomic_store(&s->flag, READY, memory_order::release);
    return true;
  }

  void advance_capacity_seq() noexcept {
    atomic_fetch_add(&capacity_seq_, uint32_t{1}, memory_order::seq_cst);
  }

  void wake_capacity_waiters(size_t available_slots) noexcept {
    // Paired SC sequence/count publication: if the consumer observes zero
    // before a producer registers, that producer's subsequent epoch recheck
    // observes this sequence advance and cannot enter the kernel on stale
    // state. Otherwise a native sleeper may exist and receives one wake.
    auto const waiters = atomic_load(&producer_waiters_, memory_order::seq_cst);
    if (waiters == 0) return;
    if (available_slots == 1)
      detail::futex_wake_one(&capacity_seq_);
    else
      detail::futex_wake_all(&capacity_seq_);
  }

  void wait_on_capacity_seq(uint32_t observed) noexcept {
#ifdef OGI_MPSC_QUEUE_TEST_HOOKS
    test_wait_word_equal(&capacity_seq_, observed);
#else
    detail::wait_word_equal(&capacity_seq_, observed);
#endif
  }

  void initialize_slots() noexcept {
    for (size_t i = 0; i < cap; ++i) {
      auto* current = reinterpret_cast<slot*>(mem_) + i;
      ::new (static_cast<void*>(current)) slot{};
      atomic_store(&current->flag, EMPTY, memory_order::relaxed);
    }
  }

 public:
  // ── lifecycle ───────────────────────────────────────────────────

  struct prepared_storage {
    byte* data{};
    size_t bytes{};
    resource_provenance provenance{};
  };

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements() noexcept {
    if (cap > resource_detail::max_size / sizeof(slot))
      return unexpected{resource_errc::arithmetic_overflow};
    auto bytes = cap * sizeof(slot);
    resource_requirements result{};
    result.backing_bytes = bytes;
    result.committed_bytes = bytes;
    result.object_count = 1;
    result.slot_count = cap;
    result.alignment = alignof(slot);
    return result;
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(
      borrowed_region<mpsc_queue_storage_tag<T, CapShift>> region) noexcept {
    auto required = requirements();
    if (!required) return unexpected{required.error()};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};
    return prepared_storage{region.data(), required->backing_bytes,
                            region.provenance()};
  }

  explicit mpsc_queue(prepared_storage prepared) noexcept
      : mem_{prepared.data},
        mem_size_{prepared.bytes},
        owns_mem_{false},
        provenance_{prepared.provenance},
        tail_{},
        head_{},
        head_public_{},
        capacity_seq_{},
        producer_waiters_{},
        counters_{cap} {
    auto required = requirements();
    if (!required || mem_ == nullptr || mem_size_ != required->backing_bytes ||
        (reinterpret_cast<uintptr_t>(mem_) & (alignof(slot) - 1)) != 0)
      trap();
    initialize_slots();
  }

 protected:
  struct owned_storage_t {};

  explicit mpsc_queue(owned_storage_t) noexcept
      : mem_{nullptr},
        mem_size_{cap * sizeof(slot)},
        owns_mem_{true},
        provenance_{},
        tail_{},
        head_{},
        head_public_{},
        capacity_seq_{},
        producer_waiters_{},
        counters_{cap} {
    mem_ = reinterpret_cast<byte*>(
        mmap(nullptr, mem_size_, {prot::read, prot::write},
             {map_flag::private_, map_flag::anon}, -1, 0));
    counters_.record_mapping();
    initialize_slots();
  }

 public:
  ~mpsc_queue() noexcept {
    if (producer_waiter_count() != 0) trap();

    auto t = atomic_load(&tail_, memory_order::relaxed);
    while (head_ < t) {
      auto* s = slot_at(head_);
      if (atomic_load(&s->flag, memory_order::relaxed) == READY)
        element_of(s)->~T();
      ++head_;
    }
    if (owns_mem_) munmap<capi::ignore_policy>(mem_, mem_size_);
  }

  mpsc_queue(const mpsc_queue&) = delete;
  mpsc_queue& operator=(const mpsc_queue&) = delete;

  // ── producers (any thread) ──────────────────────────────────────

  // Non-blocking reservation.  Failure means the ordered stream is at
  // capacity as observed via tail - head_public; it does not advance tail and
  // does not move from the input value.
  bool try_push(const T& val) noexcept {
    size_t idx;
    if (!try_reserve(idx)) return false;
    return try_emplace_reserved(idx, val);
  }

  bool try_push(T&& val) noexcept {
    size_t idx;
    if (!try_reserve(idx)) return false;
    return try_emplace_reserved(idx, ogi::move(val));
  }

  template <class... Args>
  bool try_emplace(Args&&... args) noexcept {
    size_t idx;
    if (!try_reserve(idx)) return false;
    return try_emplace_reserved(idx, ogi::forward<Args>(args)...);
  }

  template <class... Args>
  [[nodiscard]] expected<void, resource_errc> try_emplace_result(
      Args&&... args) noexcept {
    size_t idx;
    if (!try_reserve(idx)) return unexpected{resource_errc::capacity_exhausted};
    try_emplace_reserved(idx, ogi::forward<Args>(args)...);
    return {};
  }

  [[nodiscard]] expected<void, resource_errc> try_push_result(
      const T& value) noexcept {
    return try_emplace_result(value);
  }

  [[nodiscard]] expected<void, resource_errc> try_push_result(
      T&& value) noexcept {
    return try_emplace_result(ogi::move(value));
  }

  [[nodiscard]] expected<size_t, resource_errc> try_push_batch(
      T* values, size_t count) noexcept
    requires(is_nothrow_constructible_v<T, T &&>)
  {
    if (count != 0 && values == nullptr)
      return unexpected{resource_errc::invalid_region};
    size_t first{};
    if (!try_reserve_batch(count, first))
      return unexpected{resource_errc::capacity_exhausted};
    for (size_t i = 0; i < count; ++i)
      try_emplace_reserved(first + i, ogi::move(values[i]));
    return count;
  }

  // Explicit unbounded producer backpressure.  These bare queue primitives
  // require the queue object to outlive all blocked producers and require an
  // independent consumer that can publish head progress; calling them from the
  // only thread that can drain the queue can deadlock.  Destruction with
  // producers blocked in the capacity wait path is invalid and traps when
  // detected by the destructor.
  template <class... Args>
  void wait_emplace(Args&&... args) noexcept {
    for (;;) {
      if (try_emplace(ogi::forward<Args>(args)...)) return;
#ifdef OGI_MPSC_QUEUE_TEST_HOOKS
      test_after_full_check();
#endif
      auto const epoch = capacity_epoch();
      if (try_emplace(ogi::forward<Args>(args)...)) return;
      if (capacity_epoch() == epoch) wait_capacity_change(epoch);
    }
  }

  void wait_push(const T& val) noexcept { wait_emplace(val); }

  void wait_push(T&& val) noexcept { wait_emplace(ogi::move(val)); }

  // Compatibility wrapper: wait for bounded consumer progress, then trap
  // instead of corrupting tail or spinning forever if the queue stays full.
  void push(const T& val) noexcept {
    detail::bounded_spinner spin;
    while (!try_push(val)) spin.relax_or_trap();
  }

  void push(T&& val) noexcept {
    detail::bounded_spinner spin;
    while (!try_push(ogi::move(val))) spin.relax_or_trap();
  }

  // Low-level capacity wait helpers for explicit producer backpressure APIs.
  // wait_capacity_change() performs one predicate-guarded futex wait attempt:
  // callers must re-check their queue-full/closed predicates after it returns.
  uint32_t capacity_epoch() const noexcept {
    return atomic_load(&capacity_seq_, memory_order::acquire);
  }

  void wait_capacity_change(uint32_t epoch) noexcept {
#ifdef OGI_MPSC_QUEUE_TEST_HOOKS
    if (test_before_registration_hook_)
      test_before_registration_hook_(test_before_registration_arg_);
#endif
    atomic_fetch_add(&producer_waiters_, uint32_t{1}, memory_order::seq_cst);
    if (atomic_load(&capacity_seq_, memory_order::seq_cst) == epoch)
      wait_on_capacity_seq(epoch);
    atomic_fetch_sub(&producer_waiters_, uint32_t{1}, memory_order::seq_cst);
  }

  void notify_capacity_waiters() noexcept {
    advance_capacity_seq();
    if (atomic_load(&producer_waiters_, memory_order::seq_cst) != 0)
      detail::futex_wake_all(&capacity_seq_);
  }

  uint32_t producer_waiter_count() const noexcept {
    return atomic_load(&producer_waiters_, memory_order::acquire);
  }

  // ── consumer (single thread, no CAS) ────────────────────────────

  bool try_pop(T& out) noexcept {
    auto* s = slot_at(head_);
    if (atomic_load(&s->flag, memory_order::acquire) != READY) return false;
    out = ogi::move(*element_of(s));
    element_of(s)->~T();
    atomic_store(&s->flag, EMPTY, memory_order::release);
    auto next = head_ + 1;
    head_ = next;
    atomic_store(&head_public_, next, memory_order::release);
    counters_.release();
    advance_capacity_seq();
    wake_capacity_waiters(1);
    return true;
  }

  // Only valid from the consumer thread (reads non-atomic head_).
  bool empty() const noexcept {
    return head_ == atomic_load(&tail_, memory_order::acquire);
  }

  size_t try_pop_batch(T* output, size_t maximum) noexcept {
    if (maximum != 0 && output == nullptr) trap();
    size_t count = 0;
    auto next = head_;
    while (count < maximum) {
      auto* s = slot_at(next);
      if (atomic_load(&s->flag, memory_order::acquire) != READY) break;
      output[count] = ogi::move(*element_of(s));
      element_of(s)->~T();
      atomic_store(&s->flag, EMPTY, memory_order::release);
      ++next;
      ++count;
    }
    if (count != 0) {
      head_ = next;
      atomic_store(&head_public_, next, memory_order::release);
      counters_.release(count);
      advance_capacity_seq();
      wake_capacity_waiters(count);
    }
    return count;
  }

  [[nodiscard]] static constexpr size_t capacity() noexcept { return cap; }
  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return counters_.snapshot();
  }
  [[nodiscard]] resource_provenance provenance() const noexcept {
    return provenance_;
  }
};

// Mapping is an explicit compatibility choice. The canonical mpsc_queue owns
// no backing; this adapter is intentionally named at every self-mapping site.
template <class T, unsigned CapShift>
class owned_mpsc_queue : public mpsc_queue<T, CapShift> {
  using base_type = mpsc_queue<T, CapShift>;

 public:
  owned_mpsc_queue() noexcept
      : base_type{typename base_type::owned_storage_t{}} {}
};

}  // namespace ogi
