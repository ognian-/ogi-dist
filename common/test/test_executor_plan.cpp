#include <coroutine>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/io_thread.hpp>
#include <ogi/coro/strand.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/memory.hpp>
#include <ogi/resource.hpp>
#include <ogi/thread_pool.hpp>

namespace m = ogi;

static size_t global_allocation_calls = 0;
static size_t global_deallocation_calls = 0;

static void note_global_allocation() noexcept {
  __atomic_fetch_add(&global_allocation_calls, size_t{1}, __ATOMIC_RELAXED);
}

static void note_global_deallocation() noexcept {
  __atomic_fetch_add(&global_deallocation_calls, size_t{1}, __ATOMIC_RELAXED);
}

static void* allocate_global(size_t bytes) {
  note_global_allocation();
  auto* result = ::malloc(bytes == 0 ? size_t{1} : bytes);
  if (!result) ::abort();
  return result;
}

static void* allocate_global_aligned(size_t bytes, size_t alignment) {
  note_global_allocation();
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* result = nullptr;
  if (::posix_memalign(&result, alignment, bytes == 0 ? size_t{1} : bytes) != 0)
    ::abort();
  return result;
}

void* operator new(size_t bytes) { return allocate_global(bytes); }
void* operator new[](size_t bytes) { return allocate_global(bytes); }
void* operator new(size_t bytes, const std::nothrow_t&) noexcept {
  return allocate_global(bytes);
}
void* operator new[](size_t bytes, const std::nothrow_t&) noexcept {
  return allocate_global(bytes);
}
void* operator new(size_t bytes, std::align_val_t alignment) {
  return allocate_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new[](size_t bytes, std::align_val_t alignment) {
  return allocate_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new(size_t bytes, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  return allocate_global_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new[](size_t bytes, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  return allocate_global_aligned(bytes, static_cast<size_t>(alignment));
}

void operator delete(void* ptr) noexcept {
  note_global_deallocation();
  ::free(ptr);
}
void operator delete[](void* ptr) noexcept {
  note_global_deallocation();
  ::free(ptr);
}
void operator delete(void* ptr, size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, size_t) noexcept { ::operator delete[](ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept {
  ::operator delete(ptr);
}
void operator delete[](void* ptr, std::align_val_t) noexcept {
  ::operator delete[](ptr);
}
void operator delete(void* ptr, size_t, std::align_val_t) noexcept {
  ::operator delete(ptr);
}
void operator delete[](void* ptr, size_t, std::align_val_t) noexcept {
  ::operator delete[](ptr);
}

struct global_allocation_snapshot {
  size_t allocations;
  size_t deallocations;

  static global_allocation_snapshot take() noexcept {
    return {__atomic_load_n(&global_allocation_calls, __ATOMIC_RELAXED),
            __atomic_load_n(&global_deallocation_calls, __ATOMIC_RELAXED)};
  }

  bool operator==(const global_allocation_snapshot&) const noexcept = default;
};

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

template <class Tag>
class supplied_region {
  m::mapped_region<40> mapped_;
  m::borrowed_region<Tag> region_;

 public:
  explicit supplied_region(const m::resource_requirements& required)
      : mapped_{required.backing_bytes}, region_{} {
    auto made = m::borrowed_region<Tag>::try_make(
        mapped_.as_span().data, required.backing_bytes, required.alignment,
        m::resource_provenance{0x10});
    if (!made) m::trap();
    region_ = *made;
  }

  m::borrowed_region<Tag> get() const noexcept { return region_; }

  void fill(unsigned char value) noexcept {
    ::memset(region_.data(), value, region_.size());
  }

  bool all_equal(unsigned char value) const noexcept {
    auto const* data = reinterpret_cast<unsigned char const*>(region_.data());
    for (m::size_t i = 0; i < region_.size(); ++i) {
      if (data[i] != value) return false;
    }
    return true;
  }
};

struct create_gate_state {
  m::size_t fail_at{};
  m::size_t calls{};
};

static int reject_selected_thread(void* context, m::size_t index) noexcept {
  auto* state = static_cast<create_gate_state*>(context);
  ++state->calls;
  return index == state->fail_at ? EAGAIN : 0;
}

static int test_thread_pool_plan() {
  using pool_type = m::thread_pool<>;
  m::thread_pool_options options{};
  options.queue_capacity = pool_type::minimum_queue_capacity(16);
  options.threads.stack_bytes = m::size_t{512} << 10;
  options.shutdown.destroy_batch = 3;

  auto required = pool_type::requirements(2, options);
  CHECK(required.has_value(), "thread pool requirements");
  CHECK(required->stack_bytes == 2 * options.threads.stack_bytes,
        "thread pool stack accounting");
  supplied_region<typename pool_type::storage_tag> storage{*required};
  storage.fill(0xa5);
  auto short_region = m::one_byte_short(storage.get());
  CHECK(short_region.has_value(), "thread pool short region");
  auto short_result = pool_type::try_prepare(*short_region, 2, options);
  CHECK(!short_result.has_value(), "thread pool one-short rejection");
  CHECK(storage.all_equal(0xa5), "thread pool short prepare is read-only");

  create_gate_state gate{1, 0};
  options.threads.before_create = &reject_selected_thread;
  options.threads.before_create_context = &gate;
  auto allocation_before_partial = global_allocation_snapshot::take();
  auto partial = pool_type::try_prepare(storage.get(), 2, options);
  CHECK(!partial.has_value(), "thread pool partial create rejection");
  CHECK(partial.error().stage == m::executor_prepare_stage::create_thread,
        "thread pool partial create stage");
  CHECK(partial.error().system_error == EAGAIN,
        "thread pool partial create errno");
  CHECK(gate.calls == 2, "thread pool partial create index");
  CHECK(global_allocation_snapshot::take() == allocation_before_partial,
        "thread pool partial rollback avoids global new/delete");

  options.threads.before_create = nullptr;
  options.threads.before_create_context = nullptr;
  auto allocation_before_success = global_allocation_snapshot::take();
  m::executor_handle retained;
  {
    auto pool = pool_type::try_prepare(storage.get(), 2, options);
    CHECK(pool.has_value(), "thread pool borrowed construct");
    CHECK(!pool->uses_owned_backing(), "thread pool borrowed provenance");
    auto descriptor = pool->plan_descriptor();
    CHECK(descriptor.topology == m::executor_topology::shared_queue,
          "thread pool topology");
    CHECK(descriptor.worker_count == 2, "thread pool worker count");
    CHECK(descriptor.routing == m::executor_queue_routing::shared_fifo,
          "thread pool routing");
    CHECK(descriptor.shutdown.destroy_batch == options.shutdown.destroy_batch,
          "thread pool destroy batch");
    CHECK(descriptor.shutdown.terminal_wake_bound == 2,
          "thread pool terminal wake bound");
    retained = pool->share();
  }
  CHECK(!retained.try_post(std::noop_coroutine()),
        "thread pool retained handle rejects after owner stop");
  retained = {};
  CHECK(global_allocation_snapshot::take() == allocation_before_success,
        "thread pool borrowed lifetime avoids global new/delete");

  {
    auto reused = pool_type::try_prepare(storage.get(), 2, options);
    CHECK(reused.has_value(),
          "thread pool region reusable after final release");
    reused->stop();
  }
  CHECK(global_allocation_snapshot::take() == allocation_before_success,
        "thread pool reuse avoids global new/delete");
  return EXIT_SUCCESS;
}

static int test_io_thread_plan() {
  m::io_thread_options options{};
  options.queue_capacity = m::io_thread::minimum_queue_capacity(12);
  options.threads.stack_bytes = m::size_t{512} << 10;
  auto required = m::io_thread::requirements(2, options);
  CHECK(required.has_value(), "io thread requirements");
  supplied_region<m::io_thread::storage_tag> storage{*required};
  storage.fill(0xa5);
  auto short_region = m::one_byte_short(storage.get());
  CHECK(short_region.has_value(), "io thread short region");
  CHECK(!m::io_thread::try_prepare(*short_region, 2, options).has_value(),
        "io thread one-short rejection");
  CHECK(storage.all_equal(0xa5), "io thread short prepare is read-only");

  create_gate_state gate{1, 0};
  options.threads.before_create = &reject_selected_thread;
  options.threads.before_create_context = &gate;
  auto allocation_before_partial = global_allocation_snapshot::take();
  auto partial = m::io_thread::try_prepare(storage.get(), 2, options);
  CHECK(!partial.has_value(), "io thread partial create rejection");
  CHECK(partial.error().stage == m::executor_prepare_stage::create_thread,
        "io thread partial create stage");
  CHECK(gate.calls == 2, "io thread partial create index");
  CHECK(global_allocation_snapshot::take() == allocation_before_partial,
        "io thread partial rollback avoids global new/delete");

  options.threads.before_create = nullptr;
  options.threads.before_create_context = nullptr;
  auto allocation_before = global_allocation_snapshot::take();
  {
    auto io = m::io_thread::try_prepare(storage.get(), 2, options);
    CHECK(io.has_value(), "io thread borrowed construct");
    CHECK(!io->uses_owned_backing(), "io thread borrowed provenance");
    CHECK(io->plan_descriptor().topology == m::executor_topology::blocking_io,
          "io thread topology");
    io->stop();
  }
  CHECK(global_allocation_snapshot::take() == allocation_before,
        "io thread borrowed lifetime avoids global new/delete");
  return EXIT_SUCCESS;
}

static int test_work_stealing_plan() {
  using executor_type = m::work_stealing_executor<>;
  m::work_stealing_executor_options options{};
  options.shared_queue_capacity =
      executor_type::minimum_shared_queue_capacity(16);
  options.local_deque_capacity = 8;
  options.local_deque_max_capacity = 16;
  options.thread_inbox_capacity = 8;
  options.threads.stack_bytes = m::size_t{512} << 10;
  auto required = executor_type::requirements(2, options);
  CHECK(required.has_value(), "work stealing requirements");
  supplied_region<typename executor_type::storage_tag> storage{*required};
  storage.fill(0xa5);
  auto short_region = m::one_byte_short(storage.get());
  CHECK(short_region.has_value(), "work stealing short region");
  CHECK(!executor_type::try_prepare(*short_region, 2, options).has_value(),
        "work stealing one-short rejection");
  CHECK(storage.all_equal(0xa5), "work stealing short prepare is read-only");

  create_gate_state gate{1, 0};
  options.threads.before_create = &reject_selected_thread;
  options.threads.before_create_context = &gate;
  auto allocation_before_partial = global_allocation_snapshot::take();
  auto partial = executor_type::try_prepare(storage.get(), 2, options);
  CHECK(!partial.has_value(), "work stealing partial create rejection");
  CHECK(partial.error().stage == m::executor_prepare_stage::create_thread,
        "work stealing partial create stage");
  CHECK(gate.calls == 2, "work stealing partial create index");
  CHECK(global_allocation_snapshot::take() == allocation_before_partial,
        "work stealing partial rollback avoids global new/delete");

  options.threads.before_create = nullptr;
  options.threads.before_create_context = nullptr;
  auto allocation_before_success = global_allocation_snapshot::take();
  {
    auto executor = executor_type::try_prepare(storage.get(), 2, options);
    CHECK(executor.has_value(), "work stealing borrowed construct");
    CHECK(!executor->uses_owned_backing(), "work stealing borrowed provenance");
    auto descriptor = executor->plan_descriptor();
    CHECK(descriptor.topology == m::executor_topology::work_stealing,
          "work stealing topology");
    CHECK(descriptor.routing ==
              m::executor_queue_routing::local_inbox_shared_fallback,
          "work stealing routing");
    executor->stop();
  }
  CHECK(global_allocation_snapshot::take() == allocation_before_success,
        "work stealing borrowed lifetime avoids global new/delete");
  return EXIT_SUCCESS;
}

static int test_reactor_plan() {
  m::io_reactor_options options{};
  options.post_queue_capacity = m::io_reactor::minimum_post_queue_capacity(16);
  options.event_batch_size = 8;
  options.descriptor_capacity = 4;
  options.operation_capacity = 8;
  options.speculative_io = true;
  options.threads.stack_bytes = m::size_t{512} << 10;
  auto required = m::io_reactor::requirements(options);
  CHECK(required.has_value(), "reactor requirements");
#if OGI_PLATFORM_LINUX
  CHECK(required->internal_kernel_handles == 2,
        "linux reactor internal handles");
  CHECK(required->external_kernel_admissions == options.operation_capacity * 2,
        "linux reactor duplicate and registry admissions");
#else
  CHECK(required->internal_kernel_handles == 1,
        "freebsd reactor internal handles");
  CHECK(required->external_kernel_admissions == options.operation_capacity,
        "freebsd reactor registry admissions");
#endif
  auto invalid = options;
  invalid.descriptor_capacity = 0;
  CHECK(!m::io_reactor::requirements(invalid),
        "reactor zero descriptor capacity rejected");
  invalid = options;
  invalid.operation_capacity = 0;
  CHECK(!m::io_reactor::requirements(invalid),
        "reactor zero operation capacity rejected");
  invalid = options;
  invalid.debug_max_pending_operations = options.operation_capacity + 1;
  auto invalid_debug = m::io_reactor::requirements(invalid);
  CHECK(!invalid_debug &&
            invalid_debug.error() == m::resource_errc::policy_mismatch,
        "reactor debug cap cannot exceed operation capacity");
  supplied_region<m::io_reactor::storage_tag> storage{*required};
  storage.fill(0xa5);
  auto short_region = m::one_byte_short(storage.get());
  CHECK(short_region.has_value(), "reactor short region");
  CHECK(!m::io_reactor::try_prepare(*short_region, options).has_value(),
        "reactor one-short rejection");
  CHECK(storage.all_equal(0xa5), "reactor short prepare is read-only");

  create_gate_state gate{0, 0};
  options.threads.before_create = &reject_selected_thread;
  options.threads.before_create_context = &gate;
  auto allocation_before_partial = global_allocation_snapshot::take();
  auto partial = m::io_reactor::try_prepare(storage.get(), options);
  CHECK(!partial.has_value(), "reactor thread rejection");
  CHECK(partial.error().stage == m::executor_prepare_stage::create_thread,
        "reactor thread rejection stage");
  CHECK(gate.calls == 1, "reactor create gate called");
  CHECK(global_allocation_snapshot::take() == allocation_before_partial,
        "reactor partial rollback avoids global new/delete");

  options.threads.before_create = nullptr;
  options.threads.before_create_context = nullptr;
  auto allocation_before_success = global_allocation_snapshot::take();
  {
    auto reactor = m::io_reactor::try_prepare(storage.get(), options);
    CHECK(reactor.has_value(), "reactor borrowed construct");
    CHECK(!reactor->uses_owned_backing(), "reactor borrowed provenance");
    CHECK(reactor->speculative_io_enabled(),
          "reactor speculative policy observable");
    CHECK(reactor->plan_descriptor().topology == m::executor_topology::reactor,
          "reactor topology");
    auto plan = reactor->resource_plan();
    CHECK(plan.event_records == options.event_batch_size &&
              plan.descriptor_states == options.descriptor_capacity &&
              plan.operation_records == options.operation_capacity &&
              plan.operation_record_bytes >=
                  sizeof(m::detail::native_io_operation_payload) &&
              plan.socket_operation_records == options.operation_capacity &&
              plan.scatter_gather_vectors_per_operation ==
                  m::maximum_io_vectors_per_operation &&
              plan.socket_address_bytes_per_operation ==
                  sizeof(::sockaddr_storage) &&
              plan.cancellation_commands == options.operation_capacity &&
              plan.backend_registry_entries == options.operation_capacity &&
              plan.active_registry_slots ==
                  *m::detail::active_io_registry::slot_capacity(
                      options.operation_capacity) &&
              plan.completion_records == options.operation_capacity,
          "reactor detailed resource plan");
    CHECK(reactor->descriptor_pool_snapshot().capacity ==
                  options.descriptor_capacity &&
              reactor->operation_pool_snapshot().capacity ==
                  options.operation_capacity,
          "reactor planned pool capacities observable");
    reactor->stop();
  }
  CHECK(global_allocation_snapshot::take() == allocation_before_success,
        "reactor borrowed lifetime avoids global new/delete");
  return EXIT_SUCCESS;
}

static int test_strand_plan() {
  m::thread_pool_options pool_options{};
  pool_options.queue_capacity = m::thread_pool<>::minimum_queue_capacity(12);
  pool_options.threads.stack_bytes = m::size_t{512} << 10;
  auto allocation_before_base = global_allocation_snapshot::take();
  m::owned_thread_pool<> base{1, pool_options};
  CHECK(global_allocation_snapshot::take() == allocation_before_base,
        "owned pool root avoids global new/delete");

  using strand_type = m::strand<m::thread_pool<>>;
  auto required = strand_type::requirements();
  CHECK(required.has_value(), "strand requirements");
  supplied_region<typename strand_type::storage_tag> storage{*required};
  storage.fill(0xa5);
  auto short_region = m::one_byte_short(storage.get());
  CHECK(short_region.has_value(), "strand short region");
  CHECK(!strand_type::try_prepare(*short_region, base).has_value(),
        "strand one-short rejection");
  CHECK(storage.all_equal(0xa5), "strand short prepare is read-only");
  auto strand = strand_type::try_prepare(storage.get(), base);
  CHECK(strand.has_value(), "strand borrowed construct");
  CHECK(!strand->uses_owned_backing(), "strand borrowed provenance");
  CHECK(strand->plan_descriptor().routing ==
            m::executor_queue_routing::serialized_base,
        "strand routing");
  strand->close();

  m::strand_options undersized_options{};
  undersized_options.drain_frame_bytes = 1;
  undersized_options.drain_frame_alignment = 64;
  auto undersized_required = strand_type::requirements(undersized_options);
  CHECK(undersized_required.has_value(), "undersized strand requirements");
  supplied_region<typename strand_type::storage_tag> undersized_storage{
      *undersized_required};
  auto allocation_before_failure = global_allocation_snapshot::take();
  auto undersized = strand_type::try_prepare(undersized_storage.get(), base,
                                             undersized_options);
  CHECK(!undersized.has_value(), "undersized strand drain frame rejected");
  CHECK(undersized.error().resource == m::resource_errc::unsupported_resource,
        "undersized strand drain frame typed error");
  CHECK(global_allocation_snapshot::take() == allocation_before_failure,
        "undersized borrowed strand rollback avoids global new/delete");
  auto undersized_retry = strand_type::try_prepare(undersized_storage.get(),
                                                   base, undersized_options);
  CHECK(!undersized_retry.has_value(), "undersized strand region reusable");
  return EXIT_SUCCESS;
}

static int test_prethread_validation() {
  m::thread_pool_options undersized_stack{};
  undersized_stack.threads.stack_bytes = 1;
  auto stack_result = m::thread_pool_core<>::requirements(1, undersized_stack);
  CHECK(!stack_result &&
            stack_result.error() == m::resource_errc::insufficient_bytes,
        "undersized stack rejected prethread");

  m::thread_pool_options wrong_route{};
  wrong_route.routing = m::executor_queue_routing::reactor_commands;
  CHECK(!m::thread_pool_core<>::requirements(1, wrong_route).has_value(),
        "routing mismatch rejected");

  m::work_stealing_executor_options unbounded{};
  unbounded.local_deque_max_capacity = 0;
  auto unbounded_result =
      m::work_stealing_executor<>::requirements(1, unbounded);
  CHECK(!unbounded_result.has_value(), "unbounded planned deque rejected");
  CHECK(unbounded_result.error() == m::resource_errc::policy_mismatch,
        "unbounded planned deque typed error");

#if OGI_HAVE_CPU_SET
  if (!m::thread_attr::supports_affinity()) {
    auto affinity = m::cpu_set::empty().set(0);
    m::thread_pool_options options{};
    options.threads.affinity = m::executor_affinity_policy::per_thread;
    options.threads.affinity_sets = &affinity;
    options.threads.affinity_count = 1;
    auto result = m::thread_pool_core<>::requirements(1, options);
    CHECK(!result.has_value(), "unsupported affinity rejected prethread");
    CHECK(result.error() == m::resource_errc::unsupported_resource,
          "unsupported affinity typed error");
  }
#endif
  return EXIT_SUCCESS;
}

int main() {
  CHECK(test_thread_pool_plan() == EXIT_SUCCESS, "thread pool plan");
  CHECK(test_io_thread_plan() == EXIT_SUCCESS, "io thread plan");
  CHECK(test_work_stealing_plan() == EXIT_SUCCESS, "work stealing plan");
  CHECK(test_reactor_plan() == EXIT_SUCCESS, "reactor plan");
  CHECK(test_strand_plan() == EXIT_SUCCESS, "strand plan");
  CHECK(test_prethread_validation() == EXIT_SUCCESS, "prethread validation");
  puts("PASS: executor_plan");
  return EXIT_SUCCESS;
}
