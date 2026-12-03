#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/io_reactor.hpp>

namespace {

inline constexpr ogi::size_t reactor_storage_alignment = 65536;
alignas(reactor_storage_alignment)
    ogi::byte reactor_storage[ogi::size_t{2} << 20];

}  // namespace

extern "C" int ogi_dependency_reactor_probe() noexcept {
  ogi::io_reactor_options options{};
  options.post_queue_capacity = ogi::io_reactor::minimum_queue_capacity();
  options.event_batch_size = 4;
  options.descriptor_capacity = 3;
  options.operation_capacity = 5;
  options.timers.capacity = 7;
  options.timers.expiry_batch_size = 3;
  options.threads.stack_bytes = ogi::size_t{512} << 10;
  auto required = ogi::io_reactor::requirements(options);
  if (!required || required->backing_bytes > sizeof(reactor_storage) ||
      required->alignment > reactor_storage_alignment)
    return 1;
  auto region = ogi::borrowed_region<ogi::io_reactor::storage_tag>::try_make(
      reactor_storage, required->backing_bytes, required->alignment);
  if (!region) return 2;
  auto reactor = ogi::io_reactor::try_prepare(*region, options);
  if (!reactor) return 3;
  auto descriptor = reactor->plan_descriptor();
  auto plan = reactor->resource_plan();
  auto descriptor_pool = reactor->descriptor_pool_snapshot();
  auto operation_pool = reactor->operation_pool_snapshot();
  auto timer_pool = reactor->timer_snapshot();
  auto try_borrowed = &ogi::async_file_descriptor::try_borrowed;
  auto try_adopt = &ogi::async_file_descriptor::try_adopt;
  auto accept = &ogi::async_file_descriptor::accept;
  auto connect = &ogi::async_file_descriptor::connect;
  auto readv = &ogi::async_file_descriptor::readv;
  auto writev = &ogi::async_file_descriptor::writev;
#if OGI_PLATFORM_LINUX
  bool external_admissions = required && required->external_kernel_admissions ==
                                             options.operation_capacity * 2;
#else
  bool external_admissions = required && required->external_kernel_admissions ==
                                             options.operation_capacity;
#endif
  (void)try_borrowed;
  (void)try_adopt;
  (void)accept;
  (void)connect;
  (void)readv;
  (void)writev;
  return reactor->post_queue_capacity() == options.post_queue_capacity &&
                 descriptor.topology == ogi::executor_topology::reactor &&
                 required->internal_kernel_handles >= 1 &&
                 external_admissions &&
                 plan.event_records == options.event_batch_size &&
                 plan.descriptor_states == options.descriptor_capacity &&
                 plan.operation_records == options.operation_capacity &&
                 plan.operation_record_bytes >=
                     sizeof(ogi::detail::native_io_operation_payload) &&
                 plan.socket_operation_records == options.operation_capacity &&
                 plan.scatter_gather_vectors_per_operation ==
                     ogi::maximum_io_vectors_per_operation &&
                 plan.socket_address_bytes_per_operation ==
                     sizeof(sockaddr_storage) &&
                 plan.timer_slots == options.timers.capacity &&
                 plan.timer_heap_entries == options.timers.capacity &&
                 plan.timer_expiry_batch_records ==
                     options.timers.expiry_batch_size &&
                 plan.timer_wake_handles == 0 &&
                 descriptor_pool.capacity == options.descriptor_capacity &&
                 operation_pool.capacity == options.operation_capacity &&
                 timer_pool.capacity == options.timers.capacity &&
                 !reactor->uses_owned_backing()
             ? 0
             : 4;
}
