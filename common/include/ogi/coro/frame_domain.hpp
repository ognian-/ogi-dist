#pragma once

#include <new>
#include <stdlib.h>
#include <string.h>

#include <ogi/concepts.hpp>
#include <ogi/expected.hpp>
#include <ogi/pthread/key.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/resource_domain.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

struct frame_domain_storage_tag {};

enum class frame_oversize_policy : uint8_t {
  reject,
  planned_page_class,
  caller_supplied_fallback,
};

struct frame_class_options {
  size_t usable_bytes{};
  size_t block_count{};
  size_t alignment{64};
};

inline constexpr size_t no_frame_class = static_cast<size_t>(-1);

struct frame_domain_options {
  const frame_class_options* classes{};
  size_t class_count{};
  frame_oversize_policy oversize_policy{frame_oversize_policy::reject};
  size_t page_class_index{no_frame_class};
  allocation_domain_ref fallback{};
  size_t reservation_capacity{4};
  size_t fallback_frame_capacity{};
};

struct frame_domain_descriptor {
  size_t class_count{};
  size_t slot_count{};
  size_t maximum_frame_bytes{};
  size_t maximum_alignment{1};
  size_t reservation_capacity{};
  size_t fallback_frame_capacity{};
  frame_oversize_policy oversize_policy{frame_oversize_policy::reject};
  size_t page_class_index{no_frame_class};
  resource_provenance provenance{};
};

struct frame_class_snapshot {
  size_t class_index{no_frame_class};
  size_t usable_bytes{};
  size_t stride{};
  size_t alignment{1};
  resource_snapshot slots{};

  constexpr bool operator==(const frame_class_snapshot&) const noexcept =
      default;
};

namespace frame_domain_detail {

struct domain_state;

struct allocation_footer {
  domain_state* owner{};
  allocation_block fallback_block{};
  size_t class_index{no_frame_class};
  size_t requested_bytes{};
};

struct class_state {
  spinlock lock{};
  byte* free_head{};
  size_t usable_bytes{};
  size_t stride{};
  size_t alignment{1};
  size_t capacity{};
  size_t available{};
  size_t high_water{};
  size_t rejections{};
};

inline void record_class_rejection(class_state& cls) noexcept {
  auto observed = atomic_load(&cls.rejections, memory_order::relaxed);
  for (;;) {
    auto const desired = observed == resource_detail::max_size
                             ? resource_detail::max_size
                             : observed + 1;
    if (atomic_compare_exchange_weak(&cls.rejections, &observed, desired,
                                     memory_order::relaxed,
                                     memory_order::relaxed))
      return;
  }
}

inline void update_class_high_water(class_state& cls, size_t current) noexcept {
  auto observed = atomic_load(&cls.high_water, memory_order::relaxed);
  while (observed < current &&
         !atomic_compare_exchange_weak(&cls.high_water, &observed, current,
                                       memory_order::relaxed,
                                       memory_order::relaxed)) {
  }
}

struct reservation_state {
  spinlock lock{};
  domain_state* owner{};
  byte* free_head{};
  size_t class_index{no_frame_class};
  size_t remaining{};
  size_t generation{};
  bool active{};
};

struct domain_state {
  class_state* classes{};
  size_t class_count{};
  reservation_state* reservations{};
  size_t reservation_capacity{};
  spinlock reservation_lock{};
  size_t next_reservation_generation{1};
  frame_oversize_policy oversize_policy{frame_oversize_policy::reject};
  size_t page_class_index{no_frame_class};
  allocation_domain_ref fallback{};
  size_t fallback_frame_capacity{};
  spinlock fallback_lock{};
  resource_provenance provenance{};
  resource_counters counters{};
  resource_counters fallback_counters{};

