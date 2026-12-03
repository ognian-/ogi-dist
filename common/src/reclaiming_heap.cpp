#include <ogi/reclaiming_heap.hpp>

#include <ogi/lock_guard.hpp>
#include <ogi/memory.hpp>

namespace ogi {
namespace {

constexpr size_t pool_bits = 26;
constexpr size_t page_shift = 16;
using backing_allocator = page_allocator<pool_bits, page_shift>;
using pool_allocator = chain_allocator<backing_allocator, chain_allocator_slab_policy>;
constexpr size_t pool_size = size_t{1} << pool_bits;
constexpr size_t small_extent_limit = backing_allocator::page_size / 4;

// Keep the released address stable until process exit so a bare pointer can
// move between owners and between threads. The backing allocator returns idle
// pages in batches, allowing repeated small allocations without per-call maps.
struct heap_pool {
  alignas(backing_allocator::metadata_alignment) char page_metadata[backing_allocator::metadata_size];
  alignas(pool_allocator::metadata_alignment) char pool_metadata[pool_allocator::metadata_size];
  page_advice_run deferred_advice[32];
  backing_allocator pages;
  pool_allocator pool;

  explicit heap_pool(void* mapping) noexcept
      : pages{page_metadata, static_cast<byte*>(mapping),
              {page_advice_policy::deferred, deferred_advice, 32, 32}},
        pool{pages, pool_metadata} {}
};

struct alignas(16) allocation_header {
  size_t extent;
  bool pooled;
};
static_assert(sizeof(allocation_header) == 16);
#ifdef OGI_ASAN
constexpr size_t redzone = 16;
#else
constexpr size_t redzone = 0;
#endif
constexpr size_t overhead = sizeof(allocation_header) + redzone;

alignas(heap_pool) unsigned char pool_storage[sizeof(heap_pool)];
constinit spinlock pool_lock;
constinit heap_pool* shared_pool{};

void* try_map(size_t extent) noexcept {
  const auto mapped = ogi::mmap<capi::expected_policy>(
      nullptr, extent, {prot::read, prot::write}, {map_flag::private_, map_flag::anon}, -1, 0);
  return mapped ? *mapped : nullptr;
}

void* try_small_extent(size_t bytes) noexcept {
  lock_guard guard{pool_lock};
  if (!shared_pool) {
    auto* mapping = try_map(pool_size);
    if (!mapping) return nullptr;
    shared_pool = ::new (static_cast<void*>(pool_storage)) heap_pool{mapping};
  }
  const auto request = static_cast<pool_allocator::size_type>(bytes + overhead);
  auto slot = shared_pool->pool.try_allocate(request, chain_allocation_policy::slab_only);
  if (!slot) return nullptr;
  auto* header = ::new (static_cast<void*>(slot.memory.data))
      allocation_header{slot.memory.count, true};
  OGI_POISON(reinterpret_cast<byte*>(header + 1) + bytes,
             slot.memory.count - sizeof(allocation_header) - bytes);
  return header + 1;
}

}  // namespace

void* try_allocate_heap_bytes(size_t bytes) noexcept {
  if (bytes == 0 || bytes > __SIZE_MAX__ - overhead) return nullptr;
  const auto extent = bytes + overhead;
  if (extent <= small_extent_limit) {
    if (auto* pooled = try_small_extent(bytes)) return pooled;
  }
  auto* mapped = try_map(extent);
  if (!mapped) return nullptr;
  OGI_UNPOISON(mapped, extent);
  auto* header = ::new (mapped) allocation_header{extent, false};
  OGI_POISON(reinterpret_cast<byte*>(header + 1) + bytes, redzone);
  return header + 1;
}

void release_heap_bytes(void* data) noexcept {
  if (!data) return;
  auto* header = static_cast<allocation_header*>(data) - 1;
  const auto extent = header->extent;
  if (header->pooled) {
    lock_guard guard{pool_lock};
    shared_pool->pool.deallocate(reinterpret_cast<byte*>(header),
                                 static_cast<pool_allocator::size_type>(extent));
  } else {
    OGI_UNPOISON(header, extent);
    (void)ogi::munmap<capi::ignore_policy>(header, extent);
  }
}

}  // namespace ogi
