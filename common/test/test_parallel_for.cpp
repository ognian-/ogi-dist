#include <ogi/coro/parallel_for.hpp>

#include <coroutine>
#include <stdio.h>
#include <string.h>

#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/test.hpp>

#include "coro_test_owner.hpp"

namespace m = ogi;

namespace {

using traits = m::planned_hybrid_trait;
using workspace_tag = m::parallel_for_workspace_tag<traits>;
using workspace_region = m::borrowed_region<workspace_tag>;
using result_type = m::expected<void, m::parallel_for_error>;

alignas(4096) m::byte frame_backing[2 * 1024 * 1024];

struct int_range {
  int* first{};
  int* last{};

  int* begin() const noexcept { return first; }
  int* end() const noexcept { return last; }
};

struct increment_value {
  void operator()(int& value) const noexcept { ++value; }
};

template <class Executor>
concept legacy_planned_parallel_for_available =
    requires(Executor& executor, int_range range, increment_value increment) {
      m::parallel_for<traits>(executor, range, increment,
                              m::parallel_for_options{});
    };

struct manual_executor {
  static constexpr m::size_t capacity = 64;
  std::coroutine_handle<> queue[capacity]{};
  std::coroutine_handle<> destroy_queue[capacity]{};
  m::size_t head{};
  m::size_t tail{};
  m::size_t destroy_head{};
  m::size_t destroy_tail{};
  m::size_t accepted{};
  m::size_t reject_after = m::resource_detail::max_size;

  [[nodiscard]] bool try_post(std::coroutine_handle<> handle) noexcept {
    if (accepted == reject_after || tail == capacity) return false;
    queue[tail++] = handle;
    ++accepted;
    return true;
  }

  void post(std::coroutine_handle<> handle) noexcept {
    if (!try_post(handle)) m::trap();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> handle) noexcept {
    return handle;
  }

  [[nodiscard]] bool running_in_this_thread() const noexcept { return true; }

  void enqueue_destroy(std::coroutine_handle<> handle) noexcept {
    if (destroy_tail == capacity) m::trap();
    destroy_queue[destroy_tail++] = handle;
  }

  void enqueue_destroy_from_final_suspend(
      std::coroutine_handle<> handle) noexcept {
    enqueue_destroy(handle);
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

struct priority_executor : manual_executor {
  m::priority_t last_priority{};

  using manual_executor::try_post;

  [[nodiscard]] bool try_post(std::coroutine_handle<> handle,
                              m::priority_t priority) noexcept {
    last_priority = priority;
    return manual_executor::try_post(handle);
  }
};

static_assert(!legacy_planned_parallel_for_available<manual_executor>);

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
        m::resource_provenance{0x1521});
    CHECK(region.has_value());
    auto prepared = m::frame_domain::try_prepare(*region, options);
    CHECK(prepared.has_value());
    domain = *prepared;
  }
};

[[nodiscard]] workspace_region make_workspace(void* data,
                                              m::size_t bytes) noexcept {
  auto region =
      workspace_region::try_make(data, bytes, alignof(std::coroutine_handle<>),
                                 m::resource_provenance{0x1522});
  CHECK(region.has_value());
  return *region;
}

void test_requirements_and_short_workspace() {
  auto zero = m::parallel_for_workspace_requirements<traits>(0);
  auto exact = m::parallel_for_workspace_requirements<traits>(4);
  auto frames = m::parallel_for_frame_count(4);
  auto frames_with_root = m::parallel_for_frame_count(4, true);
  CHECK(!zero.has_value());
  CHECK(zero.error() == m::resource_errc::insufficient_slots);
  CHECK(exact.has_value());
  CHECK(exact->backing_bytes ==
        4 * sizeof(std::coroutine_handle<
                   m::detail::fork_task<traits>::promise_type>));
  CHECK(exact->slot_count == 4);
  CHECK(frames.has_value() && *frames == 4);
  CHECK(frames_with_root.has_value() && *frames_with_root == 5);

  fixture f;
  manual_executor executor;
  auto reservation = f.domain.try_reserve(4, 4096);
  CHECK(reservation.has_value());
  alignas(64) m::byte workspace[256];
  ::memset(workspace, 0xa5, sizeof(workspace));
  int values[4]{};
  m::planned_parallel_for_options options{};
  options.maximum_forks = 4;
  options.chunk_size = 1;
  auto awaiter = m::try_parallel_for<traits>(
      executor, reservation->reference(),
      make_workspace(workspace, exact->backing_bytes - 1),
      int_range{values, values + 4}, [](int& value) { ++value; }, options);
  auto transfer = awaiter.await_suspend(std::noop_coroutine());
  CHECK(transfer == std::noop_coroutine());
  auto result = awaiter.await_resume();
  CHECK(!result.has_value());
  CHECK(result.error().code == m::parallel_for_errc::insufficient_workspace);
  CHECK(result.error().resource == m::resource_errc::insufficient_bytes);
  CHECK(reservation->remaining() == 4);
  CHECK(executor.accepted == 0);
  for (auto byte : workspace) CHECK(static_cast<unsigned char>(byte) == 0xa5);
}