  explicit domain_state(size_t slots, size_t fallback_slots) noexcept
      : counters{slots}, fallback_counters{fallback_slots} {}
};

inline void store_next(byte* block, byte* next) noexcept {
  OGI_UNPOISON(block, sizeof(next));
  memcpy(block, &next, sizeof(next));
}

inline byte* load_next(byte* block) noexcept {
  byte* next{};
  OGI_UNPOISON(block, sizeof(next));
  memcpy(&next, block, sizeof(next));
  return next;
}

inline void mark_free(byte* block, size_t stride, byte* next) noexcept {
  OGI_POISON(block, stride);
  store_next(block, next);
}

inline void write_footer(byte* block, size_t requested,
                         allocation_footer footer) noexcept {
  OGI_UNPOISON(block, requested + sizeof(footer));
  memcpy(block + requested, &footer, sizeof(footer));
}

inline allocation_footer read_footer(void* ptr, size_t requested) noexcept {
  allocation_footer footer{};
  auto* address = static_cast<byte*>(ptr) + requested;
  OGI_UNPOISON(address, sizeof(footer));
  memcpy(&footer, address, sizeof(footer));
  return footer;
}

[[nodiscard]] constexpr expected<void, resource_errc> validate_options(
    frame_domain_options options) noexcept {
  if (options.class_count == 0)
    return unexpected{resource_errc::insufficient_slots};
  // GCC's UBSan instrumentation currently makes a known-non-null static array
  // pointer comparison non-constant. Runtime plans still need the defensive
  // null check; a constant-evaluated nonempty plan necessarily dereferences
  // its class array below.
  if !consteval {
    if (options.classes == nullptr)
      return unexpected{resource_errc::insufficient_slots};
  }

  size_t prior_size{};
  for (size_t i = 0; i < options.class_count; ++i) {
    auto const& cls = options.classes[i];
    if (cls.usable_bytes == 0 || cls.block_count == 0)
      return unexpected{resource_errc::insufficient_slots};
    if (i != 0 && cls.usable_bytes <= prior_size)
      return unexpected{resource_errc::policy_mismatch};
    if (!resource_detail::valid_alignment(cls.alignment) ||
        cls.alignment < alignof(magic::max_align_t))
      return unexpected{resource_errc::invalid_alignment};
    prior_size = cls.usable_bytes;
  }

  switch (options.oversize_policy) {
    case frame_oversize_policy::reject:
      if (options.page_class_index != no_frame_class ||
          options.fallback.valid() || options.fallback_frame_capacity != 0)
        return unexpected{resource_errc::policy_mismatch};
      break;
    case frame_oversize_policy::planned_page_class:
      if (options.page_class_index >= options.class_count ||
          options.page_class_index + 1 != options.class_count ||
          options.fallback.valid() || options.fallback_frame_capacity != 0)
        return unexpected{resource_errc::policy_mismatch};
      if (options.classes[options.page_class_index].alignment < size_t{4096} ||
          (options.classes[options.page_class_index].usable_bytes &
           size_t{4095}) != 0)
        return unexpected{resource_errc::invalid_alignment};
      break;
    case frame_oversize_policy::caller_supplied_fallback:
      if (options.page_class_index != no_frame_class ||
          !options.fallback.valid() || options.fallback_frame_capacity == 0)
        return unexpected{resource_errc::policy_mismatch};
      if (!options.fallback.is_sealed_safe())
        return unexpected{resource_errc::policy_mismatch};
      break;
    default:
      return unexpected{resource_errc::unsupported_resource};
  }
  return {};
}

[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
requirements(frame_domain_options options) noexcept {
  auto valid = validate_options(options);
  if (!valid) return unexpected{valid.error()};

  resource_requirements result{};
  result.alignment = alignof(domain_state);
  if (alignof(class_state) > result.alignment)
    result.alignment = alignof(class_state);
  if (alignof(reservation_state) > result.alignment)
    result.alignment = alignof(reservation_state);
  result.object_count = 1;

  size_t offset = sizeof(domain_state);
  if (!resource_detail::checked_align_up(offset, alignof(class_state), offset))
    return unexpected{resource_errc::arithmetic_overflow};
  size_t class_bytes{};
  if (!resource_detail::checked_multiply(sizeof(class_state),
                                         options.class_count, class_bytes) ||
      !resource_detail::checked_add(offset, class_bytes, offset) ||
      !resource_detail::checked_add(result.object_count, options.class_count,
                                    result.object_count))
    return unexpected{resource_errc::arithmetic_overflow};
  if (!resource_detail::checked_align_up(offset, alignof(reservation_state),
                                         offset))
    return unexpected{resource_errc::arithmetic_overflow};
  size_t reservation_bytes{};
  if (!resource_detail::checked_multiply(sizeof(reservation_state),
                                         options.reservation_capacity,
                                         reservation_bytes) ||
      !resource_detail::checked_add(offset, reservation_bytes, offset) ||
      !resource_detail::checked_add(result.object_count,
                                    options.reservation_capacity,
                                    result.object_count))
    return unexpected{resource_errc::arithmetic_overflow};
  result.metadata_bytes = offset;

  for (size_t i = 0; i < options.class_count; ++i) {
    auto const& cls = options.classes[i];
    size_t payload{};
    size_t stride{};
    size_t bytes{};
    if (!resource_detail::checked_add(cls.usable_bytes,
                                      sizeof(allocation_footer), payload) ||
        !resource_detail::checked_align_up(payload, cls.alignment, stride) ||
        !resource_detail::checked_align_up(offset, cls.alignment, offset) ||
        !resource_detail::checked_multiply(stride, cls.block_count, bytes) ||
        !resource_detail::checked_add(offset, bytes, offset) ||
        !resource_detail::checked_add(result.committed_bytes, bytes,
                                      result.committed_bytes) ||
        !resource_detail::checked_add(result.slot_count, cls.block_count,
                                      result.slot_count))
      return unexpected{resource_errc::arithmetic_overflow};
    if (cls.alignment > result.alignment) result.alignment = cls.alignment;
  }
  if (!resource_detail::checked_add(result.slot_count,
                                    options.fallback_frame_capacity,
                                    result.slot_count))
    return unexpected{resource_errc::arithmetic_overflow};
  result.backing_bytes = offset;
  return result;
}

inline size_t select_class(domain_state const* state, size_t bytes) noexcept {
  for (size_t i = 0; i < state->class_count; ++i) {
    if (bytes <= state->classes[i].usable_bytes) return i;
  }
  return no_frame_class;
}

inline void record_provider_error(resource_counters& counters,
                                  resource_errc error) noexcept {
  switch (error) {
    case resource_errc::insufficient_bytes:
    case resource_errc::insufficient_slots:
    case resource_errc::layout_capacity_exhausted:
    case resource_errc::unsupported_resource:
    case resource_errc::capacity_exhausted:
    case resource_errc::closed:
    case resource_errc::base_rejected:
      counters.record_rejection();
      return;
    default:
      counters.record_failure();
      return;
  }
}

inline expected<byte*, resource_errc> pop_class(domain_state* state,
                                                size_t class_index,
                                                size_t requested) noexcept {
  auto& cls = state->classes[class_index];
  cls.lock.lock();
  auto* block = cls.free_head;
  if (!block) {
    record_class_rejection(cls);
    cls.lock.unlock();
    state->counters.record_rejection();
    return unexpected{resource_errc::capacity_exhausted};
  }
  cls.free_head = load_next(block);
  auto available = atomic_load(&cls.available, memory_order::relaxed);
  if (available == 0) trap();
  --available;
  update_class_high_water(cls, cls.capacity - available);
  atomic_store(&cls.available, available, memory_order::release);
  cls.lock.unlock();

  if (!state->counters.try_acquire()) trap();
  OGI_UNPOISON(block, cls.stride);
  write_footer(block, requested,
               allocation_footer{state, {}, class_index, requested});
  return block;
}

inline expected<byte*, resource_errc> allocate(domain_state* state,
                                               size_t bytes) noexcept {
  if (!state || bytes == 0) return unexpected{resource_errc::invalid_region};
  auto const class_index = select_class(state, bytes);
  if (class_index != no_frame_class)
    return pop_class(state, class_index, bytes);

  if (state->oversize_policy !=
      frame_oversize_policy::caller_supplied_fallback) {
    state->counters.record_rejection();
    return unexpected{resource_errc::unsupported_resource};
  }

  size_t total{};
  if (!resource_detail::checked_add(bytes, sizeof(allocation_footer), total)) {
    state->counters.record_failure();
    return unexpected{resource_errc::arithmetic_overflow};
  }
  if (!state->fallback_counters.try_acquire()) {
    state->counters.record_rejection();
    return unexpected{resource_errc::capacity_exhausted};
  }
  if (!state->counters.try_acquire()) {
    state->fallback_counters.release();
    trap();
  }
  state->fallback_lock.lock();
  auto block = state->fallback.try_allocate(
      allocation_request{total, alignof(magic::max_align_t)});
  state->fallback_lock.unlock();
  if (!block) {
    state->counters.release();
    state->fallback_counters.release();
    record_provider_error(state->counters, block.error());
    return unexpected{block.error()};
  }

  size_t block_end{};
  auto const address =
      static_cast<size_t>(reinterpret_cast<uintptr_t>(block->data));
  resource_errc shape_error{};
  bool invalid_shape{};
  if (!block->data || block->bytes < total ||
      !resource_detail::checked_add(address, total, block_end)) {
    shape_error = resource_errc::invalid_region;
    invalid_shape = true;
  } else if (!resource_detail::valid_alignment(block->alignment) ||
             block->alignment < alignof(magic::max_align_t) ||
             (address & (block->alignment - 1)) != 0) {
    shape_error = resource_errc::invalid_alignment;
    invalid_shape = true;
  }
  if (invalid_shape) {
    state->fallback_lock.lock();
    auto released = state->fallback.try_deallocate(*block);
    state->fallback_lock.unlock();
    state->counters.release();
    state->fallback_counters.release();
    state->counters.record_failure();
    if (!released) state->counters.record_failure();
    return unexpected{shape_error};
  }
  state->counters.record_fallback();
  write_footer(block->data, bytes,
               allocation_footer{state, *block, no_frame_class, bytes});
  return block->data;
}

inline expected<void, resource_errc> deallocate(void* ptr,
                                                size_t bytes) noexcept {
  if (!ptr || bytes == 0)
    return unexpected{resource_errc::invalid_deallocation};
  auto footer = read_footer(ptr, bytes);
  auto* state = footer.owner;
  if (!state || footer.requested_bytes != bytes)
    return unexpected{resource_errc::invalid_deallocation};

  if (footer.class_index == no_frame_class) {
    state->fallback_lock.lock();
    auto released = state->fallback.try_deallocate(footer.fallback_block);
    state->fallback_lock.unlock();
    if (!released) {
      state->counters.record_failure();
      return released;
    }
    state->counters.release();
    state->fallback_counters.release();
    return {};
  }
  if (footer.class_index >= state->class_count)
    return unexpected{resource_errc::invalid_deallocation};

  auto& cls = state->classes[footer.class_index];
  auto* block = static_cast<byte*>(ptr);
  cls.lock.lock();
  auto* next = cls.free_head;
  mark_free(block, cls.stride, next);
  cls.free_head = block;
  auto available = atomic_load(&cls.available, memory_order::relaxed);
  if (available == cls.capacity) trap();
  atomic_store(&cls.available, available + 1, memory_order::release);
  cls.lock.unlock();
  state->counters.release();
  return {};
}

}  // namespace frame_domain_detail

class frame_domain_ref;
class frame_reservation;

// Copyable reference to reservation state stored inside the caller-backed
// domain. A promise may retain this reference across token moves and thread
// hops; the owning frame_reservation must still outlive every such promise.
class frame_reservation_ref {
  frame_domain_detail::reservation_state* state_{};
  size_t generation_{};

