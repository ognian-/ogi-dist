#include <pthread.h>

#include <ogi/coro/detail/reactor_slot_pool.hpp>
#include <ogi/runtime_storage.hpp>
#include <ogi/test.hpp>

namespace m = ogi;

struct worker_record {
  m::size_t value;
};

struct thread_record {
  void* handle;
};

struct event_record {
  int fd;
  unsigned flags;
};

struct reactor_test_pool_tag {};
using reactor_test_pool = m::detail::reactor_slot_pool<reactor_test_pool_tag>;

struct reactor_pool_thread_args {
  reactor_test_pool* pool{};
  m::size_t iterations{};
  m::size_t failures{};
};

static void* churn_reactor_pool(void* raw) {
  auto* args = static_cast<reactor_pool_thread_args*>(raw);
  for (m::size_t i = 0; i < args->iterations; ++i) {
    auto lease = args->pool->try_acquire(32, 16);
    if (!lease) {
      ++args->failures;
      continue;
    }
    auto released = args->pool->try_release(*lease);
    if (!released) ++args->failures;
  }
  return nullptr;
}

template <class Tag, m::size_t N, m::size_t Alignment>
static m::borrowed_region<Tag> region_of(unsigned char (&storage)[N]) noexcept {
  auto result =
      m::borrowed_region<Tag>::try_make(storage, N, Alignment, {0x9911});
  CHECK(result);
  return *result;
}

static void test_record_storage() {
  using workers = m::worker_record_storage<worker_record>;
  using threads = m::thread_record_storage<thread_record>;

  auto worker_req = workers::requirements(4);
  CHECK(worker_req);
  CHECK(worker_req->backing_bytes == sizeof(worker_record) * 4);
  CHECK(worker_req->metadata_bytes == worker_req->backing_bytes);
  CHECK(worker_req->object_count == 4);
  CHECK(worker_req->slot_count == 4);
  CHECK(worker_req->alignment == alignof(worker_record));

  alignas(
      worker_record) unsigned char worker_bytes[sizeof(worker_record) * 4]{};
  auto worker_region =
      region_of<m::worker_record_storage_tag, sizeof(worker_bytes),
                alignof(worker_record)>(worker_bytes);
  auto prepared_workers = workers::try_prepare(worker_region, 4);
  CHECK(prepared_workers);
  CHECK(prepared_workers->capacity() == 4);
  CHECK(prepared_workers->slot(3) == prepared_workers->data() + 3);

  auto worker_short = m::one_byte_short(worker_region);
  CHECK(worker_short);
  auto rejected = workers::try_prepare(*worker_short, 4);
  CHECK(!rejected);
  CHECK(rejected.error() == m::resource_errc::insufficient_bytes);

  alignas(
      thread_record) unsigned char thread_bytes[sizeof(thread_record) * 3]{};
  auto thread_region =
      region_of<m::thread_record_storage_tag, sizeof(thread_bytes),
                alignof(thread_record)>(thread_bytes);
  auto prepared_threads = threads::try_prepare(thread_region, 3);
  CHECK(prepared_threads);
  CHECK(prepared_threads->capacity() == 3);

  auto overflow = workers::requirements(static_cast<m::size_t>(-1));
  CHECK(!overflow);
  CHECK(overflow.error() == m::resource_errc::arithmetic_overflow);
}

static void test_parked_bitmap() {
  auto requirements = m::parked_bitmap_storage::requirements(65);
  CHECK(requirements);
  CHECK(requirements->backing_bytes == sizeof(m::uint64_t) * 2);
  CHECK(requirements->slot_count == 65);

  alignas(m::uint64_t) unsigned char bytes[sizeof(m::uint64_t) * 2];
  for (auto& byte : bytes) byte = 0xff;
  auto region = region_of<m::parked_bitmap_storage_tag, sizeof(bytes),
                          alignof(m::uint64_t)>(bytes);

  auto short_region = m::one_byte_short(region);
  CHECK(short_region);
  auto rejected = m::parked_bitmap_storage::try_prepare(*short_region, 65);
  CHECK(!rejected);
  CHECK(rejected.error() == m::resource_errc::insufficient_bytes);
  for (auto byte : bytes) CHECK(byte == 0xff);

  auto bitmap = m::parked_bitmap_storage::try_prepare(region, 65);
  CHECK(bitmap);
  CHECK(bitmap->provenance() == region.provenance());
  CHECK(bitmap->word_count() == 2);
  CHECK(!bitmap->marked(64));
  CHECK(bitmap->try_mark(64));
  CHECK(bitmap->marked(64));
  CHECK(bitmap->try_clear(64));
  CHECK(!bitmap->marked(64));
  auto outside = bitmap->try_mark(65);
  CHECK(!outside);
  CHECK(outside.error() == m::resource_errc::insufficient_slots);

  auto overflow =
      m::parked_bitmap_storage::requirements(static_cast<m::size_t>(-1));
  CHECK(!overflow);
  CHECK(overflow.error() == m::resource_errc::arithmetic_overflow);
}

