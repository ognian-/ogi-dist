#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// A borrowed, fallible byte provider for ChainAllocator consumers. The
// callbacks return fresh, sufficiently aligned storage or null. Their context
// outlives every allocation, including allocations transferred to another owner.
// There is no default allocation policy, ownership, accounting or page API.
class byte_callback_allocator {
 public:
  using size_type = size_t;
  using allocate_callback = void* (*)(void*, size_type) noexcept;
  using release_callback = void (*)(void*, void*) noexcept;
  struct segment { byte* data; size_type count; };

 private:
  void* context_{};
  allocate_callback allocate_{};
  release_callback release_{};

 public:
  constexpr byte_callback_allocator() noexcept = default;
  constexpr byte_callback_allocator(void* context, allocate_callback allocate,
                                    release_callback release) noexcept
      : context_{context}, allocate_{allocate}, release_{release} {}

  [[nodiscard]] constexpr bool bound() const noexcept {
    return allocate_ != nullptr && release_ != nullptr;
  }

  // Zero requests and incomplete callback pairs perform no callback. A null
  // result reports no storage; success reports exactly the requested bytes.
  [[nodiscard]] segment allocate(size_type bytes) noexcept {
    if (!bytes || !bound()) return {nullptr, 0};
    auto* data = static_cast<byte*>(allocate_(context_, bytes));
    return {data, data ? bytes : 0};
  }

  // The pointer must belong to this provider. The free-like callback has no
  // size argument; original_bytes is the allocator-concept byte count only.
  // Copying/destroying this facade never releases storage. Consumers borrowing
  // its address must keep the facade stable and alive until they retire.
  void deallocate(byte* pointer, size_type /* original_bytes */) noexcept {
    if (pointer && bound()) release_(context_, pointer);
  }
};

} // namespace ogi
