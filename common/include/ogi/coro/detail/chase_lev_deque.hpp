#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/cache_line.hpp>
#include <ogi/mman.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

#ifdef OGI_TEST_CHASE_LEV_DEQUE_HOOKS
namespace detail {
struct chase_lev_deque_test_hooks {
  void (*before_owner_last_cas)(void*) noexcept = nullptr;
  void (*before_thief_cas)(void*) noexcept = nullptr;
  void* context = nullptr;
  void (*before_thief_array_load)(void*) noexcept = nullptr;
  void (*before_thief_bottom_load)(void*) noexcept = nullptr;
  void (*before_thief_slot_load)(void*) noexcept = nullptr;
  void (*before_grow_array_publish)(void*) noexcept = nullptr;
};

inline chase_lev_deque_test_hooks* chase_lev_deque_active_test_hooks = nullptr;

inline void chase_lev_deque_before_owner_last_cas_hook() noexcept {
  auto* hooks =
      atomic_load(&chase_lev_deque_active_test_hooks, memory_order::acquire);
  if (hooks && hooks->before_owner_last_cas)
    hooks->before_owner_last_cas(hooks->context);
}

inline void chase_lev_deque_before_thief_cas_hook() noexcept {
  auto* hooks =
      atomic_load(&chase_lev_deque_active_test_hooks, memory_order::acquire);
  if (hooks && hooks->before_thief_cas) hooks->before_thief_cas(hooks->context);
}

inline void chase_lev_deque_before_thief_array_load_hook() noexcept {
  auto* hooks =
      atomic_load(&chase_lev_deque_active_test_hooks, memory_order::acquire);
  if (hooks && hooks->before_thief_array_load)
    hooks->before_thief_array_load(hooks->context);
}

inline void chase_lev_deque_before_thief_bottom_load_hook() noexcept {
  auto* hooks =
      atomic_load(&chase_lev_deque_active_test_hooks, memory_order::acquire);
  if (hooks && hooks->before_thief_bottom_load)
    hooks->before_thief_bottom_load(hooks->context);
}

inline void chase_lev_deque_before_thief_slot_load_hook() noexcept {
  auto* hooks =
      atomic_load(&chase_lev_deque_active_test_hooks, memory_order::acquire);
  if (hooks && hooks->before_thief_slot_load)
    hooks->before_thief_slot_load(hooks->context);
}

inline void chase_lev_deque_before_grow_array_publish_hook() noexcept {
  auto* hooks =
      atomic_load(&chase_lev_deque_active_test_hooks, memory_order::acquire);
  if (hooks && hooks->before_grow_array_publish)
    hooks->before_grow_array_publish(hooks->context);
}
}  // namespace detail
#endif

// ── chase_lev_deque ──────────────────────────────────────────────
//
// Single-owner / multi-thief work deque storing std::coroutine_handle<>.
// Only the owning worker may call try_push(), push(), or pop(); violating that
// owner-only contract is outside the API contract.  Any worker may call
// steal(). Destruction requires all owners/thieves to have stopped and joined.
//
// Capacity contract: planned construction requires finite power-of-two initial
// and maximum capacities and prepartitions every doubling generation in one
// caller-owned region. try_push_result() grows only into those generations and
// returns capacity_exhausted at the maximum. owned_chase_lev_deque retains the
// compatibility mapping path, including max_capacity == 0 for no project-
// imposed limit. push() remains a trapping wrapper.
//
// Memory-order summary:
//
// | edge / operation | ordering | reason |
// | --- | --- | --- |
// | owner slot store -> bottom_ advance | relaxed slot, release bottom_ | The
// |   bottom_ release publishes the initialized slot. |
// | thief non-empty decision | acquire bottom_ | Synchronizes with the owner
// |   push release before the thief reads the array and slot. |
// | thief array load after bottom_ | acquire array_ | A thief that observes a
// |   post-grow bottom_ cannot read the pre-grow array for that index. |
// | owner grow publication | release array_ before release bottom_ | The copied
// |   array is visible before any bottom_ value exposes slots requiring it. |
// | owner pop empty precheck / restore | acquire top_, release bottom_ restore
// | |   bottom_ is decremented only after a safe precheck and restored on the
// |   empty-after-decrement and last-element CAS-loss paths. |
// | owner pop fence/CAS and thief CAS | seq_cst | Provides the classic total
// |   order for the last-element owner-pop / thief-steal race. |
// | CAS failure paths | discard pre-read handle | Ownership transfers only to
// |   the successful top_ CAS; failed paths must not resume or destroy it. |
// | owner-only reads/writes | relaxed where annotated | The owner is the sole
// |   writer of bottom_ and the only grower; thieves still need acquire/CAS
// |   before consuming any slot. |

