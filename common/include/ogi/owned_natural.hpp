#pragma once

#include <ogi/bounded_natural.hpp>
#include <ogi/new.hpp>
#include <ogi/owned_byte_storage.hpp>

namespace ogi {

enum class natural_storage_errc {
  invalid_argument, storage_limit, extent_overflow,
  allocation_failure, interrupted, result_limit
};
enum class natural_storage_event { growth, copy, checkpoint };
enum class natural_add_limit_order { minimum_before_storage, at_kernel };

// Only this free-like binding persists. Its context outlives every allocation,
// including backing transferred by a shallow move. No call context is retained.
struct natural_storage_release {
  void* context{};
  void (*release)(void*,void*) noexcept{};
};

// Borrowed synchronously. allocate returns fresh uint32-aligned backing of the
// requested byte extent, or null; it may retain a diagnostic in this call's
// context. It must match the owner's release provider. admit precedes growth,
// each copied word, or a cancellation checkpoint. False denies that step.
// observe records completed growth/copy, cannot fail and is never a checkpoint.
// Null admit/observe opts out. Callbacks do not reenter/mutate this owner or its
// inputs. Allocation/release callbacks and all observations are nonthrowing.
struct natural_storage_call {
  void* context{};
  void* (*allocate)(void*,size_t bytes) noexcept{};
  bool (*admit)(void*,natural_storage_event,size_t words) noexcept{};
  void (*observe)(void*,natural_storage_event,size_t words) noexcept{};
};

// Contiguous initialized limbs, possibly a ragged pool rather than one value.
// No per-value allocation, normalization/readiness policy or hidden provider.
// Views expire on relevant growth/clear/assign/reset/move/destruction. clear
// retains capacity; reset releases backing but retains the release binding.
class owned_natural_words {
  owned_byte_storage backing_{};
  size_t size_{};
 public:
  owned_natural_words() noexcept;
  explicit owned_natural_words(natural_storage_release) noexcept;
  ~owned_natural_words();
  owned_natural_words(const owned_natural_words&)=delete;
  owned_natural_words& operator=(const owned_natural_words&)=delete;
  owned_natural_words(owned_natural_words&&) noexcept;
  owned_natural_words& operator=(owned_natural_words&&) noexcept;

  const uint32_t* data() const noexcept { return static_cast<const uint32_t*>(backing_.data()); }
  size_t size() const noexcept { return size_; }
  size_t capacity() const noexcept { return backing_.capacity_bytes()/sizeof(uint32_t); }
  span<const uint32_t> view() const noexcept { return {data(),size_}; }
  void clear() noexcept { size_=0; }
  void reset() noexcept;

  // No-growth returns before callbacks. Exact growth keeps old backing until
  // acquisition and live-word copying succeed. Growth observers cannot fail.
  expected<void,natural_storage_errc> reserve_exact(
      size_t required,natural_storage_call) noexcept;
  // Geometric floor16; a lower ceiling does not revoke existing capacity.
  expected<void,natural_storage_errc> reserve(
      size_t required,size_t capacity_limit,natural_storage_call) noexcept;
  // Extent first, then null/alignment/end/whole-backing overlap defenses, all
  // before begin or owner mutation. Empty sources form no endpoints. Valid
  // preflight assigns begin=start before growth. Failure may retain capacity
  // and an initialized copied prefix; begin is not a published value.
  expected<void,natural_storage_errc> append(
      span<const uint32_t> source,size_t& begin,natural_storage_call) noexcept;
  // Value cap first, then source defenses before clear. Later failure may
  // destroy the old private value and retain a new prefix, not a public result.
  expected<void,natural_storage_errc> assign(
      span<const uint32_t> source,size_t max_value_limbs,natural_storage_call) noexcept;
  // Logical size must be0. Start scalar lifetimes without initialization
  // stores, retain size0 and assign output fields only on success. Kernels
  // initialize every word they read. Growth/cancellation may expire an older
  // borrow even when its pointer/count fields remain unchanged on failure.
  expected<void,natural_storage_errc> prepare_overwrite(
      size_t required,size_t capacity_limit,span<uint32_t>& output,
      natural_storage_call) noexcept;
};

// Two initially unallocated overwrite lanes. Reuse the first whole allocation
// disjoint from both operands. The second allocates only when required; never
// acquire a third or copy operands. Inputs have the existing natural-kernel
// live/normalized preconditions. Metadata defenses do not prove accessibility.
// Returned borrows expire on their lane's preparation/growth/reset/move/dtor.
// Controls and operation results are not retained by the workspace.
class natural_workspace {
  owned_natural_words lanes_[2];
 public:
  explicit natural_workspace(natural_storage_release) noexcept;
  ~natural_workspace();
  natural_workspace(const natural_workspace&)=delete;
  natural_workspace& operator=(const natural_workspace&)=delete;
  natural_workspace(natural_workspace&&) noexcept;
  natural_workspace& operator=(natural_workspace&&) noexcept;
  // Out-of-range getters are pure0/null, with no callbacks.
  size_t capacity(unsigned lane) const noexcept { return lane<2?lanes_[lane].capacity():0; }
  const uint32_t* data(unsigned lane) const noexcept { return lane<2?lanes_[lane].data():nullptr; }
  void reset() noexcept;

  // Failure holds only result's POINTER/COUNT FIELDS. A prior payload may
  // already have expired or changed during preparation/interrupted arithmetic.
  // ADD's explicit order preserves distinct real callers' width-admission
  // phases; MUL always admits its normalized minimum width before storage.
  expected<void,natural_storage_errc> add(
      span<const uint32_t> a,span<const uint32_t> b,size_t max_result_limbs,
      natural_add_limit_order,natural_storage_call,natural_control,
      span<const uint32_t>& result) noexcept;
  expected<void,natural_storage_errc> multiply(
      span<const uint32_t> a,span<const uint32_t> b,size_t max_result_limbs,
      natural_storage_call,natural_control,span<const uint32_t>& result) noexcept;
};

} // namespace ogi
