#include <ogi/coro/parallel_for.hpp>
#include <ogi/coro/runtime.hpp>
#include <ogi/coro/task_group.hpp>
#include <ogi/coro/task_scope.hpp>
#include <ogi/coro/timer.hpp>
#include <ogi/coro/when_all.hpp>
#include <ogi/coro/when_any.hpp>

namespace {

using traits = ogi::planned_hybrid_trait;
using scope_type = ogi::task_scope<traits>;
using group_type = ogi::task_group<int, traits>;

inline constexpr auto scope_required = scope_type::requirements(4);
inline constexpr auto group_required = group_type::requirements(4);
inline constexpr auto parallel_required =
    ogi::parallel_for_workspace_requirements<traits>(4);
inline constexpr auto scope_frames = ogi::task_scope_frame_count(4);
inline constexpr auto group_frames = ogi::task_group_frame_count(4);
inline constexpr auto parallel_frames = ogi::parallel_for_frame_count(4);
inline constexpr auto deadline_frames = ogi::deadline_fanout_frame_count();
inline constexpr auto timer_required = ogi::timer_service_requirements(
    ogi::timer_service_options{.capacity = 4, .expiry_batch_size = 2});

static_assert(scope_required.has_value());
static_assert(group_required.has_value());
static_assert(parallel_required.has_value());
static_assert(scope_frames.has_value() && *scope_frames == 4);
static_assert(group_frames.has_value() && *group_frames == 8);
static_assert(parallel_frames.has_value() && *parallel_frames == 4);
static_assert(deadline_frames == 5);
static_assert(timer_required.has_value() && timer_required->slot_count == 4);

struct executor_key {};
struct frame_key {};
struct scope_key {};
struct group_key {};
struct parallel_key {};

using scope_component =
    ogi::runtime_task_scope_component<scope_key, executor_key, frame_key,
                                      traits>;
using group_component =
    ogi::runtime_task_group_component<int, group_key, executor_key, frame_key,
                                      traits>;
using parallel_component =
    ogi::runtime_parallel_for_component<parallel_key, frame_key, traits>;

}  // namespace

extern "C" int ogi_dependency_structured_probe() noexcept {
  return scope_required->slot_count == 4 && group_required->slot_count == 8 &&
                 parallel_required->slot_count == 4 &&
                 timer_required->slot_count == 4 && deadline_frames == 5 &&
                 sizeof(scope_component) != 0 && sizeof(group_component) != 0 &&
                 sizeof(parallel_component) != 0
             ? 0
             : 1;
}