  friend class frame_domain_ref;
  friend class frame_reservation;

  explicit constexpr frame_reservation_ref(
      frame_domain_detail::reservation_state* state, size_t generation) noexcept
      : state_{state}, generation_{generation} {}

 public:
  constexpr frame_reservation_ref() noexcept = default;
  constexpr frame_reservation_ref(nullptr_t) noexcept
      : frame_reservation_ref{} {}

  [[nodiscard]] constexpr bool valid() const noexcept {
    return state_ != nullptr;
  }
  explicit constexpr operator bool() const noexcept { return valid(); }
  constexpr bool operator==(frame_reservation_ref const&) const noexcept =
      default;

  [[nodiscard]] frame_domain_ref domain() const noexcept;
  [[nodiscard]] size_t remaining() const noexcept;
  [[nodiscard]] size_t maximum_frame_bytes() const noexcept;
  [[nodiscard]] expected<void*, resource_errc> try_allocate(
      size_t bytes) const noexcept;

  // Internal pthread-TLS bridge. Reservation state is domain-owned and stable
  // even when the move-only owning token changes address.
  [[nodiscard]] constexpr void* opaque_state() const noexcept { return state_; }
  [[nodiscard]] static frame_reservation_ref from_opaque_state(
      void* state) noexcept {
    auto* reservation =
        static_cast<frame_domain_detail::reservation_state*>(state);
    if (!reservation) return {};
    reservation->lock.lock();
    auto result =
        reservation->active
            ? frame_reservation_ref{reservation, reservation->generation}
            : frame_reservation_ref{};
    reservation->lock.unlock();
    return result;
  }
};

class frame_domain_ref {
  frame_domain_detail::domain_state* state_{};