inline constexpr size_t default_work_deque_capacity = 1024;
inline constexpr size_t legacy_work_deque_capacity = size_t{1} << 16;
inline constexpr size_t default_work_deque_max_capacity = size_t{0};

struct chase_lev_deque_storage_tag {};

struct chase_lev_deque_options {
  size_t initial_capacity = default_work_deque_capacity;
  size_t max_capacity = default_work_deque_capacity;
};

class chase_lev_deque {
 public:
  static constexpr size_t default_capacity = default_work_deque_capacity;
  static constexpr size_t default_max_capacity =
      default_work_deque_max_capacity;

 private:
  using index_type = uint64_t;
  static_assert(atomic_always_lock_free(sizeof(index_type), nullptr),
                "chase_lev_deque requires lock-free index atomics");
  static_assert(atomic_always_lock_free(sizeof(void*), nullptr),
                "chase_lev_deque requires lock-free pointer/slot atomics");
  static constexpr index_type max_index = ~index_type{0};
  // Keep the monotonic counters in the lower half of uint64_t.  Normal runs
  // cannot approach this range, and trapping here keeps unsigned differences
  // and grow-copy index arithmetic from silently spanning a wrap boundary.
  static constexpr index_type counter_unsafe_start = max_index / 2 + 1;

  static constexpr bool is_power_of_two(size_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
  }

  struct circular_array {
    size_t capacity;
    size_t mask;
    size_t byte_size;
    circular_array* previous;
    circular_array* planned_next;

    void** slots() noexcept { return reinterpret_cast<void**>(this + 1); }
    void* const* slots() const noexcept {
      return reinterpret_cast<void* const*>(this + 1);
    }

    void put_address(index_type index, void* address) noexcept {
      // Slot accesses are relaxed: bottom_/top_ publication and CAS ownership
      // transfer provide the inter-thread ordering for the handle stored here.
      atomic_store(slots() + (static_cast<size_t>(index) & mask), address,
                   memory_order::relaxed);
    }

    void* get_address(index_type index) const noexcept {
      // A loaded address is only usable after the caller wins the relevant
      // ownership protocol.  Failed CAS paths discard the pre-read value.
      return atomic_load(slots() + (static_cast<size_t>(index) & mask),
                         memory_order::relaxed);
    }

    void put(index_type index, std::coroutine_handle<> h) noexcept {
      put_address(index, h.address());
    }

    std::coroutine_handle<> get(index_type index) const noexcept {
      void* address = get_address(index);
      if (!address) return {};
      return std::coroutine_handle<>::from_address(address);
    }

    static size_t checked_byte_size(size_t capacity) noexcept {
      if (!chase_lev_deque::is_power_of_two(capacity)) trap();
      if (capacity > (~size_t{0} - sizeof(circular_array)) / sizeof(void*))
        trap();
      return sizeof(circular_array) + capacity * sizeof(void*);
    }

    static constexpr expected<size_t, resource_errc> try_byte_size(
        size_t capacity) noexcept {
      if (!chase_lev_deque::is_power_of_two(capacity))
        return unexpected{resource_errc::insufficient_slots};
      if (capacity >
          (resource_detail::max_size - sizeof(circular_array)) / sizeof(void*))
        return unexpected{resource_errc::arithmetic_overflow};
      return sizeof(circular_array) + capacity * sizeof(void*);
    }

    void initialize_slots() noexcept {
      auto* slot = slots();
      for (size_t i = 0; i < capacity; ++i) {
        new (static_cast<void*>(slot + i)) void*;
        atomic_store(slot + i, static_cast<void*>(nullptr),
                     memory_order::relaxed);
      }
    }

    static circular_array* allocate(
        size_t capacity, circular_array* previous = nullptr) noexcept {
      size_t const bytes = checked_byte_size(capacity);
      auto* mem = static_cast<circular_array*>(
          mmap<capi::trap_policy>(nullptr, bytes, {prot::read, prot::write},
                                  {map_flag::private_, map_flag::anon}, -1, 0));
      auto* array = new (static_cast<void*>(mem))
          circular_array{capacity, capacity - 1, bytes, previous, nullptr};
      array->initialize_slots();

      return array;
    }

