#include <ogi/type_traits.hpp>
#include <stdint.h>
#include <stdlib.h>
#include <ogi/memory.hpp>
#include <ogi/small_vector.hpp>
#include <ogi/byte_callback_allocator.hpp>

static_assert(ogi::ChainAllocator<ogi::byte_callback_allocator>);
static_assert(!ogi::PageAllocator<ogi::byte_callback_allocator>);

bool byte_callback_allocator_reverse_headers() noexcept {
  ogi::byte_callback_allocator unbound{};
  const auto result = unbound.allocate(31);
  unbound.deallocate(nullptr, 31);
  return !unbound.bound() && !result.data && result.count == 0;
}