  friend class frame_domain;
  friend class frame_reservation;
  friend class frame_reservation_ref;

  explicit constexpr frame_domain_ref(
      frame_domain_detail::domain_state* state) noexcept
      : state_{state} {}

 public:
  constexpr frame_domain_ref() noexcept = default;
  constexpr frame_domain_ref(nullptr_t) noexcept : frame_domain_ref{} {}

  [[nodiscard]] constexpr bool valid() const noexcept {
    return state_ != nullptr;
  }
  explicit constexpr operator bool() const noexcept { return valid(); }
  constexpr bool operator==(frame_domain_ref const&) const noexcept = default;

  // Internal TLS bridge. The state is stored in caller backing and therefore
  // remains stable across wrapper moves and cross-thread coroutine resumes.
  [[nodiscard]] constexpr void* opaque_state() const noexcept { return state_; }
  [[nodiscard]] static constexpr frame_domain_ref from_opaque_state(
      void* state) noexcept {
    return frame_domain_ref{
        static_cast<frame_domain_detail::domain_state*>(state)};
  }

  [[nodiscard]] expected<void*, resource_errc> try_allocate(
      size_t bytes) const noexcept {
    auto result = frame_domain_detail::allocate(state_, bytes);
    if (!result) return unexpected{result.error()};
    return static_cast<void*>(*result);
  }

  [[nodiscard]] static expected<void, resource_errc> try_deallocate(
      void* ptr, size_t bytes) noexcept {
    return frame_domain_detail::deallocate(ptr, bytes);
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return state_ ? state_->counters.snapshot() : resource_snapshot{};
  }

  [[nodiscard]] expected<frame_class_snapshot, resource_errc> class_snapshot(
      size_t class_index) const noexcept {
    if (!state_) return unexpected{resource_errc::invalid_region};
    if (class_index >= state_->class_count)
      return unexpected{resource_errc::insufficient_slots};
    auto const& cls = state_->classes[class_index];
    frame_class_snapshot result{
        class_index,
        cls.usable_bytes,
        cls.stride,
        cls.alignment,
        resource_snapshot{
            .current = cls.capacity -
                       atomic_load(&cls.available, memory_order::acquire),
            .capacity = cls.capacity,
            .high_water = atomic_load(&cls.high_water, memory_order::acquire),
            .rejections = atomic_load(&cls.rejections, memory_order::acquire),
        },
    };
    return result;
  }

  [[nodiscard]] frame_domain_descriptor descriptor() const noexcept {
    if (!state_) return {};
    frame_domain_descriptor result{};
    result.class_count = state_->class_count;
    result.reservation_capacity = state_->reservation_capacity;
    result.fallback_frame_capacity = state_->fallback_frame_capacity;
    result.oversize_policy = state_->oversize_policy;
    result.page_class_index = state_->page_class_index;
    result.provenance = state_->provenance;
    for (size_t i = 0; i < state_->class_count; ++i) {
      auto const& cls = state_->classes[i];
      result.slot_count += cls.capacity;
      result.maximum_frame_bytes = cls.usable_bytes;
      if (cls.alignment > result.maximum_alignment)
        result.maximum_alignment = cls.alignment;
    }
    result.slot_count += state_->fallback_frame_capacity;
    return result;
  }

