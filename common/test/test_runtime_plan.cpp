#include <ogi/coro/runtime.hpp>

#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/task.hpp>

#include <errno.h>
#include <new>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__) && defined(__x86_64__)
#include <signal.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#endif

#include <ogi/test.hpp>

static size_t runtime_global_allocation_calls{};
static size_t runtime_global_deallocation_calls{};

static void* runtime_global_allocate(size_t bytes) {
  __atomic_fetch_add(&runtime_global_allocation_calls, size_t{1},
                     __ATOMIC_RELAXED);
  auto* result = ::malloc(bytes == 0 ? size_t{1} : bytes);
  if (!result) ::abort();
  return result;
}

static void* runtime_global_allocate_aligned(size_t bytes, size_t alignment) {
  __atomic_fetch_add(&runtime_global_allocation_calls, size_t{1},
                     __ATOMIC_RELAXED);
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* result{};
  if (::posix_memalign(&result, alignment, bytes == 0 ? size_t{1} : bytes) != 0)
    ::abort();
  return result;
}

void* operator new(size_t bytes) { return runtime_global_allocate(bytes); }
void* operator new[](size_t bytes) { return runtime_global_allocate(bytes); }
void* operator new(size_t bytes, const std::nothrow_t&) noexcept {
  return runtime_global_allocate(bytes);
}
void* operator new[](size_t bytes, const std::nothrow_t&) noexcept {
  return runtime_global_allocate(bytes);
}
void* operator new(size_t bytes, std::align_val_t alignment) {
  return runtime_global_allocate_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new[](size_t bytes, std::align_val_t alignment) {
  return runtime_global_allocate_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new(size_t bytes, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  return runtime_global_allocate_aligned(bytes, static_cast<size_t>(alignment));
}
void* operator new[](size_t bytes, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  return runtime_global_allocate_aligned(bytes, static_cast<size_t>(alignment));
}

void operator delete(void* pointer) noexcept {
  __atomic_fetch_add(&runtime_global_deallocation_calls, size_t{1},
                     __ATOMIC_RELAXED);
  ::free(pointer);
}
void operator delete[](void* pointer) noexcept {
  __atomic_fetch_add(&runtime_global_deallocation_calls, size_t{1},
                     __ATOMIC_RELAXED);
  ::free(pointer);
}
void operator delete(void* pointer, size_t) noexcept {
  ::operator delete(pointer);
}
void operator delete[](void* pointer, size_t) noexcept {
  ::operator delete[](pointer);
}
void operator delete(void* pointer, std::align_val_t) noexcept {
  ::operator delete(pointer);
}
void operator delete[](void* pointer, std::align_val_t) noexcept {
  ::operator delete[](pointer);
}
void operator delete(void* pointer, size_t, std::align_val_t) noexcept {
  ::operator delete(pointer);
}
void operator delete[](void* pointer, size_t, std::align_val_t) noexcept {
  ::operator delete[](pointer);
}

struct global_allocation_snapshot {
  size_t allocations{};
  size_t deallocations{};

  [[nodiscard]] static global_allocation_snapshot take() noexcept {
    return {
        __atomic_load_n(&runtime_global_allocation_calls, __ATOMIC_RELAXED),
        __atomic_load_n(&runtime_global_deallocation_calls, __ATOMIC_RELAXED)};
  }

  bool operator==(const global_allocation_snapshot&) const noexcept = default;
};

namespace {

bool runtime_native_trace_child{};
constexpr unsigned long runtime_trace_begin = 1;
constexpr unsigned long runtime_trace_end = 2;

#if defined(__linux__) && defined(__x86_64__)
constexpr unsigned long runtime_trace_magic_first = 0x4f474931ul;
constexpr unsigned long runtime_trace_magic_last = 0x5345414cul;

void runtime_trace_marker(unsigned long phase) noexcept {
  (void)::syscall(SYS_prctl, PR_GET_DUMPABLE, runtime_trace_magic_first, phase,
                  runtime_trace_magic_last, 0ul);
}
#else
void runtime_trace_marker(unsigned long) noexcept {}
#endif

struct first_key {};
struct second_key {};
struct compute_key {};
struct reactor_key {};
struct frames_key {};
struct channel_key {};
struct services_key {};
struct strand_key {};
struct extension_key {};
struct full_parallel_key {};
struct full_scope_key {};
struct full_group_key {};
struct trace_first_key {};
struct trace_second_key {};
struct trace_third_key {};

struct lifecycle_log {
  ogi::size_t values[16]{};
  ogi::size_t count{};

  void push(ogi::size_t value) noexcept {
    if (count == 16) ogi::trap();
    values[count++] = value;
  }
};

struct snapshot_stop_race_state {
  void* runtime{};
  void (*observe)(void*) noexcept {};
  ogi::size_t start{};
  ogi::size_t completed{};
  ogi::size_t completed_before_stop_return{};
  ogi::size_t observation_valid{};
  ogi::size_t keep_reading{};
  ogi::size_t reader_calls{};
  ogi::size_t final_reads{};
  ogi::size_t invalid_reads{};
  ogi::size_t destroyed{};
};

void* run_snapshot_stop_race(void* raw) noexcept {
  auto& state = *static_cast<snapshot_stop_race_state*>(raw);
  while (ogi::atomic_load(&state.start, ogi::memory_order::acquire) == 0)
    ::sched_yield();
  state.observe(state.runtime);
  ogi::atomic_store(&state.completed, ogi::size_t{1},
                    ogi::memory_order::release);
  return nullptr;
}

struct snapshot_race_key {};
struct snapshot_race_storage_tag {};

struct snapshot_race_component {
  using key_type = snapshot_race_key;
  using dependencies = ogi::runtime_dependencies<>;
  using storage_tag = snapshot_race_storage_tag;

  struct object_type {
    snapshot_stop_race_state* state{};
  };

  snapshot_stop_race_state* state{};

  [[nodiscard]] constexpr ogi::expected<ogi::resource_requirements,
                                        ogi::resource_errc>
  requirements() const noexcept {
    return ogi::resource_requirements{
        .backing_bytes = 1,
        .metadata_bytes = 1,
        .object_count = 1,
        .alignment = 1,
    };
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] ogi::expected<object_type*, ogi::runtime_component_error>
  try_start(void* storage, ogi::borrowed_region<storage_tag>,
            Access&) const noexcept {
    return ::new (storage) object_type{state};
  }

  static void stop(object_type& object) noexcept {
    ogi::atomic_store(&object.state->start, ogi::size_t{1},
                      ogi::memory_order::release);
    for (ogi::size_t i = 0; i != (ogi::size_t{1} << 22); ++i) {
      if (ogi::atomic_load(&object.state->completed,
                           ogi::memory_order::acquire) != 0)
        break;
      ::sched_yield();
    }
    ogi::atomic_store(
        &object.state->completed_before_stop_return,
        ogi::atomic_load(&object.state->completed, ogi::memory_order::acquire),
        ogi::memory_order::release);
  }

  static void destroy(object_type& object) noexcept {
    ogi::atomic_store(&object.state->destroyed, ogi::size_t{1},
                      ogi::memory_order::release);
    object.~object_type();
  }

  [[nodiscard]] static ogi::resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    if (ogi::atomic_load(&object.state->destroyed,
                         ogi::memory_order::acquire) != 0)
      ogi::atomic_fetch_add(&object.state->invalid_reads, ogi::size_t{1},
                            ogi::memory_order::relaxed);
    ogi::atomic_fetch_add(&object.state->reader_calls, ogi::size_t{1},
                          ogi::memory_order::release);
    return {};
  }
};

struct misreported_key {};
struct misreported_storage_tag {};

struct misreported_component {
  using key_type = misreported_key;
  using dependencies = ogi::runtime_dependencies<>;
  using storage_tag = misreported_storage_tag;

  struct object_type {};

  [[nodiscard]] constexpr ogi::expected<ogi::resource_requirements,
                                        ogi::resource_errc>
  requirements() const noexcept {
    return ogi::resource_requirements{
        .backing_bytes = 1,
        .metadata_bytes = 1,
        .object_count = 1,
        .slot_count = 10,
        .alignment = 1,
    };
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] ogi::expected<object_type*, ogi::runtime_component_error>
  try_start(void* storage, ogi::borrowed_region<storage_tag>,
            Access&) const noexcept {
    return ::new (storage) object_type{};
  }

  static void stop(object_type&) noexcept {}
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static ogi::resource_snapshot primary_snapshot(
      const object_type&) noexcept {
    return {.capacity = 5};
  }
};

template <class Key>
struct lifecycle_storage_tag {};

template <class Key, class Dependencies = ogi::runtime_dependencies<>>
struct lifecycle_component {
  using key_type = Key;
  using dependencies = Dependencies;
  using storage_tag = lifecycle_storage_tag<Key>;

  struct object_type {
    lifecycle_log* log{};
    ogi::size_t id{};
    bool stopped{};
  };

  lifecycle_log* log{};
  ogi::size_t id{};

  constexpr ogi::expected<ogi::resource_requirements, ogi::resource_errc>
  requirements() const noexcept {
    return ogi::resource_requirements{
        .backing_bytes = 1,
        .metadata_bytes = 1,
        .object_count = 1,
        .alignment = 1,
    };
  }

  constexpr bool sealed_safe() const noexcept { return true; }

  template <class Access>
  ogi::expected<object_type*, ogi::runtime_component_error> try_start(
      void* storage, ogi::borrowed_region<storage_tag>,
      Access&) const noexcept {
    return ::new (storage) object_type{log, id, false};
  }

  static void stop(object_type& object) noexcept {
    if (object.stopped) return;
    object.log->push(object.id);
    object.stopped = true;
  }

  static void destroy(object_type& object) noexcept {
    object.log->push(100 + object.id);
    object.~object_type();
  }
};

struct start_hook_state {
  ogi::size_t thread_creates{};
  ogi::size_t component_calls{};
  ogi::size_t fail_component{ogi::no_runtime_component};
  bool fail_before_start{};
};

struct runtime_io_record {
  ogi::size_t done{};
  int system_error{-1};
  ogi::resource_errc resource{ogi::resource_errc::unsupported_resource};
};

struct runtime_socket_record {
  ogi::size_t done{};
  int write_error{-1};
  int read_error{-1};
  ogi::resource_errc write_resource{ogi::resource_errc::unsupported_resource};
  ogi::resource_errc read_resource{ogi::resource_errc::unsupported_resource};
  ogi::size_t written{};
  ogi::size_t read{};
  char bytes[4]{};
};

ogi::task<void, ogi::planned_io_trait> run_runtime_wait_readable(
    ogi::async_file_descriptor* descriptor, ogi::channel<int>* output,
    runtime_io_record* record) {
  auto result = co_await descriptor->wait_readable();
  if (result && output) {
    int value = 47;
    auto sent = output->try_send(value);
    if (!sent) result.resource = sent.error();
  }
  ogi::atomic_store(&record->system_error, result.ec,
                    ogi::memory_order::release);
  ogi::atomic_store(&record->resource, result.resource,
                    ogi::memory_order::release);
  ogi::atomic_store(&record->done, ogi::size_t{1}, ogi::memory_order::release);
}

ogi::task<void, ogi::planned_io_trait> run_runtime_socket_vectors(
    ogi::async_file_descriptor* writer, ogi::async_file_descriptor* reader,
    runtime_socket_record* record) {
  char first[2] = {'s', 'e'};
  char second[2] = {'a', 'l'};
  ogi::const_buffer outgoing[2]{
      {reinterpret_cast<ogi::byte const*>(first), sizeof(first)},
      {reinterpret_cast<ogi::byte const*>(second), sizeof(second)}};
  auto written = co_await writer->writev({outgoing, 2});
  record->write_error = written.ec;
  record->write_resource = written.resource;
  if (written) record->written = written.get<0>();

  ogi::mutable_buffer incoming[2]{
      {reinterpret_cast<ogi::byte*>(record->bytes), 1},
      {reinterpret_cast<ogi::byte*>(record->bytes + 1), 3}};
  auto read = co_await reader->readv({incoming, 2});
  record->read_error = read.ec;
  record->read_resource = read.resource;
  if (read) record->read = read.get<0>();
  ogi::atomic_store(&record->done, ogi::size_t{1}, ogi::memory_order::release);
}

bool wait_for(ogi::size_t* value, ogi::size_t target) noexcept {
#if defined(OGI_TSAN)
  constexpr ogi::size_t attempts = 300000;
#else
  constexpr ogi::size_t attempts = 50000;
#endif
  for (ogi::size_t i = 0; i < attempts; ++i) {
    if (ogi::atomic_load(value, ogi::memory_order::acquire) >= target)
      return true;
    ::usleep(100);
  }
  return ogi::atomic_load(value, ogi::memory_order::acquire) >= target;
}

bool wait_for_frame_release(ogi::frame_domain_ref domain) noexcept {
#if defined(OGI_TSAN)
  constexpr ogi::size_t attempts = 300000;
#else
  constexpr ogi::size_t attempts = 50000;
#endif
  for (ogi::size_t i = 0; i < attempts; ++i) {
    if (domain.snapshot().current == 0) return true;
    ::usleep(100);
  }
  return domain.snapshot().current == 0;
}

int count_thread_create(void* opaque, ogi::size_t) noexcept {
  auto& state = *static_cast<start_hook_state*>(opaque);
  ogi::atomic_fetch_add(&state.thread_creates, ogi::size_t{1},
                        ogi::memory_order::release);
  return 0;
}

int reject_thread_create(void* opaque, ogi::size_t) noexcept {
  auto& state = *static_cast<start_hook_state*>(opaque);
  ogi::atomic_fetch_add(&state.thread_creates, ogi::size_t{1},
                        ogi::memory_order::release);
  return EAGAIN;
}

int inject_before_start(void* opaque) noexcept {
  auto& state = *static_cast<start_hook_state*>(opaque);
  return state.fail_before_start ? EAGAIN : 0;
}

int inject_component(void* opaque, ogi::size_t index) noexcept {
  auto& state = *static_cast<start_hook_state*>(opaque);
  ogi::atomic_fetch_add(&state.component_calls, ogi::size_t{1},
                        ogi::memory_order::release);
  return index == state.fail_component ? EAGAIN : 0;
}

struct service_a {
  static inline ogi::size_t constructions{};
  static inline ogi::size_t stops{};
  service_a() noexcept { ++constructions; }
  void stop() noexcept { ++stops; }
};

struct service_b {
  service_a* dependency{};
  static inline ogi::size_t constructions{};
  static inline ogi::size_t stops{};
  explicit service_b(service_a* service) noexcept : dependency{service} {
    ++constructions;
  }
  void stop() noexcept { ++stops; }
};

}  // namespace

template <>
struct ogi::service_traits<service_b> {
  using dependencies = ogi::service_dependencies<service_a>;
  static constexpr ogi::uint32_t required_capabilities = 0;

  template <class Pack>
  static service_b* construct(void* storage, Pack& services) noexcept {
    return ::new (storage) service_b{&services.template get<service_a>()};
  }

  static void stop(service_b& service) noexcept { service.stop(); }
};

namespace {

using first_component = ogi::runtime_resource_component<first_key>;
using second_component =
    ogi::runtime_resource_component<second_key,
                                    ogi::runtime_dependencies<first_key>>;
using missing_dependency_component =
    ogi::runtime_resource_component<second_key,
                                    ogi::runtime_dependencies<extension_key>>;
using plan_type = ogi::runtime_plan<first_component, second_component>;
using runtime_type = typename plan_type::runtime_type;

static_assert(
    ogi::runtime_graph_validation<first_component, second_component>::valid);
static_assert(
    !ogi::runtime_graph_validation<first_component, first_component>::valid);
static_assert(!ogi::runtime_graph_validation<
              first_component, missing_dependency_component>::valid);
static_assert(
    !ogi::runtime_graph_validation<second_component, first_component>::valid);

using compute_component = ogi::runtime_work_stealing_component<compute_key>;
using reactor_component = ogi::runtime_io_reactor_component<reactor_key>;
using frames_component = ogi::runtime_frame_domain_component<frames_key>;
using channel_component = ogi::runtime_channel_component<int, channel_key>;
using services_component =
    ogi::runtime_service_component<services_key, service_a, service_b>;
using strand_component =
    ogi::runtime_strand_component<strand_key, compute_key, 4>;
using extension_component =
    ogi::runtime_resource_component<extension_key,
                                    ogi::runtime_dependencies<frames_key>>;
using aggregate_plan =
    ogi::runtime_plan<compute_component, reactor_component, frames_component,
                      channel_component, services_component, strand_component,
                      extension_component>;
using aggregate_runtime = typename aggregate_plan::runtime_type;
using full_parallel_component =
    ogi::runtime_parallel_for_component<full_parallel_key, frames_key,
                                        ogi::planned_cpu_trait>;
using full_scope_component =
    ogi::runtime_task_scope_component<full_scope_key, compute_key, frames_key,
                                      ogi::planned_cpu_trait>;
using full_group_component =
    ogi::runtime_task_group_component<int, full_group_key, compute_key,
                                      frames_key, ogi::planned_cpu_trait>;
using full_aggregate_plan =
    ogi::runtime_plan<compute_component, reactor_component, frames_component,
                      full_parallel_component, full_scope_component,
                      full_group_component, channel_component,
                      strand_component>;
using full_aggregate_runtime = typename full_aggregate_plan::runtime_type;
using snapshot_race_plan = ogi::runtime_plan<snapshot_race_component>;
using snapshot_race_runtime = typename snapshot_race_plan::runtime_type;
using misreported_plan = ogi::runtime_plan<misreported_component>;
using misreported_runtime = typename misreported_plan::runtime_type;

void observe_during_stop(void* raw) noexcept {
  auto& runtime = *static_cast<snapshot_race_runtime*>(raw);
  auto observation = runtime.observability_snapshot();
  auto& state = runtime.template get<snapshot_race_key>().state;
  ogi::atomic_store(
      &state->observation_valid,
      observation.validation.within_plan() ? ogi::size_t{1} : ogi::size_t{0},
      ogi::memory_order::release);
}

struct snapshot_join_reader_args {
  snapshot_race_runtime* runtime{};
  snapshot_stop_race_state* state{};
  ogi::size_t saw_active{};
  ogi::size_t saw_final{};
  ogi::size_t completed{};
};

void* run_snapshot_join_race(void* raw) noexcept {
  auto* args = static_cast<snapshot_join_reader_args*>(raw);
  while (ogi::atomic_load(&args->state->keep_reading,
                          ogi::memory_order::acquire) != 0) {
    auto component =
        args->runtime->template component_snapshot<snapshot_race_key>();
    if (component.active && component.has_primary)
      ogi::atomic_store(&args->saw_active, ogi::size_t{1},
                        ogi::memory_order::release);
    if (component.active && !component.has_primary)
      ogi::atomic_fetch_add(&args->state->invalid_reads, ogi::size_t{1},
                            ogi::memory_order::relaxed);
    auto observation = args->runtime->observability_snapshot();
    if (!observation.validation.within_plan())
      ogi::atomic_fetch_add(&args->state->invalid_reads, ogi::size_t{1},
                            ogi::memory_order::relaxed);
    if (observation.epoch ==
        ogi::runtime_observation_epoch::final_before_component_destroy) {
      ogi::atomic_store(&args->saw_final, ogi::size_t{1},
                        ogi::memory_order::release);
      ogi::atomic_fetch_add(&args->state->final_reads, ogi::size_t{1},
                            ogi::memory_order::release);
    }
  }
  ogi::atomic_store(&args->completed, ogi::size_t{1},
                    ogi::memory_order::release);
  return nullptr;
}

ogi::work_stealing_executor_options compute_options() {
  ogi::work_stealing_executor_options options{};
  options.shared_queue_capacity =
      compute_component::object_type::minimum_shared_queue_capacity(16);
  options.local_deque_capacity = 8;
  options.local_deque_max_capacity = 16;
  options.thread_inbox_capacity = 8;
  options.threads.stack_bytes = ogi::size_t{512} << 10;
  options.collect_metrics = true;
  return options;
}

ogi::io_reactor_options reactor_options() {
  ogi::io_reactor_options options{};
  options.post_queue_capacity =
      ogi::io_reactor::minimum_post_queue_capacity(16);
  options.event_batch_size = 8;
  options.descriptor_capacity = 4;
  options.operation_capacity = 8;
  options.timers.capacity = 8;
  options.timers.expiry_batch_size = 4;
  options.threads.stack_bytes = ogi::size_t{512} << 10;
  options.collect_metrics = true;
  return options;
}

aggregate_plan make_aggregate_plan(ogi::runtime_options runtime_options = {}) {
  static constexpr ogi::frame_class_options frame_classes[]{
      {4096, 16, 4096},
  };
  ogi::frame_domain_options frame_options{
      frame_classes,
      1,
      ogi::frame_oversize_policy::reject,
      ogi::no_frame_class,
      {},
      4,
      0,
  };
  ogi::strand_options serialized{};
  serialized.drain_frame_bytes = 8192;
  serialized.drain_frame_alignment = 4096;
  ogi::resource_requirements extension{
      .backing_bytes = 127,
      .committed_bytes = 64,
      .metadata_bytes = 63,
      .object_count = 2,
      .slot_count = 5,
      .alignment = 64,
  };
  return aggregate_plan{
      runtime_options,
      compute_component{2, compute_options()},
      reactor_component{reactor_options()},
      frames_component{frame_options},
      channel_component{{.capacity = 8, .capture_waiter_executor = true}},
      services_component{ogi::resource_capabilities::all(), true},
      strand_component{serialized},
      extension_component{extension},
  };
}

full_aggregate_plan make_full_aggregate_plan() {
  static constexpr ogi::frame_class_options frame_classes[]{
      {4096, 16, 4096},
  };
  ogi::frame_domain_options frame_options{
      frame_classes,
      1,
      ogi::frame_oversize_policy::reject,
      ogi::no_frame_class,
      {},
      4,
      0,
  };
  ogi::strand_options serialized{};
  serialized.drain_frame_bytes = 8192;
  serialized.drain_frame_alignment = 4096;
  return full_aggregate_plan{
      compute_component{2, compute_options()},
      reactor_component{reactor_options()},
      frames_component{frame_options},
      full_parallel_component{2, 4096},
      full_scope_component{{.child_capacity = 2, .maximum_frame_bytes = 4096}},
      full_group_component{{.child_capacity = 2, .maximum_frame_bytes = 4096}},
      channel_component{{.capacity = 8, .capture_waiter_executor = true}},
      strand_component{serialized},
  };
}

template <class Plan>
void* allocate_for(const Plan& plan) {
  auto required = plan.requirements();
  CHECK(required);
  auto alignment = required->alignment;
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* memory{};
  CHECK(posix_memalign(&memory, alignment, required->backing_bytes) == 0);
  return memory;
}

enum class unjoined_runtime_lifetime_case {
  prepared,
  started,
  stopped,
  start_failed,
  move_assignment,
};

void expect_unjoined_runtime_lifetime_trap(
    unjoined_runtime_lifetime_case lifetime_case) {
  auto child = ::fork();
  CHECK(child >= 0);
  if (child == 0) {
    first_component first{{
        .backing_bytes = 17,
        .metadata_bytes = 17,
        .object_count = 1,
        .slot_count = 2,
        .alignment = 8,
    }};
    second_component second{{
        .backing_bytes = 33,
        .committed_bytes = 33,
        .object_count = 1,
        .slot_count = 3,
        .alignment = 16,
    }};
    start_hook_state start_hook{};
    ogi::runtime_options options{};
    if (lifetime_case == unjoined_runtime_lifetime_case::start_failed) {
      start_hook.fail_before_start = true;
      options.before_start = &inject_before_start;
      options.hook_context = &start_hook;
    }
    plan_type plan{options, first, second};
    auto required = plan.requirements();
    if (!required) _exit(120);

    void* target_memory{};
    auto alignment = required->alignment;
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    if (::posix_memalign(&target_memory, alignment,
                         required->backing_bytes) != 0)
      _exit(121);
    auto target_region =
        ogi::borrowed_region<plan_type::storage_tag>::try_make(
            target_memory, required->backing_bytes, required->alignment,
            {0x1311});
    if (!target_region) _exit(122);
    auto target = runtime_type::try_prepare(*target_region, plan);
    if (!target) _exit(123);

    if (lifetime_case == unjoined_runtime_lifetime_case::started ||
        lifetime_case == unjoined_runtime_lifetime_case::stopped) {
      if (!target->start()) _exit(124);
    }
    if (lifetime_case == unjoined_runtime_lifetime_case::stopped)
      if (!target->stop()) _exit(125);
    if (lifetime_case == unjoined_runtime_lifetime_case::start_failed) {
      auto failed = target->start();
      if (failed ||
          target->snapshot().state !=
              ogi::runtime_lifecycle_state::start_failed)
        _exit(129);
    }

    if (lifetime_case == unjoined_runtime_lifetime_case::move_assignment) {
      void* source_memory{};
      if (::posix_memalign(&source_memory, alignment,
                           required->backing_bytes) != 0)
        _exit(126);
      auto source_region =
          ogi::borrowed_region<plan_type::storage_tag>::try_make(
              source_memory, required->backing_bytes, required->alignment,
              {0x1312});
      if (!source_region) _exit(127);
      auto source = runtime_type::try_prepare(*source_region, plan);
      if (!source || !source->join()) _exit(128);
      *target = ogi::move(*source);
      _exit(0);
    }

    target = {};
    _exit(0);
  }

  int status{};
  CHECK(::waitpid(child, &status, 0) == child);
  CHECK(WIFSIGNALED(status));
}

void test_runtime_requires_explicit_join_before_owner_destruction() {
  expect_unjoined_runtime_lifetime_trap(
      unjoined_runtime_lifetime_case::prepared);
  expect_unjoined_runtime_lifetime_trap(
      unjoined_runtime_lifetime_case::started);
  expect_unjoined_runtime_lifetime_trap(
      unjoined_runtime_lifetime_case::stopped);
  expect_unjoined_runtime_lifetime_trap(
      unjoined_runtime_lifetime_case::start_failed);
  expect_unjoined_runtime_lifetime_trap(
      unjoined_runtime_lifetime_case::move_assignment);

  first_component first{{.backing_bytes = 17, .alignment = 8}};
  second_component second{{.backing_bytes = 33, .alignment = 16}};
  plan_type plan{first, second};
  auto required = plan.requirements();
  CHECK(required);

  auto* target_memory = allocate_for(plan);
  auto* source_memory = allocate_for(plan);
  auto target_region = ogi::borrowed_region<plan_type::storage_tag>::try_make(
      target_memory, required->backing_bytes, required->alignment, {0x1313});
  auto source_region = ogi::borrowed_region<plan_type::storage_tag>::try_make(
      source_memory, required->backing_bytes, required->alignment, {0x1314});
  CHECK(target_region);
  CHECK(source_region);
  auto target = runtime_type::try_prepare(*target_region, plan);
  auto source = runtime_type::try_prepare(*source_region, plan);
  CHECK(target);
  CHECK(source);
  CHECK(target->join());
  CHECK(source->join());
  *target = ogi::move(*source);
  CHECK(target->snapshot().state == ogi::runtime_lifecycle_state::joined);
  target = {};
  source = {};
  free(target_memory);
  free(source_memory);

  runtime_type inert;
  runtime_type moved_inert{ogi::move(inert)};
  inert = ogi::move(moved_inert);
}

void test_generic_composition_and_lifecycle() {
  first_component first{{
      .backing_bytes = 17,
      .metadata_bytes = 17,
      .object_count = 1,
      .slot_count = 2,
      .alignment = 8,
  }};
  second_component second{{
      .backing_bytes = 33,
      .committed_bytes = 33,
      .object_count = 1,
      .slot_count = 3,
      .internal_kernel_handles = 1,
      .external_kernel_admissions = 2,
      .alignment = 16,
  }};
  plan_type plan{first, second};
  auto layout = plan.try_layout();
  auto required = plan.requirements();
  CHECK(plan.validate());
  CHECK(layout);
  CHECK(required);
  CHECK(layout->size() == 3);
  CHECK((*layout)[0].offset == 0);
  CHECK((*layout)[1].offset == 32);
  CHECK(required->slot_count == 5);
  CHECK(required->internal_kernel_handles == 1);
  CHECK(required->external_kernel_admissions == 2);

  void* memory{};
  auto allocation_alignment = required->alignment;
  if (allocation_alignment < sizeof(void*))
    allocation_alignment = sizeof(void*);
  CHECK(posix_memalign(&memory, allocation_alignment,
                       required->backing_bytes) == 0);
  auto region = ogi::borrowed_region<plan_type::storage_tag>::try_make(
      memory, required->backing_bytes, required->alignment, {0x1300});
  CHECK(region);

  auto prepared = runtime_type::try_prepare(
      *region, plan, ogi::runtime_resource_budget::exact(*required));
  CHECK(prepared);
  CHECK(prepared->snapshot().state == ogi::runtime_lifecycle_state::prepared);
  CHECK(prepared->snapshot().active_components == 0);
  auto premature_seal = prepared->seal();
  CHECK(!premature_seal);
  CHECK(premature_seal.error().stage == ogi::runtime_prepare_stage::seal);
  CHECK(prepared->start());
  CHECK(prepared->snapshot().state == ogi::runtime_lifecycle_state::started);
  CHECK(prepared->snapshot().active_components == 2);
  CHECK(prepared->template get<first_key>().size() == 17);
  CHECK(prepared->template get<second_key>().size() == 33);
  CHECK(prepared->seal());
  CHECK(prepared->snapshot().state == ogi::runtime_lifecycle_state::sealed);
  CHECK(prepared->snapshot().seal_generation == 1);
  auto observation = prepared->observability_snapshot();
  CHECK(observation.validation.within_plan());
  auto const& reservations = observation.resource_plan(
      ogi::runtime_observed_resource::static_reservations);
  CHECK(reservations.observations == 2);
  CHECK(reservations.planned_capacity == 5);
  CHECK(reservations.observed_capacity == 5);
  CHECK(reservations.capacity_margin() == 0);
  CHECK(reservations.high_water_margin() == 0);
  CHECK(reservations.high_water_bound ==
        ogi::resource_bound::conservative_upper_bound);
  CHECK(prepared->stop());
  CHECK(prepared->stop());
  CHECK(prepared->join());
  CHECK(prepared->join());
  CHECK(prepared->snapshot().state == ogi::runtime_lifecycle_state::joined);
  CHECK(prepared->snapshot().active_components == 0);
  auto restart = prepared->start();
  CHECK(!restart);
  CHECK(restart.error().resource == ogi::resource_errc::policy_mismatch);

  prepared = {};
  free(memory);
}

void test_snapshot_reader_does_not_block_stop_progress() {
  snapshot_stop_race_state state{};
  state.observe = &observe_during_stop;
  snapshot_race_plan plan{snapshot_race_component{&state}};
  auto required = plan.requirements();
  CHECK(required);
  auto* memory = allocate_for(plan);
  auto region = ogi::borrowed_region<snapshot_race_plan::storage_tag>::try_make(
      memory, required->backing_bytes, required->alignment, {0x1309});
  CHECK(region);
  auto prepared = snapshot_race_runtime::try_prepare(*region, plan);
  CHECK(prepared);
  state.runtime = &*prepared;
  CHECK(prepared->start());

  pthread_t reader{};
  CHECK(::pthread_create(&reader, nullptr, &run_snapshot_stop_race, &state) ==
        0);
  CHECK(prepared->seal());
  CHECK(prepared->stop());
  CHECK(::pthread_join(reader, nullptr) == 0);
  CHECK(ogi::atomic_load(&state.completed_before_stop_return,
                         ogi::memory_order::acquire) == 1);
  CHECK(ogi::atomic_load(&state.observation_valid,
                         ogi::memory_order::acquire) == 1);
  CHECK(prepared->join());
  auto final = prepared->observability_snapshot();
  CHECK(final.epoch ==
        ogi::runtime_observation_epoch::final_before_component_destroy);
  CHECK(final.validation.within_plan());
  prepared = {};
  free(memory);
}

void test_snapshot_readers_race_join_without_destroyed_access() {
  constexpr ogi::size_t reader_count = 8;
  snapshot_stop_race_state state{};
  state.completed = 1;
  state.keep_reading = 1;
  snapshot_race_plan plan{snapshot_race_component{&state}};
  auto required = plan.requirements();
  CHECK(required);
  auto* memory = allocate_for(plan);
  auto region = ogi::borrowed_region<snapshot_race_plan::storage_tag>::try_make(
      memory, required->backing_bytes, required->alignment, {0x1310});
  CHECK(region);
  auto prepared = snapshot_race_runtime::try_prepare(*region, plan);
  CHECK(prepared);
  CHECK(prepared->start());
  CHECK(prepared->seal());

  pthread_t readers[reader_count]{};
  snapshot_join_reader_args args[reader_count]{};
  for (ogi::size_t i = 0; i < reader_count; ++i) {
    args[i] = {&*prepared, &state};
    CHECK(::pthread_create(&readers[i], nullptr, &run_snapshot_join_race,
                           &args[i]) == 0);
  }
  bool all_active{};
  for (ogi::size_t spin = 0; spin != (ogi::size_t{1} << 24); ++spin) {
    all_active = true;
    for (ogi::size_t i = 0; i < reader_count; ++i)
      if (ogi::atomic_load(&args[i].saw_active, ogi::memory_order::acquire) ==
          0) {
        all_active = false;
        break;
      }
    if (all_active) break;
    ::sched_yield();
  }
  CHECK(all_active);

  CHECK(prepared->join());
  bool all_final{};
  for (ogi::size_t spin = 0; spin != (ogi::size_t{1} << 24); ++spin) {
    all_final = true;
    for (ogi::size_t i = 0; i < reader_count; ++i)
      if (ogi::atomic_load(&args[i].saw_final, ogi::memory_order::acquire) ==
          0) {
        all_final = false;
        break;
      }
    if (all_final) break;
    ::sched_yield();
  }
  CHECK(all_final);
  ogi::atomic_store(&state.keep_reading, ogi::size_t{0},
                    ogi::memory_order::release);
  for (ogi::size_t i = 0; i < reader_count; ++i) {
    CHECK(::pthread_join(readers[i], nullptr) == 0);
    CHECK(ogi::atomic_load(&args[i].completed, ogi::memory_order::acquire) ==
          1);
  }
  CHECK(ogi::atomic_load(&state.destroyed, ogi::memory_order::acquire) == 1);
  CHECK(ogi::atomic_load(&state.invalid_reads, ogi::memory_order::acquire) ==
        0);
  auto const reads_after_join =
      ogi::atomic_load(&state.reader_calls, ogi::memory_order::acquire);
  for (ogi::size_t i = 0; i < 128; ++i) {
    auto final = prepared->observability_snapshot();
    auto component = prepared->template component_snapshot<snapshot_race_key>();
    CHECK(final.epoch ==
          ogi::runtime_observation_epoch::final_before_component_destroy);
    CHECK(component.stopped && !component.active);
  }
  CHECK(ogi::atomic_load(&state.reader_calls, ogi::memory_order::acquire) ==
        reads_after_join);
  prepared = {};
  free(memory);
}

void test_misreported_exact_capacity_is_rejected() {
#ifndef NDEBUG
  auto child = ::fork();
  CHECK(child >= 0);
  if (child == 0) {
    misreported_plan plan{misreported_component{}};
    auto required = plan.requirements();
    if (!required) _exit(120);
    auto* memory = allocate_for(plan);
    auto region = ogi::borrowed_region<misreported_plan::storage_tag>::try_make(
        memory, required->backing_bytes, required->alignment, {0x130a});
    if (!region) _exit(121);
    auto prepared = misreported_runtime::try_prepare(*region, plan);
    if (!prepared || !prepared->start()) _exit(122);
    (void)prepared->seal();
    _exit(0);
  }
  int status{};
  CHECK(::waitpid(child, &status, 0) == child);
  CHECK(WIFSIGNALED(status));
#else
  misreported_plan plan{misreported_component{}};
  auto required = plan.requirements();
  CHECK(required);
  auto* memory = allocate_for(plan);
  auto region = ogi::borrowed_region<misreported_plan::storage_tag>::try_make(
      memory, required->backing_bytes, required->alignment, {0x130a});
  CHECK(region);
  auto prepared = misreported_runtime::try_prepare(*region, plan);
  CHECK(prepared);
  CHECK(prepared->start());
  CHECK(prepared->seal());
  auto observation = prepared->observability_snapshot();
  CHECK(!observation.validation.within_plan());
  CHECK(observation.validation.resource_plan_checks == 1);
  CHECK(observation.validation.resource_plan_violations == 1);
  CHECK(observation.validation.component_plan_checks == 1);
  CHECK(observation.validation.component_plan_violations == 1);
  CHECK(observation.validation.exact_components == 0);
  CHECK(prepared->stop());
  CHECK(prepared->join());
  prepared = {};
  free(memory);
#endif
}

void test_representative_runtime() {
  service_a::stops = 0;
  service_b::stops = 0;
  service_a::constructions = 0;
  service_b::constructions = 0;
  auto plan = make_aggregate_plan();
  auto layout = plan.try_layout();
  auto required = plan.requirements();
  CHECK(layout);
  CHECK(required);
  CHECK(layout->size() == aggregate_plan::component_count + 1);
  CHECK(required->bound == ogi::resource_bound::exact);
  CHECK(required->stack_bytes == 3 * (ogi::size_t{512} << 10));

  ogi::resource_requirements component_total{};
  auto add_component = [&component_total](auto const& component) {
    auto one = component.requirements();
    CHECK(one);
    auto next = component_total.try_compose(*one);
    CHECK(next);
    component_total = *next;
  };
  add_component(plan.template component<0>());
  add_component(plan.template component<1>());
  add_component(plan.template component<2>());
  add_component(plan.template component<3>());
  add_component(plan.template component<4>());
  add_component(plan.template component<5>());
  add_component(plan.template component<6>());
  auto const& control = (*layout)[aggregate_plan::component_count];
  CHECK(control.bytes == sizeof(aggregate_runtime::core_type));
  CHECK(control.offset + control.bytes == required->backing_bytes);
  CHECK(required->virtual_bytes == component_total.virtual_bytes);
  CHECK(required->committed_bytes == component_total.committed_bytes);
  CHECK(required->stack_bytes == component_total.stack_bytes);
  CHECK(required->slot_count == component_total.slot_count);
  CHECK(required->internal_kernel_handles ==
        component_total.internal_kernel_handles);
  CHECK(required->external_kernel_admissions ==
        component_total.external_kernel_admissions);
  CHECK(required->metadata_bytes ==
        component_total.metadata_bytes + sizeof(aggregate_runtime::core_type));
  CHECK(required->object_count ==
        component_total.object_count + aggregate_plan::component_count + 1);

  // A later extension cannot move any already-declared component segment.
  using prefix_plan = ogi::runtime_plan<compute_component, reactor_component,
                                        frames_component, channel_component,
                                        services_component, strand_component>;
  auto complete = make_aggregate_plan();
  prefix_plan prefix{
      complete.template component<0>(), complete.template component<1>(),
      complete.template component<2>(), complete.template component<3>(),
      complete.template component<4>(), complete.template component<5>()};
  auto prefix_layout = prefix.try_layout();
  CHECK(prefix_layout);
  for (ogi::size_t i = 0; i < prefix_plan::component_count; ++i) {
    CHECK((*prefix_layout)[i].offset == (*layout)[i].offset);
    CHECK((*prefix_layout)[i].bytes == (*layout)[i].bytes);
    CHECK((*prefix_layout)[i].alignment == (*layout)[i].alignment);
  }

  auto* memory = allocate_for(plan);
  auto region = ogi::borrowed_region<aggregate_plan::storage_tag>::try_make(
      memory, required->backing_bytes, required->alignment, {0x1301});
  CHECK(region);
  auto allocation_before_runtime = global_allocation_snapshot::take();
  auto prepared = aggregate_runtime::try_prepare(
      *region, plan, ogi::runtime_resource_budget::exact(*required));
  CHECK(prepared);
  CHECK(prepared->snapshot().active_components == 0);
  CHECK(prepared->start());
  CHECK(prepared->snapshot().active_components ==
        aggregate_plan::component_count);
  CHECK(!prepared->template get<compute_key>().uses_owned_backing());
  CHECK(!prepared->template get<reactor_key>().uses_owned_backing());
  CHECK(!prepared->template get<strand_key>().uses_owned_backing());
  CHECK(prepared->template get<compute_key>().num_workers() == 2);
  CHECK(prepared->template get<reactor_key>().event_batch_size() == 8);
  CHECK(prepared->template get<frames_key>().descriptor().slot_count == 16);
  CHECK(prepared->template get<channel_key>().capacity() == 8);
  auto& services = prepared->template get<services_key>();
  CHECK(services.template get<service_b>().dependency ==
        &services.template get<service_a>());
  CHECK(prepared->template get<extension_key>().size() == 127);
  CHECK(prepared->seal());

  if (runtime_native_trace_child) runtime_trace_marker(runtime_trace_begin);

  ogi::detail::runtime_backing_test_hooks backing_hooks{};
  ogi::atomic_store(&backing_hooks.deny, ogi::uint8_t{1},
                    ogi::memory_order::release);
  ogi::atomic_store(&ogi::detail::runtime_backing_active_test_hooks,
                    &backing_hooks, ogi::memory_order::release);
  auto sealed_allocations = global_allocation_snapshot::take();

  {
    auto& reactor = prepared->template get<reactor_key>();
    auto& compute = prepared->template get<compute_key>();
    auto& frames = prepared->template get<frames_key>();
    auto& output = prepared->template get<channel_key>();
    auto& serialized = prepared->template get<strand_key>();

    auto reactor_plan = reactor.resource_plan();
    CHECK(reactor_plan.socket_operation_records ==
          reactor_options().operation_capacity);
    CHECK(reactor_plan.scatter_gather_vectors_per_operation ==
          ogi::maximum_io_vectors_per_operation);
    CHECK(reactor_plan.socket_address_bytes_per_operation ==
          sizeof(::sockaddr_storage));

    CHECK(compute.try_post(std::noop_coroutine()));
    CHECK(reactor.try_post(std::noop_coroutine()));
    CHECK(serialized.try_post(std::noop_coroutine()));

    int pipe_fds[2]{-1, -1};
    CHECK(::pipe(pipe_fds) == 0);
    CHECK(ogi::async_file_descriptor::set_nonblocking(pipe_fds[0]));
    CHECK(ogi::async_file_descriptor::set_nonblocking(pipe_fds[1]));
    auto descriptor = ogi::async_file_descriptor::try_adopt(
        reactor, pipe_fds[0], ogi::async_fd_ownership::borrowed);
    CHECK(descriptor);
    auto invalid = ogi::async_file_descriptor::try_adopt(
        reactor, -1, ogi::async_fd_ownership::borrowed);
    CHECK(!invalid);
    CHECK(invalid.error().system_error == EBADF);

    ogi::stop_source readiness_stop{};
    auto readiness_env = ogi::make_io_env(reactor.share(), serialized.share(),
                                          readiness_stop.get_token(), frames);
    auto readiness_reservation = frames.try_reserve(1, 4096);
    CHECK(readiness_reservation);
    runtime_io_record readiness{};
    auto spawned = ogi::try_spawn_detached(
        reactor, readiness_env, *readiness_reservation, [&] {
          return run_runtime_wait_readable(&*descriptor, &output, &readiness);
        });
    CHECK(spawned);
    char byte = 'r';
    CHECK(::write(pipe_fds[1], &byte, 1) == 1);
    CHECK(wait_for(&readiness.done, 1));
    CHECK(ogi::atomic_load(&readiness.system_error,
                           ogi::memory_order::acquire) == 0);
    CHECK(ogi::atomic_load(&readiness.resource, ogi::memory_order::acquire) ==
          ogi::resource_errc::none);
    CHECK(wait_for_frame_release(frames));
    descriptor = {};
    CHECK(::close(pipe_fds[0]) == 0);
    CHECK(::close(pipe_fds[1]) == 0);

    int cancel_fds[2]{-1, -1};
    CHECK(::pipe(cancel_fds) == 0);
    CHECK(ogi::async_file_descriptor::set_nonblocking(cancel_fds[0]));
    auto cancel_descriptor = ogi::async_file_descriptor::try_adopt(
        reactor, cancel_fds[0], ogi::async_fd_ownership::borrowed);
    CHECK(cancel_descriptor);
    ogi::stop_source cancel_source{};
    auto cancel_env = ogi::make_io_env(reactor.share(), serialized.share(),
                                       cancel_source.get_token(), frames);
    auto cancel_reservation = frames.try_reserve(1, 4096);
    CHECK(cancel_reservation);
    runtime_io_record cancelled{};
    auto cancel_spawned =
        ogi::try_spawn_detached(reactor, cancel_env, *cancel_reservation, [&] {
          return run_runtime_wait_readable(&*cancel_descriptor, nullptr,
                                           &cancelled);
        });
    CHECK(cancel_spawned);
    CHECK(cancel_source.request_stop());
    CHECK(wait_for(&cancelled.done, 1));
    CHECK(ogi::atomic_load(&cancelled.system_error,
                           ogi::memory_order::acquire) == ECANCELED);
    CHECK(wait_for_frame_release(frames));
    cancel_descriptor = {};
    CHECK(::close(cancel_fds[0]) == 0);
    CHECK(::close(cancel_fds[1]) == 0);

    int socket_fds[2]{-1, -1};
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds) == 0);
    CHECK(ogi::async_file_descriptor::set_nonblocking(socket_fds[0]));
    CHECK(ogi::async_file_descriptor::set_nonblocking(socket_fds[1]));
    auto socket_reader =
        ogi::async_file_descriptor::try_borrowed(reactor, socket_fds[0]);
    auto socket_writer =
        ogi::async_file_descriptor::try_borrowed(reactor, socket_fds[1]);
    CHECK(socket_reader);
    CHECK(socket_writer);
    auto socket_reservation = frames.try_reserve(1, 4096);
    CHECK(socket_reservation);
    runtime_socket_record socket_record{};
    auto socket_spawned = ogi::try_spawn_detached(
        reactor, readiness_env, *socket_reservation, [&] {
          return run_runtime_socket_vectors(&*socket_writer, &*socket_reader,
                                            &socket_record);
        });
    CHECK(socket_spawned);
    CHECK(wait_for(&socket_record.done, 1));
    CHECK(socket_record.write_error == 0);
    CHECK(socket_record.write_resource == ogi::resource_errc::none);
    CHECK(socket_record.written == 4);
    CHECK(socket_record.read_error == 0);
    CHECK(socket_record.read_resource == ogi::resource_errc::none);
    CHECK(socket_record.read == 4);
    CHECK(::memcmp(socket_record.bytes, "seal", 4) == 0);
    CHECK(wait_for_frame_release(frames));
    socket_reader = {};
    socket_writer = {};
    CHECK(::close(socket_fds[0]) == 0);
    CHECK(::close(socket_fds[1]) == 0);
  }

  auto snapshot = prepared->snapshot();
  CHECK(snapshot.planned == *required);
  CHECK(snapshot.actual == snapshot.planned);
  CHECK(snapshot.supplied_backing_bytes == required->backing_bytes);
  CHECK(snapshot.unused_backing_bytes == 0);
  CHECK(snapshot.caller_backed);
  auto reactor_snapshot = prepared->template component_snapshot<reactor_key>();
  CHECK(reactor_snapshot.has_primary);
  CHECK(reactor_snapshot.has_secondary);
  CHECK(reactor_snapshot.primary.capacity == 4);
  CHECK(reactor_snapshot.secondary.capacity == 8);
  auto channel_snapshot = prepared->template component_snapshot<channel_key>();
  CHECK(channel_snapshot.has_primary);
  CHECK(channel_snapshot.primary.capacity == 8);
  CHECK(channel_snapshot.primary.current == 1);
  auto frame_snapshot = prepared->template component_snapshot<frames_key>();
  CHECK(frame_snapshot.has_primary);
  CHECK(frame_snapshot.primary.high_water >= 1);
  CHECK(frame_snapshot.primary.current == 0);
  CHECK(reactor_snapshot.secondary.high_water >= 1);
  CHECK(reactor_snapshot.secondary.current == 0);
  auto reactor_observation = prepared->template get<reactor_key>().snapshot();
  CHECK(reactor_observation.metrics_enabled);
  CHECK(reactor_observation.descriptors.capacity == 4);
  CHECK(reactor_observation.operations.capacity == 8);
  CHECK(reactor_observation.backend_registry.capacity == 8);
  CHECK(reactor_observation.metrics.wake_requests > 0);
  CHECK(reactor_observation.metrics.backend_wait_syscalls > 0);
  CHECK(reactor_observation.metrics.data_read_syscalls >= 1);
  CHECK(reactor_observation.metrics.data_write_syscalls >= 1);
  CHECK(reactor_observation.metrics.registry_change_syscalls >= 2);
  CHECK(reactor_observation.metrics.completion_posts > 0);
  CHECK(reactor_observation.descriptors.high_water <=
        reactor_observation.descriptors.capacity);
  CHECK(reactor_observation.operations.high_water <=
        reactor_observation.operations.capacity);
  CHECK(reactor_observation.timers.high_water <=
        reactor_observation.timers.capacity);

  auto compute_observation = prepared->template get<compute_key>().snapshot();
  CHECK(compute_observation.metrics_enabled);
  CHECK(compute_observation.workers == 2);
  CHECK(compute_observation.metrics.accepted_posts > 0);
  CHECK(compute_observation.metrics.executed_tasks > 0);

  auto allocation_before_observation = global_allocation_snapshot::take();
  auto aggregate_observation = prepared->observability_snapshot();
  CHECK(global_allocation_snapshot::take() == allocation_before_observation);
  CHECK(aggregate_observation.lifecycle.state ==
        ogi::runtime_lifecycle_state::sealed);
  CHECK(aggregate_observation.lifecycle.planned == *required);
  CHECK(aggregate_observation.observed_components ==
        aggregate_plan::component_count);
  CHECK(aggregate_observation.validation.within_plan());
  CHECK(aggregate_observation.validation.memory_checks == 3);
  CHECK(aggregate_observation.validation.resource_plan_checks == 21);
  CHECK(aggregate_observation.validation.resource_plan_violations == 0);
  CHECK(aggregate_observation.validation.exact_components ==
        aggregate_plan::component_count);
  CHECK(aggregate_observation.executor_components == 1);
  CHECK(aggregate_observation.reactor_components == 1);
  CHECK(aggregate_observation.executors.metrics.accepted_posts ==
        compute_observation.metrics.accepted_posts);
  CHECK(aggregate_observation.reactors.metrics.data_read_syscalls ==
        reactor_observation.metrics.data_read_syscalls);
  CHECK(aggregate_observation.reactors.metrics.data_write_syscalls ==
        reactor_observation.metrics.data_write_syscalls);
  CHECK(aggregate_observation.frame_domains.current == 0);
  CHECK(aggregate_observation.channels.current == 1);
  CHECK(aggregate_observation.strands.high_water >= 1);
  CHECK(aggregate_observation.static_reservations.capacity == 5);
  auto const& local_plan = aggregate_observation.resource_plan(
      ogi::runtime_observed_resource::executor_local_deques);
  CHECK(local_plan.observations == 1);
  CHECK(local_plan.planned_capacity == local_plan.observed_capacity);
  CHECK(local_plan.capacity_margin() == 0);
  CHECK(local_plan.high_water_bound ==
        ogi::resource_bound::conservative_upper_bound);
  auto const& static_plan = aggregate_observation.resource_plan(
      ogi::runtime_observed_resource::static_reservations);
  CHECK(static_plan.observations == 1);
  CHECK(static_plan.planned_capacity == 5);
  CHECK(static_plan.observed_capacity == 5);
  CHECK(static_plan.high_water_margin() == 0);
  CHECK(static_plan.high_water_bound == ogi::resource_bound::exact);

  CHECK(prepared->stop());
  CHECK(prepared->join());
  auto final_observation = prepared->observability_snapshot();
  CHECK(final_observation.epoch ==
        ogi::runtime_observation_epoch::final_before_component_destroy);
  CHECK(final_observation.lifecycle.state ==
        ogi::runtime_lifecycle_state::joined);
  CHECK(final_observation.lifecycle.active_components == 0);
  CHECK(final_observation.observed_components ==
        aggregate_plan::component_count);
  CHECK(final_observation.validation.within_plan());
  CHECK(final_observation.channels.current == 1);
  CHECK(final_observation.reactors.metrics.data_read_syscalls >= 1);
  if (runtime_native_trace_child) runtime_trace_marker(runtime_trace_end);
  CHECK(global_allocation_snapshot::take() == sealed_allocations);
  ogi::atomic_store(
      &ogi::detail::runtime_backing_active_test_hooks,
      static_cast<ogi::detail::runtime_backing_test_hooks*>(nullptr),
      ogi::memory_order::release);
  CHECK(backing_hooks.map_calls == 0);
  CHECK(backing_hooks.unmap_calls == 0);
  CHECK(backing_hooks.advise_calls == 0);
  CHECK(backing_hooks.residency_calls == 0);
  CHECK(backing_hooks.lock_calls == 0);
  CHECK(backing_hooks.unlock_calls == 0);
  CHECK(service_a::stops == 1);
  CHECK(service_b::stops == 1);
  CHECK(service_a::constructions == 1);
  CHECK(service_b::constructions == 1);
  prepared = {};
  CHECK(global_allocation_snapshot::take() == allocation_before_runtime);
  free(memory);
}

