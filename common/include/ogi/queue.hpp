#pragma once

#include <ogi/atomic.hpp>
#include <ogi/cache_line.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/memory.hpp>
#include <ogi/new.hpp>
#include <ogi/magic/runtime_mode.hpp>
#include <ogi/pthread/mutex.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

template <class T, size_t PageShift>
struct queue_storage_tag {};

// Bounded MPMC ring over caller-owned mapped storage.
//
// Producers reserve monotonically increasing tickets in tail_. Consumers
// claim FIFO tickets in head_, then publish completed destruction through a
// per-slot generation word. reclaim_ advances only across a contiguous prefix
// of completed consumers, so tail_ - reclaim_ is the exact live occupancy,
// including unpublished producer reservations and in-flight consumers.
//
// Each slot sequence encodes {generation, state}. Zero-filled mappings already
// represent every slot free in generation zero, so construction does not touch
// the full reservation. Counter and generation arithmetic is unsigned and the
// logical slot count is a power of two, making ordinary size_t wrap a valid
// transition rather than a reset requirement.
template <class T, size_t PageShift>
class queue {
  static_assert(alignof(T) <= (size_t{1} << PageShift),
                "element alignment exceeds page size");
  static_assert(is_nothrow_assignable_v<T&, T&&>,
                "queue pop requires noexcept move assignment");

  // Two low sequence bits are state; the upper bits are the ring generation.
  static constexpr size_t sequence_state_bits = 2;
  static constexpr size_t FREE = 0;
  static constexpr size_t READY = 1;
  static constexpr size_t CANCELLED = 2;

  struct slot {
    size_t sequence;
    alignas(T) char storage[sizeof(T)];
  };

  static constexpr size_t page_size = size_t{1} << PageShift;
  static constexpr size_t slot_size = sizeof(slot);
  static constexpr size_t minimum_slot_capacity = 4;
  static constexpr size_t frozen_bit = size_t{1} << (sizeof(size_t) * 8 - 1);
  static constexpr size_t active_mask = frozen_bit - 1;
  static constexpr size_t maximum_slot_capacity =
      (~size_t{0} >> sequence_state_bits) + 1;

 public:
  static constexpr size_t page_bytes = page_size;
  static constexpr size_t slot_bytes = slot_size;

  struct prepared_storage {
    byte* data{};
    size_t bytes{};
    size_t slots{};
    resource_provenance provenance{};
  };

  static constexpr size_t slot_capacity_for_bytes(size_t bytes) noexcept {
    auto slots = bytes / slot_size;
    if (slots < minimum_slot_capacity) return 0;
    size_t result = 1;
    while (result <= slots / 2) result <<= 1;
    return result <= maximum_slot_capacity ? result : maximum_slot_capacity;
  }

  static size_t storage_bytes_for_slots(size_t requested_slots) noexcept {
    if (requested_slots < minimum_slot_capacity)
      requested_slots = minimum_slot_capacity;
    size_t slots = 1;
    while (slots < requested_slots) {
      if (slots >= maximum_slot_capacity) trap();
      slots <<= 1;
    }
    if (slots > ~size_t{0} / slot_size) trap();
    return slots * slot_size;
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t requested_slots) noexcept {
    if (requested_slots < minimum_slot_capacity)
      requested_slots = minimum_slot_capacity;

    size_t slots = 1;
    while (slots < requested_slots) {
      if (slots >= maximum_slot_capacity ||
          slots > resource_detail::max_size / 2)
        return unexpected{resource_errc::arithmetic_overflow};
      slots <<= 1;
    }
    if (slots > maximum_slot_capacity ||
        slots > resource_detail::max_size / slot_size)
      return unexpected{resource_errc::arithmetic_overflow};

    auto bytes = slots * slot_size;
    resource_requirements result{};
    result.backing_bytes = bytes;
    result.virtual_bytes = bytes;
    // Borrowed preparation cannot assume zero-filled storage and therefore
    // initializes every sequence word.
    result.committed_bytes = bytes;
    result.object_count = 1;
    result.slot_count = slots;
    result.alignment = alignof(slot);
    return result;
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(borrowed_region<queue_storage_tag<T, PageShift>> region,
              size_t requested_slots) noexcept {
    auto required = requirements(requested_slots);
    if (!required) return unexpected{required.error()};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};
    return prepared_storage{region.data(), required->backing_bytes,
                            required->slot_count, region.provenance()};
  }

#ifdef OGI_QUEUE_TEST_HOOKS
  // Header-only deterministic scheduling hooks. Production instantiations do
  // not contain these pointers or calls.
  using test_before_wait_hook_t = void (*)(void*) noexcept;
  using test_after_wait_hook_t = void (*)(void*, int, uint32_t,
                                          uint32_t) noexcept;
  using test_after_full_hook_t = void (*)(void*) noexcept;
  using test_operation_enter_hook_t = void (*)(void*, bool) noexcept;

