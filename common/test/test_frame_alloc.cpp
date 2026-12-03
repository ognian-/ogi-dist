#include <coroutine>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ogi/coro/frame_domain.hpp>
#include <ogi/coro/parallel_for.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/spawn_tuple.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/when_all.hpp>
#include <ogi/coro/when_any.hpp>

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

struct allocation_snapshot {
  size_t allocations{};
  size_t deallocations{};

  static allocation_snapshot take() noexcept {
    return {__atomic_load_n(&global_allocation_calls, __ATOMIC_RELAXED),
            __atomic_load_n(&global_deallocation_calls, __ATOMIC_RELAXED)};
  }

  bool operator==(allocation_snapshot const&) const noexcept = default;
};

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

using planned_inline_trait = m::planned_inline_trait;

struct planned_async_trait : planned_inline_trait {
  static constexpr m::scheduler_kind scheduler =
      m::scheduler_kind::shared_queue;
};

static_assert(m::CoroTraits<planned_inline_trait>);
static_assert(m::validate_coro_trait_dag<planned_inline_trait>());
static_assert(m::validate_coro_trait_dag<planned_async_trait>());

using planned_task = m::task<int, planned_inline_trait>;

inline constexpr m::frame_class_options main_classes[] = {
    {512, 4, 64},
    {4096, 32, 4096},
};
inline constexpr m::frame_domain_options main_options{
    main_classes, 2, m::frame_oversize_policy::planned_page_class, 1, {}, 4, 0};
inline constexpr auto main_required =
    m::frame_domain::requirements(main_options);
static_assert(main_required.has_value());

inline constexpr m::frame_class_options misplaced_page_classes[] = {
    {4096, 1, 4096},
    {8192, 1, 64},
};
inline constexpr m::frame_domain_options misplaced_page_options{
    misplaced_page_classes,
    2,
    m::frame_oversize_policy::planned_page_class,
    0,
    {},
    1,
    0};
inline constexpr auto misplaced_page_required =
    m::frame_domain::requirements(misplaced_page_options);
static_assert(!misplaced_page_required &&
              misplaced_page_required.error() ==
                  m::resource_errc::policy_mismatch);
alignas(4096) static unsigned char main_storage[main_required->backing_bytes];
alignas(4096) static unsigned char short_storage[main_required->backing_bytes];

inline constexpr m::frame_class_options small_classes[] = {{512, 2, 64}};
inline constexpr m::frame_domain_options small_options{
    small_classes,     1,  m::frame_oversize_policy::reject,
    m::no_frame_class, {}, 1};
inline constexpr auto small_required =
    m::frame_domain::requirements(small_options);
static_assert(small_required.has_value());
alignas(64) static unsigned char small_storage[small_required->backing_bytes];

inline constexpr m::frame_class_options short_fanout_classes[] = {
    {4096, 6, 4096}};
inline constexpr m::frame_domain_options short_fanout_options{
    short_fanout_classes,
    1,
    m::frame_oversize_policy::planned_page_class,
    0,
    {},
    1};
inline constexpr auto short_fanout_required =
    m::frame_domain::requirements(short_fanout_options);
static_assert(short_fanout_required.has_value());
alignas(4096) static unsigned char short_fanout_storage[short_fanout_required
                                                            ->backing_bytes];

template <size_t N>
static m::frame_domain_ref prepare_domain(unsigned char (&storage)[N],
                                          m::frame_domain_options options,
                                          m::resource_provenance provenance) {
  auto required = m::frame_domain::requirements(options);
  if (!required || required->backing_bytes != N) m::trap();
  auto region = m::borrowed_region<m::frame_domain_storage_tag>::try_make(
      storage, N, required->alignment, provenance);
  if (!region) m::trap();
  auto domain = m::frame_domain::try_prepare(*region, options);
  if (!domain) m::trap();
  return *domain;
}

struct deallocate_args {
  void* ptr{};
  size_t bytes{};
  bool success{};
};