void test_complete_runtime_observability_aggregate() {
  auto plan = make_full_aggregate_plan();
  auto required = plan.requirements();
  CHECK(required);
  CHECK(required->bound == ogi::resource_bound::exact);

  auto* memory = allocate_for(plan);
  auto region =
      ogi::borrowed_region<full_aggregate_plan::storage_tag>::try_make(
          memory, required->backing_bytes, required->alignment, {0x1308});
  CHECK(region);
  auto allocation_before_runtime = global_allocation_snapshot::take();
  auto prepared = full_aggregate_runtime::try_prepare(
      *region, plan, ogi::runtime_resource_budget::exact(*required));
  CHECK(prepared);
  CHECK(prepared->start());
  CHECK(prepared->seal());

  auto allocation_before_observation = global_allocation_snapshot::take();
  auto observation = prepared->observability_snapshot();
  CHECK(global_allocation_snapshot::take() == allocation_before_observation);
  CHECK(observation.epoch == ogi::runtime_observation_epoch::live);
  CHECK(observation.lifecycle.state == ogi::runtime_lifecycle_state::sealed);
  CHECK(observation.lifecycle.planned == *required);
  CHECK(observation.observed_components ==
        full_aggregate_plan::component_count);
  CHECK(observation.executor_components == 1);
  CHECK(observation.reactor_components == 1);
  CHECK(observation.validation.within_plan());
  CHECK(observation.validation.exact_components ==
        full_aggregate_plan::component_count);
  CHECK(observation.validation.conservative_components == 0);
  CHECK(observation.validation.component_plan_checks ==
        full_aggregate_plan::component_count);
  CHECK(observation.validation.resource_checks == 18);
  CHECK(observation.validation.resource_plan_checks == 22);
  CHECK(observation.validation.resource_plan_violations == 0);
  CHECK(observation.executors.shared_queue.capacity >= 16);
  CHECK(observation.reactors.descriptors.capacity ==
        reactor_options().descriptor_capacity);
  CHECK(observation.reactors.operations.capacity ==
        reactor_options().operation_capacity);
  CHECK(observation.reactors.timers.capacity ==
        reactor_options().timers.capacity);
  CHECK(observation.frame_domains.current == 8);
  CHECK(observation.frame_domains.capacity == 16);
  CHECK(observation.parallel_workspaces.capacity == 2);
  CHECK(observation.parallel_workspaces.current == 0);
  CHECK(observation.task_scopes.capacity == 2);
  CHECK(observation.task_scopes.current == 0);
  CHECK(observation.task_groups.capacity == 2);
  CHECK(observation.task_groups.current == 0);
  CHECK(observation.channels.capacity == 8);
  CHECK(observation.strands.capacity == 16);
  for (ogi::size_t i = 0; i < ogi::runtime_observed_resource_count; ++i) {
    auto const resource = static_cast<ogi::runtime_observed_resource>(i);
    auto const& resource_plan = observation.resource_plan(resource);
    if (resource == ogi::runtime_observed_resource::static_reservations) {
      CHECK(resource_plan.observations == 0);
      continue;
    }
    CHECK(resource_plan.observations == 1);
    CHECK(resource_plan.within_plan());
    CHECK(resource_plan.planned_capacity == resource_plan.observed_capacity);
    CHECK(resource_plan.capacity_margin() == 0);
  }
  CHECK(
      observation
          .resource_plan(ogi::runtime_observed_resource::executor_local_deques)
          .high_water_bound == ogi::resource_bound::conservative_upper_bound);
  CHECK(observation.resource_plan(ogi::runtime_observed_resource::channels)
            .high_water_bound == ogi::resource_bound::exact);
  CHECK(observation.resource_plan(ogi::runtime_observed_resource::frame_domains)
            .high_water_margin() == 8);

  auto frame_class = prepared->template get<frames_key>().class_snapshot(0);
  CHECK(frame_class);
  CHECK(frame_class->slots.current == 8);
  CHECK(frame_class->slots.capacity == 16);
  CHECK(frame_class->slots.high_water == 8);

  CHECK(prepared->stop());
  CHECK(prepared->join());
  auto final_observation = prepared->observability_snapshot();
  CHECK(final_observation.epoch ==
        ogi::runtime_observation_epoch::final_before_component_destroy);
  CHECK(final_observation.lifecycle.state ==
        ogi::runtime_lifecycle_state::joined);
  CHECK(final_observation.lifecycle.active_components == 0);
  CHECK(final_observation.observed_components ==
        full_aggregate_plan::component_count);
  CHECK(final_observation.validation.within_plan());
  CHECK(final_observation.frame_domains.current == 8);
  CHECK(final_observation.parallel_workspaces.capacity == 2);
  CHECK(final_observation.task_scopes.capacity == 2);
  CHECK(final_observation.task_groups.capacity == 2);
  CHECK(global_allocation_snapshot::take() == allocation_before_observation);

  prepared = {};
  CHECK(global_allocation_snapshot::take() == allocation_before_runtime);
  free(memory);
}