  static void set_test_wait_hooks(test_before_wait_hook_t before,
                                  test_after_wait_hook_t after,
                                  void* arg) noexcept {
    test_before_wait_hook_ = before;
    test_after_wait_hook_ = after;
    test_wait_hook_arg_ = arg;
  }

  static void set_test_capacity_wait_hooks(test_after_full_hook_t after_full,
                                           test_before_wait_hook_t before,
                                           test_after_wait_hook_t after,
                                           void* arg) noexcept {
    test_after_full_hook_ = after_full;
    test_before_capacity_wait_hook_ = before;
    test_after_capacity_wait_hook_ = after;
    test_capacity_wait_hook_arg_ = arg;
  }

  static void set_test_operation_enter_hook(test_operation_enter_hook_t hook,
                                            void* arg) noexcept {
    test_operation_enter_hook_ = hook;
    test_operation_enter_hook_arg_ = arg;
  }

  static void set_test_before_consumer_registration_hook(
      test_before_wait_hook_t hook, void* arg) noexcept {
    test_before_consumer_registration_hook_ = hook;
    test_before_consumer_registration_arg_ = arg;
  }

 private:
  inline static test_before_wait_hook_t test_before_wait_hook_ = nullptr;
  inline static test_after_wait_hook_t test_after_wait_hook_ = nullptr;
  inline static void* test_wait_hook_arg_ = nullptr;
  inline static test_after_full_hook_t test_after_full_hook_ = nullptr;
  inline static test_before_wait_hook_t test_before_capacity_wait_hook_ =
      nullptr;
  inline static test_after_wait_hook_t test_after_capacity_wait_hook_ = nullptr;
  inline static void* test_capacity_wait_hook_arg_ = nullptr;
  inline static test_operation_enter_hook_t test_operation_enter_hook_ =
      nullptr;
  inline static void* test_operation_enter_hook_arg_ = nullptr;
  inline static test_before_wait_hook_t
      test_before_consumer_registration_hook_ = nullptr;
  inline static void* test_before_consumer_registration_arg_ = nullptr;
#endif

  byte* base_;
  size_t storage_bytes_;
  size_t slot_capacity_;
  size_t slot_mask_;
  size_t slot_shift_;
  size_t generation_mask_;
  resource_provenance provenance_;

  alignas(cache_line_size) size_t tail_;     // producer reservation ticket
  alignas(cache_line_size) size_t head_;     // consumer claim ticket
  alignas(cache_line_size) size_t reclaim_;  // contiguous completed ticket

  // The high bit freezes new operations; low bits count producers/consumers
  // that entered before the freeze. Because admission and freeze modify one
  // atomic word, neither side can miss the other as in a two-word SB pattern.
  alignas(cache_line_size) size_t operation_state_;
  alignas(cache_line_size) uint32_t wake_seq_;
  alignas(cache_line_size) uint32_t capacity_seq_;
  alignas(cache_line_size) uint32_t consumer_waiters_;
  alignas(cache_line_size) uint32_t producer_waiters_;

  resource_counters counters_;

  mutex reset_mtx_;

  static size_t checked_slot_capacity(size_t bytes) noexcept {
    auto const result = slot_capacity_for_bytes(bytes);
    if (result == 0) trap();
    return result;
  }

  static size_t checked_storage_bytes(size_t slots) noexcept {
    if (slots > ~size_t{0} / slot_size) trap();
    return slots * slot_size;
  }

  static byte* checked_base(byte* base) noexcept {
    if (!base) trap();
    if ((reinterpret_cast<uintptr_t>(base) & (alignof(slot) - 1)) != 0) trap();
    return base;
  }

  static size_t slot_shift_for(size_t slots) noexcept {
    return static_cast<size_t>(
        countr_zero(static_cast<unsigned long long>(slots)));
  }

  slot* slot_at_ticket(size_t ticket) noexcept {
    return reinterpret_cast<slot*>(base_ + (ticket & slot_mask_) * slot_size);
  }

