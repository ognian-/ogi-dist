#include <ogi/coro/task_group.hpp>

#include <coroutine>
#include <stdio.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/test.hpp>

namespace m = ogi;

namespace {

using traits = m::planned_hybrid_trait;
using int_group = m::task_group<int, traits>;

alignas(4096) m::byte frame_backing[2 * 1024 * 1024];
alignas(4096) m::byte group_backing[128 * 1024];

struct manual_executor {
  static constexpr m::size_t capacity = 256;
  std::coroutine_handle<> queue[capacity]{};
  std::coroutine_handle<> destroy_queue[capacity]{};
  m::size_t head{};
  m::size_t tail{};
  m::size_t destroy_head{};
  m::size_t destroy_tail{};

  [[nodiscard]] bool try_post(std::coroutine_handle<> h) noexcept {
    if (tail == capacity) return false;
    queue[tail++] = h;
    return true;
  }
  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) m::trap();
  }
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return h;
  }
  [[nodiscard]] bool running_in_this_thread() const noexcept { return true; }
  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (destroy_tail == capacity) m::trap();
    destroy_queue[destroy_tail++] = h;
  }
  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    enqueue_destroy(h);
  }
  [[nodiscard]] m::size_t drain_destroy(m::size_t maximum) noexcept {
    m::size_t count{};
    while (destroy_head != destroy_tail && count != maximum) {
      destroy_queue[destroy_head++].destroy();
      ++count;
    }
    return count;
  }
  void run_all() noexcept {
    while (head != tail) queue[head++].resume();
  }
};

struct fixture {
  m::frame_domain_ref domain;

  fixture() noexcept {
    m::frame_class_options classes[] = {{4096, 128, 4096}};
    m::frame_domain_options options{};
    options.classes = classes;
    options.class_count = 1;
    options.reservation_capacity = 8;
    auto required = m::frame_domain::requirements(options);
    CHECK(required.has_value());
    CHECK(required->backing_bytes <= sizeof(frame_backing));
    auto region = m::borrowed_region<m::frame_domain_storage_tag>::try_make(
        frame_backing, required->backing_bytes, 4096,
        m::resource_provenance{0x1511});
    CHECK(region.has_value());
    auto prepared = m::frame_domain::try_prepare(*region, options);
    CHECK(prepared.has_value());
    domain = *prepared;
  }

  template <class T>
  [[nodiscard]] m::task_group<T, traits> make_group(manual_executor& executor,
                                                    m::size_t count) noexcept {
    using group_type = m::task_group<T, traits>;
    auto required = group_type::requirements(count);
    auto frames = m::task_group_frame_count(count);
    CHECK(required.has_value());
    CHECK(frames.has_value());
    CHECK(required->backing_bytes <= sizeof(group_backing));
    auto region =
        m::borrowed_region<typename group_type::storage_tag>::try_make(
            group_backing, required->backing_bytes, required->alignment,
            m::resource_provenance{0x1512});
    CHECK(region.has_value());
    auto reservation = domain.try_reserve(*frames, 4096);
    CHECK(reservation.has_value());
    auto prepared = group_type::try_prepare(*region, m::executor_ref{executor},
                                            m::move(*reservation), count);
    CHECK(prepared.has_value());
    return m::move(*prepared);
  }
};

m::task<int, traits> value_child(m::size_t index, m::size_t* ran) {
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return static_cast<int>(index * 7 + 3);
}

m::task<int, traits> cancelled_value_child(m::size_t* cancelled) {
  if (co_await m::cancel_point{}) {
    m::atomic_fetch_add(cancelled, m::size_t{1}, m::memory_order::release);
    co_return -1;
  }
  co_return 1;
}

m::task<int, traits> throwing_child() {
  throw 42;
  co_return 0;
}

m::task<void, traits> void_child(m::size_t* ran) {
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return;
}

using value_result = m::expected<int, m::resource_errc>;

m::task<value_result, traits> value_failure_child(m::size_t index) {
  if (index == 1) co_return m::unexpected{m::resource_errc::base_rejected};
  co_return static_cast<int>(index + 10);
}