    static void deallocate(circular_array* array) noexcept {
      if (!array) return;
      size_t const bytes = array->byte_size;
      array->~circular_array();
      munmap<capi::ignore_policy>(array, bytes);
    }
  };

  circular_array* array_;
  circular_array* planned_first_;
  size_t initial_capacity_;  // construction-time capacity
  size_t max_capacity_;      // 0 means unlimited
  bool owns_arrays_;
  resource_provenance provenance_;

  alignas(cache_line_size) index_type bottom_;  // owner push/pop end
  alignas(cache_line_size) index_type top_;     // thief steal end
  resource_counters counters_;

  static size_t checked_capacity(size_t capacity) noexcept {
    // checked_byte_size() traps unless capacity is a non-zero power of two and
    // the mmap-backed slot storage size is representable.
    (void)circular_array::checked_byte_size(capacity);
    return capacity;
  }

  static size_t checked_max_capacity(size_t initial_capacity,
                                     size_t max_capacity) noexcept {
    if (max_capacity == 0) return 0;
    // A non-zero maximum follows the same power-of-two/allocation validation
    // and must not be smaller than the initial array.
    (void)circular_array::checked_byte_size(max_capacity);
    if (max_capacity < initial_capacity) trap();
    return max_capacity;
  }

  static constexpr expected<void, resource_errc> validate_planned_options(
      chase_lev_deque_options options) noexcept {
    if (options.max_capacity == 0)
      return unexpected{resource_errc::policy_mismatch};
    if (!is_power_of_two(options.initial_capacity) ||
        !is_power_of_two(options.max_capacity))
      return unexpected{resource_errc::insufficient_slots};
    if (options.max_capacity < options.initial_capacity)
      return unexpected{resource_errc::insufficient_slots};
    auto initial_bytes =
        circular_array::try_byte_size(options.initial_capacity);
    if (!initial_bytes) return unexpected{initial_bytes.error()};
    auto maximum_bytes = circular_array::try_byte_size(options.max_capacity);
    if (!maximum_bytes) return unexpected{maximum_bytes.error()};
    return {};
  }

  static constexpr expected<resource_requirements, resource_errc>
  planned_requirements(chase_lev_deque_options options) noexcept {
    auto valid = validate_planned_options(options);
    if (!valid) return unexpected{valid.error()};

    size_t bytes{};
    size_t slots{};
    size_t generations{};
    for (size_t capacity = options.initial_capacity;;) {
      size_t aligned{};
      auto array_bytes = circular_array::try_byte_size(capacity);
      if (!array_bytes) return unexpected{array_bytes.error()};
      if (!resource_detail::checked_align_up(bytes, alignof(circular_array),
                                             aligned) ||
          !resource_detail::checked_add(aligned, *array_bytes, bytes) ||
          !resource_detail::checked_add(slots, capacity, slots) ||
          !resource_detail::checked_add(generations, size_t{1}, generations))
        return unexpected{resource_errc::arithmetic_overflow};
      if (capacity == options.max_capacity) break;
      if (capacity > options.max_capacity / 2)
        return unexpected{resource_errc::arithmetic_overflow};
      capacity *= 2;
    }

    resource_requirements result{};
    result.backing_bytes = bytes;
    result.committed_bytes = bytes;
    result.object_count = generations;
    result.slot_count = slots;
    result.alignment = alignof(circular_array);
    return result;
  }

  void initialize_planned_arrays(byte* storage,
                                 chase_lev_deque_options options) noexcept {
    circular_array* previous = nullptr;
    size_t offset{};
    for (size_t capacity = options.initial_capacity;;) {
      if (!resource_detail::checked_align_up(offset, alignof(circular_array),
                                             offset))
        trap();
      auto array_bytes = circular_array::try_byte_size(capacity);
      if (!array_bytes) trap();
      auto* current = new (static_cast<void*>(storage + offset)) circular_array{
          capacity, capacity - 1, *array_bytes, previous, nullptr};
      current->initialize_slots();
      if (previous)
        previous->planned_next = current;
      else
        planned_first_ = current;
      previous = current;
      offset += *array_bytes;
      if (capacity == options.max_capacity) break;
      capacity *= 2;
    }
    array_ = planned_first_;
  }

  static index_type as_index_capacity(size_t capacity) noexcept {
    return static_cast<index_type>(capacity);
  }

