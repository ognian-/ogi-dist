#pragma once

#include <ogi/byte_callback_allocator.hpp>

namespace ogi {

// Fallible process-wide heap, backed by anonymous mappings. Successful
// nonzero requests have 16-byte alignment. Pass either such an address or
// nullptr to release. Small blocks share a bounded reclaiming pool, and
// larger blocks own their mappings. Callers account for their own budgets.
[[nodiscard]] void* try_allocate_heap_bytes(size_t bytes) noexcept;
void release_heap_bytes(void* data) noexcept;

[[nodiscard]] inline byte_callback_allocator reclaiming_heap_allocator() noexcept {
  return {nullptr,
          [](void*, size_t bytes) noexcept { return try_allocate_heap_bytes(bytes); },
          [](void*, void* data) noexcept { release_heap_bytes(data); }};
}

}  // namespace ogi
