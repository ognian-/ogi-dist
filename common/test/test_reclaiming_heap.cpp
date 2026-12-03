#include <ogi/reclaiming_heap.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/test.hpp>

int main() {
  CHECK(ogi::try_allocate_heap_bytes(0) == nullptr);
  CHECK(ogi::try_allocate_heap_bytes(__SIZE_MAX__) == nullptr);
  ogi::release_heap_bytes(nullptr);

  // An outstanding allocation in the same class leaves the slab live.
  auto* first = ogi::try_allocate_heap_bytes(31);
  auto* adjacent = ogi::try_allocate_heap_bytes(31);
  CHECK(first && adjacent && first != adjacent);
  ogi::release_heap_bytes(first);
#ifdef OGI_ASAN
  CHECK(ogi::sanitizer::address_is_poisoned(first));
#endif
  auto* reused = ogi::try_allocate_heap_bytes(31);
  CHECK(reused == first);

  auto provider = ogi::reclaiming_heap_allocator();
  const ogi::size_t sizes[]{1, 15, 16, 17, 33, 63, 512, 4096, 16368, 16369, 128 * 1024};
  decltype(provider.allocate(1)) live[sizeof(sizes) / sizeof(sizes[0])]{};
  for (ogi::size_t i = 0; i != sizeof(sizes) / sizeof(sizes[0]); ++i) {
    live[i] = provider.allocate(sizes[i]);
    CHECK(live[i].data && live[i].count >= sizes[i]);
    CHECK(reinterpret_cast<ogi::uintptr_t>(live[i].data) % 16 == 0);
    auto* bytes = reinterpret_cast<unsigned char*>(live[i].data);
    bytes[0] = static_cast<unsigned char>(i + 1);
    bytes[sizes[i] - 1] = static_cast<unsigned char>(i + 1);
#ifdef OGI_ASAN
    const auto tail = (sizes[i] + 7) & ~ogi::size_t{7};
    CHECK(ogi::sanitizer::address_is_poisoned(bytes + tail));
#endif
  }
  for (ogi::size_t i = 0; i != sizeof(sizes) / sizeof(sizes[0]); ++i) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(live[i].data);
    CHECK(bytes[0] == i + 1 && bytes[sizes[i] - 1] == i + 1);
    provider.deallocate(live[i].data, live[i].count);
  }
  ogi::release_heap_bytes(reused);
  ogi::release_heap_bytes(adjacent);
  return 0;
}
