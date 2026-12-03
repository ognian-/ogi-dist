#include <ogi/thread_pool.hpp>

namespace {

inline constexpr ogi::size_t executor_storage_alignment = 65536;
alignas(executor_storage_alignment)
    ogi::byte executor_storage[ogi::size_t{2} << 20];

}  // namespace

extern "C" int ogi_dependency_executor_probe() noexcept {
  ogi::thread_pool_options options{};
  options.queue_capacity = ogi::thread_pool<>::minimum_queue_capacity();
  options.threads.stack_bytes = ogi::size_t{512} << 10;
  auto required = ogi::thread_pool<>::requirements(1, options);
  if (!required || required->backing_bytes > sizeof(executor_storage) ||
      required->alignment > executor_storage_alignment)
    return 1;
  auto region = ogi::borrowed_region<ogi::thread_pool<>::storage_tag>::try_make(
      executor_storage, required->backing_bytes, required->alignment);
  if (!region) return 2;
  auto pool = ogi::thread_pool<>::try_prepare(*region, 1, options);
  if (!pool) return 3;
  auto descriptor = pool->plan_descriptor();
  return pool->queue_capacity() == options.queue_capacity &&
                 descriptor.topology == ogi::executor_topology::shared_queue &&
                 descriptor.worker_count == 1 && !pool->uses_owned_backing()
             ? 0
             : 4;
}