  [[nodiscard]] expected<frame_reservation, resource_errc> try_reserve(
      size_t count, size_t maximum_frame_bytes) const noexcept;
};

inline frame_domain_ref frame_reservation_ref::domain() const noexcept {
  if (!state_) return {};
  state_->lock.lock();
  auto* owner = state_->active && state_->generation == generation_
                    ? state_->owner
                    : nullptr;
  state_->lock.unlock();
  return frame_domain_ref{owner};
}

inline size_t frame_reservation_ref::remaining() const noexcept {
  if (!state_) return 0;
  state_->lock.lock();
  auto result = state_->active && state_->generation == generation_
                    ? state_->remaining
                    : size_t{};
  state_->lock.unlock();
  return result;
}

inline size_t frame_reservation_ref::maximum_frame_bytes() const noexcept {
  if (!state_) return 0;
  state_->lock.lock();
  size_t result{};
  if (state_->active && state_->generation == generation_ && state_->owner &&
      state_->class_index < state_->owner->class_count)
    result = state_->owner->classes[state_->class_index].usable_bytes;
  state_->lock.unlock();
  return result;
}

inline expected<void*, resource_errc> frame_reservation_ref::try_allocate(
    size_t bytes) const noexcept {
  if (!state_) return unexpected{resource_errc::invalid_region};
  state_->lock.lock();
  if (!state_->active || state_->generation != generation_ || !state_->owner) {
    state_->lock.unlock();
    return unexpected{resource_errc::invalid_region};
  }
  auto* owner = state_->owner;
  if (state_->remaining == 0) {
    state_->lock.unlock();
    owner->counters.record_rejection();
    return unexpected{resource_errc::capacity_exhausted};
  }
  if (state_->class_index >= owner->class_count) trap();
  auto const class_index = state_->class_index;
  auto& cls = owner->classes[class_index];
  if (bytes == 0 || bytes > cls.usable_bytes) {
    state_->lock.unlock();
    owner->counters.record_rejection();
    return unexpected{resource_errc::unsupported_resource};
  }
  auto* block = state_->free_head;
  if (!block) trap();
  state_->free_head = frame_domain_detail::load_next(block);
  --state_->remaining;
  state_->lock.unlock();

  OGI_UNPOISON(block, cls.stride);
  frame_domain_detail::write_footer(
      block, bytes,
      frame_domain_detail::allocation_footer{owner, {}, class_index, bytes});
  return static_cast<void*>(block);
}

class frame_reservation {
  frame_reservation_ref ref_{};
  size_t reserved_{};

  friend class frame_domain_ref;

  constexpr frame_reservation(frame_reservation_ref ref, size_t count) noexcept
      : ref_{ref}, reserved_{count} {}

  void release_unused() noexcept {
    if (!ref_) return;
    auto* reservation = ref_.state_;
    // owner is fixed when the domain is prepared and never changes across
    // reservation generations.
    auto* owner = reservation->owner;
    if (!owner) trap();
    owner->reservation_lock.lock();
    reservation->lock.lock();
    if (!reservation->active || reservation->generation != ref_.generation_ ||
        reservation->owner != owner)
      trap();
    if (reservation->class_index >= owner->class_count) trap();
    auto& cls = owner->classes[reservation->class_index];
    auto* head = reservation->free_head;
    auto remaining = reservation->remaining;
    reservation->free_head = nullptr;
    reservation->remaining = 0;

    cls.lock.lock();
    while (head) {
      auto* block = head;
      head = frame_domain_detail::load_next(block);
      frame_domain_detail::mark_free(block, cls.stride, cls.free_head);
      cls.free_head = block;
      auto available = atomic_load(&cls.available, memory_order::relaxed);
      if (available == cls.capacity) trap();
      atomic_store(&cls.available, available + 1, memory_order::release);
    }
    cls.lock.unlock();
    if (remaining) owner->counters.release(remaining);
    reservation->active = false;
    reservation->lock.unlock();
    owner->reservation_lock.unlock();
    ref_ = {};
  }

 public:
  constexpr frame_reservation() noexcept = default;
  frame_reservation(frame_reservation const&) = delete;
  frame_reservation& operator=(frame_reservation const&) = delete;

  frame_reservation(frame_reservation&& other) noexcept
      : ref_{exchange(other.ref_, frame_reservation_ref{})},
        reserved_{exchange(other.reserved_, size_t{})} {}

  frame_reservation& operator=(frame_reservation&& other) noexcept {
    if (this != &other) {
      release_unused();
      ref_ = exchange(other.ref_, frame_reservation_ref{});
      reserved_ = exchange(other.reserved_, size_t{});
    }
    return *this;
  }

  ~frame_reservation() noexcept { release_unused(); }

  [[nodiscard]] constexpr bool valid() const noexcept { return ref_.valid(); }
  explicit constexpr operator bool() const noexcept { return valid(); }
  [[nodiscard]] constexpr size_t reserved() const noexcept { return reserved_; }
  [[nodiscard]] size_t remaining() const noexcept { return ref_.remaining(); }
  [[nodiscard]] size_t maximum_frame_bytes() const noexcept {
    return ref_.maximum_frame_bytes();
  }
  [[nodiscard]] frame_domain_ref domain() const noexcept {
    return ref_.domain();
  }
  [[nodiscard]] constexpr frame_reservation_ref reference() const noexcept {
    return ref_;
  }