void test_requirements_and_transactional_prepare() {
  fixture f;
  manual_executor executor;
  constexpr m::size_t count = 3;
  auto frames = m::task_group_frame_count(count);
  auto with_root = m::task_group_frame_count(count, true);
  auto required = int_group::requirements(count);
  CHECK(frames.has_value() && *frames == 6);
  CHECK(with_root.has_value() && *with_root == 7);
  CHECK(required.has_value());
  CHECK(required->slot_count == 6);

  auto short_frames = f.domain.try_reserve(*frames - 1, 4096);
  CHECK(short_frames.has_value());
  auto exact_region =
      m::borrowed_region<typename int_group::storage_tag>::try_make(
          group_backing, required->backing_bytes, required->alignment);
  CHECK(exact_region.has_value());
  auto insufficient = int_group::try_prepare(
      *exact_region, m::executor_ref{executor}, m::move(*short_frames), count);
  CHECK(!insufficient.has_value());
  CHECK(insufficient.error() == m::resource_errc::insufficient_slots);
  CHECK(short_frames->remaining() == *frames - 1);
  short_frames = {};

  auto reservation = f.domain.try_reserve(*frames, 4096);
  CHECK(reservation.has_value());
  auto short_region =
      m::borrowed_region<typename int_group::storage_tag>::try_make(
          group_backing, required->backing_bytes - 1, required->alignment);
  CHECK(short_region.has_value());
  auto short_result = int_group::try_prepare(
      *short_region, m::executor_ref{executor}, m::move(*reservation), count);
  CHECK(!short_result.has_value());
  CHECK(short_result.error() == m::resource_errc::insufficient_bytes);
  CHECK(reservation->remaining() == *frames);
}

void test_runtime_when_all_results() {
  fixture f;
  manual_executor executor;
  auto group = f.make_group<int>(executor, 8);
  m::size_t ran{};
  auto admitted = m::try_runtime_when_all(
      group, [&](m::size_t index) { return value_child(index, &ran); });
  CHECK(admitted.has_value());
  CHECK(group.snapshot().current == 8);
  executor.run_all();
  group.join();
  CHECK(ran == 8);
  CHECK(group.snapshot().current == 0);
  CHECK(group.snapshot().high_water == 8);
  for (m::size_t i = 0; i < group.size(); ++i) {
    auto result = group.take_result(i);
    CHECK(result.has_value());
    CHECK(*result == static_cast<int>(i * 7 + 3));
    auto again = group.take_result(i);
    CHECK(!again.has_value());
    CHECK(again.error().code == m::task_group_errc::result_already_taken);
  }
  CHECK(executor.drain_destroy(64) == 16);
}

void test_cancellation_and_exception_result() {
  fixture f;
  manual_executor executor;
  {
    auto group = f.make_group<int>(executor, 3);
    m::size_t cancelled{};
    auto admitted = m::try_runtime_when_all(
        group, [&](m::size_t) { return cancelled_value_child(&cancelled); });
    CHECK(admitted.has_value());
    CHECK(group.request_cancel());
    executor.run_all();
    group.join();
    CHECK(cancelled == 3);
    for (m::size_t i = 0; i < group.size(); ++i) {
      auto result = group.take_result(i);
      CHECK(result.has_value() && *result == -1);
    }
    CHECK(executor.drain_destroy(64) == 6);
  }

  {
    auto group = f.make_group<int>(executor, 1);
    CHECK(group.try_spawn(0, [] { return throwing_child(); }).has_value());
    group.close();
    executor.run_all();
    group.join();
    auto result = group.take_result(0);
    CHECK(!result.has_value());
    CHECK(result.error().code == m::task_group_errc::child_failed);
    CHECK(result.error().resource == m::resource_errc::base_rejected);
    CHECK(executor.drain_destroy(8) == 2);
  }
}