bool all_bytes_equal(void* memory, ogi::size_t bytes,
                     unsigned char value) noexcept {
  auto* data = static_cast<unsigned char*>(memory);
  for (ogi::size_t i = 0; i < bytes; ++i)
    if (data[i] != value) return false;
  return true;
}

void test_prestart_rejection_and_rollback() {
  service_a::constructions = 0;
  service_b::constructions = 0;
  auto plan = make_aggregate_plan();
  start_hook_state admission_state{};
  plan.template component<compute_key>().options.threads.before_create =
      &count_thread_create;
  plan.template component<compute_key>().options.threads.before_create_context =
      &admission_state;
  plan.template component<reactor_key>().options.threads.before_create =
      &count_thread_create;
  plan.template component<reactor_key>().options.threads.before_create_context =
      &admission_state;
  auto required = plan.requirements();
  CHECK(required);
  auto* memory = allocate_for(plan);
  auto region = ogi::borrowed_region<aggregate_plan::storage_tag>::try_make(
      memory, required->backing_bytes, required->alignment, {0x1302});
  CHECK(region);

  memset(memory, 0xa5, required->backing_bytes);
  auto short_region = region->try_subregion(0, required->backing_bytes - 1,
                                            required->alignment);
  CHECK(short_region);
  auto one_byte_short = aggregate_runtime::try_prepare(
      *short_region, plan, ogi::runtime_resource_budget::exact(*required));
  CHECK(!one_byte_short);
  CHECK(one_byte_short.error().resource ==
        ogi::resource_errc::insufficient_bytes);
  CHECK(one_byte_short.error().stage ==
        ogi::runtime_prepare_stage::bind_backing);
  CHECK(all_bytes_equal(memory, required->backing_bytes, 0xa5));

  auto budget = ogi::runtime_resource_budget::exact(*required);
  CHECK(budget.slots > 0);
  --budget.slots;
  auto one_slot_short = aggregate_runtime::try_prepare(*region, plan, budget);
  CHECK(!one_slot_short);
  CHECK(one_slot_short.error().resource ==
        ogi::resource_errc::insufficient_slots);
  CHECK(one_slot_short.error().budget == ogi::runtime_budget_kind::slots);
  CHECK(all_bytes_equal(memory, required->backing_bytes, 0xa5));

  budget = ogi::runtime_resource_budget::exact(*required);
  CHECK(budget.internal_kernel_handles > 0);
  --budget.internal_kernel_handles;
  auto one_internal_short =
      aggregate_runtime::try_prepare(*region, plan, budget);
  CHECK(!one_internal_short);
  CHECK(one_internal_short.error().budget ==
        ogi::runtime_budget_kind::internal_kernel_handles);
  CHECK(all_bytes_equal(memory, required->backing_bytes, 0xa5));

  budget = ogi::runtime_resource_budget::exact(*required);
  CHECK(budget.external_kernel_admissions > 0);
  --budget.external_kernel_admissions;
  auto one_external_short =
      aggregate_runtime::try_prepare(*region, plan, budget);
  CHECK(!one_external_short);
  CHECK(one_external_short.error().budget ==
        ogi::runtime_budget_kind::external_kernel_admissions);
  CHECK(all_bytes_equal(memory, required->backing_bytes, 0xa5));
  CHECK(ogi::atomic_load(&admission_state.thread_creates,
                         ogi::memory_order::acquire) == 0);
  CHECK(service_a::constructions == 0);
  CHECK(service_b::constructions == 0);

  start_hook_state before_state{};
  before_state.fail_before_start = true;
  ogi::runtime_options before_options{};
  before_options.before_start = &inject_before_start;
  before_options.hook_context = &before_state;
  auto before_plan = make_aggregate_plan(before_options);
  before_plan.template component<compute_key>().options.threads.before_create =
      &count_thread_create;
  before_plan.template component<compute_key>()
      .options.threads.before_create_context = &before_state;
  auto before = aggregate_runtime::try_prepare(
      *region, before_plan, ogi::runtime_resource_budget::exact(*required));
  CHECK(before);
  auto rejected_start = before->start();
  CHECK(!rejected_start);
  CHECK(rejected_start.error().stage ==
        ogi::runtime_prepare_stage::before_start);
  CHECK(before->snapshot().state == ogi::runtime_lifecycle_state::start_failed);
  CHECK(before->snapshot().active_components == 0);
  CHECK(ogi::atomic_load(&before_state.thread_creates,
                         ogi::memory_order::acquire) == 0);
  CHECK(before->join());
  before = {};

  start_hook_state partial_state{};
  partial_state.fail_component = 2;
  ogi::runtime_options partial_options{};
  partial_options.before_component_start = &inject_component;
  partial_options.hook_context = &partial_state;
  auto partial_plan = make_aggregate_plan(partial_options);
  partial_plan.template component<compute_key>().options.threads.before_create =
      &count_thread_create;
  partial_plan.template component<compute_key>()
      .options.threads.before_create_context = &partial_state;
  partial_plan.template component<reactor_key>().options.threads.before_create =
      &count_thread_create;
  partial_plan.template component<reactor_key>()
      .options.threads.before_create_context = &partial_state;
  auto partial = aggregate_runtime::try_prepare(
      *region, partial_plan, ogi::runtime_resource_budget::exact(*required));
  CHECK(partial);
  auto partial_start = partial->start();
  CHECK(!partial_start);
  CHECK(partial_start.error().component_index == 2);
  CHECK(partial_start.error().resource == ogi::resource_errc::injected_failure);
  CHECK(partial->snapshot().active_components == 0);
  CHECK(ogi::atomic_load(&partial_state.thread_creates,
                         ogi::memory_order::acquire) == 3);
  CHECK(service_a::constructions == 0);
  CHECK(service_b::constructions == 0);
  CHECK(partial->join());
  partial = {};

  start_hook_state native_failure_state{};
  auto native_failure_plan = make_aggregate_plan();
  native_failure_plan.template component<compute_key>()
      .options.threads.before_create = &count_thread_create;
  native_failure_plan.template component<compute_key>()
      .options.threads.before_create_context = &native_failure_state;
  native_failure_plan.template component<reactor_key>()
      .options.threads.before_create = &reject_thread_create;
  native_failure_plan.template component<reactor_key>()
      .options.threads.before_create_context = &native_failure_state;
  auto native_failure = aggregate_runtime::try_prepare(
      *region, native_failure_plan,
      ogi::runtime_resource_budget::exact(*required));
  CHECK(native_failure);
  auto native_failure_start = native_failure->start();
  CHECK(!native_failure_start);
  CHECK(native_failure_start.error().component_index == 1);
  CHECK(native_failure_start.error().system_error == EAGAIN);
  CHECK(native_failure_start.error().executor_stage ==
        ogi::executor_prepare_stage::create_thread);
  CHECK(native_failure->snapshot().active_components == 0);
  CHECK(ogi::atomic_load(&native_failure_state.thread_creates,
                         ogi::memory_order::acquire) == 3);
  CHECK(service_a::constructions == 0);
  CHECK(service_b::constructions == 0);
  CHECK(native_failure->join());
  native_failure = {};

  auto reused = aggregate_runtime::try_prepare(
      *region, plan, ogi::runtime_resource_budget::exact(*required));
  CHECK(reused);
  CHECK(reused->start());
  CHECK(reused->seal());
  CHECK(reused->stop());
  CHECK(reused->join());
  reused = {};

  auto unsafe_service_plan = make_aggregate_plan();
  unsafe_service_plan.template component<services_key>().safe_after_seal =
      false;
  auto unsafe_services = aggregate_runtime::try_prepare(
      *region, unsafe_service_plan,
      ogi::runtime_resource_budget::exact(*required));
  CHECK(unsafe_services);
  CHECK(unsafe_services->start());
  auto unsafe_seal = unsafe_services->seal();
  CHECK(!unsafe_seal);
  CHECK(unsafe_seal.error().resource == ogi::resource_errc::policy_mismatch);
  CHECK(unsafe_seal.error().stage == ogi::runtime_prepare_stage::seal);
  CHECK(unsafe_services->stop());
  CHECK(unsafe_services->join());
  unsafe_services = {};
  free(memory);
}