  [[nodiscard]] expected<void*, resource_errc> try_allocate(
      size_t bytes) noexcept {
    return ref_.try_allocate(bytes);
  }
};

inline expected<frame_reservation, resource_errc> frame_domain_ref::try_reserve(
    size_t count, size_t maximum_frame_bytes) const noexcept {
  if (!state_ || count == 0 || maximum_frame_bytes == 0)
    return unexpected{resource_errc::invalid_region};
  auto const class_index =
      frame_domain_detail::select_class(state_, maximum_frame_bytes);
  if (class_index == no_frame_class) {
    state_->counters.record_rejection();
    return unexpected{resource_errc::unsupported_resource};
  }

  state_->reservation_lock.lock();
  frame_domain_detail::reservation_state* reservation{};
  for (size_t i = 0; i < state_->reservation_capacity; ++i) {
    if (!state_->reservations[i].active) {
      reservation = state_->reservations + i;
      break;
    }
  }
  if (!reservation) {
    state_->reservation_lock.unlock();
    state_->counters.record_rejection();
    return unexpected{resource_errc::capacity_exhausted};
  }

  reservation->lock.lock();
  auto& cls = state_->classes[class_index];
  cls.lock.lock();
  auto available = atomic_load(&cls.available, memory_order::relaxed);
  if (available < count) {
    frame_domain_detail::record_class_rejection(cls);
    cls.lock.unlock();
    reservation->lock.unlock();
    state_->reservation_lock.unlock();
    state_->counters.record_rejection();
    return unexpected{resource_errc::capacity_exhausted};
  }
  if (!state_->counters.try_acquire(count)) {
    cls.lock.unlock();
    reservation->lock.unlock();
    state_->reservation_lock.unlock();
    trap();
  }

  byte* reserved_head{};
  for (size_t i = 0; i < count; ++i) {
    auto* block = cls.free_head;
    if (!block) trap();
    cls.free_head = frame_domain_detail::load_next(block);
    frame_domain_detail::store_next(block, reserved_head);
    reserved_head = block;
  }
  available -= count;
  frame_domain_detail::update_class_high_water(cls, cls.capacity - available);
  atomic_store(&cls.available, available, memory_order::release);

  auto generation = state_->next_reservation_generation++;
  if (generation == 0) generation = state_->next_reservation_generation++;
  if (reservation->owner != state_) trap();
  reservation->free_head = reserved_head;
  reservation->class_index = class_index;
  reservation->remaining = count;
  reservation->generation = generation;
  reservation->active = true;
  cls.lock.unlock();
  reservation->lock.unlock();
  state_->reservation_lock.unlock();
  return frame_reservation{frame_reservation_ref{reservation, generation},
                           count};
}

class frame_domain {
 public:
  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(frame_domain_options options) noexcept {
    return frame_domain_detail::requirements(options);
  }

  [[nodiscard]] static expected<frame_domain_ref, resource_errc> try_prepare(
      borrowed_region<frame_domain_storage_tag> region,
      frame_domain_options options) noexcept {
    auto required = requirements(options);
    if (!required) return unexpected{required.error()};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};

    // A prior frame-domain lifetime may have left its free blocks poisoned.
    // Re-preparation is the allocator's explicit ownership transition back to
    // live storage, so make the complete admitted region addressable before
    // constructing metadata or choosing a different class layout.
    OGI_UNPOISON(region.data(), required->backing_bytes);
    auto* state = ::new (static_cast<void*>(region.data()))
        frame_domain_detail::domain_state{required->slot_count,
                                          options.fallback_frame_capacity};
    size_t offset = sizeof(*state);
    if (!resource_detail::checked_align_up(
            offset, alignof(frame_domain_detail::class_state), offset))
      trap();
    auto* classes = reinterpret_cast<frame_domain_detail::class_state*>(
        region.data() + offset);
    state->classes = classes;
    state->class_count = options.class_count;
    state->reservation_capacity = options.reservation_capacity;
    state->fallback_frame_capacity = options.fallback_frame_capacity;
    state->oversize_policy = options.oversize_policy;
    state->page_class_index = options.page_class_index;
    state->fallback = options.fallback;
    state->provenance = region.provenance();
    offset += sizeof(*classes) * options.class_count;

    if (!resource_detail::checked_align_up(
            offset, alignof(frame_domain_detail::reservation_state), offset))
      trap();
    auto* reservations =
        reinterpret_cast<frame_domain_detail::reservation_state*>(
            region.data() + offset);
    state->reservations = reservations;
    for (size_t i = 0; i < options.reservation_capacity; ++i) {
      auto* reservation = ::new (static_cast<void*>(reservations + i))
          frame_domain_detail::reservation_state{};
      reservation->owner = state;
    }
    offset += sizeof(*reservations) * options.reservation_capacity;

    for (size_t i = 0; i < options.class_count; ++i) {
      auto const& spec = options.classes[i];
      size_t payload{};
      size_t stride{};
      if (!resource_detail::checked_add(
              spec.usable_bytes, sizeof(frame_domain_detail::allocation_footer),
              payload) ||
          !resource_detail::checked_align_up(payload, spec.alignment, stride) ||
          !resource_detail::checked_align_up(offset, spec.alignment, offset))
        trap();
      auto* cls = ::new (static_cast<void*>(classes + i))
          frame_domain_detail::class_state{};
      cls->usable_bytes = spec.usable_bytes;
      cls->stride = stride;
      cls->alignment = spec.alignment;
      cls->capacity = spec.block_count;
      atomic_store(&cls->available, spec.block_count, memory_order::relaxed);
      cls->free_head = nullptr;
      for (size_t j = spec.block_count; j != 0; --j) {
        auto* block = region.data() + offset + (j - 1) * stride;
        frame_domain_detail::mark_free(block, stride, cls->free_head);
        cls->free_head = block;
      }
      offset += stride * spec.block_count;
    }
    if (offset != required->backing_bytes) trap();
    return frame_domain_ref{state};
  }
};