  static void check_can_advance(index_type bottom) noexcept {
    if (bottom >= counter_unsafe_start - 1) trap();
  }

  static void check_restored_not_inverted(index_type restored_bottom,
                                          index_type observed_top) noexcept {
    if (restored_bottom < observed_top) trap();
  }

  size_t grown_capacity(size_t current_capacity,
                        index_type active_count) const noexcept {
    if (max_capacity_ != 0 && current_capacity >= max_capacity_) return 0;

    if (current_capacity > ~size_t{0} / 2) trap();
    size_t next = current_capacity * 2;
    if (max_capacity_ != 0 && next > max_capacity_) next = max_capacity_;

    // The Chase-Lev invariant normally makes one doubling enough: growth is
    // entered only when active_count == current_capacity.  If an acquire load
    // of top_ is conservative while thieves have already advanced it, keep the
    // copied interval safe by growing until the sampled interval plus the new
    // push fits, or report the configured max-capacity limit.
    while (static_cast<index_type>(next) <= active_count) {
      if (max_capacity_ != 0 && next >= max_capacity_) return 0;
      if (next > ~size_t{0} / 2) trap();
      next *= 2;
      if (max_capacity_ != 0 && next > max_capacity_) next = max_capacity_;
    }

    (void)circular_array::checked_byte_size(next);
    return next;
  }

  circular_array* grow(circular_array* old_array, index_type top,
                       index_type bottom) noexcept {
    auto const active_count = bottom - top;
    size_t const next_capacity =
        grown_capacity(old_array->capacity, active_count);
    if (next_capacity == 0) return nullptr;

    circular_array* new_array = nullptr;
    if (owns_arrays_) {
      new_array = circular_array::allocate(next_capacity, old_array);
      counters_.record_mapping();
    } else {
      new_array = old_array->planned_next;
      while (new_array && new_array->capacity < next_capacity)
        new_array = new_array->planned_next;
      if (!new_array || new_array->capacity != next_capacity) trap();
      if (new_array->previous != old_array) trap();
    }
    for (index_type offset = 0; offset < active_count; ++offset) {
      auto const index = top + offset;
      new_array->put_address(index, old_array->get_address(index));
    }

    // Publish the copied array before any later bottom_ release store can make
    // an index outside old_array's capacity visible.  Old arrays remain linked
    // through previous and are reclaimed only at deque destruction, so thieves
    // that captured an old top/bottom/array tuple before this store can still
    // finish safely.
#ifdef OGI_TEST_CHASE_LEV_DEQUE_HOOKS
    detail::chase_lev_deque_before_grow_array_publish_hook();
#endif
    atomic_store(&array_, new_array, memory_order::release);
    return new_array;
  }

 public:
  struct prepared_storage {
    byte* data{};
    size_t bytes{};
    chase_lev_deque_options options{};
    resource_provenance provenance{};
  };

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(chase_lev_deque_options options) noexcept {
    return planned_requirements(options);
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(borrowed_region<chase_lev_deque_storage_tag> region,
              chase_lev_deque_options options) noexcept {
    auto required = planned_requirements(options);
    if (!required) return unexpected{required.error()};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};
    return prepared_storage{region.data(), required->backing_bytes, options,
                            region.provenance()};
  }

  explicit chase_lev_deque(prepared_storage prepared) noexcept
      : array_{nullptr},
        planned_first_{nullptr},
        initial_capacity_{prepared.options.initial_capacity},
        max_capacity_{prepared.options.max_capacity},
        owns_arrays_{false},
        provenance_{prepared.provenance},
        bottom_{0},
        top_{0},
        counters_{max_capacity_} {
    auto required = planned_requirements(prepared.options);
    if (!required || prepared.data == nullptr ||
        prepared.bytes != required->backing_bytes ||
        (reinterpret_cast<uintptr_t>(prepared.data) &
         (required->alignment - 1)) != 0)
      trap();
    initialize_planned_arrays(prepared.data, prepared.options);
  }

 protected:
  struct owned_storage_t {};

  explicit chase_lev_deque(owned_storage_t, size_t initial_capacity,
                           size_t max_capacity) noexcept
      : array_{circular_array::allocate(checked_capacity(initial_capacity))},
        planned_first_{nullptr},
        initial_capacity_{array_->capacity},
        max_capacity_{checked_max_capacity(initial_capacity_, max_capacity)},
        owns_arrays_{true},
        provenance_{},
        bottom_{0},
        top_{0},
        counters_{max_capacity_ == 0 ? resource_detail::max_size
                                     : max_capacity_} {
    counters_.record_mapping();
  }

