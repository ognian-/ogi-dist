#include <ogi/atomic.hpp>
#include <ogi/resource.hpp>
#include <ogi/runtime_storage.hpp>

int main() {
  unsigned value = 1;
  ogi::resource_requirements requirements{
      .backing_bytes = 64,
      .slot_count = 4,
      .alignment = 16,
  };
  auto event_storage = ogi::event_batch_storage<unsigned>::requirements(8);
  return ogi::atomic_load(&value, ogi::memory_order::relaxed) == 1 &&
                 requirements.validate() && event_storage &&
                 event_storage->slot_count == 8
             ? 0
             : 1;
}
