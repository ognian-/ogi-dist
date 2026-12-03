#include <ogi/coro/detail/strand_queue.hpp>
#include <ogi/coro/execution_context.hpp>
#include <ogi/coro/task.hpp>

namespace {

ogi::task<int, ogi::planned_inline_trait> planned_dependency_value() {
  co_return 23;
}

inline constexpr ogi::frame_class_options dependency_frame_classes[] = {
    {512, 2, 64},
};
inline constexpr ogi::frame_domain_options dependency_frame_options{
    dependency_frame_classes, 1,  ogi::frame_oversize_policy::reject,
    ogi::no_frame_class,      {}, 2,
};
inline constexpr auto dependency_frame_requirements =
    ogi::frame_domain::requirements(dependency_frame_options);
static_assert(dependency_frame_requirements.has_value());

struct dependency_service {};
using dependency_services = ogi::execution_context<dependency_service>;
static_assert(ogi::service_graph_validation<dependency_service>::valid);

}  // namespace

extern "C" int ogi_dependency_coroutine_probe() noexcept {
  // Defining planned_dependency_value instantiates the complete strict task
  // promise/frame ABI. Running it would require a caller-provided frame domain,
  // which is outside a dependency consumer's purpose.
  auto pending = ogi::detail::strand_queue<2>::requirements();
  auto services = dependency_services::requirements();
  return pending && sizeof(planned_dependency_value()) ==
                     sizeof(ogi::task<int, ogi::planned_inline_trait>) &&
                 dependency_frame_requirements->slot_count == 2 &&
                 pending->slot_count == 4 && services &&
                 services->object_count == 1
             ? 0
             : 1;
}