static void* deallocate_on_thread(void* raw) {
  auto* args = static_cast<deallocate_args*>(raw);
  args->success =
      m::frame_domain_ref::try_deallocate(args->ptr, args->bytes).has_value();
  return nullptr;
}

struct class_snapshot_args {
  m::frame_domain_ref domain{};
  m::size_t entered{};
  m::size_t done{};
  bool valid{};
};

static void* snapshot_class_on_thread(void* raw) {
  auto* args = static_cast<class_snapshot_args*>(raw);
  m::atomic_store(&args->entered, m::size_t{1}, m::memory_order::release);
  auto snapshot = args->domain.class_snapshot(0);
  args->valid = snapshot &&
                snapshot->slots.current <= snapshot->slots.capacity &&
                snapshot->slots.high_water <= snapshot->slots.capacity;
  m::atomic_store(&args->done, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

struct class_churn_args {
  m::frame_domain_ref domain{};
  m::size_t iterations{};
  m::size_t paused_with_block{};
  m::size_t release{};
  m::size_t done{};
  bool valid{true};
};

static void* churn_class_on_thread(void* raw) {
  auto* args = static_cast<class_churn_args*>(raw);
  for (m::size_t i = 0; i < args->iterations; ++i) {
    auto block = args->domain.try_allocate(400);
    if (!block) {
      args->valid = false;
      break;
    }
    if (i == 0) {
      m::atomic_store(&args->paused_with_block, m::size_t{1},
                      m::memory_order::release);
      while (m::atomic_load(&args->release, m::memory_order::acquire) == 0)
        ::sched_yield();
    }
    if (!m::frame_domain_ref::try_deallocate(*block, 400).has_value()) {
      args->valid = false;
      break;
    }
  }
  m::atomic_store(&args->done, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

planned_task child_value(int value, int* bodies) {
  if (bodies) ++*bodies;
  co_return value;
}

m::task<int, planned_async_trait> detached_child(int* bodies) {
  ++*bodies;
  co_return 1;
}

m::task<void, m::planned_io_trait> detached_io_child(
    m::io_env const* expected_env, m::frame_domain_ref expected_domain,
    int* bodies) {
  if (m::current_io_env() == expected_env &&
      m::current_frame_domain() == expected_domain)
    ++*bodies;
  co_return;
}

planned_task fanout_parent(planned_task first, planned_task second,
                           planned_task third) {
  auto [a, b, c] = co_await m::when_all<planned_inline_trait>(
      m::move(first), m::move(second), m::move(third));
  co_return a + b + c;
}

struct ready_value {
  int value{};
  bool await_ready() const noexcept { return true; }
  void await_suspend(std::coroutine_handle<>) const noexcept {}
  int await_resume() const noexcept { return value; }
};

planned_task combinator_workload() {
  auto [a, b] = co_await m::when_all<planned_inline_trait>(
      child_value(1, nullptr), child_value(2, nullptr));
  auto any = co_await m::when_any<planned_inline_trait>(
      child_value(3, nullptr), child_value(4, nullptr));
  auto [c, d] = co_await m::spawn_tuple<planned_inline_trait>(ready_value{5},
                                                              ready_value{6});
  auto tuple_any = co_await m::spawn_tuple_any<planned_inline_trait>(
      ready_value{7}, ready_value{8});
  co_return a + b + any.value + c + d + static_cast<int>(tuple_any.index);
}

planned_task oversized_frame(int* body_count) {
  volatile unsigned char scratch[1500]{};
  scratch[0] = 19;
  co_await std::suspend_always{};
  ++*body_count;
  co_return scratch[0];
}

planned_task nested_exhaustion(int* factory_calls, int* child_bodies) {
  auto nested =
      m::try_invoke_frame_factory(m::current_frame_reservation(), [&] {
        ++*factory_calls;
        return child_value(9, child_bodies);
      });
  co_return nested ? 0 : 1;
}

planned_task cross_thread_nested(int* child_bodies) {
  auto child = child_value(23, child_bodies);
  if (!child) co_return -1;
  child.handle().resume();
  co_return child.handle().promise().result();
}

struct resume_args {
  planned_task* task{};
};

static void* resume_on_thread(void* raw) {
  auto* args = static_cast<resume_args*>(raw);
  args->task->handle().resume();
  return nullptr;
}

struct immediate_executor {
  bool accept{true};

  bool try_post(std::coroutine_handle<> h) noexcept {
    if (!accept) return false;
    h.resume();
    return true;
  }
  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) m::trap();
  }
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return h;
  }
  bool running_in_this_thread() const noexcept { return true; }
  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (h) h.destroy();
  }
  size_t drain_destroy(size_t) noexcept { return 0; }
};