 public:
  ~chase_lev_deque() noexcept {
    if (owns_arrays_) {
      auto* array = array_;
      while (array) {
        auto* previous = array->previous;
        circular_array::deallocate(array);
        array = previous;
      }
    } else {
      auto* array = planned_first_;
      while (array) {
        auto* next = array->planned_next;
        array->~circular_array();
        array = next;
      }
    }
  }

  chase_lev_deque(const chase_lev_deque&) = delete;
  chase_lev_deque& operator=(const chase_lev_deque&) = delete;

  // ── owner operations ──────────────────────────────────────────

  [[nodiscard]] expected<void, resource_errc> try_push_result(
      std::coroutine_handle<> h) noexcept {
    if (!counters_.try_acquire())
      return unexpected{resource_errc::capacity_exhausted};
    // Owner-only fast path: bottom_ is written only by this owner, while top_
    // is acquire-loaded so a concurrent thief's successful CAS is considered
    // before deciding whether the current array is full and must grow.
    auto const b = atomic_load(&bottom_, memory_order::relaxed);
    auto t = atomic_load(&top_, memory_order::acquire);
    if (b < t) trap();
    check_can_advance(b);

    auto* array = atomic_load(&array_, memory_order::relaxed);
    if (b - t >= as_index_capacity(array->capacity)) {
      array = grow(array, t, b);
      if (!array) {
        // A thief may have advanced top_ after the first sample.  Take one
        // fresh sample before reporting the configured max-capacity limit so a
        // stale top_ does not force an avoidable spill/rejection.
        t = atomic_load(&top_, memory_order::acquire);
        if (b < t) trap();
        array = atomic_load(&array_, memory_order::relaxed);
        if (b - t >= as_index_capacity(array->capacity)) {
          array = grow(array, t, b);
          if (!array) {
            counters_.release();
            counters_.record_rejection();
            return unexpected{resource_errc::capacity_exhausted};
          }
        }
      }
    }

    // Publish protocol: initialize the slot first, then release-store the new
    // bottom.  If this push grew the deque, grow() has already release-
    // published the copied array; a thief that acquire-loads this new bottom_
    // value must then load array_ and see the grown array (or a later one)
    // before indexing a slot that only exists in the grown capacity.
    array->put(b, h);
    atomic_store(&bottom_, b + 1, memory_order::release);
    return {};
  }

  bool try_push(std::coroutine_handle<> h) noexcept {
    return static_cast<bool>(try_push_result(h));
  }

  void push(std::coroutine_handle<> h) noexcept {
    if (!try_push(h)) trap();
  }

  std::coroutine_handle<> pop() noexcept {
    auto const b = atomic_load(&bottom_, memory_order::relaxed);
    auto t = atomic_load(&top_, memory_order::acquire);

    // No-underflow precheck: do not decrement bottom_ while the sampled deque
    // is empty.  This keeps a zero-index empty deque from wrapping to
    // UINT64_MAX.
    if (b <= t) return {};

    auto const new_bottom = b - 1;
    // Publish the shrunken non-empty bottom with release ordering.  When
    // t < new_bottom this value can remain visible to thieves; a thief whose
    // acquire load reads it must still synchronize with the owner's earlier
    // slot stores and any prior grown-array publication.
    atomic_store(&bottom_, new_bottom, memory_order::release);

    // Pair with thieves' seq-cst top_ CAS operations for the last-element race.
    // After this fence, a reloaded top_ decides whether the owner has a private
    // element (top < new_bottom), must race for the last element (top ==
    // new_bottom), or lost the element to a thief that saw the old bottom.
    atomic_thread_fence(memory_order::seq_cst);
    t = atomic_load(&top_, memory_order::seq_cst);

    if (t > new_bottom) {
      // Empty after the decrement: restore bottom_ to its pre-decrement value
      // before reporting empty.  The only valid observed top here is b; a
      // larger value would mean a counter/order invariant was violated.
      atomic_store(&bottom_, b, memory_order::release);
      check_restored_not_inverted(b, t);
      return {};
    }

    auto* array = atomic_load(&array_, memory_order::relaxed);
    auto h = array->get(new_bottom);

    if (t == new_bottom) {
      // Last element: ownership transfers only if this CAS beats all thieves'
      // seq-cst CAS attempts.  On failure, discard the pre-read slot value.
#ifdef OGI_TEST_CHASE_LEV_DEQUE_HOOKS
      detail::chase_lev_deque_before_owner_last_cas_hook();
#endif
      auto expected = t;
      bool const won = atomic_compare_exchange_strong(&top_, &expected, t + 1,
                                                      memory_order::seq_cst,
                                                      memory_order::relaxed);
      if (!won) {
        // The thief that advanced top_ owns the pre-read slot value.  Drop the
        // local handle copy explicitly; coroutine_handle destruction is inert,
        // but only the CAS winner may resume/destroy the coroutine.
        h = {};
      } else {
        counters_.release();
      }

      // Whether the owner won or lost, the deque is now empty at index b.
      atomic_store(&bottom_, b, memory_order::release);
      if (!won) check_restored_not_inverted(b, expected);
    }

    if (t < new_bottom) counters_.release();
    return h;
  }