void test_explicit_prewarm() {
  ogi::runtime_options options{};
  options.prewarm = ogi::runtime_prewarm_policy::touch_selected_pages;
  options.prewarm_component_mask = 1;
  options.prewarm_stride = 16;
  plan_type plan{
      options,
      first_component{
          {.backing_bytes = 33, .committed_bytes = 33, .alignment = 8}},
      second_component{
          {.backing_bytes = 1, .metadata_bytes = 1, .alignment = 1}},
  };
  auto required = plan.requirements();
  CHECK(required);
  auto* memory = allocate_for(plan);
  auto region = ogi::borrowed_region<plan_type::storage_tag>::try_make(
      memory, required->backing_bytes, required->alignment, {0x1303});
  CHECK(region);
  auto prepared = runtime_type::try_prepare(*region, plan);
  CHECK(prepared);
  CHECK(prepared->snapshot().prewarm_touches == 0);
  CHECK(prepared->start());
  CHECK(prepared->snapshot().prewarm_touches == 3);
  CHECK(prepared->stop());
  CHECK(prepared->join());
  prepared = {};
  free(memory);
}

void test_reverse_lifecycle_order() {
  using first = lifecycle_component<trace_first_key>;
  using second =
      lifecycle_component<trace_second_key,
                          ogi::runtime_dependencies<trace_first_key>>;
  using third =
      lifecycle_component<trace_third_key,
                          ogi::runtime_dependencies<trace_second_key>>;
  using trace_plan = ogi::runtime_plan<first, second, third>;
  using trace_runtime = typename trace_plan::runtime_type;

  lifecycle_log normal_log{};
  trace_plan plan{first{&normal_log, 1}, second{&normal_log, 2},
                  third{&normal_log, 3}};
  auto required = plan.requirements();
  CHECK(required);
  auto* memory = allocate_for(plan);
  auto region = ogi::borrowed_region<trace_plan::storage_tag>::try_make(
      memory, required->backing_bytes, required->alignment, {0x1304});
  CHECK(region);
  auto prepared = trace_runtime::try_prepare(*region, plan);
  CHECK(prepared);
  CHECK(prepared->start());
  CHECK(prepared->stop());
  CHECK(normal_log.count == 3);
  CHECK(normal_log.values[0] == 3);
  CHECK(normal_log.values[1] == 2);
  CHECK(normal_log.values[2] == 1);
  CHECK(prepared->join());
  CHECK(normal_log.count == 6);
  CHECK(normal_log.values[3] == 103);
  CHECK(normal_log.values[4] == 102);
  CHECK(normal_log.values[5] == 101);
  prepared = {};

  lifecycle_log rollback_log{};
  start_hook_state injection{};
  injection.fail_component = 2;
  ogi::runtime_options options{};
  options.before_component_start = &inject_component;
  options.hook_context = &injection;
  trace_plan rollback_plan{options, first{&rollback_log, 1},
                           second{&rollback_log, 2}, third{&rollback_log, 3}};
  auto rollback = trace_runtime::try_prepare(*region, rollback_plan);
  CHECK(rollback);
  auto failed = rollback->start();
  CHECK(!failed);
  CHECK(failed.error().component_index == 2);
  CHECK(rollback->snapshot().active_components == 0);
  CHECK(rollback_log.count == 4);
  CHECK(rollback_log.values[0] == 2);
  CHECK(rollback_log.values[1] == 1);
  CHECK(rollback_log.values[2] == 102);
  CHECK(rollback_log.values[3] == 101);
  CHECK(rollback->join());
  rollback = {};
  free(memory);
}