  slot* slot_at_index(size_t index) noexcept {
    return reinterpret_cast<slot*>(base_ + index * slot_size);
  }

  T* element_of(slot* s) noexcept {
    return launder(reinterpret_cast<T*>(s->storage));
  }

  size_t generation_of(size_t ticket) const noexcept {
    return ticket >> slot_shift_;
  }

  size_t sequence_of(size_t ticket, size_t state) const noexcept {
    return (generation_of(ticket) << sequence_state_bits) | state;
  }

  size_t next_free_sequence(size_t ticket) const noexcept {
    auto const next_generation = (generation_of(ticket) + 1) & generation_mask_;
    return next_generation << sequence_state_bits;
  }

  void poison_slot(slot* s) noexcept { OGI_POISON(s->storage, sizeof(T)); }
  void unpoison_slot(slot* s) noexcept { OGI_UNPOISON(s->storage, sizeof(T)); }

  bool try_enter_operation() noexcept {
    auto state = atomic_load(&operation_state_, memory_order::acquire);
    for (;;) {
      if ((state & frozen_bit) != 0) return false;
      if ((state & active_mask) == active_mask) trap();
      if (atomic_compare_exchange_weak(&operation_state_, &state, state + 1,
                                       memory_order::seq_cst,
                                       memory_order::acquire))
        return true;
      detail::cpu_relax();
    }
  }

  void leave_operation() noexcept {
    auto const old =
        atomic_fetch_sub(&operation_state_, size_t{1}, memory_order::release);
    if ((old & active_mask) == 0) trap();
  }

  class operation_guard {
    queue* owner_;

   public:
    explicit operation_guard(queue& owner) noexcept
        : owner_{owner.try_enter_operation() ? &owner : nullptr} {}
    ~operation_guard() noexcept {
      if (owner_) owner_->leave_operation();
    }
    operation_guard(operation_guard const&) = delete;
    operation_guard& operator=(operation_guard const&) = delete;
    explicit operator bool() const noexcept { return owner_ != nullptr; }
  };

  void note_operation_enter(bool consumer) noexcept {
#ifdef OGI_QUEUE_TEST_HOOKS
    if (test_operation_enter_hook_)
      test_operation_enter_hook_(test_operation_enter_hook_arg_, consumer);
#else
    (void)consumer;
#endif
  }

  void advance_work_sequence_and_wake_one() noexcept {
    atomic_fetch_add(&wake_seq_, uint32_t{1}, memory_order::seq_cst);
    // The sequence publication and waiter registration participate in one SC
    // order. If this load observes zero before a racing registration, that
    // waiter necessarily registers after the sequence advance and either its
    // second predicate check sees the item or its futex comparison sees the
    // changed epoch. A non-zero count means a native waiter may be parked.
    if (atomic_load(&consumer_waiters_, memory_order::seq_cst) != 0)
      detail::futex_wake_one(&wake_seq_);
  }

  void advance_capacity_sequence_and_wake(size_t available_slots) noexcept {
    atomic_fetch_add(&capacity_seq_, uint32_t{1}, memory_order::seq_cst);
    auto const waiters = atomic_load(&producer_waiters_, memory_order::seq_cst);
    if (waiters == 0) return;
    if (available_slots == 1)
      detail::futex_wake_one(&capacity_seq_);
    else
      detail::futex_wake_all(&capacity_seq_);
  }

  void notify_all_waiters() noexcept {
    atomic_fetch_add(&wake_seq_, uint32_t{1}, memory_order::seq_cst);
    atomic_fetch_add(&capacity_seq_, uint32_t{1}, memory_order::seq_cst);
    if (atomic_load(&consumer_waiters_, memory_order::seq_cst) != 0)
      detail::futex_wake_all(&wake_seq_);
    if (atomic_load(&producer_waiters_, memory_order::seq_cst) != 0)
      detail::futex_wake_all(&capacity_seq_);
  }

  void wait_on_work_sequence_registered(uint32_t observed) noexcept {
#ifdef OGI_QUEUE_TEST_HOOKS
    if (test_before_wait_hook_) test_before_wait_hook_(test_wait_hook_arg_);
    auto const seq_at_wait = atomic_load(&wake_seq_, memory_order::acquire);
    auto const rc = detail::wait_word_equal(&wake_seq_, observed);
    if (test_after_wait_hook_)
      test_after_wait_hook_(test_wait_hook_arg_, rc, observed, seq_at_wait);
#else
    detail::wait_word_equal(&wake_seq_, observed);
#endif
  }