static void test_thread_stacks() {
  constexpr m::thread_stack_options options{3, 5000, 4096};
  auto requirements = m::thread_stack_storage::requirements(options);
  CHECK(requirements);
  CHECK(requirements->backing_bytes == 3 * 8192);
  CHECK(requirements->stack_bytes == requirements->backing_bytes);
  CHECK(requirements->alignment == 4096);

  alignas(4096) unsigned char bytes[3 * 8192]{};
  auto region =
      region_of<m::thread_stack_storage_tag, sizeof(bytes), 4096>(bytes);
  auto stacks = m::thread_stack_storage::try_prepare(region, options);
  CHECK(stacks);
  CHECK(stacks->provenance() == region.provenance());
  CHECK(stacks->capacity() == 3);
  CHECK(stacks->stride() == 8192);
  auto second = stacks->try_stack(1);
  CHECK(second);
  CHECK(second->data() == region.data() + 8192);
  CHECK(second->size() == 5000);
  CHECK(second->provenance() == region.provenance());

  auto short_region = m::one_byte_short(region);
  CHECK(short_region);
  auto rejected = m::thread_stack_storage::try_prepare(*short_region, options);
  CHECK(!rejected);
  CHECK(rejected.error() == m::resource_errc::insufficient_bytes);

  auto invalid = m::thread_stack_storage::requirements({1, 4096, 3});
  CHECK(!invalid);
  CHECK(invalid.error() == m::resource_errc::invalid_alignment);
  auto overflow = m::thread_stack_storage::requirements(
      {static_cast<m::size_t>(-1), 4096, 4096});
  CHECK(!overflow);
  CHECK(overflow.error() == m::resource_errc::arithmetic_overflow);
}

static void test_event_batches() {
  using events = m::event_batch_storage<event_record>;
  using tag = m::event_batch_storage_tag<event_record>;

  auto requirements = events::requirements(8);
  CHECK(requirements);
  CHECK(requirements->backing_bytes == sizeof(event_record) * 8);
  CHECK(requirements->committed_bytes == requirements->backing_bytes);
  CHECK(requirements->slot_count == 8);

  alignas(event_record) unsigned char bytes[sizeof(event_record) * 8]{};
  auto region = region_of<tag, sizeof(bytes), alignof(event_record)>(bytes);
  auto batch = events::try_prepare(region, 8);
  CHECK(batch);
  CHECK(batch->provenance() == region.provenance());
  CHECK(batch->capacity() == 8);
  (*batch)[3] = {7, 11};
  CHECK(batch->data()[3].fd == 7);
  CHECK(batch->data()[3].flags == 11);

  auto short_region = m::one_byte_short(region);
  CHECK(short_region);
  auto rejected = events::try_prepare(*short_region, 8);
  CHECK(!rejected);
  CHECK(rejected.error() == m::resource_errc::insufficient_bytes);
}

static void test_reactor_slot_pool() {
  constexpr m::detail::reactor_slot_pool_options options{4, 32, 16};
  auto requirements = reactor_test_pool::requirements(options);
  CHECK(requirements);
  CHECK(requirements->slot_count == options.capacity);
  CHECK(requirements->object_count == options.capacity);
  CHECK(requirements->backing_bytes < 4096);
  CHECK(requirements->alignment == 16);

  alignas(16) unsigned char bytes[4096];
  for (auto& value : bytes) value = 0xa5;
  auto exact = m::borrowed_region<reactor_test_pool_tag>::try_make(
      bytes, requirements->backing_bytes, requirements->alignment, {0x7712});
  CHECK(exact);
  auto short_region = m::one_byte_short(*exact);
  CHECK(short_region);
  auto rejected_prepare =
      reactor_test_pool::try_prepare(*short_region, options);
  CHECK(!rejected_prepare);
  CHECK(rejected_prepare.error() == m::resource_errc::insufficient_bytes);
  for (auto value : bytes) CHECK(value == 0xa5);

  auto prepared = reactor_test_pool::try_prepare(*exact, options);
  CHECK(prepared);
  reactor_test_pool pool{*prepared};
  CHECK(pool.provenance() == exact->provenance());
  CHECK(pool.capacity() == 4);

  auto first = pool.try_acquire(32, 16);
  auto second = pool.try_acquire(32, 16);
  auto third = pool.try_acquire(32, 16);
  auto fourth = pool.try_acquire(32, 16);
  CHECK(first && second && third && fourth);
  auto one_over = pool.try_acquire(32, 16);
  CHECK(!one_over);
  CHECK(one_over.error() == m::resource_errc::capacity_exhausted);
  auto full = pool.snapshot();
  CHECK(full.current == 4 && full.capacity == 4 && full.high_water == 4 &&
        full.rejections == 1);

  auto stale = *second;
  CHECK(pool.try_release(*second));
  auto reused = pool.try_acquire(32, 16);
  CHECK(reused);
  CHECK(reused->data == stale.data && reused->index == stale.index);
  CHECK(reused->generation != stale.generation);
  auto stale_release = pool.try_release(stale);
  CHECK(!stale_release);
  CHECK(stale_release.error() == m::resource_errc::invalid_deallocation);
  CHECK(pool.try_resolve(reused->index, reused->generation) == reused->data);
  CHECK(pool.try_resolve(stale.index, stale.generation) == nullptr);

  CHECK(pool.try_release(*first));
  CHECK(pool.try_release(*third));
  CHECK(pool.try_release(*fourth));
  CHECK(pool.try_release(*reused));
  CHECK(pool.snapshot().current == 0);

  constexpr m::size_t thread_count = 4;
  constexpr m::size_t iterations = 10000;
  pthread_t threads[thread_count]{};
  reactor_pool_thread_args args[thread_count]{};
  for (m::size_t i = 0; i < thread_count; ++i) {
    args[i] = {&pool, iterations, 0};
    CHECK(::pthread_create(&threads[i], nullptr, &churn_reactor_pool,
                           &args[i]) == 0);
  }
  for (m::size_t i = 0; i < thread_count; ++i) {
    CHECK(::pthread_join(threads[i], nullptr) == 0);
    CHECK(args[i].failures == 0);
  }
  auto drained = pool.snapshot();
  CHECK(drained.current == 0 && drained.high_water == 4 &&
        drained.rejections == 1 && drained.failures == 1);
}

int main() {
  test_record_storage();
  test_parked_bitmap();
  test_thread_stacks();
  test_event_batches();
  test_reactor_slot_pool();
  return 0;
}