void test_static_boundaries_and_empty() {
  fixture f;
  {
    manual_executor executor;
    auto reservation = f.domain.try_reserve(3, 4096);
    CHECK(reservation.has_value());
    alignas(64) m::byte workspace[256]{};
    int values[5]{};
    m::planned_parallel_for_options options{};
    options.maximum_forks = 3;
    options.chunk_size = 2;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 256),
        int_range{values, values + 5}, [](int& value) { ++value; }, options);
    CHECK(awaiter.await_suspend(std::noop_coroutine()) ==
          std::noop_coroutine());
    CHECK(executor.accepted == 3);
    executor.run_all();
    auto result = awaiter.await_resume();
    CHECK(result.has_value());
    for (int value : values) CHECK(value == 1);
    CHECK(reservation->remaining() == 0);
    CHECK(executor.drain_destroy(8) == 3);
  }

  {
    manual_executor executor;
    auto reservation = f.domain.try_reserve(1, 4096);
    CHECK(reservation.has_value());
    alignas(64) m::byte workspace[64]{};
    int value{};
    m::planned_parallel_for_options options{};
    options.maximum_forks = 1;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 64),
        int_range{&value, &value}, [](int& item) { ++item; }, options);
    CHECK(awaiter.await_suspend(std::noop_coroutine()) ==
          std::noop_coroutine());
    CHECK(awaiter.await_resume().has_value());
    CHECK(executor.accepted == 0);
    CHECK(reservation->remaining() == 1);
    CHECK(value == 0);
  }
}

void test_validation_precedes_admission() {
  fixture f;
  alignas(64) m::byte workspace[256];
  int values[5]{};

  {
    manual_executor executor;
    auto reservation = f.domain.try_reserve(4, 4096);
    CHECK(reservation.has_value());
    ::memset(workspace, 0x6c, sizeof(workspace));
    m::planned_parallel_for_options options{};
    options.maximum_forks = 4;
    options.chunk_size = 1;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 256),
        int_range{values + 4, values}, [](int& value) { ++value; }, options);
    (void)awaiter.await_suspend(std::noop_coroutine());
    auto result = awaiter.await_resume();
    CHECK(!result.has_value());
    CHECK(result.error().code == m::parallel_for_errc::invalid_range);
    CHECK(reservation->remaining() == 4);
    CHECK(executor.accepted == 0);
    for (auto byte : workspace) CHECK(static_cast<unsigned char>(byte) == 0x6c);
  }

  {
    manual_executor executor;
    auto reservation = f.domain.try_reserve(4, 4096);
    CHECK(reservation.has_value());
    ::memset(workspace, 0x4d, sizeof(workspace));
    m::planned_parallel_for_options options{};
    options.maximum_forks = 4;
    options.chunk_size = 1;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 256),
        int_range{values, values + 5}, [](int& value) { ++value; }, options);
    (void)awaiter.await_suspend(std::noop_coroutine());
    auto result = awaiter.await_resume();
    CHECK(!result.has_value());
    CHECK(result.error().code == m::parallel_for_errc::fork_limit_exceeded);
    CHECK(reservation->remaining() == 4);
    CHECK(executor.accepted == 0);
    for (auto byte : workspace) CHECK(static_cast<unsigned char>(byte) == 0x4d);
  }

  {
    manual_executor executor;
    auto reservation = f.domain.try_reserve(2, 4096);
    CHECK(reservation.has_value());
    m::planned_parallel_for_options options{};
    options.maximum_forks = 4;
    options.chunk_size = 1;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 256),
        int_range{values, values + 3}, [](int& value) { ++value; }, options);
    (void)awaiter.await_suspend(std::noop_coroutine());
    auto result = awaiter.await_resume();
    CHECK(!result.has_value());
    CHECK(result.error().code == m::parallel_for_errc::insufficient_frames);
    CHECK(reservation->remaining() == 2);
    CHECK(executor.accepted == 0);
  }

  {
    manual_executor executor;
    auto reservation = f.domain.try_reserve(1, 4096);
    CHECK(reservation.has_value());
    m::planned_parallel_for_options options{};
    options.maximum_forks = 1;
    options.partition = m::parallel_for_partition_policy::dynamic_work_stealing;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 256),
        int_range{values, values + 1}, [](int& value) { ++value; }, options);
    (void)awaiter.await_suspend(std::noop_coroutine());
    auto result = awaiter.await_resume();
    CHECK(!result.has_value());
    CHECK(result.error().code == m::parallel_for_errc::unsupported_partition);
    CHECK(reservation->remaining() == 1);
  }
}