  void wait_on_capacity_sequence(uint32_t observed) noexcept {
    atomic_fetch_add(&producer_waiters_, uint32_t{1}, memory_order::seq_cst);
    if (atomic_load(&capacity_seq_, memory_order::seq_cst) == observed) {
#ifdef OGI_QUEUE_TEST_HOOKS
      if (test_before_capacity_wait_hook_)
        test_before_capacity_wait_hook_(test_capacity_wait_hook_arg_);
      auto const seq_at_wait =
          atomic_load(&capacity_seq_, memory_order::acquire);
      auto const rc = detail::wait_word_equal(&capacity_seq_, observed);
      if (test_after_capacity_wait_hook_)
        test_after_capacity_wait_hook_(test_capacity_wait_hook_arg_, rc,
                                       observed, seq_at_wait);
#else
      detail::wait_word_equal(&capacity_seq_, observed);
#endif
    }
    atomic_fetch_sub(&producer_waiters_, uint32_t{1}, memory_order::release);
  }

  bool try_reserve(size_t reserved_slots, size_t& ticket) noexcept {
    if (reserved_slots >= slot_capacity_) return false;
    auto const limit = slot_capacity_ - reserved_slots;

    for (;;) {
      auto const reclaimed = atomic_load(&reclaim_, memory_order::acquire);
      auto tail = atomic_load(&tail_, memory_order::acquire);
      if (tail - reclaimed >= limit) return false;
      if (atomic_compare_exchange_weak(&tail_, &tail, tail + 1,
                                       memory_order::acq_rel,
                                       memory_order::acquire)) {
        ticket = tail;
        return true;
      }
      detail::cpu_relax();
    }
  }

  bool try_reserve_batch(size_t reserved_slots, size_t count,
                         size_t& first_ticket) noexcept {
    if (count == 0) {
      first_ticket = atomic_load(&tail_, memory_order::acquire);
      return true;
    }
    if (reserved_slots >= slot_capacity_) return false;
    auto const limit = slot_capacity_ - reserved_slots;
    if (count > limit) return false;

    for (;;) {
      auto const reclaimed = atomic_load(&reclaim_, memory_order::acquire);
      auto tail = atomic_load(&tail_, memory_order::acquire);
      if (tail - reclaimed > limit - count) return false;
      if (atomic_compare_exchange_weak(&tail_, &tail, tail + count,
                                       memory_order::acq_rel,
                                       memory_order::acquire)) {
        first_ticket = tail;
        return true;
      }
      detail::cpu_relax();
    }
  }

  void publish_cancelled(slot* s, size_t ticket) noexcept {
    poison_slot(s);
    atomic_store(&s->sequence, sequence_of(ticket, CANCELLED),
                 memory_order::release);
    advance_work_sequence_and_wake_one();
  }

  template <class... Args>
  void construct_and_publish(slot* s, size_t ticket, Args&&... args) {
    unpoison_slot(s);
    if constexpr (is_nothrow_constructible_v<T, Args&&...>) {
      ::new (static_cast<void*>(s->storage)) T(ogi::forward<Args>(args)...);
    } else {
#if OGI_HOSTED_CXX_RUNTIME
      try {
        ::new (static_cast<void*>(s->storage)) T(ogi::forward<Args>(args)...);
      } catch (...) {
        publish_cancelled(s, ticket);
        throw;
      }
#else
      static_assert(is_nothrow_constructible_v<T, Args&&...>,
                    "throwing queue construction requires ogi::hosted");
#endif
    }
    atomic_store(&s->sequence, sequence_of(ticket, READY),
                 memory_order::release);
    advance_work_sequence_and_wake_one();
  }

  bool reclaim_completed() noexcept {
    for (;;) {
      auto reclaimed = atomic_load(&reclaim_, memory_order::acquire);
      auto const claimed = atomic_load(&head_, memory_order::acquire);
      auto desired = reclaimed;
      while (desired != claimed) {
        auto* s = slot_at_ticket(desired);
        if (atomic_load(&s->sequence, memory_order::acquire) !=
            next_free_sequence(desired))
          break;
        ++desired;
      }
      if (desired == reclaimed) return false;

      if (!atomic_compare_exchange_weak(&reclaim_, &reclaimed, desired,
                                        memory_order::acq_rel,
                                        memory_order::acquire)) {
        detail::cpu_relax();
        continue;
      }
      advance_capacity_sequence_and_wake(desired - reclaimed);
      return true;
    }
  }