  // ── thief operation ───────────────────────────────────────────

  std::coroutine_handle<> steal() noexcept {
    auto const t = atomic_load(&top_, memory_order::acquire);

    // Pair with owner pop's bottom-decrement-then-seq-cst-fence protocol before
    // sampling bottom_.  This is the classic Chase-Lev thief-side fence: on
    // weakly ordered machines it prevents seeing an advanced top_ while still
    // using a stale pre-pop bottom_ value for the emptiness decision.
    atomic_thread_fence(memory_order::seq_cst);

    // Acquire bottom_ before deciding non-empty.  The matching owner push
    // release-store publishes the slot contents; after this acquire, load the
    // array pointer so a future thief that observes a post-grow bottom cannot
    // index the old array for a newly published slot.
#ifdef OGI_TEST_CHASE_LEV_DEQUE_HOOKS
    detail::chase_lev_deque_before_thief_bottom_load_hook();
#endif
    auto const b = atomic_load(&bottom_, memory_order::acquire);
    if (t >= b) return {};

#ifdef OGI_TEST_CHASE_LEV_DEQUE_HOOKS
    detail::chase_lev_deque_before_thief_array_load_hook();
#endif
    auto* array = atomic_load(&array_, memory_order::acquire);
#ifdef OGI_TEST_CHASE_LEV_DEQUE_HOOKS
    detail::chase_lev_deque_before_thief_slot_load_hook();
#endif
    auto h = array->get(t);

    // A failed CAS means another thief/owner won this index; the pre-read
    // handle is ignored and ownership is not transferred.
#ifdef OGI_TEST_CHASE_LEV_DEQUE_HOOKS
    detail::chase_lev_deque_before_thief_cas_hook();
#endif
    auto expected = t;
    if (!atomic_compare_exchange_strong(&top_, &expected, t + 1,
                                        memory_order::seq_cst,
                                        memory_order::relaxed)) {
      // Another thief or the owner won.  Discard the speculative read; this
      // path never resumes or destroys the handle because ownership did not
      // transfer to this thief.
      h = {};
      return h;
    }
    counters_.release();
    return h;
  }

  // ── queries ───────────────────────────────────────────────────

  // Current circular-array capacity; this may grow above initial_capacity().
  size_t capacity() const noexcept {
    return atomic_load(&array_, memory_order::acquire)->capacity;
  }
  size_t initial_capacity() const noexcept { return initial_capacity_; }
  size_t max_capacity() const noexcept { return max_capacity_; }

  resource_snapshot snapshot() const noexcept { return counters_.snapshot(); }
  resource_provenance provenance() const noexcept { return provenance_; }

  bool empty() const noexcept {
    auto const t = atomic_load(&top_, memory_order::acquire);
    auto const b = atomic_load(&bottom_, memory_order::acquire);
    return t >= b;
  }
};

// Mapping/grow-on-demand behavior remains available only through this explicit
// compatibility adapter. Planned chase_lev_deque instances require a finite
// maximum and prepartition every generation in caller-owned storage.
class owned_chase_lev_deque : public chase_lev_deque {
 public:
  explicit owned_chase_lev_deque(
      size_t initial_capacity = default_capacity,
      size_t max_capacity = default_max_capacity) noexcept
      : chase_lev_deque{owned_storage_t{}, initial_capacity, max_capacity} {}
};

}  // namespace ogi
