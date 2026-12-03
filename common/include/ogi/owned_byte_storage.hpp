#pragma once

#include <ogi/resource.hpp>

namespace ogi {

// The release provider alone persists. Its context outlives every allocation,
// including backing transferred by a shallow owner move.
struct byte_storage_release {
  void* context{};
  void (*release)(void*,void*) noexcept{};
};

// Borrowed synchronously. allocate returns fresh backing of the exact requested
// usable extent, aligned for the caller's element type, or null. It matches the
// persistent release provider. observe_growth records completed prefix copying,
// including zero-byte growth, before the old allocation retires. No callback
// may reenter/mutate participating owners. Read-only reset observation is valid.
struct byte_storage_call {
  void* context{};
  void* (*allocate)(void*,size_t bytes) noexcept{};
  void (*observe_growth)(void*,size_t copied_bytes) noexcept{};
};

// Exact raw backing: no element lifetime, logical size, growth, padding,
// allocation, accounting, scratch or cancellation policy. Call contexts never
// persist. Successful growth expires old borrows; refused growth preserves them.
class owned_byte_storage {
  byte_storage_release release_{};
  void* data_{};
  size_t capacity_{};
 public:
  owned_byte_storage() noexcept;
  explicit owned_byte_storage(byte_storage_release) noexcept;
  ~owned_byte_storage() noexcept;
  owned_byte_storage(const owned_byte_storage&)=delete;
  owned_byte_storage& operator=(const owned_byte_storage&)=delete;
  owned_byte_storage(owned_byte_storage&&) noexcept;
  owned_byte_storage& operator=(owned_byte_storage&&) noexcept;

  // Reject live>capacity or required<live first. Then no-growth succeeds with
  // no callbacks/bindings, including default-empty reserve_exact(0,0,{}).
  // Actual growth needs release+allocate; invalid inputs report invalid_region,
  // null acquisition capacity_exhausted. Acquire/copy/observe/release/publish
  // is nonfallible after acquisition; neither extra allocation nor padding.
  [[nodiscard]] expected<void,resource_errc> reserve_exact(
      size_t required_bytes,size_t live_bytes,byte_storage_call) noexcept;

  // Clear ownership before one release; keep its binding for later reuse.
  void reset() noexcept;
  [[nodiscard]] void* data() const noexcept {return data_;}
  [[nodiscard]] size_t capacity_bytes() const noexcept {return capacity_;}
  [[nodiscard]] byte_storage_release release_binding() const noexcept {return release_;}
};

} // namespace ogi