void test_partial_value_failure_and_factory_rejection() {
  fixture f;
  manual_executor executor;
  {
    auto group = f.make_group<value_result>(executor, 3);
    auto admitted = m::try_runtime_when_all(
        group, [](m::size_t index) { return value_failure_child(index); });
    CHECK(admitted.has_value());
    executor.run_all();
    group.join();
    auto first = group.take_result(0);
    auto second = group.take_result(1);
    auto third = group.take_result(2);
    CHECK(first.has_value() && first->has_value() && **first == 10);
    CHECK(second.has_value() && !second->has_value());
    CHECK(second->error() == m::resource_errc::base_rejected);
    CHECK(third.has_value() && third->has_value() && **third == 12);
    CHECK(executor.drain_destroy(16) == 6);
  }

  {
    auto group = f.make_group<int>(executor, 2);
    m::size_t factory_calls{};
    auto admitted = m::try_runtime_when_all(
        group, [&](m::size_t index) -> m::task<int, traits> {
          ++factory_calls;
          if (index == 1) return {};
          return cancelled_value_child(&factory_calls);
        });
    CHECK(!admitted.has_value());
    CHECK(admitted.error() == m::resource_errc::capacity_exhausted);
    CHECK(factory_calls == 2);
    executor.run_all();
    group.join();
    CHECK(group.snapshot().current == 0);
    CHECK(executor.drain_destroy(8) == 2);
  }
}

void test_throwing_factory_rolls_back_slot_and_scope() {
#if defined(__cpp_exceptions)
  fixture f;
  manual_executor executor;
  auto group = f.make_group<int>(executor, 1);
  bool caught{};
  try {
    (void)group.try_spawn(0, []() -> m::task<int, traits> { throw 23; });
  } catch (int value) {
    caught = value == 23;
  }
  CHECK(caught);
  CHECK(group.snapshot().current == 0);

  m::size_t ran{};
  CHECK(group.try_spawn(0, [&] { return value_child(0, &ran); }).has_value());
  group.close();
  executor.run_all();
  group.join();
  CHECK(ran == 1);
  auto result = group.take_result(0);
  CHECK(result.has_value() && *result == 3);
  CHECK(executor.drain_destroy(8) == 2);
#endif
}

void test_runtime_when_all_throw_cancels_prior_children() {
#if defined(__cpp_exceptions)
  fixture f;
  manual_executor executor;
  auto group = f.make_group<int>(executor, 2);
  m::size_t cancelled{};
  m::size_t factory_calls{};
  bool caught{};
  try {
    (void)m::try_runtime_when_all(group,
                                  [&](m::size_t index) -> m::task<int, traits> {
                                    ++factory_calls;
                                    if (index == 1) throw 29;
                                    return cancelled_value_child(&cancelled);
                                  });
  } catch (int value) {
    caught = value == 29;
  }
  CHECK(caught);
  CHECK(factory_calls == 2);
  CHECK(group.snapshot().current == 1);

  executor.run_all();
  group.join();
  CHECK(cancelled == 1);
  auto first = group.take_result(0);
  CHECK(first.has_value() && *first == -1);
  auto second = group.take_result(1);
  CHECK(!second.has_value());
  CHECK(second.error().code == m::task_group_errc::not_ready);

  auto after_close =
      group.try_spawn(1, [&] { return value_child(1, &factory_calls); });
  CHECK(!after_close.has_value());
  CHECK(after_close.error() == m::resource_errc::closed);
  CHECK(factory_calls == 2);
  CHECK(executor.drain_destroy(8) == 2);
#endif
}

void test_void_group() {
  fixture f;
  manual_executor executor;
  auto group = f.make_group<void>(executor, 2);
  m::size_t ran{};
  auto admitted = m::try_runtime_when_all(
      group, [&](m::size_t) { return void_child(&ran); });
  CHECK(admitted.has_value());
  executor.run_all();
  group.join();
  CHECK(ran == 2);
  CHECK(group.take_result(0).has_value());
  CHECK(group.take_result(1).has_value());
  CHECK(executor.drain_destroy(8) == 4);
}

}  // namespace

int main() {
  test_requirements_and_transactional_prepare();
  test_runtime_when_all_results();
  test_cancellation_and_exception_result();
  test_partial_value_failure_and_factory_rejection();
  test_throwing_factory_rolls_back_slot_and_scope();
  test_runtime_when_all_throw_cancels_prior_children();
  test_void_group();
  return m::test::report("test_task_group");
}