  enum class pop_claim : uint8_t { unavailable, cancelled, value };

  pop_claim try_claim_one(T& out) noexcept {
    for (;;) {
      auto head = atomic_load(&head_, memory_order::acquire);
      auto const tail = atomic_load(&tail_, memory_order::acquire);
      if (head == tail) return pop_claim::unavailable;

      auto* s = slot_at_ticket(head);
      auto const state = atomic_load(&s->sequence, memory_order::acquire);
      auto const ready = sequence_of(head, READY);
      auto const cancelled = sequence_of(head, CANCELLED);
      if (state != ready && state != cancelled) return pop_claim::unavailable;

      if (!atomic_compare_exchange_weak(&head_, &head, head + 1,
                                        memory_order::acq_rel,
                                        memory_order::acquire)) {
        detail::cpu_relax();
        continue;
      }

      auto const has_value = state == ready;
      if (has_value) {
        out = ogi::move(*element_of(s));
        element_of(s)->~T();
        poison_slot(s);
      }
      atomic_store(&s->sequence, next_free_sequence(head),
                   memory_order::release);
      counters_.release();
      return has_value ? pop_claim::value : pop_claim::cancelled;
    }
  }

  void freeze_operations() noexcept {
    auto const old =
        atomic_fetch_or(&operation_state_, frozen_bit, memory_order::seq_cst);
    if ((old & frozen_bit) != 0) trap();
    notify_all_waiters();
    while ((atomic_load(&operation_state_, memory_order::seq_cst) &
            active_mask) != 0)
      detail::cpu_relax();
  }

  void unfreeze_operations() noexcept {
    auto const old =
        atomic_fetch_and(&operation_state_, ~frozen_bit, memory_order::release);
    if ((old & frozen_bit) == 0 || (old & active_mask) != 0) trap();
    notify_all_waiters();
  }

  void reset_empty_storage() noexcept {
    auto const first_page_end =
        storage_bytes_ < page_size ? storage_bytes_ : page_size;
    for (size_t index = 0; index < slot_capacity_; ++index) {
      auto const offset = index * slot_size;
      if (offset >= first_page_end) break;
      atomic_store(&slot_at_index(index)->sequence, size_t{0},
                   memory_order::relaxed);
    }

    if (storage_bytes_ > page_size) {
      madvise<capi::ignore_policy>(base_ + page_size,
                                   storage_bytes_ - page_size, madv::dontneed);
    }

    atomic_store(&tail_, size_t{0}, memory_order::relaxed);
    atomic_store(&head_, size_t{0}, memory_order::relaxed);
    atomic_store(&reclaim_, size_t{0}, memory_order::relaxed);
  }

 public:
  explicit queue(byte* base, size_t storage_bytes) noexcept
      : base_{checked_base(base)},
        storage_bytes_{
            checked_storage_bytes(checked_slot_capacity(storage_bytes))},
        slot_capacity_{checked_slot_capacity(storage_bytes)},
        slot_mask_{slot_capacity_ - 1},
        slot_shift_{slot_shift_for(slot_capacity_)},
        generation_mask_{~size_t{0} >> slot_shift_},
        provenance_{},
        tail_{},
        head_{},
        reclaim_{},
        operation_state_{},
        wake_seq_{},
        capacity_seq_{},
        consumer_waiters_{},
        producer_waiters_{},
        counters_{slot_capacity_} {
    auto const first_page_slots =
        (storage_bytes_ < page_size ? storage_bytes_ : page_size) / slot_size;
    for (size_t index = 0; index < first_page_slots; ++index)
      poison_slot(slot_at_index(index));
  }

  explicit queue(prepared_storage prepared) noexcept
      : queue{prepared.data, prepared.bytes} {
    if (prepared.slots != slot_capacity_) trap();
    provenance_ = prepared.provenance;
    for (size_t index = 0; index < slot_capacity_; ++index) {
      auto* current = slot_at_index(index);
      OGI_UNPOISON(current, sizeof(slot));
      ::new (static_cast<void*>(current)) slot{};
      atomic_store(&current->sequence, size_t{0}, memory_order::relaxed);
      poison_slot(current);
    }
  }