void test_priority_and_executor_rejection() {
  fixture f;
  alignas(64) m::byte workspace[256]{};
  int values[2]{};

  {
    manual_executor executor;
    auto reservation = f.domain.try_reserve(1, 4096);
    CHECK(reservation.has_value());
    m::planned_parallel_for_options options{};
    options.maximum_forks = 1;
    options.prio = 3;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 256),
        int_range{values, values + 1}, [](int& value) { ++value; }, options);
    (void)awaiter.await_suspend(std::noop_coroutine());
    auto result = awaiter.await_resume();
    CHECK(!result.has_value());
    CHECK(result.error().code == m::parallel_for_errc::unsupported_priority);
    CHECK(reservation->remaining() == 1);
  }

  {
    priority_executor executor;
    auto reservation = f.domain.try_reserve(1, 4096);
    CHECK(reservation.has_value());
    m::planned_parallel_for_options options{};
    options.maximum_forks = 1;
    options.prio = 7;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 256),
        int_range{values, values + 1}, [](int& value) { ++value; }, options);
    (void)awaiter.await_suspend(std::noop_coroutine());
    executor.run_all();
    CHECK(awaiter.await_resume().has_value());
    CHECK(executor.last_priority == 7);
    CHECK(executor.drain_destroy(4) == 1);
  }

  {
    manual_executor executor;
    executor.reject_after = 0;
    values[0] = 0;
    values[1] = 0;
    auto reservation = f.domain.try_reserve(2, 4096);
    CHECK(reservation.has_value());
    m::planned_parallel_for_options options{};
    options.maximum_forks = 2;
    options.chunk_size = 1;
    auto awaiter = m::try_parallel_for<traits>(
        executor, reservation->reference(), make_workspace(workspace, 256),
        int_range{values, values + 2}, [](int& value) { ++value; }, options);
    (void)awaiter.await_suspend(std::noop_coroutine());
    auto result = awaiter.await_resume();
    CHECK(!result.has_value());
    CHECK(result.error().code == m::parallel_for_errc::executor_rejected);
    CHECK(result.error().fork_count == 2);
    CHECK(result.error().admitted_forks == 0);
    CHECK(values[0] == 0 && values[1] == 0);
    CHECK(executor.accepted == 0);
    executor.run_all();
    CHECK(values[0] == 0 && values[1] == 0);
  }
}

m::task<result_type, traits> cancellation_parent(
    manual_executor* executor, m::frame_reservation_ref frames,
    workspace_region workspace, int* values, m::stop_source* source,
    m::size_t* processed) {
  m::planned_parallel_for_options options{};
  options.maximum_forks = 1;
  options.chunk_size = 4;
  auto result = co_await m::try_parallel_for<traits>(
      *executor, frames, workspace, int_range{values, values + 4},
      [&](int& value) {
        ++value;
        ++*processed;
        if (*processed == 1) (void)source->request_stop();
      },
      options);
  co_return m::move(result);
}

void test_parent_cancellation_bridge() {
  fixture f;
  manual_executor executor;
  alignas(64) m::byte workspace_bytes[256]{};
  auto workspace = make_workspace(workspace_bytes, sizeof(workspace_bytes));
  auto reservation = f.domain.try_reserve(2, 4096);
  CHECK(reservation.has_value());
  int values[4]{};
  m::size_t processed{};
  m::stop_source source;

  {
    m::task<result_type, traits> root;
    {
      m::detail::current_owner_guard owner{m::executor_ref{executor}};
      m::scoped_frame_reservation frame_scope{*reservation};
      root = cancellation_parent(&executor, reservation->reference(), workspace,
                                 values, &source, &processed);
    }
    CHECK(root);
    root.set_parent_token(source.get_token());
    ogi::test::task_completion completion;
    completion.arm(root);
    root.handle().resume();
    CHECK(executor.accepted == 1);
    executor.run_all();
    completion.wait();
    auto& result = root.handle().promise().result();
    CHECK(!result.has_value());
    CHECK(result.error().code == m::parallel_for_errc::cancelled);
    CHECK(processed == 1);
    CHECK(values[0] == 1);
    CHECK(values[1] == 0 && values[2] == 0 && values[3] == 0);
    CHECK(reservation->remaining() == 0);
  }
  CHECK(executor.drain_destroy(8) == 2);
}

}  // namespace

int main() {
  test_requirements_and_short_workspace();
  test_static_boundaries_and_empty();
  test_validation_precedes_admission();
  test_priority_and_executor_rejection();
  test_parent_cancellation_bridge();
  return m::test::report("test_parallel_for");
}