void test_backing_wrapper_denial() {
  auto child = ::fork();
  CHECK(child >= 0);
  if (child == 0) {
    ogi::detail::runtime_backing_test_hooks hooks{};
    ogi::atomic_store(&hooks.deny, ogi::uint8_t{1}, ogi::memory_order::release);
    ogi::atomic_store(&ogi::detail::runtime_backing_active_test_hooks, &hooks,
                      ogi::memory_order::release);
    (void)ogi::mmap<ogi::capi::ignore_policy>(
        nullptr, 4096, {ogi::prot::read, ogi::prot::write},
        {ogi::map_flag::private_, ogi::map_flag::anon}, -1, 0);
    _exit(0);
  }
  int status{};
  CHECK(::waitpid(child, &status, 0) == child);
  CHECK(WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0));
}

#if defined(__linux__) && defined(__x86_64__) && !defined(OGI_ASAN) && \
    !defined(OGI_TSAN)

struct traced_thread_state {
  pid_t tid{};
};

struct native_trace_counts {
  ogi::size_t entry_calls{};
  ogi::size_t prctl_calls{};
  ogi::size_t mmap_calls{};
  ogi::size_t mremap_calls{};
  ogi::size_t brk_calls{};
  ogi::size_t madvise_calls{};
  ogi::size_t mlock_calls{};
  ogi::size_t munmap_calls{};
  bool saw_begin{};
  bool saw_end{};
};