  ~queue() noexcept {
    if (atomic_load(&operation_state_, memory_order::acquire) != 0) trap();
    if (consumer_waiter_count() != 0 || producer_waiter_count() != 0) trap();

    auto const reclaimed = atomic_load(&reclaim_, memory_order::relaxed);
    auto head = atomic_load(&head_, memory_order::relaxed);
    auto const tail = atomic_load(&tail_, memory_order::relaxed);
    if (reclaimed != head) trap();

    while (head != tail) {
      auto* s = slot_at_ticket(head);
      auto const state = atomic_load(&s->sequence, memory_order::relaxed);
      if (state == sequence_of(head, READY)) {
        element_of(s)->~T();
      } else if (state != sequence_of(head, CANCELLED)) {
        trap();
      }
      poison_slot(s);
      ++head;
    }
  }

  queue(queue const&) = delete;
  queue& operator=(queue const&) = delete;

  size_t capacity() const noexcept { return slot_capacity_; }
  size_t storage_bytes() const noexcept { return storage_bytes_; }
  resource_snapshot snapshot() const noexcept { return counters_.snapshot(); }
  resource_provenance provenance() const noexcept { return provenance_; }

  size_t size() const noexcept {
    auto const reclaimed = atomic_load(&reclaim_, memory_order::acquire);
    auto const tail = atomic_load(&tail_, memory_order::acquire);
    auto const live = tail - reclaimed;
    return live <= slot_capacity_ ? live : slot_capacity_;
  }

  bool empty() const noexcept { return size() == 0; }

  template <class... Args>
  expected<void, resource_errc> try_emplace_result_reserved(
      size_t reserved_slots, Args&&... args) {
    operation_guard operation{*this};
    if (!operation) {
      counters_.record_rejection();
      return unexpected{resource_errc::closed};
    }
    note_operation_enter(false);

    if (!counters_.try_acquire())
      return unexpected{resource_errc::capacity_exhausted};

    size_t ticket;
    if (!try_reserve(reserved_slots, ticket)) {
      counters_.release();
      counters_.record_rejection();
      return unexpected{resource_errc::capacity_exhausted};
    }
    auto* s = slot_at_ticket(ticket);
    if (atomic_load(&s->sequence, memory_order::acquire) !=
        sequence_of(ticket, FREE))
      trap();

    construct_and_publish(s, ticket, ogi::forward<Args>(args)...);
    return {};
  }

  template <class... Args>
  bool try_emplace_reserved(size_t reserved_slots, Args&&... args) {
    return static_cast<bool>(try_emplace_result_reserved(
        reserved_slots, ogi::forward<Args>(args)...));
  }

  template <class... Args>
  bool try_emplace(Args&&... args) {
    return try_emplace_reserved(0, ogi::forward<Args>(args)...);
  }

  bool try_push_reserved(size_t reserved_slots, T const& value) {
    return try_emplace_reserved(reserved_slots, value);
  }

  bool try_push_reserved(size_t reserved_slots, T&& value) {
    return try_emplace_reserved(reserved_slots, ogi::move(value));
  }

  bool try_push(T const& value) { return try_push_reserved(0, value); }
  bool try_push(T&& value) { return try_push_reserved(0, ogi::move(value)); }

  [[nodiscard]] expected<void, resource_errc> try_push_result(T const& value) {
    return try_emplace_result_reserved(0, value);
  }

  [[nodiscard]] expected<void, resource_errc> try_push_result(T&& value) {
    return try_emplace_result_reserved(0, ogi::move(value));
  }

  // All-or-none ticket admission. Values are moved only after the complete
  // contiguous range is reserved. Restricting this primitive to nothrow moves
  // guarantees that every admitted ticket is published exactly once.
  [[nodiscard]] expected<size_t, resource_errc> try_push_batch(
      T* values, size_t count) noexcept
    requires(is_nothrow_constructible_v<T, T &&>)
  {
    if (count != 0 && values == nullptr)
      return unexpected{resource_errc::invalid_region};
    if (count == 0) return size_t{0};
    operation_guard operation{*this};
    if (!operation) {
      counters_.record_rejection();
      return unexpected{resource_errc::closed};
    }
    note_operation_enter(false);
    if (!counters_.try_acquire(count))
      return unexpected{resource_errc::capacity_exhausted};

    size_t first{};
    if (!try_reserve_batch(0, count, first)) {
      counters_.release(count);
      counters_.record_rejection();
      return unexpected{resource_errc::capacity_exhausted};
    }
    for (size_t i = 0; i < count; ++i) {
      auto ticket = first + i;
      auto* s = slot_at_ticket(ticket);
      if (atomic_load(&s->sequence, memory_order::acquire) !=
          sequence_of(ticket, FREE))
        trap();
      unpoison_slot(s);
      ::new (static_cast<void*>(s->storage)) T(ogi::move(values[i]));
      atomic_store(&s->sequence, sequence_of(ticket, READY),
                   memory_order::release);
    }
    advance_work_sequence_and_wake_one();
    return count;
  }

