#include <ogi/memory.hpp>
#include <ogi/resource.hpp>
#include <ogi/runtime_storage.hpp>

extern "C" int ogi_dependency_core_probe() noexcept {
  alignas(64) ogi::byte storage[256]{};
  ogi::bump_allocator<32> arena{
      ogi::writable_memory<32>{storage, sizeof(storage)}};
  auto* value = arena.alloc<ogi::uint64_t>(42);
  ogi::resource_requirements requirements{
      .backing_bytes = sizeof(storage),
      .metadata_bytes = sizeof(storage),
      .alignment = alignof(decltype(storage)),
  };
  auto records = ogi::worker_record_storage<ogi::uint64_t>::requirements(4);
  return value && *value == 42 && arena.used() == sizeof(*value) &&
                 requirements.validate() && records && records->slot_count == 4
             ? 0
             : 1;
}