struct short_fallback_provider {
  alignas(64) unsigned char storage[2048]{};
  bool deallocated{};

  constexpr m::resource_provenance provenance() const noexcept {
    return {0x17};
  }
  static constexpr m::allocation_domain_policy policy() noexcept {
    return m::allocation_domain_policy::prepared_bounded;
  }
  m::expected<m::allocation_block, m::resource_errc> try_allocate(
      m::allocation_request request) noexcept {
    return m::allocation_block{reinterpret_cast<m::byte*>(storage),
                               request.bytes - 1, request.alignment,
                               provenance()};
  }
  m::expected<void, m::resource_errc> try_deallocate(
      m::allocation_block) noexcept {
    deallocated = true;
    return {};
  }
  m::resource_snapshot snapshot() const noexcept { return {}; }
};

struct int_range {
  int* first{};
  int* last{};
  int* begin() noexcept { return first; }
  int* end() noexcept { return last; }
};

planned_task parallel_workload(
    immediate_executor* executor, int* values, size_t count,
    m::frame_reservation_ref frames,
    m::borrowed_region<m::parallel_for_workspace_tag<planned_inline_trait>>
        workspace) {
  m::planned_parallel_for_options options{};
  options.maximum_forks = count;
  options.chunk_size = 1;
  auto result = co_await m::try_parallel_for<planned_inline_trait>(
      *executor, frames, workspace, int_range{values, values + count},
      [](int& value) { ++value; }, options);
  if (!result) co_return -1;
  co_return values[0] + values[1] + values[2] + values[3];
}

struct planned_run {
  m::frame_reservation reservation{};
  planned_task root{};
};