  template <class... Args>
  void wait_emplace_reserved(size_t reserved_slots, Args&&... args) {
    if (reserved_slots >= slot_capacity_) trap();
    for (;;) {
      if (try_emplace_reserved(reserved_slots, ogi::forward<Args>(args)...))
        return;
#ifdef OGI_QUEUE_TEST_HOOKS
      if (test_after_full_hook_)
        test_after_full_hook_(test_capacity_wait_hook_arg_);
#endif
      auto const epoch = capacity_epoch();
      if (try_emplace_reserved(reserved_slots, ogi::forward<Args>(args)...))
        return;
      if (capacity_epoch() == epoch) wait_capacity_change(epoch);
    }
  }

  template <class... Args>
  void wait_emplace(Args&&... args) {
    wait_emplace_reserved(0, ogi::forward<Args>(args)...);
  }

  void wait_push_reserved(size_t reserved_slots, T const& value) {
    wait_emplace_reserved(reserved_slots, value);
  }

  void wait_push_reserved(size_t reserved_slots, T&& value) {
    wait_emplace_reserved(reserved_slots, ogi::move(value));
  }

  void wait_push(T const& value) { wait_push_reserved(0, value); }
  void wait_push(T&& value) { wait_push_reserved(0, ogi::move(value)); }

  template <class... Args>
  void emplace_or_trap(Args&&... args) {
    if (!try_emplace(ogi::forward<Args>(args)...)) trap();
  }

  void push_or_trap(T const& value) {
    if (!try_push(value)) trap();
  }

  void push_or_trap(T&& value) {
    if (!try_push(ogi::move(value))) trap();
  }

  // Compatibility aliases. New code should choose try_*, wait_*, or the
  // explicit *_or_trap tier.
  template <class... Args>
  void emplace(Args&&... args) {
    emplace_or_trap(ogi::forward<Args>(args)...);
  }
  void push(T const& value) { push_or_trap(value); }
  void push(T&& value) { push_or_trap(ogi::move(value)); }

  bool try_pop(T& out) noexcept {
    if (atomic_load(&head_, memory_order::acquire) ==
        atomic_load(&tail_, memory_order::acquire))
      return false;
    operation_guard operation{*this};
    if (!operation) return false;
    note_operation_enter(true);

    bool claimed = false;
    for (;;) {
      auto const result = try_claim_one(out);
      if (result == pop_claim::unavailable) {
        if (claimed) (void)reclaim_completed();
        return false;
      }
      claimed = true;
      if (result == pop_claim::value) {
        (void)reclaim_completed();
        // A wake caused by an out-of-order publication can be consumed while
        // an earlier reserved ticket is still unpublished.  Once that earlier
        // ticket becomes consumable, the woken thread returns after one value;
        // pass a baton so already-ready successors cannot remain behind a
        // sleeping consumer with no publication left to wake it.  The helper
        // gates the native wake on registered waiter presence.
        advance_work_sequence_and_wake_one();
        return true;
      }
    }
  }

  size_t try_pop_batch(T* output, size_t maximum) noexcept {
    if (maximum != 0 && output == nullptr) trap();
    if (maximum == 0 || atomic_load(&head_, memory_order::acquire) ==
                            atomic_load(&tail_, memory_order::acquire))
      return 0;
    operation_guard operation{*this};
    if (!operation) return 0;
    note_operation_enter(true);

    size_t count = 0;
    bool claimed = false;
    while (count < maximum) {
      auto const result = try_claim_one(output[count]);
      if (result == pop_claim::unavailable) break;
      claimed = true;
      if (result == pop_claim::value) ++count;
    }
    if (claimed) (void)reclaim_completed();
    if (count != 0) advance_work_sequence_and_wake_one();
    return count;
  }

