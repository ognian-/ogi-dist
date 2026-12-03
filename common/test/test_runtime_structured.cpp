#include <ogi/coro/runtime.hpp>

#include <coroutine>
#include <stdio.h>

#include <ogi/atomic.hpp>
#include <ogi/test.hpp>

namespace m = ogi;

namespace {

using traits = m::planned_hybrid_trait;

struct executor_key {};
struct frame_key {};
struct scope_key {};
struct group_key {};
struct parallel_key {};
struct manual_executor_storage_tag {};

class manual_executor {
  static constexpr m::size_t capacity = 128;
  std::coroutine_handle<> queue_[capacity]{};
  std::coroutine_handle<> destroy_queue_[capacity]{};
  m::size_t head_{};
  m::size_t tail_{};
  m::size_t destroy_head_{};
  m::size_t destroy_tail_{};
  bool accepting_{true};
  bool stopped_{};

 public:
  [[nodiscard]] bool try_post(std::coroutine_handle<> handle) noexcept {
    if (!accepting_ || tail_ == capacity) return false;
    queue_[tail_++] = handle;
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
    if (destroy_tail_ == capacity) m::trap();
    destroy_queue_[destroy_tail_++] = handle;
  }

  void enqueue_destroy_from_final_suspend(
      std::coroutine_handle<> handle) noexcept {
    enqueue_destroy(handle);
  }

  [[nodiscard]] m::size_t drain_destroy(m::size_t maximum) noexcept {
    m::size_t count{};
    while (destroy_head_ != destroy_tail_ && count != maximum) {
      destroy_queue_[destroy_head_++].destroy();
      ++count;
    }
    return count;
  }

  void stop() noexcept {
    if (stopped_) return;
    // Internal continuations and final-suspend destruction remain accepted
    // while the already admitted queue drains.
    while (head_ != tail_) queue_[head_++].resume();
    accepting_ = false;
    while (drain_destroy(capacity) != 0) {
    }
    stopped_ = true;
  }

  [[nodiscard]] bool stopped() const noexcept { return stopped_; }
  [[nodiscard]] m::size_t queued() const noexcept { return tail_ - head_; }
  [[nodiscard]] m::size_t pending_destroy() const noexcept {
    return destroy_tail_ - destroy_head_;
  }
};

struct manual_executor_component {
  using key_type = executor_key;
  using dependencies = m::runtime_dependencies<>;
  using object_type = manual_executor;
  using storage_tag = manual_executor_storage_tag;

  [[nodiscard]] static constexpr m::expected<m::resource_requirements,
                                             m::resource_errc>
  requirements() noexcept {
    return m::resource_requirements{};
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] m::expected<object_type*, m::runtime_component_error> try_start(
      void* storage, m::borrowed_region<storage_tag>, Access&) const noexcept {
    return ::new (storage) object_type{};
  }