traced_thread_state* trace_thread(traced_thread_state* threads,
                                  ogi::size_t& count, pid_t tid) noexcept {
  for (ogi::size_t i = 0; i < count; ++i)
    if (threads[i].tid == tid) return threads + i;
  if (count == 64) return nullptr;
  threads[count] = {tid};
  return threads + count++;
}

bool resume_tracee(pid_t tid, int signal = 0) noexcept {
  return ::ptrace(PTRACE_SYSCALL, tid, nullptr,
                  reinterpret_cast<void*>(static_cast<intptr_t>(signal))) == 0;
}

void inspect_syscall_entry(uint64_t number, const uint64_t* arguments,
                           bool& sealed, native_trace_counts& counts) noexcept {
  ++counts.entry_calls;
  if (number == SYS_prctl) ++counts.prctl_calls;
  if (number == SYS_prctl && arguments[0] == PR_GET_DUMPABLE &&
      arguments[1] == runtime_trace_magic_first &&
      arguments[3] == runtime_trace_magic_last) {
    if (arguments[2] == runtime_trace_begin) {
      counts.saw_begin = true;
      sealed = true;
    } else if (arguments[2] == runtime_trace_end) {
      counts.saw_end = true;
      sealed = false;
    }
    return;
  }
  if (!sealed) return;
  switch (number) {
    case SYS_mmap:
      ++counts.mmap_calls;
      break;
#ifdef SYS_mremap
    case SYS_mremap:
      ++counts.mremap_calls;
      break;
#endif
    case SYS_brk:
      ++counts.brk_calls;
      break;
    case SYS_madvise:
      ++counts.madvise_calls;
      break;
    case SYS_mlock:
      ++counts.mlock_calls;
      break;
    case SYS_munmap:
      ++counts.munmap_calls;
      break;
    default:
      break;
  }
}