  void pop(T& out) noexcept {
    for (;;) {
      auto const observed = atomic_load(&wake_seq_, memory_order::acquire);
      if (try_pop(out)) return;

      // Register then recheck the sequence in the same SC order used by the
      // publisher's sequence/count pair. A publisher ordered before this
      // registration changes the epoch, so this thread unregisters and
      // retries. A publisher ordered after it observes the count and wakes.
#ifdef OGI_QUEUE_TEST_HOOKS
      if (test_before_consumer_registration_hook_)
        test_before_consumer_registration_hook_(
            test_before_consumer_registration_arg_);
#endif
      atomic_fetch_add(&consumer_waiters_, uint32_t{1}, memory_order::seq_cst);
      if (atomic_load(&wake_seq_, memory_order::seq_cst) != observed) {
        atomic_fetch_sub(&consumer_waiters_, uint32_t{1},
                         memory_order::release);
        continue;
      }
      wait_on_work_sequence_registered(observed);
      atomic_fetch_sub(&consumer_waiters_, uint32_t{1}, memory_order::release);
    }
  }

  uint32_t capacity_epoch() const noexcept {
    return atomic_load(&capacity_seq_, memory_order::acquire);
  }

  void wait_capacity_change(uint32_t epoch) noexcept {
    wait_on_capacity_sequence(epoch);
  }

  void notify_capacity_waiters() noexcept {
    atomic_fetch_add(&capacity_seq_, uint32_t{1}, memory_order::seq_cst);
    if (atomic_load(&producer_waiters_, memory_order::seq_cst) != 0)
      detail::futex_wake_all(&capacity_seq_);
  }

  void notify_consumer_waiters() noexcept {
    atomic_fetch_add(&wake_seq_, uint32_t{1}, memory_order::seq_cst);
    if (atomic_load(&consumer_waiters_, memory_order::seq_cst) != 0)
      detail::futex_wake_all(&wake_seq_);
  }

  uint32_t producer_waiter_count() const noexcept {
    return atomic_load(&producer_waiters_, memory_order::acquire);
  }

  uint32_t consumer_waiter_count() const noexcept {
    return atomic_load(&consumer_waiters_, memory_order::acquire);
  }

#ifdef OGI_QUEUE_TEST_HOOKS
  uint32_t test_work_epoch() const noexcept {
    return atomic_load(&wake_seq_, memory_order::acquire);
  }
#endif

  // Optional maintenance only: freeze new operations, wait for entrants that
  // won before the freeze, and rebase/release pages iff live occupancy is zero.
  // Ring reuse never calls or depends on this operation.
  bool try_reset() noexcept {
    unique_lock<mutex> lock{reset_mtx_};
    freeze_operations();
    auto const tail = atomic_load(&tail_, memory_order::relaxed);
    auto const head = atomic_load(&head_, memory_order::relaxed);
    auto const reclaimed = atomic_load(&reclaim_, memory_order::relaxed);
    auto const can_reset = tail == head && head == reclaimed;
    if (can_reset) reset_empty_storage();
    unfreeze_operations();
    return can_reset;
  }

#ifdef OGI_QUEUE_TEST_HOOKS
  // Rebase an empty, externally quiescent test queue to an arbitrary ticket and
  // initialize the next complete generation window. This makes size_t wrap and
  // per-slot generation transitions deterministic without billions of ops.
  void test_seed_empty(size_t first_ticket) noexcept {
    unique_lock<mutex> lock{reset_mtx_};
    freeze_operations();
    auto const tail = atomic_load(&tail_, memory_order::relaxed);
    auto const head = atomic_load(&head_, memory_order::relaxed);
    auto const reclaimed = atomic_load(&reclaim_, memory_order::relaxed);
    if (tail != head || head != reclaimed) trap();
    for (size_t i = 0; i < slot_capacity_; ++i) {
      auto const ticket = first_ticket + i;
      atomic_store(&slot_at_ticket(ticket)->sequence, sequence_of(ticket, FREE),
                   memory_order::relaxed);
    }
    atomic_store(&tail_, first_ticket, memory_order::relaxed);
    atomic_store(&head_, first_ticket, memory_order::relaxed);
    atomic_store(&reclaim_, first_ticket, memory_order::relaxed);
    unfreeze_operations();
  }

  size_t test_tail_ticket() const noexcept {
    return atomic_load(&tail_, memory_order::acquire);
  }

  size_t test_head_ticket() const noexcept {
    return atomic_load(&head_, memory_order::acquire);
  }

  size_t test_reclaim_ticket() const noexcept {
    return atomic_load(&reclaim_, memory_order::acquire);
  }

  bool test_is_frozen() const noexcept {
    return (atomic_load(&operation_state_, memory_order::acquire) &
            frozen_bit) != 0;
  }
#endif
};

}  // namespace ogi