namespace detail {

struct frame_allocation_context {
  frame_domain_ref domain{};
  frame_reservation_ref reservation{};
  resource_errc error{resource_errc::capacity_exhausted};
  bool failed{};
};

inline process_thread_key<frame_allocation_context>
    tls_frame_allocation_context{};
inline process_thread_key<frame_domain_detail::domain_state>
    tls_current_frame_domain{};
inline process_thread_key<frame_domain_detail::reservation_state>
    tls_current_frame_reservation{};

inline frame_allocation_context* current_frame_allocation_context() noexcept {
  return tls_frame_allocation_context.get();
}

}  // namespace detail

inline frame_domain_ref current_frame_domain() noexcept {
  auto* context = detail::current_frame_allocation_context();
  if (context) return context->domain;
  return frame_domain_ref::from_opaque_state(
      detail::tls_current_frame_domain.get());
}

inline frame_reservation_ref current_frame_reservation() noexcept {
  auto* context = detail::current_frame_allocation_context();
  if (context) return context->reservation;
  return frame_reservation_ref::from_opaque_state(
      detail::tls_current_frame_reservation.get());
}

namespace detail {

inline void restore_current_frame_context(
    frame_domain_ref domain, frame_reservation_ref reservation = {}) noexcept {
  tls_current_frame_domain.set(
      static_cast<frame_domain_detail::domain_state*>(domain.opaque_state()));
  tls_current_frame_reservation.set(
      static_cast<frame_domain_detail::reservation_state*>(
          reservation.opaque_state()));
}

inline void restore_current_frame_domain(frame_domain_ref domain) noexcept {
  restore_current_frame_context(domain);
}

inline void clear_current_frame_context() noexcept {
  restore_current_frame_context({});
}

}  // namespace detail

class scoped_frame_domain {
  detail::frame_allocation_context context_{};
  detail::frame_allocation_context* previous_{};
  frame_domain_ref previous_domain_{};
  frame_reservation_ref previous_reservation_{};
  bool installed_{};

 public:
  explicit scoped_frame_domain(frame_domain_ref domain) noexcept
      : scoped_frame_domain{domain, {}} {}

  scoped_frame_domain(frame_domain_ref domain,
                      frame_reservation_ref reservation) noexcept
      : context_{domain, reservation, resource_errc::capacity_exhausted, false},
        previous_{detail::current_frame_allocation_context()},
        previous_domain_{current_frame_domain()},
        previous_reservation_{current_frame_reservation()},
        installed_{domain.valid()} {
    if (installed_) {
      if (reservation && reservation.domain() != domain) trap();
      detail::tls_frame_allocation_context.set(&context_);
      detail::restore_current_frame_context(domain, reservation);
    }
  }

  scoped_frame_domain(scoped_frame_domain const&) = delete;
  scoped_frame_domain& operator=(scoped_frame_domain const&) = delete;

  ~scoped_frame_domain() noexcept {
    if (installed_) {
      detail::tls_frame_allocation_context.set(previous_);
      detail::restore_current_frame_context(previous_domain_,
                                            previous_reservation_);
    }
  }

  [[nodiscard]] bool failed() const noexcept { return context_.failed; }
  [[nodiscard]] resource_errc error() const noexcept { return context_.error; }
};

class scoped_frame_reservation {
  detail::frame_allocation_context context_{};
  detail::frame_allocation_context* previous_{};
  frame_domain_ref previous_domain_{};
  frame_reservation_ref previous_reservation_{};
  bool installed_{};

 public:
  explicit scoped_frame_reservation(frame_reservation& reservation) noexcept
      : scoped_frame_reservation{reservation.reference()} {}

  explicit scoped_frame_reservation(frame_reservation_ref reservation) noexcept
      : context_{reservation.domain(), reservation,
                 resource_errc::capacity_exhausted, false},
        previous_{detail::current_frame_allocation_context()},
        previous_domain_{current_frame_domain()},
        previous_reservation_{current_frame_reservation()},
        installed_{reservation.valid()} {
    if (installed_) {
      detail::tls_frame_allocation_context.set(&context_);
      detail::restore_current_frame_context(reservation.domain(), reservation);
    }
  }

  scoped_frame_reservation(scoped_frame_reservation const&) = delete;
  scoped_frame_reservation& operator=(scoped_frame_reservation const&) = delete;

  ~scoped_frame_reservation() noexcept {
    if (installed_) {
      detail::tls_frame_allocation_context.set(previous_);
      detail::restore_current_frame_context(previous_domain_,
                                            previous_reservation_);
    }
  }

  [[nodiscard]] bool failed() const noexcept { return context_.failed; }
  [[nodiscard]] resource_errc error() const noexcept { return context_.error; }
};

// Planned provider: allocation is legal only under an explicit domain or
// reservation scope. Failure is returned to the coroutine through
// get_return_object_on_allocation_failure(); it never falls back to global
// allocation or mapping.
struct planned_frame_provider {
  static constexpr bool planned = true;