void test_native_sealed_syscall_trace() {
  auto child = ::fork();
  CHECK(child >= 0);
  if (child == 0) {
    if (::ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != 0) _exit(120);
    if (::raise(SIGSTOP) != 0) _exit(121);
    runtime_native_trace_child = true;
    auto failures_before =
        ogi::atomic_load(&ogi::test::failures, ogi::memory_order::acquire);
    test_representative_runtime();
    auto failures_after =
        ogi::atomic_load(&ogi::test::failures, ogi::memory_order::acquire);
    _exit(failures_after == failures_before ? 0 : 122);
  }

  int status{};
  CHECK(::waitpid(child, &status, 0) == child);
  CHECK(WIFSTOPPED(status));
  constexpr long options = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACECLONE |
                           PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL;
  CHECK(::ptrace(PTRACE_SETOPTIONS, child, nullptr,
                 reinterpret_cast<void*>(options)) == 0);

  traced_thread_state threads[64]{};
  ogi::size_t thread_count{};
  CHECK(trace_thread(threads, thread_count, child) != nullptr);
  ogi::size_t live_threads = 1;
  bool sealed{};
  native_trace_counts counts{};
  bool trace_ok = resume_tracee(child);
  bool child_ok{};

  while (trace_ok && live_threads != 0) {
    pid_t tid = ::waitpid(-1, &status, __WALL);
    if (tid < 0) {
      if (errno == EINTR) continue;
      trace_ok = false;
      break;
    }
    auto* thread = trace_thread(threads, thread_count, tid);
    if (!thread) {
      trace_ok = false;
      break;
    }
    if (WIFEXITED(status) || WIFSIGNALED(status)) {
      if (tid == child)
        child_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
      --live_threads;
      continue;
    }
    if (!WIFSTOPPED(status)) continue;

    auto stop_signal = WSTOPSIG(status);
    auto event = static_cast<unsigned>(status) >> 16;
    if (stop_signal == SIGTRAP && event == PTRACE_EVENT_CLONE) {
      unsigned long new_tid{};
      if (::ptrace(PTRACE_GETEVENTMSG, tid, nullptr, &new_tid) != 0 ||
          !trace_thread(threads, thread_count, static_cast<pid_t>(new_tid))) {
        trace_ok = false;
        break;
      }
      ++live_threads;
      trace_ok = resume_tracee(tid);
      continue;
    }
    if (stop_signal == (SIGTRAP | 0x80)) {
      __ptrace_syscall_info syscall_info{};
      auto info_size = ::ptrace(PTRACE_GET_SYSCALL_INFO, tid,
                                reinterpret_cast<void*>(sizeof(syscall_info)),
                                &syscall_info);
      if (info_size < 0) {
        trace_ok = false;
        break;
      }
      if (syscall_info.op == PTRACE_SYSCALL_INFO_ENTRY)
        inspect_syscall_entry(syscall_info.entry.nr, syscall_info.entry.args,
                              sealed, counts);
      trace_ok = resume_tracee(tid);
      continue;
    }
    if (stop_signal == SIGSTOP || stop_signal == SIGTRAP) {
      (void)::ptrace(PTRACE_SETOPTIONS, tid, nullptr,
                     reinterpret_cast<void*>(options));
      trace_ok = resume_tracee(tid);
      continue;
    }
    trace_ok = resume_tracee(tid, stop_signal);
  }

  CHECK(trace_ok);
  CHECK(child_ok);
  CHECK(counts.saw_begin);
  CHECK(counts.saw_end);
  CHECK(counts.prctl_calls == 2);
  CHECK(counts.mmap_calls == 0);
  CHECK(counts.mremap_calls == 0);
  CHECK(counts.brk_calls == 0);
  CHECK(counts.madvise_calls == 0);
  CHECK(counts.mlock_calls == 0);
  CHECK(counts.munmap_calls == 0);
  printf(
      "runtime sealed syscall trace: mmap=%zu mremap=%zu brk=%zu "
      "madvise=%zu mlock=%zu munmap=%zu entries=%zu markers=%zu\n",
      counts.mmap_calls, counts.mremap_calls, counts.brk_calls,
      counts.madvise_calls, counts.mlock_calls, counts.munmap_calls,
      counts.entry_calls, counts.prctl_calls);
}

#else

void test_native_sealed_syscall_trace() {}

#endif

}  // namespace

int main() {
  test_runtime_requires_explicit_join_before_owner_destruction();
  test_generic_composition_and_lifecycle();
  test_snapshot_reader_does_not_block_stop_progress();
  test_snapshot_readers_race_join_without_destroyed_access();
  test_misreported_exact_capacity_is_rejected();
  test_representative_runtime();
  test_complete_runtime_observability_aggregate();
  test_native_sealed_syscall_trace();
  test_prestart_rejection_and_rollback();
  test_explicit_prewarm();
  test_reverse_lifecycle_order();
  test_backing_wrapper_denial();
  return ogi::test::report("test_runtime_plan");
}