  static void stop(object_type& object) noexcept { object.stop(); }
  static void destroy(object_type& object) noexcept { object.~object_type(); }
};

using frame_component = m::runtime_frame_domain_component<frame_key>;
using parallel_component =
    m::runtime_parallel_for_component<parallel_key, frame_key, traits>;
using scope_component =
    m::runtime_task_scope_component<scope_key, executor_key, frame_key, traits>;
using group_component =
    m::runtime_task_group_component<int, group_key, executor_key, frame_key,
                                    traits>;
using plan_type =
    m::runtime_plan<manual_executor_component, frame_component,
                    parallel_component, scope_component, group_component>;
using runtime_type = typename plan_type::runtime_type;

alignas(4096) m::byte runtime_backing[4 * 1024 * 1024];

[[nodiscard]] plan_type make_plan(m::frame_class_options* classes,
                                  m::size_t frame_count) noexcept {
  classes[0] = {4096, frame_count, 4096};
  frame_component frames{};
  frames.options.classes = classes;
  frames.options.class_count = 1;
  frames.options.reservation_capacity = 3;

  parallel_component parallel{};
  parallel.maximum_forks = 4;
  parallel.maximum_frame_bytes = 4096;

  scope_component scope{};
  scope.options.child_capacity = 2;
  scope.options.maximum_frame_bytes = 4096;

  group_component group{};
  group.options.child_capacity = 3;
  group.options.maximum_frame_bytes = 4096;
  return plan_type{manual_executor_component{}, frames, parallel, scope, group};
}

[[nodiscard]] m::borrowed_region<typename runtime_type::storage_tag>
make_runtime_region(m::size_t bytes) noexcept {
  CHECK(bytes <= sizeof(runtime_backing));
  auto region =
      m::borrowed_region<typename runtime_type::storage_tag>::try_make(
          runtime_backing, bytes, 4096, m::resource_provenance{0x1531});
  CHECK(region.has_value());
  return *region;
}

m::task<void, traits> scope_child(m::size_t* ran, m::size_t* cancelled) {
  if (co_await m::cancel_point{})
    m::atomic_fetch_add(cancelled, m::size_t{1}, m::memory_order::release);
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return;
}

m::task<int, traits> group_child(m::size_t index, m::size_t* ran) {
  m::atomic_fetch_add(ran, m::size_t{1}, m::memory_order::release);
  co_return static_cast<int>(100 + index);
}

void test_exact_runtime_lifecycle() {
  m::frame_class_options classes[1]{};
  auto plan = make_plan(classes, 12);
  auto required = plan.requirements();
  CHECK(required.has_value());
  CHECK(required->slot_count >= 24);
  auto prepared = runtime_type::try_prepare(
      make_runtime_region(required->backing_bytes), plan,
      m::runtime_resource_budget::exact(*required));
  CHECK(prepared.has_value());
  auto runtime = m::move(*prepared);
  CHECK(runtime.start().has_value());
  CHECK(runtime.seal().has_value());
  CHECK(runtime.snapshot().state == m::runtime_lifecycle_state::sealed);

  auto& scope = runtime.get<scope_key>();
  auto& group = runtime.get<group_key>();
  auto& parallel = runtime.get<parallel_key>();
  CHECK(parallel.maximum_forks() == 4);
  CHECK(parallel.remaining_frames() == 4);
  CHECK(parallel.workspace().size() ==
        m::parallel_for_workspace_requirements<traits>(4)->backing_bytes);
  m::size_t scope_ran{};
  m::size_t scope_cancelled{};
  m::size_t group_ran{};

  CHECK(
      scope.try_spawn([&] { return scope_child(&scope_ran, &scope_cancelled); })
          .has_value());
  CHECK(
      scope.try_spawn([&] { return scope_child(&scope_ran, &scope_cancelled); })
          .has_value());
  auto rejected = scope.try_spawn(
      [&] { return scope_child(&scope_ran, &scope_cancelled); });
  CHECK(!rejected.has_value());
  CHECK(rejected.error() == m::resource_errc::capacity_exhausted);

  auto admitted = m::try_runtime_when_all(
      group, [&](m::size_t index) { return group_child(index, &group_ran); });
  CHECK(admitted.has_value());
  CHECK(scope.snapshot().current == 2);
  CHECK(group.snapshot().current == 3);

  auto scope_before_stop = runtime.component_snapshot<scope_key>();
  auto group_before_stop = runtime.component_snapshot<group_key>();
  CHECK(scope_before_stop.has_primary);
  CHECK(scope_before_stop.primary.high_water == 2);
  CHECK(scope_before_stop.primary.rejections == 1);
  CHECK(group_before_stop.has_primary);
  CHECK(group_before_stop.primary.high_water == 3);

  CHECK(runtime.stop().has_value());
  CHECK(runtime.snapshot().state == m::runtime_lifecycle_state::stopped);
  CHECK(runtime.get<executor_key>().stopped());
  CHECK(runtime.get<executor_key>().queued() == 0);
  CHECK(runtime.get<executor_key>().pending_destroy() == 0);
  CHECK(scope.snapshot().current == 0);
  CHECK(group.snapshot().current == 0);
  CHECK(scope_ran == 2);
  CHECK(scope_cancelled == 2);
  CHECK(group_ran == 3);

  for (m::size_t i = 0; i < 3; ++i) {
    auto value = group.take_result(i);
    CHECK(value.has_value());
    CHECK(*value == static_cast<int>(100 + i));
  }

  CHECK(runtime.join().has_value());
  CHECK(runtime.snapshot().state == m::runtime_lifecycle_state::joined);
  CHECK(runtime.snapshot().active_components == 0);
}

void test_one_short_frame_start_rolls_back() {
  m::frame_class_options classes[1]{};
  auto plan = make_plan(classes, 11);
  auto required = plan.requirements();
  CHECK(required.has_value());
  auto prepared = runtime_type::try_prepare(
      make_runtime_region(required->backing_bytes), plan,
      m::runtime_resource_budget::exact(*required));
  CHECK(prepared.has_value());
  auto runtime = m::move(*prepared);
  auto started = runtime.start();
  CHECK(!started.has_value());
  CHECK(started.error().stage == m::runtime_prepare_stage::start_component);
  CHECK(started.error().component_index == 4);
  CHECK(started.error().resource == m::resource_errc::capacity_exhausted);
  CHECK(runtime.snapshot().state == m::runtime_lifecycle_state::start_failed);
  CHECK(runtime.snapshot().active_components == 0);
  CHECK(runtime.join().has_value());
  CHECK(runtime.snapshot().state == m::runtime_lifecycle_state::joined);
}

}  // namespace

int main() {
  test_exact_runtime_lifecycle();
  test_one_short_frame_start_rolls_back();
  return m::test::report("test_runtime_structured");
}