  [[nodiscard]] static void* try_allocate(size_t bytes) noexcept {
    auto* context = detail::current_frame_allocation_context();
    if (!context) {
      auto reservation = current_frame_reservation();
      if (reservation) {
        auto result = reservation.try_allocate(bytes);
        return result ? *result : nullptr;
      }
      auto domain = current_frame_domain();
      if (!domain) return nullptr;
      auto result = domain.try_allocate(bytes);
      return result ? *result : nullptr;
    }
    expected<void*, resource_errc> result =
        context->reservation ? context->reservation.try_allocate(bytes)
                             : context->domain.try_allocate(bytes);
    if (!result) {
      context->failed = true;
      context->error = result.error();
      return nullptr;
    }
    return *result;
  }

  static void deallocate(void* ptr, size_t bytes) noexcept {
    auto result = frame_domain_ref::try_deallocate(ptr, bytes);
    if (!result) trap();
  }
};

// Explicit compatibility providers. They are intentionally not sealed-safe
// and remain visible in dependency evidence until the strict hosted-runtime
// ABI is removed. Unlike the former recycling/page choices, they have no
// process singleton and no leaked mapped state.
struct hosted_frame_provider {
  static constexpr bool planned = false;

  [[nodiscard]] static void* try_allocate(size_t bytes) noexcept {
    return ::malloc(bytes);
  }
  static void deallocate(void* ptr, size_t) noexcept { ::free(ptr); }
};

struct hosted_cache_aligned_frame_provider {
  static constexpr bool planned = false;
  static constexpr size_t alignment = 64;

  [[nodiscard]] static void* try_allocate(size_t bytes) noexcept {
    void* result{};
    return ::posix_memalign(&result, alignment, bytes) == 0 ? result : nullptr;
  }
  static void deallocate(void* ptr, size_t) noexcept { ::free(ptr); }
};

struct hosted_page_aligned_frame_provider {
  static constexpr bool planned = false;
  static constexpr size_t alignment = 4096;

  [[nodiscard]] static void* try_allocate(size_t bytes) noexcept {
    void* result{};
    return ::posix_memalign(&result, alignment, bytes) == 0 ? result : nullptr;
  }
  static void deallocate(void* ptr, size_t) noexcept { ::free(ptr); }
};

template <class Provider>
concept FrameProvider = requires(void* ptr, size_t bytes) {
  { Provider::planned } -> SameAs<const bool&>;
  { Provider::try_allocate(bytes) } -> SameAs<void*>;
  { Provider::deallocate(ptr, bytes) };
  requires noexcept(Provider::try_allocate(bytes));
  requires noexcept(Provider::deallocate(ptr, bytes));
};

template <class Factory>
using frame_factory_result_t = decltype(declval<Factory>()());

template <class Factory>
  requires requires(frame_factory_result_t<Factory>& value) {
    static_cast<bool>(value);
  }
[[nodiscard]] auto try_invoke_frame_factory(frame_reservation_ref reservation,
                                            Factory&& factory)
    -> expected<frame_factory_result_t<Factory>, resource_errc> {
  if (!reservation) return unexpected{resource_errc::invalid_region};
  scoped_frame_reservation scope{reservation};
  auto value = static_cast<Factory&&>(factory)();
  if (!static_cast<bool>(value))
    return unexpected{scope.failed() ? scope.error()
                                     : resource_errc::capacity_exhausted};
  return ogi::move(value);
}

template <class Factory>
  requires requires(frame_factory_result_t<Factory>& value) {
    static_cast<bool>(value);
  }
[[nodiscard]] auto try_invoke_frame_factory(frame_reservation& reservation,
                                            Factory&& factory)
    -> expected<frame_factory_result_t<Factory>, resource_errc> {
  return try_invoke_frame_factory(reservation.reference(),
                                  static_cast<Factory&&>(factory));
}

// The callback is not invoked until the complete reservation succeeds. This
// is the primitive used by lazy task-group builders: the callback normally
// returns an object that owns the moved reservation alongside the not-yet-run
// tasks it creates from it.
template <class Factory>
using reserved_factory_result_t =
    decltype(declval<Factory>()(declval<frame_reservation&&>()));

template <class Factory>
[[nodiscard]] auto try_with_frame_reservation(frame_domain_ref domain,
                                              size_t frame_count,
                                              size_t maximum_frame_bytes,
                                              Factory&& factory)
    -> expected<reserved_factory_result_t<Factory>, resource_errc> {
  auto reservation = domain.try_reserve(frame_count, maximum_frame_bytes);
  if (!reservation) return unexpected{reservation.error()};
  return static_cast<Factory&&>(factory)(ogi::move(*reservation));
}

[[nodiscard]] constexpr expected<size_t, resource_errc> task_fanout_frame_count(
    size_t child_count, size_t management_blocks = 0) noexcept {
  size_t children_and_forks{};
  size_t with_root{};
  size_t total{};
  if (!resource_detail::checked_multiply(child_count, size_t{2},
                                         children_and_forks) ||
      !resource_detail::checked_add(children_and_forks, size_t{1}, with_root) ||
      !resource_detail::checked_add(with_root, management_blocks, total))
    return unexpected{resource_errc::arithmetic_overflow};
  return total;
}

}  // namespace ogi