int main() {
  memset(short_storage, 0xa5, sizeof(short_storage));
  auto short_region = m::borrowed_region<m::frame_domain_storage_tag>::try_make(
      short_storage, sizeof(short_storage) - 1, main_required->alignment,
      m::resource_provenance{0x11});
  CHECK(short_region.has_value(), "one-short region valid");
  auto short_prepare =
      m::frame_domain::try_prepare(*short_region, main_options);
  CHECK(!short_prepare.has_value(), "one-short prepare rejected");
  for (auto value : short_storage)
    CHECK(value == 0xa5, "one-short prepare read-only");

  auto domain =
      prepare_domain(main_storage, main_options, m::resource_provenance{0x12});
  auto descriptor = domain.descriptor();
  CHECK(descriptor.class_count == 2, "descriptor class count");
  CHECK(descriptor.slot_count == 36, "descriptor slot count");
  CHECK(descriptor.reservation_capacity == 4,
        "descriptor reservation capacity");
  CHECK(descriptor.maximum_frame_bytes == 4096,
        "descriptor maximum frame bytes");
  CHECK(descriptor.oversize_policy ==
            m::frame_oversize_policy::planned_page_class,
        "descriptor oversize policy");
  CHECK(descriptor.provenance == m::resource_provenance{0x12},
        "descriptor provenance");
  auto invalid_class = domain.class_snapshot(2);
  CHECK(!invalid_class &&
            invalid_class.error() == m::resource_errc::insufficient_slots,
        "frame class snapshot bound typed");
  auto initial_small_class = domain.class_snapshot(0);
  CHECK(initial_small_class && initial_small_class->class_index == 0 &&
            initial_small_class->usable_bytes == 512 &&
            initial_small_class->alignment == 64 &&
            initial_small_class->slots.capacity == 4 &&
            initial_small_class->slots.current == 0 &&
            initial_small_class->slots.high_water == 0,
        "initial frame class snapshot exact");

  {
    m::frame_domain_detail::class_state metric_state{};
    m::atomic_store(&metric_state.rejections, m::resource_detail::max_size - 1,
                    m::memory_order::relaxed);
    m::frame_domain_detail::record_class_rejection(metric_state);
    m::frame_domain_detail::record_class_rejection(metric_state);
    CHECK(m::atomic_load(&metric_state.rejections, m::memory_order::relaxed) ==
              m::resource_detail::max_size,
          "frame class rejection metric saturates");
  }

  {
    auto* state = static_cast<m::frame_domain_detail::domain_state*>(
        domain.opaque_state());
    state->classes[0].lock.lock();
    class_snapshot_args args{domain};
    pthread_t reader{};
    CHECK(
        pthread_create(&reader, nullptr, &snapshot_class_on_thread, &args) == 0,
        "frame class snapshot reader create");
    while (m::atomic_load(&args.entered, m::memory_order::acquire) == 0)
      ::sched_yield();
    bool completed_while_locked{};
    for (m::size_t i = 0; i != (m::size_t{1} << 22); ++i) {
      if (m::atomic_load(&args.done, m::memory_order::acquire) != 0) {
        completed_while_locked = true;
        break;
      }
      ::sched_yield();
    }
    state->classes[0].lock.unlock();
    CHECK(pthread_join(reader, nullptr) == 0,
          "frame class snapshot reader join");
    CHECK(completed_while_locked && args.valid,
          "frame class snapshot is bounded independently of allocation lock");
  }

  {
    class_churn_args args{domain, 100'000};
    pthread_t churn{};
    CHECK(pthread_create(&churn, nullptr, &churn_class_on_thread, &args) == 0,
          "frame class churn create");
    m::size_t reads{};
    bool paused{};
    for (m::size_t spin = 0; spin != (m::size_t{1} << 24); ++spin) {
      if (m::atomic_load(&args.paused_with_block, m::memory_order::acquire) !=
          0) {
        paused = true;
        break;
      }
      ::sched_yield();
    }
    CHECK(paused, "frame class churn exposes a live allocation");
    auto live = domain.class_snapshot(0);
    CHECK(live && live->slots.current == 1 &&
              live->slots.high_water >= live->slots.current,
          "frame class snapshot observes paused live allocation");
    ++reads;
    m::atomic_store(&args.release, m::size_t{1}, m::memory_order::release);
    while (m::atomic_load(&args.done, m::memory_order::acquire) == 0) {
      auto snapshot = domain.class_snapshot(0);
      CHECK(snapshot && snapshot->slots.current <= snapshot->slots.capacity &&
                snapshot->slots.high_water <= snapshot->slots.capacity,
            "concurrent frame class snapshot remains within bounds");
      ++reads;
    }
    CHECK(pthread_join(churn, nullptr) == 0, "frame class churn join");
    CHECK(args.valid && reads != 0,
          "frame class snapshots complete during allocation churn");
    auto final = domain.class_snapshot(0);
    CHECK(final && final->slots.current == 0 && final->slots.high_water >= 1 &&
              final->slots.high_water <= final->slots.capacity,
          "frame class churn final snapshot is exact");
  }

  allocation_snapshot fallback_allocation_before = allocation_snapshot::take();
  {
    alignas(64) unsigned char upstream_storage[4096]{};
    auto upstream_region = m::borrowed_region<void>::try_make(
        upstream_storage, sizeof(upstream_storage), 64,
        m::resource_provenance{0x15});
    CHECK(upstream_region.has_value(), "fallback upstream region");
    m::monotonic_region_provider upstream{*upstream_region};
    auto upstream_ref = m::allocation_domain_ref::bind(upstream);
    m::frame_class_options fallback_class{256, 1, 64};
    m::frame_domain_options fallback_options{
        &fallback_class,
        1,
        m::frame_oversize_policy::caller_supplied_fallback,
        m::no_frame_class,
        upstream_ref,
        1,
        1};
    auto fallback_required = m::frame_domain::requirements(fallback_options);
    CHECK(fallback_required.has_value(), "fallback requirements");
    alignas(64) unsigned char fallback_root[4096]{};
    CHECK(fallback_required->backing_bytes <= sizeof(fallback_root),
          "fallback root bound");
    auto fallback_region =
        m::borrowed_region<m::frame_domain_storage_tag>::try_make(
            fallback_root, fallback_required->backing_bytes,
            fallback_required->alignment, m::resource_provenance{0x16});
    CHECK(fallback_region.has_value(), "fallback root region");
    auto fallback_domain =
        m::frame_domain::try_prepare(*fallback_region, fallback_options);
    CHECK(fallback_domain.has_value(), "fallback domain prepare");
    auto fallback_descriptor = fallback_domain->descriptor();
    CHECK(fallback_descriptor.slot_count == 2 &&
              fallback_descriptor.fallback_frame_capacity == 1,
          "fallback descriptor finite capacity");
    auto oversized = fallback_domain->try_allocate(1024);
    CHECK(oversized.has_value(), "caller fallback allocation");
    auto fallback_full = fallback_domain->try_allocate(1024);
    CHECK(!fallback_full &&
              fallback_full.error() == m::resource_errc::capacity_exhausted,
          "caller fallback frame bound typed");
    CHECK(m::frame_domain_ref::try_deallocate(*oversized, 1024).has_value(),
          "caller fallback deallocation");
    auto fallback_snapshot = fallback_domain->snapshot();
    CHECK(fallback_snapshot.current == 0 && fallback_snapshot.fallbacks == 1,
          "caller fallback observable");
  }
  CHECK(allocation_snapshot::take() == fallback_allocation_before,
        "caller-supplied fallback avoids global new/delete");

  {
    short_fallback_provider upstream;
    auto upstream_ref = m::allocation_domain_ref::bind(upstream);
    m::frame_class_options fallback_class{256, 1, 64};
    m::frame_domain_options fallback_options{
        &fallback_class,
        1,
        m::frame_oversize_policy::caller_supplied_fallback,
        m::no_frame_class,
        upstream_ref,
        1,
        1};
    auto required = m::frame_domain::requirements(fallback_options);
    CHECK(required.has_value(), "invalid fallback requirements");
    alignas(64) unsigned char storage[4096]{};
    CHECK(required->backing_bytes <= sizeof(storage),
          "invalid fallback root bound");
    auto region = m::borrowed_region<m::frame_domain_storage_tag>::try_make(
        storage, required->backing_bytes, required->alignment,
        m::resource_provenance{0x18});
    CHECK(region.has_value(), "invalid fallback root region");
    auto fallback_domain =
        m::frame_domain::try_prepare(*region, fallback_options);
    CHECK(fallback_domain.has_value(), "invalid fallback domain prepare");
    auto rejected = fallback_domain->try_allocate(1024);
    CHECK(!rejected && rejected.error() == m::resource_errc::invalid_region,
          "short fallback block rejected");
    CHECK(upstream.deallocated, "short fallback block rolled back");
    auto snapshot = fallback_domain->snapshot();
    CHECK(snapshot.current == 0 && snapshot.failures == 1,
          "invalid fallback accounting balanced");
  }

  void* blocks[4]{};
  for (auto& block : blocks) {
    auto allocated = domain.try_allocate(400);
    CHECK(allocated.has_value(), "exact class allocation");
    block = *allocated;
  }
  auto full = domain.try_allocate(400);
  CHECK(
      !full.has_value() && full.error() == m::resource_errc::capacity_exhausted,
      "class exhaustion typed");
  auto full_class = domain.class_snapshot(0);
  CHECK(full_class && full_class->slots.current == 4 &&
            full_class->slots.high_water == 4 &&
            full_class->slots.rejections == 1,
        "full frame class snapshot exact");
  for (auto* block : blocks)
    CHECK(m::frame_domain_ref::try_deallocate(block, 400).has_value(),
          "exact class deallocation");
  auto released_class = domain.class_snapshot(0);
  CHECK(released_class && released_class->slots.current == 0 &&
            released_class->slots.high_water == 4 &&
            released_class->slots.rejections == 1,
        "released frame class snapshot retains peak");

  auto cross = domain.try_allocate(400);
  CHECK(cross.has_value(), "cross-thread allocate");
  deallocate_args args{*cross, 400, false};
  pthread_t thread{};
  CHECK(pthread_create(&thread, nullptr, &deallocate_on_thread, &args) == 0,
        "cross-thread create");
  CHECK(pthread_join(thread, nullptr) == 0, "cross-thread join");
  CHECK(args.success, "cross-thread frame reclamation");

  auto cross_thread_allocation_before = allocation_snapshot::take();
  {
    int child_bodies = 0;
    m::frame_reservation reservation;
    planned_task root;
    {
      auto prepared = domain.try_reserve(2, 4096);
      CHECK(prepared.has_value(), "cross-thread reservation");
      reservation = m::move(*prepared);
      m::scoped_frame_reservation scope{reservation};
      root = cross_thread_nested(&child_bodies);
    }
    CHECK(root, "cross-thread root allocation");
    resume_args resume{&root};
    pthread_t resume_thread{};
    CHECK(pthread_create(&resume_thread, nullptr, &resume_on_thread, &resume) ==
              0,
          "cross-thread coroutine create");
    CHECK(pthread_join(resume_thread, nullptr) == 0,
          "cross-thread coroutine join");
    CHECK(root.handle().done(), "cross-thread coroutine completed");
    CHECK(root.handle().promise().result() == 23 && child_bodies == 1,
          "cross-thread nested allocation used restored domain");
    CHECK(reservation.remaining() == 0,
          "cross-thread nested allocation consumed moved reservation");
  }
  CHECK(allocation_snapshot::take() == cross_thread_allocation_before,
        "cross-thread task/footer path avoids global new/delete");

  {
    auto reserved = domain.try_reserve(4, 512);
    CHECK(reserved.has_value(), "exact reservation");
    CHECK(reserved->reserved() == 4 && reserved->remaining() == 4,
          "reservation counts");
    auto unavailable = domain.try_allocate(64);
    CHECK(!unavailable.has_value(), "reservation removes class capacity");
  }
  auto returned_first = domain.try_allocate(64);
  auto returned_second = domain.try_allocate(64);
  CHECK(returned_first.has_value() && returned_second.has_value(),
        "unused reservation returned");
  CHECK(m::frame_domain_ref::try_deallocate(*returned_first, 64).has_value(),
        "first returned block deallocate");
  CHECK(m::frame_domain_ref::try_deallocate(*returned_second, 64).has_value(),
        "second returned block deallocate");

  {
    auto first = domain.try_reserve(1, 4096);
    auto second = domain.try_reserve(1, 4096);
    auto third = domain.try_reserve(1, 4096);
    auto fourth = domain.try_reserve(1, 4096);
    CHECK(first && second && third && fourth,
          "exact reservation-record capacity");
    auto fifth = domain.try_reserve(1, 4096);
    CHECK(!fifth && fifth.error() == m::resource_errc::capacity_exhausted,
          "reservation-record capacity typed");
  }

  auto short_domain = prepare_domain(short_fanout_storage, short_fanout_options,
                                     m::resource_provenance{0x13});
  constexpr size_t fanout_children = 3;
  constexpr auto fanout_frames = m::task_fanout_frame_count(fanout_children);
  static_assert(fanout_frames.has_value() && *fanout_frames == 7);
  int failed_factory_calls = 0;
  auto short_fanout = m::try_with_frame_reservation(
      short_domain, *fanout_frames, 4096, [&](m::frame_reservation&&) {
        ++failed_factory_calls;
        return 0;
      });
  CHECK(!short_fanout.has_value() &&
            short_fanout.error() == m::resource_errc::capacity_exhausted,
        "one-frame-short fanout rejected");
  CHECK(failed_factory_calls == 0,
        "one-frame-short fanout starts no factory or child");

  auto allocation_before = allocation_snapshot::take();
  {
    int factory_calls = 0;
    int bodies = 0;
    auto run = m::try_with_frame_reservation(
        domain, *fanout_frames, 4096,
        [&](m::frame_reservation&& reservation) -> planned_run {
          auto first = m::try_invoke_frame_factory(reservation, [&] {
            ++factory_calls;
            return child_value(1, &bodies);
          });
          auto second = m::try_invoke_frame_factory(reservation, [&] {
            ++factory_calls;
            return child_value(2, &bodies);
          });
          auto third = m::try_invoke_frame_factory(reservation, [&] {
            ++factory_calls;
            return child_value(3, &bodies);
          });
          if (!first || !second || !third) m::trap();
          m::scoped_frame_reservation scope{reservation};
          auto root =
              fanout_parent(m::move(*first), m::move(*second), m::move(*third));
          if (!root) m::trap();
          return {m::move(reservation), m::move(root)};
        });
    CHECK(run.has_value(), "exact fanout preparation");
    CHECK(factory_calls == 3 && bodies == 0,
          "lazy factories allocate but bodies do not start");
    run->root.handle().resume();
    CHECK(run->root.handle().done(), "planned fanout completed");
    CHECK(run->root.handle().promise().result() == 6, "planned fanout result");
    CHECK(bodies == 3, "planned fanout starts every child once");
    CHECK(run->reservation.remaining() == 0,
          "planned fanout consumes exact frame budget");
    CHECK(!m::current_frame_domain() && !m::current_frame_reservation(),
          "fanout resume clears executor-thread frame context");
  }
  CHECK(allocation_snapshot::take() == allocation_before,
        "planned fanout uses zero global new/delete");

  allocation_before = allocation_snapshot::take();
  {
    constexpr size_t combinator_frames = 17;
    auto reservation = domain.try_reserve(combinator_frames, 4096);
    CHECK(reservation.has_value(), "combinator reservation");
    planned_task root;
    {
      m::scoped_frame_reservation scope{*reservation};
      root = combinator_workload();
    }
    CHECK(root, "combinator root allocation");
    root.handle().resume();
    CHECK(root.handle().done(), "combinator workload completed");
    CHECK(root.handle().promise().result() == 17, "combinator workload result");
    CHECK(reservation->remaining() == 0,
          "combinators consume exact task/fork/promotion budget");
    CHECK(!m::current_frame_domain() && !m::current_frame_reservation(),
          "combinator resume clears executor-thread frame context");
  }
  CHECK(allocation_snapshot::take() == allocation_before,
        "combinators use zero global new/delete");

  auto small_domain = prepare_domain(small_storage, small_options,
                                     m::resource_provenance{0x14});
  int oversized_body = 0;
  {
    m::scoped_frame_domain scope{small_domain};
    auto rejected = oversized_frame(&oversized_body);
    CHECK(!rejected, "oversized frame rejected");
    CHECK(scope.failed() &&
              scope.error() == m::resource_errc::unsupported_resource,
          "oversized rejection typed");
  }
  CHECK(oversized_body == 0, "rejected oversized body never exists");
  {
    m::scoped_frame_domain scope{domain};
    auto accepted = oversized_frame(&oversized_body);
    CHECK(accepted, "planned page class accepts oversized frame");
    accepted.handle().resume();
    CHECK(!accepted.handle().done(), "oversized frame suspension");
    accepted.handle().resume();
    CHECK(accepted.handle().done(), "oversized frame completion");
    CHECK(accepted.handle().promise().result() == 19, "oversized frame value");
  }
  CHECK(oversized_body == 1, "planned page frame body ran once");

  allocation_before = allocation_snapshot::take();
  {
    auto reservation = domain.try_reserve(1, 4096);
    CHECK(reservation.has_value(), "nested reservation");
    int factory_calls = 0;
    int child_bodies = 0;
    planned_task root;
    {
      m::scoped_frame_reservation scope{*reservation};
      root = nested_exhaustion(&factory_calls, &child_bodies);
    }
    CHECK(root, "nested root allocation");
    root.handle().resume();
    CHECK(root.handle().done(), "nested exhaustion parent completed");
    CHECK(root.handle().promise().result() == 1,
          "nested exhaustion propagated as value");
    CHECK(factory_calls == 1 && child_bodies == 0,
          "nested exhaustion creates no child body");
  }
  CHECK(allocation_snapshot::take() == allocation_before,
        "nested exhaustion uses zero global new/delete");

  allocation_before = allocation_snapshot::take();
  {
    constexpr size_t chunks = 4;
    auto parallel_frames = m::parallel_for_frame_count(chunks, true);
    auto workspace_required =
        m::parallel_for_workspace_requirements<planned_inline_trait>(chunks);
    CHECK(parallel_frames.has_value(), "parallel_for frame formula");
    CHECK(workspace_required.has_value(), "parallel_for workspace formula");
    alignas(64) m::byte parallel_workspace[128]{};
    CHECK(workspace_required->backing_bytes <= sizeof(parallel_workspace),
          "parallel_for workspace backing");
    auto workspace = m::borrowed_region<m::parallel_for_workspace_tag<
        planned_inline_trait>>::try_make(parallel_workspace,
                                         workspace_required->backing_bytes,
                                         workspace_required->alignment,
                                         m::resource_provenance{0x18});
    CHECK(workspace.has_value(), "parallel_for workspace region");
    auto reservation = domain.try_reserve(*parallel_frames, 4096);
    CHECK(reservation.has_value(), "parallel_for reservation");
    int values[chunks]{};
    immediate_executor executor;
    planned_task root;
    {
      m::scoped_frame_reservation scope{*reservation};
      root = parallel_workload(&executor, values, chunks,
                               reservation->reference(), *workspace);
    }
    CHECK(root, "parallel_for root allocation");
    root.handle().resume();
    CHECK(root.handle().done(), "parallel_for completed");
    CHECK(root.handle().promise().result() == 4, "parallel_for updated range");
    CHECK(reservation->remaining() == 0, "parallel_for frame budget exact");
  }
  CHECK(allocation_snapshot::take() == allocation_before,
        "parallel_for uses caller workspace without management allocation");

  allocation_before = allocation_snapshot::take();
  {
    auto reservation = domain.try_reserve(1, 4096);
    CHECK(reservation.has_value(), "detached reservation");
    immediate_executor executor;
    int bodies = 0;
    auto spawned = m::try_spawn_detached(
        executor, *reservation, [&] { return detached_child(&bodies); });
    CHECK(spawned.has_value(), "planned detached spawn");
    CHECK(bodies == 1, "planned detached body completed");
    CHECK(reservation->remaining() == 0, "planned detached consumes one frame");
  }
  CHECK(allocation_snapshot::take() == allocation_before,
        "planned detached uses zero global new/delete");

  allocation_before = allocation_snapshot::take();
  {
    auto reservation = domain.try_reserve(1, 4096);
    CHECK(reservation.has_value(), "detached I/O reservation");
    immediate_executor executor;
    auto env = m::make_io_env(m::executor_ref{executor}, {}, domain);
    int bodies = 0;
    auto spawned = m::try_spawn_detached(executor, env, *reservation, [&] {
      return detached_io_child(&env, domain, &bodies);
    });
    CHECK(spawned.has_value(), "planned detached I/O spawn");
    CHECK(bodies == 1, "planned detached I/O context restored");
    CHECK(reservation->remaining() == 0,
          "planned detached I/O consumes one frame");
  }
  CHECK(allocation_snapshot::take() == allocation_before,
        "planned detached I/O uses zero global new/delete");

  auto final_snapshot = domain.snapshot();
  CHECK(final_snapshot.current == 0, "all planned frames reclaimed");
  CHECK(final_snapshot.high_water == 17, "frame high-water observable");
  CHECK(final_snapshot.rejections >= 3, "frame rejections observable");

  printf("PASS: frame_domain_planning\n");
  return EXIT_SUCCESS;
}
