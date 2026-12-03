#pragma once

#include <ogi/atomic.hpp>
#include <ogi/coro/channel.hpp>
#include <ogi/coro/execution_context.hpp>
#include <ogi/coro/frame_domain.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/parallel_for.hpp>
#include <ogi/coro/strand.hpp>
#include <ogi/coro/task_group.hpp>
#include <ogi/coro/task_scope.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/expected.hpp>
#include <ogi/index_sequence.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/tuple.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

inline constexpr size_t no_runtime_component = resource_detail::max_size;

enum class runtime_lifecycle_state : uint8_t {
  prepared,
  starting,
  started,
  sealed,
  stopping,
  stopped,
  start_failed,
  joined,
};

enum class runtime_prepare_stage : uint8_t {
  validate_plan,
  admit_budget,
  bind_backing,
  construct_control,
  prewarm,
  before_start,
  start_component,
  seal,
  stop,
  join,
};

enum class runtime_budget_kind : uint8_t {
  none,
  slots,
  internal_kernel_handles,
  external_kernel_admissions,
};

struct runtime_component_error {
  resource_errc resource{resource_errc::unsupported_resource};
  int system_error{};
  executor_prepare_stage executor_stage{executor_prepare_stage::validate};

  constexpr bool operator==(const runtime_component_error&) const noexcept =
      default;
};

struct runtime_error {
  resource_errc resource{resource_errc::unsupported_resource};
  int system_error{};
  runtime_prepare_stage stage{runtime_prepare_stage::validate_plan};
  runtime_budget_kind budget{runtime_budget_kind::none};
  size_t component_index{no_runtime_component};
  executor_prepare_stage executor_stage{executor_prepare_stage::validate};

  constexpr bool operator==(const runtime_error&) const noexcept = default;
};

struct runtime_resource_budget {
  size_t slots{resource_detail::max_size};
  size_t internal_kernel_handles{resource_detail::max_size};
  size_t external_kernel_admissions{resource_detail::max_size};

  [[nodiscard]] static constexpr runtime_resource_budget exact(
      const resource_requirements& requirements) noexcept {
    return {requirements.slot_count, requirements.internal_kernel_handles,
            requirements.external_kernel_admissions};
  }
};

enum class runtime_prewarm_policy : uint8_t {
  none,
  touch_selected_pages,
};

struct runtime_options {
  runtime_prewarm_policy prewarm{runtime_prewarm_policy::none};
  // Component I is selected by bit I. The runtime control block is separate
  // because it has already been touched by prepare.
  uint64_t prewarm_component_mask{};
  size_t prewarm_stride{4096};
  int (*before_start)(void*) noexcept {};
  int (*before_component_start)(void*, size_t) noexcept {};
  void* hook_context{};
};

struct runtime_snapshot {
  resource_requirements planned{};
  // Caller backing and finite admission capacities are committed in prepare;
  // component object lifetimes become active during start.
  resource_requirements actual{};
  runtime_resource_budget admitted{};
  size_t supplied_backing_bytes{};
  size_t unused_backing_bytes{};
  size_t active_components{};
  size_t prewarm_touches{};
  size_t seal_generation{};
  runtime_lifecycle_state state{runtime_lifecycle_state::prepared};
  bool caller_backed{true};
};

struct runtime_component_snapshot {
  resource_requirements planned{};
  resource_snapshot primary{};
  resource_snapshot secondary{};
  resource_snapshot tertiary{};
  bool active{};
  bool stopped{};
  bool has_primary{};
  bool has_secondary{};
  bool has_tertiary{};
};

enum class runtime_observation_epoch : uint8_t {
  live,
  final_before_component_destroy,
};

enum class runtime_observed_resource : uint8_t {
  executor_shared_queue,
  executor_local_deques,
  executor_inboxes,
  executor_destroy_fast_lanes,
  executor_destroy_waiter_lanes,
  reactor_post_queue,
  reactor_destroy_queue,
  reactor_descriptors,
  reactor_operations,
  reactor_timers,
  reactor_duplicated_descriptors,
  reactor_backend_registry,
  static_reservations,
  frame_domains,
  parallel_workspaces,
  task_scopes,
  task_groups,
  channels,
  strands,
  count,
};

inline constexpr size_t runtime_observed_resource_count =
    static_cast<size_t>(runtime_observed_resource::count);

// Reconciles a named logical resource with the capacity compiled into its
// component plan. A single resource reports its exact lifetime high-water;
// sums of independently peaking resources are explicitly conservative.
struct runtime_resource_plan_snapshot {
  size_t observations{};
  size_t planned_capacity{};
  size_t observed_capacity{};
  size_t observed_high_water{};
  size_t violations{};
  resource_bound capacity_bound{resource_bound::exact};
  resource_bound high_water_bound{resource_bound::exact};

  [[nodiscard]] constexpr bool within_plan() const noexcept {
    return violations == 0;
  }

  [[nodiscard]] constexpr size_t capacity_margin() const noexcept {
    return observed_capacity <= planned_capacity
               ? planned_capacity - observed_capacity
               : 0;
  }

  [[nodiscard]] constexpr size_t high_water_margin() const noexcept {
    return observed_high_water <= planned_capacity
               ? planned_capacity - observed_high_water
               : 0;
  }
};

struct runtime_budget_validation {
  size_t memory_checks{};
  size_t memory_violations{};
  size_t resource_checks{};
  size_t capacity_violations{};
  size_t resource_plan_checks{};
  size_t resource_plan_violations{};
  size_t component_plan_checks{};
  size_t component_plan_violations{};
  size_t exact_components{};
  size_t conservative_components{};

  [[nodiscard]] constexpr bool within_plan() const noexcept {
    return memory_violations == 0 && capacity_violations == 0 &&
           resource_plan_violations == 0 && component_plan_violations == 0;
  }
};

// Fixed-size aggregate telemetry.  Independent component peaks are summed as
// conservative upper bounds; typed component snapshots retain their exact
// per-instance peaks and frame_domain_ref additionally exposes each class.
struct runtime_observability_snapshot {
  runtime_snapshot lifecycle{};
  work_stealing_executor_snapshot executors{};
  io_reactor_snapshot reactors{};
  resource_snapshot static_reservations{};
  resource_snapshot frame_domains{};
  resource_snapshot parallel_workspaces{};
  resource_snapshot task_scopes{};
  resource_snapshot task_groups{};
  resource_snapshot channels{};
  resource_snapshot strands{};
  runtime_resource_plan_snapshot
      resource_plans[runtime_observed_resource_count]{};
  runtime_budget_validation validation{};
  size_t observed_components{};
  size_t executor_components{};
  size_t reactor_components{};
  runtime_observation_epoch epoch{runtime_observation_epoch::live};

  [[nodiscard]] constexpr runtime_resource_plan_snapshot& resource_plan(
      runtime_observed_resource resource) noexcept {
    auto const index = static_cast<size_t>(resource);
    if (index >= runtime_observed_resource_count) trap();
    return resource_plans[index];
  }

  [[nodiscard]] constexpr const runtime_resource_plan_snapshot& resource_plan(
      runtime_observed_resource resource) const noexcept {
    return const_cast<runtime_observability_snapshot*>(this)->resource_plan(
        resource);
  }
};

template <class... Keys>
struct runtime_dependencies {};

template <class... Components>
struct runtime_storage_tag {};

template <class... Components>
class runtime_plan;

template <class... Components>
class runtime;

namespace runtime_detail {

inline constexpr runtime_component_error from_executor_error(
    executor_prepare_error error) noexcept {
  return {error.resource, error.system_error, error.stage};
}

template <class Key, class... Components>
inline constexpr size_t key_count_v =
    (size_t{0} + ... +
     (is_same_v<Key, typename Components::key_type> ? size_t{1} : size_t{0}));

template <class T, class... Ts>
inline constexpr size_t type_count_v =
    (size_t{0} + ... + (is_same_v<T, Ts> ? size_t{1} : size_t{0}));

template <class Key, class... Components>
consteval size_t key_index() {
  size_t index = 0;
  size_t result = sizeof...(Components);
  ((is_same_v<Key, typename Components::key_type> ? (result = index, false)
                                                  : (++index, false)),
   ...);
  return result;
}

template <size_t I, class Head, class... Tail>
struct component_at_impl : component_at_impl<I - 1, Tail...> {};

template <class Head, class... Tail>
struct component_at_impl<0, Head, Tail...> {
  using type = Head;
};

template <size_t I, class... Components>
using component_at_t = typename component_at_impl<I, Components...>::type;

template <class... Keys>
consteval bool dependency_list_unique(runtime_dependencies<Keys...>) {
  return ((type_count_v<Keys, Keys...> == 1) && ...);
}

template <class Component, class... Components, class... Keys>
consteval bool dependencies_present(runtime_dependencies<Keys...>) {
  return ((key_count_v<Keys, Components...> == 1) && ...);
}

template <class Component, class... Components, class... Keys>
consteval bool dependencies_precede(runtime_dependencies<Keys...>) {
  constexpr auto component_index =
      key_index<typename Component::key_type, Components...>();
  return ((key_index<Keys, Components...>() < component_index) && ...);
}

template <class... Components>
consteval bool keys_unique() {
  return ((key_count_v<typename Components::key_type, Components...> == 1) &&
          ...);
}

template <class... Components>
consteval bool dependency_lists_unique() {
  return (dependency_list_unique(typename Components::dependencies{}) && ...);
}

template <class... Components>
consteval bool dependency_graph_complete() {
  return (dependencies_present<Components, Components...>(
              typename Components::dependencies{}) &&
          ...);
}

template <class... Components>
consteval bool dependency_order_topological() {
  if constexpr (!dependency_graph_complete<Components...>()) return false;
  return (dependencies_precede<Components, Components...>(
              typename Components::dependencies{}) &&
          ...);
}

template <class Component>
struct component_holder {
  using object_type = typename Component::object_type;

  alignas(object_type) byte object_bytes[sizeof(object_type)]{};
  borrowed_region<typename Component::storage_tag> region{};
  resource_requirements planned{};
  bool active{};
  uint8_t stopped{};

  [[nodiscard]] object_type* object() noexcept {
    return ogi::launder(reinterpret_cast<object_type*>(object_bytes));
  }

  [[nodiscard]] const object_type* object() const noexcept {
    return ogi::launder(reinterpret_cast<const object_type*>(object_bytes));
  }
};

template <class... Components>
class runtime_core;

template <class Core, class DependencyList>
class dependency_view;

template <class Core, class... Keys>
class dependency_view<Core, runtime_dependencies<Keys...>> {
  Core* core_{};

 public:
  explicit dependency_view(Core& core) noexcept : core_{&core} {}

  template <class Key>
  [[nodiscard]] auto& get() noexcept {
    static_assert(type_count_v<Key, Keys...> == 1,
                  "component start may access only declared dependencies");
    return core_->template get<Key>();
  }
};

template <class... Components>
[[nodiscard]] constexpr expected<resource_layout<sizeof...(Components) + 1>,
                                 resource_errc>
make_layout(const runtime_plan<Components...>& plan,
            size_t* failed_component = nullptr) noexcept;

}  // namespace runtime_detail

template <class... Components>
struct runtime_graph_validation {
  static constexpr bool unique = runtime_detail::keys_unique<Components...>();
  static constexpr bool dependencies_unique =
      unique && runtime_detail::dependency_lists_unique<Components...>();
  static constexpr bool dependencies_present =
      dependencies_unique &&
      runtime_detail::dependency_graph_complete<Components...>();
  static constexpr bool topologically_ordered =
      dependencies_present &&
      runtime_detail::dependency_order_topological<Components...>();
  static constexpr bool valid = unique && dependencies_unique &&
                                dependencies_present && topologically_ordered;
};

template <class... Components>
class runtime_plan {
  tuple<Components...> components_;
  runtime_options options_{};

 public:
  static constexpr size_t component_count = sizeof...(Components);
  using runtime_type = runtime<Components...>;
  using storage_tag = runtime_storage_tag<Components...>;

  static_assert(runtime_graph_validation<Components...>::unique,
                "runtime component keys must be unique");
  static_assert(runtime_graph_validation<Components...>::dependencies_unique,
                "runtime dependency lists must be unique");
  static_assert(runtime_graph_validation<Components...>::dependencies_present,
                "runtime dependency key is missing or duplicated");
  static_assert(
      runtime_graph_validation<Components...>::topologically_ordered,
      "runtime dependencies must precede their consumers; cycles are invalid");
  static_assert(sizeof...(Components) <= 64,
                "the runtime prewarm selection mask supports 64 components");
  static_assert((is_nothrow_constructible_v<Components, const Components&> &&
                 ...),
                "runtime component plans must be nothrow copy constructible");
  static_assert(
      (requires(const Components& component) {
        typename Components::key_type;
        typename Components::dependencies;
        typename Components::storage_tag;
        typename Components::object_type;
        {
          component.requirements()
        } -> SameAs<expected<resource_requirements, resource_errc>>;
        { component.sealed_safe() } -> SameAs<bool>;
      } && ...),
      "runtime components must implement the typed planning protocol");

  constexpr explicit runtime_plan(Components... components) noexcept
      : components_{ogi::move(components)...} {}

  constexpr runtime_plan(runtime_options options,
                         Components... components) noexcept
      : components_{ogi::move(components)...}, options_{options} {}

  template <size_t I>
  [[nodiscard]] constexpr auto& component() noexcept {
    static_assert(I < component_count);
    return ogi::get<I>(components_);
  }

  template <size_t I>
  [[nodiscard]] constexpr const auto& component() const noexcept {
    static_assert(I < component_count);
    return ogi::get<I>(components_);
  }

  template <class Key>
  [[nodiscard]] constexpr auto& component() noexcept {
    static_assert(runtime_detail::key_count_v<Key, Components...> == 1,
                  "runtime key is missing or duplicated");
    return component<runtime_detail::key_index<Key, Components...>()>();
  }

  template <class Key>
  [[nodiscard]] constexpr const auto& component() const noexcept {
    return const_cast<runtime_plan*>(this)->template component<Key>();
  }

  [[nodiscard]] constexpr runtime_options& options() noexcept {
    return options_;
  }

  [[nodiscard]] constexpr const runtime_options& options() const noexcept {
    return options_;
  }

  [[nodiscard]] constexpr expected<resource_layout<sizeof...(Components) + 1>,
                                   resource_errc>
  try_layout() const noexcept;

  [[nodiscard]] constexpr expected<void, resource_errc> validate()
      const noexcept;

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept;
};

template <class... Components>
runtime_plan(Components...) -> runtime_plan<Components...>;

template <class... Components>
runtime_plan(runtime_options, Components...) -> runtime_plan<Components...>;

namespace runtime_detail {

[[nodiscard]] inline constexpr size_t saturating_sum(size_t lhs,
                                                     size_t rhs) noexcept {
  return rhs > resource_detail::max_size - lhs ? resource_detail::max_size
                                               : lhs + rhs;
}

inline void add_resource_snapshot(resource_snapshot& total,
                                  resource_snapshot value) noexcept {
  total.current = saturating_sum(total.current, value.current);
  total.capacity = saturating_sum(total.capacity, value.capacity);
  total.high_water = saturating_sum(total.high_water, value.high_water);
  total.rejections = saturating_sum(total.rejections, value.rejections);
  total.failures = saturating_sum(total.failures, value.failures);
  total.fallbacks = saturating_sum(total.fallbacks, value.fallbacks);
  total.mappings = saturating_sum(total.mappings, value.mappings);
  total.syscalls = saturating_sum(total.syscalls, value.syscalls);
}

inline void observe_resource(
    runtime_observability_snapshot& aggregate,
    runtime_observed_resource resource, resource_snapshot& destination,
    resource_snapshot value, size_t planned_capacity,
    resource_bound capacity_bound = resource_bound::exact,
    resource_bound high_water_bound = resource_bound::exact) noexcept {
  ++aggregate.validation.resource_checks;
  if (value.current > value.capacity || value.high_water > value.capacity)
    ++aggregate.validation.capacity_violations;

  auto& plan = aggregate.resource_plan(resource);
  ++aggregate.validation.resource_plan_checks;
  ++plan.observations;
  bool violates_plan = capacity_bound == resource_bound::exact
                           ? value.capacity != planned_capacity
                           : value.capacity > planned_capacity;
  if (violates_plan) {
    ++aggregate.validation.resource_plan_violations;
    ++plan.violations;
  }
  plan.planned_capacity =
      saturating_sum(plan.planned_capacity, planned_capacity);
  plan.observed_capacity =
      saturating_sum(plan.observed_capacity, value.capacity);
  plan.observed_high_water =
      saturating_sum(plan.observed_high_water, value.high_water);
  plan.capacity_bound =
      resource_detail::compose_bound(plan.capacity_bound, capacity_bound);
  if (plan.observations > 1 ||
      high_water_bound == resource_bound::conservative_upper_bound)
    plan.high_water_bound = resource_bound::conservative_upper_bound;
  add_resource_snapshot(destination, value);
}

inline void observe_scalar_plan(runtime_observability_snapshot& aggregate,
                                bool matches) noexcept {
  ++aggregate.validation.resource_plan_checks;
  if (!matches) ++aggregate.validation.resource_plan_violations;
}

struct executor_resource_plan {
  size_t shared_queue{};
  size_t local_deques{};
  size_t inboxes{};
  size_t destroy_fast_lanes{};
  size_t destroy_waiter_lanes{};
  size_t workers{};
  size_t priorities{};
  resource_bound worker_peak_bound{resource_bound::exact};
};

inline void add_executor_metrics(
    work_stealing_executor_metrics& total,
    work_stealing_executor_metrics value) noexcept {
#define OGI_RUNTIME_ADD_EXECUTOR_METRIC(name) \
  total.name = saturating_sum(total.name, value.name)
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(accepted_posts);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(targeted_posts);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(inline_dispatches);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(executed_tasks);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(successful_steals);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(park_announcements);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(futex_waits);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(wake_requests);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(wake_syscalls);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(wake_misses);
  OGI_RUNTIME_ADD_EXECUTOR_METRIC(post_rejections);
#undef OGI_RUNTIME_ADD_EXECUTOR_METRIC
}

inline void observe_executor(runtime_observability_snapshot& aggregate,
                             work_stealing_executor_snapshot value,
                             executor_resource_plan planned) noexcept {
  auto& total = aggregate.executors;
  observe_scalar_plan(aggregate, value.workers == planned.workers &&
                                     value.priorities == planned.priorities);
  observe_resource(aggregate, runtime_observed_resource::executor_shared_queue,
                   total.shared_queue, value.shared_queue,
                   planned.shared_queue);
  observe_resource(aggregate, runtime_observed_resource::executor_local_deques,
                   total.local_deques, value.local_deques, planned.local_deques,
                   resource_bound::exact, planned.worker_peak_bound);
  observe_resource(aggregate, runtime_observed_resource::executor_inboxes,
                   total.inboxes, value.inboxes, planned.inboxes,
                   resource_bound::exact, planned.worker_peak_bound);
  observe_resource(aggregate,
                   runtime_observed_resource::executor_destroy_fast_lanes,
                   total.destroy_fast_lanes, value.destroy_fast_lanes,
                   planned.destroy_fast_lanes, resource_bound::exact,
                   planned.worker_peak_bound);
  observe_resource(aggregate,
                   runtime_observed_resource::executor_destroy_waiter_lanes,
                   total.destroy_waiter_lanes, value.destroy_waiter_lanes,
                   planned.destroy_waiter_lanes, resource_bound::exact,
                   planned.worker_peak_bound);
  add_executor_metrics(total.metrics, value.metrics);
  total.workers = saturating_sum(total.workers, value.workers);
  total.priorities = saturating_sum(total.priorities, value.priorities);
  if (aggregate.executor_components != 0 ||
      value.worker_peak_bound == resource_bound::conservative_upper_bound)
    total.worker_peak_bound = resource_bound::conservative_upper_bound;
  total.metrics_enabled = total.metrics_enabled || value.metrics_enabled;
  ++aggregate.executor_components;
}

struct reactor_resource_plan {
  size_t post_queue{};
  size_t destroy_queue{};
  size_t descriptors{};
  size_t operations{};
  size_t timers{};
  size_t duplicated_descriptors{};
  size_t backend_registry{};
  size_t event_batch{};
  size_t timer_expiry_batch{};
  bool shape_matches{};
};

inline void add_reactor_metrics(io_reactor_metrics& total,
                                io_reactor_metrics value) noexcept {
#define OGI_RUNTIME_ADD_REACTOR_METRIC(name) \
  total.name = saturating_sum(total.name, value.name)
  OGI_RUNTIME_ADD_REACTOR_METRIC(wake_requests);
  OGI_RUNTIME_ADD_REACTOR_METRIC(wake_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(wake_drain_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(backend_wait_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(registry_change_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(registry_add_records);
  OGI_RUNTIME_ADD_REACTOR_METRIC(registry_modify_records);
  OGI_RUNTIME_ADD_REACTOR_METRIC(registry_delete_records);
  OGI_RUNTIME_ADD_REACTOR_METRIC(duplicate_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(duplicate_close_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(validation_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(data_read_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(data_write_syscalls);
  OGI_RUNTIME_ADD_REACTOR_METRIC(completion_posts);
  OGI_RUNTIME_ADD_REACTOR_METRIC(registry_probes);
  OGI_RUNTIME_ADD_REACTOR_METRIC(speculative_attempts);
  OGI_RUNTIME_ADD_REACTOR_METRIC(speculative_hits);
  OGI_RUNTIME_ADD_REACTOR_METRIC(speculative_misses);
#undef OGI_RUNTIME_ADD_REACTOR_METRIC
}

inline void add_timer_metrics(timer_service_metrics& total,
                              timer_service_metrics value) noexcept {
  total.expirations = saturating_sum(total.expirations, value.expirations);
  total.cancellations =
      saturating_sum(total.cancellations, value.cancellations);
  total.shutdown_cancellations = saturating_sum(total.shutdown_cancellations,
                                                value.shutdown_cancellations);
  total.clock_failures =
      saturating_sum(total.clock_failures, value.clock_failures);
  total.expiry_batches =
      saturating_sum(total.expiry_batches, value.expiry_batches);
  if (value.maximum_expiry_batch > total.maximum_expiry_batch)
    total.maximum_expiry_batch = value.maximum_expiry_batch;
  total.backend_waits =
      saturating_sum(total.backend_waits, value.backend_waits);
  total.zero_timeout_waits =
      saturating_sum(total.zero_timeout_waits, value.zero_timeout_waits);
  total.wake_requests =
      saturating_sum(total.wake_requests, value.wake_requests);
}

inline void observe_reactor(runtime_observability_snapshot& aggregate,
                            io_reactor_snapshot value,
                            reactor_resource_plan planned) noexcept {
  auto& total = aggregate.reactors;
  observe_scalar_plan(aggregate, planned.shape_matches);
  observe_resource(aggregate, runtime_observed_resource::reactor_post_queue,
                   total.post_queue, value.post_queue, planned.post_queue);
  observe_resource(aggregate, runtime_observed_resource::reactor_destroy_queue,
                   total.destroy_queue, value.destroy_queue,
                   planned.destroy_queue);
  observe_resource(aggregate, runtime_observed_resource::reactor_descriptors,
                   total.descriptors, value.descriptors, planned.descriptors);
  observe_resource(aggregate, runtime_observed_resource::reactor_operations,
                   total.operations, value.operations, planned.operations);
  observe_resource(aggregate, runtime_observed_resource::reactor_timers,
                   total.timers, value.timers, planned.timers);
  observe_resource(aggregate,
                   runtime_observed_resource::reactor_duplicated_descriptors,
                   total.duplicated_descriptors, value.duplicated_descriptors,
                   planned.duplicated_descriptors);
  observe_resource(
      aggregate, runtime_observed_resource::reactor_backend_registry,
      total.backend_registry, value.backend_registry, planned.backend_registry);
  add_timer_metrics(total.timer_activity, value.timer_activity);
  add_reactor_metrics(total.metrics, value.metrics);
  total.metrics_enabled = total.metrics_enabled || value.metrics_enabled;
  ++aggregate.reactor_components;
}

inline void observe_component_resource(
    runtime_observability_snapshot& aggregate,
    runtime_observed_resource resource, resource_snapshot& destination,
    resource_snapshot value, size_t planned_capacity,
    resource_bound capacity_bound = resource_bound::exact,
    resource_bound high_water_bound = resource_bound::exact) noexcept {
  observe_resource(aggregate, resource, destination, value, planned_capacity,
                   capacity_bound, high_water_bound);
}

inline void debug_require_valid(
    runtime_observability_snapshot const& observation) noexcept {
#ifndef NDEBUG
  if (!observation.validation.within_plan()) trap();
#else
  (void)observation;
#endif
}

}  // namespace runtime_detail

// A typed reservation is the common extension point for later algorithm,
// task-group, timer, and I/O plans. It contributes all requirement categories
// without adding a central registry or acquiring backing itself.
template <class Key>
struct runtime_resource_storage_tag {};

template <class Key>
class runtime_resource_view {
  borrowed_region<runtime_resource_storage_tag<Key>> region_{};
  resource_requirements requirements_{};

 public:
  constexpr runtime_resource_view() noexcept = default;
  constexpr runtime_resource_view(
      borrowed_region<runtime_resource_storage_tag<Key>> region,
      resource_requirements requirements) noexcept
      : region_{region}, requirements_{requirements} {}

  [[nodiscard]] constexpr byte* data() const noexcept { return region_.data(); }
  [[nodiscard]] constexpr size_t size() const noexcept {
    return region_.size();
  }
  [[nodiscard]] constexpr size_t alignment() const noexcept {
    return region_.alignment();
  }
  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return region_.provenance();
  }
  [[nodiscard]] constexpr const resource_requirements& requirements()
      const noexcept {
    return requirements_;
  }
};

template <class Key, class Dependencies = runtime_dependencies<>>
struct runtime_resource_component {
  using key_type = Key;
  using dependencies = Dependencies;
  using storage_tag = runtime_resource_storage_tag<Key>;
  using object_type = runtime_resource_view<Key>;

  resource_requirements required{};
  bool safe_after_seal{true};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    auto valid = required.validate();
    if (!valid) return unexpected{valid.error()};
    return required;
  }

  [[nodiscard]] constexpr bool sealed_safe() const noexcept {
    return safe_after_seal;
  }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access&) const noexcept {
    return ::new (storage) object_type{region, required};
  }

  static void stop(object_type&) noexcept {}
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    auto const slots = object.requirements().slot_count;
    return {.current = slots, .capacity = slots, .high_water = slots};
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    runtime_detail::observe_scalar_plan(aggregate,
                                        object.requirements() == required);
    auto const slots = required.slot_count;
    runtime_detail::observe_component_resource(
        aggregate, runtime_observed_resource::static_reservations,
        aggregate.static_reservations,
        {.current = slots, .capacity = slots, .high_water = slots}, slots,
        required.bound);
  }
};

template <class Key, CoroTraits Traits = planned_cpu_trait,
          size_t PageShift = 14>
struct runtime_work_stealing_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<>;
  using object_type = work_stealing_executor<Traits, PageShift>;
  using storage_tag = typename object_type::storage_tag;

  size_t workers{};
  work_stealing_executor_options options{};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    return object_type::requirements(workers, options);
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access&) const noexcept {
    auto result = object_type::try_prepare(region, workers, options);
    if (!result)
      return unexpected{runtime_detail::from_executor_error(result.error())};
    return ::new (storage) object_type{ogi::move(*result)};
  }

  static void stop(object_type& object) noexcept { object.stop(); }
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    return object.snapshot().shared_queue;
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    using queue_type = queue<std::coroutine_handle<>, PageShift>;
    constexpr size_t priorities =
        Traits::priority > 1 ? static_cast<size_t>(Traits::priority) : 1;
    constexpr size_t destroy_lane_capacity = size_t{1} << 12;
    size_t local_deques{};
    size_t inboxes{};
    size_t destroy_lanes{};
    if (!resource_detail::checked_multiply(workers, priorities, local_deques) ||
        !resource_detail::checked_multiply(
            local_deques, options.local_deque_max_capacity, local_deques) ||
        !resource_detail::checked_multiply(
            workers, options.thread_inbox_capacity, inboxes) ||
        !resource_detail::checked_multiply(workers, destroy_lane_capacity,
                                           destroy_lanes))
      trap();
    runtime_detail::observe_executor(
        aggregate, object.snapshot(),
        {
            queue_type::slot_capacity_for_bytes(options.shared_queue_capacity),
            local_deques,
            inboxes,
            destroy_lanes,
            destroy_lanes,
            workers,
            priorities,
            workers == 1 && priorities == 1
                ? resource_bound::exact
                : resource_bound::conservative_upper_bound,
        });
  }
};

template <class Key>
struct runtime_io_reactor_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<>;
  using object_type = io_reactor;
  using storage_tag = typename object_type::storage_tag;

  io_reactor_options options{};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    return object_type::requirements(options);
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access&) const noexcept {
    auto result = object_type::try_prepare(region, options);
    if (!result)
      return unexpected{runtime_detail::from_executor_error(result.error())};
    return ::new (storage) object_type{ogi::move(*result)};
  }

  static void stop(object_type& object) noexcept { object.stop(); }
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    return object.descriptor_pool_snapshot();
  }
  [[nodiscard]] static resource_snapshot secondary_snapshot(
      const object_type& object) noexcept {
    return object.operation_pool_snapshot();
  }
  [[nodiscard]] static resource_snapshot tertiary_snapshot(
      const object_type& object) noexcept {
    return object.timer_snapshot();
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    using post_queue_type = queue<std::coroutine_handle<>, 14>;
    constexpr size_t destroy_queue_capacity = size_t{1} << 12;
    auto const plan = object.resource_plan();
    size_t platform_operation_records{};
    bool const platform_records_valid = resource_detail::checked_add(
        plan.start_commands, plan.duplicated_descriptors,
        platform_operation_records);
    bool const shape_matches =
        plan.event_records == options.event_batch_size &&
        plan.descriptor_states == options.descriptor_capacity &&
        plan.operation_records == options.operation_capacity &&
        plan.socket_operation_records == options.operation_capacity &&
        platform_records_valid &&
        platform_operation_records == options.operation_capacity &&
        plan.cancellation_commands == options.operation_capacity &&
        plan.backend_registry_entries == options.operation_capacity &&
        plan.completion_records == options.operation_capacity &&
        plan.timer_slots == options.timers.capacity &&
        plan.timer_heap_entries == options.timers.capacity &&
        plan.timer_expiry_batch_records == options.timers.expiry_batch_size;
    runtime_detail::observe_reactor(
        aggregate, object.snapshot(),
        {
            post_queue_type::slot_capacity_for_bytes(
                options.post_queue_capacity),
            destroy_queue_capacity,
            options.descriptor_capacity,
            options.operation_capacity,
            options.timers.capacity,
            plan.duplicated_descriptors,
            options.operation_capacity,
            options.event_batch_size,
            options.timers.expiry_batch_size,
            shape_matches,
        });
  }
};

template <class Key>
struct runtime_frame_domain_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<>;
  using object_type = frame_domain_ref;
  using storage_tag = frame_domain_storage_tag;

  frame_domain_options options{};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    return frame_domain::requirements(options);
  }

  [[nodiscard]] constexpr bool sealed_safe() const noexcept {
    if (options.oversize_policy !=
        frame_oversize_policy::caller_supplied_fallback)
      return true;
    return options.fallback.is_sealed_safe();
  }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access&) const noexcept {
    auto result = frame_domain::try_prepare(region, options);
    if (!result) return unexpected{runtime_component_error{result.error()}};
    return ::new (storage) object_type{*result};
  }

  static void stop(object_type&) noexcept {}
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    return object.snapshot();
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    size_t planned_capacity = options.fallback_frame_capacity;
    for (size_t i = 0; i < options.class_count; ++i) {
      if (!resource_detail::checked_add(planned_capacity,
                                        options.classes[i].block_count,
                                        planned_capacity))
        trap();
      auto cls = object.class_snapshot(i);
      runtime_detail::observe_scalar_plan(
          aggregate, cls && cls->class_index == i &&
                         cls->usable_bytes == options.classes[i].usable_bytes &&
                         cls->alignment == options.classes[i].alignment &&
                         cls->slots.capacity == options.classes[i].block_count);
    }
    auto const descriptor = object.descriptor();
    runtime_detail::observe_scalar_plan(
        aggregate,
        descriptor.class_count == options.class_count &&
            descriptor.reservation_capacity == options.reservation_capacity &&
            descriptor.fallback_frame_capacity ==
                options.fallback_frame_capacity &&
            descriptor.slot_count == planned_capacity &&
            descriptor.oversize_policy == options.oversize_policy &&
            descriptor.page_class_index == options.page_class_index);
    runtime_detail::observe_component_resource(
        aggregate, runtime_observed_resource::frame_domains,
        aggregate.frame_domains, object.snapshot(), planned_capacity);
  }
};

// One one-shot planned parallel_for admission: the aggregate contributes the
// exact caller-backed handle array and atomically acquires its complete fork
// frame budget from the named frame domain during startup.
template <CoroTraits Traits>
  requires(Traits::frame_provider::planned)
class runtime_parallel_for_resources {
  borrowed_region<parallel_for_workspace_tag<Traits>> workspace_{};
  frame_reservation frames_{};
  size_t maximum_forks_{};

 public:
  runtime_parallel_for_resources() noexcept = default;
  runtime_parallel_for_resources(
      borrowed_region<parallel_for_workspace_tag<Traits>> workspace,
      frame_reservation&& frames, size_t maximum_forks) noexcept
      : workspace_{workspace},
        frames_{ogi::move(frames)},
        maximum_forks_{maximum_forks} {}

  runtime_parallel_for_resources(runtime_parallel_for_resources const&) =
      delete;
  runtime_parallel_for_resources& operator=(
      runtime_parallel_for_resources const&) = delete;
  runtime_parallel_for_resources(runtime_parallel_for_resources&&) noexcept =
      default;
  runtime_parallel_for_resources& operator=(
      runtime_parallel_for_resources&&) noexcept = default;

  [[nodiscard]] auto workspace() const noexcept { return workspace_; }
  [[nodiscard]] frame_reservation_ref frames() const noexcept {
    return frames_.reference();
  }
  [[nodiscard]] size_t maximum_forks() const noexcept { return maximum_forks_; }
  [[nodiscard]] size_t remaining_frames() const noexcept {
    return frames_.remaining();
  }
  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    auto const remaining = frames_.remaining();
    if (remaining > maximum_forks_) trap();
    auto const used = maximum_forks_ - remaining;
    return {
        .current = used,
        .capacity = maximum_forks_,
        // This one-shot reservation only moves from unused to consumed, so its
        // current use is also its exact lifetime peak.
        .high_water = used,
    };
  }
};

template <class Key, class FrameDomainKey,
          CoroTraits Traits = planned_cpu_trait>
  requires(Traits::frame_provider::planned)
struct runtime_parallel_for_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<FrameDomainKey>;
  using object_type = runtime_parallel_for_resources<Traits>;
  using storage_tag = parallel_for_workspace_tag<Traits>;

  size_t maximum_forks{};
  size_t maximum_frame_bytes{};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    if (maximum_frame_bytes == 0)
      return unexpected{resource_errc::unsupported_resource};
    return parallel_for_workspace_requirements<Traits>(maximum_forks);
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access& access) const noexcept {
    auto frame_count = parallel_for_frame_count(maximum_forks);
    if (!frame_count)
      return unexpected{runtime_component_error{frame_count.error()}};
    auto frames = access.template get<FrameDomainKey>().try_reserve(
        *frame_count, maximum_frame_bytes);
    if (!frames) return unexpected{runtime_component_error{frames.error()}};
    return ::new (storage)
        object_type{region, ogi::move(*frames), maximum_forks};
  }

  static void stop(object_type&) noexcept {}
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    return object.snapshot();
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    runtime_detail::observe_component_resource(
        aggregate, runtime_observed_resource::parallel_workspaces,
        aggregate.parallel_workspaces, object.snapshot(), maximum_forks);
  }
};

// A scope is committed as a dependency-ordered runtime component. Startup
// atomically reserves its complete one-shot child-frame budget from the named
// frame domain before constructing any scope state. Runtime stop closes and
// cancels it; the explicit runtime join waits for cooperative children before
// the scope's nonblocking destructor is reached.
template <class Key, class ExecutorKey, class FrameDomainKey,
          CoroTraits Traits = planned_cpu_trait>
  requires(Traits::frame_provider::planned &&
           Traits::scheduler != scheduler_kind::inline_only)
struct runtime_task_scope_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<ExecutorKey, FrameDomainKey>;
  using object_type = task_scope<Traits>;
  using storage_tag = typename object_type::storage_tag;

  task_scope_options options{};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    if (options.maximum_frame_bytes == 0)
      return unexpected{resource_errc::unsupported_resource};
    return object_type::requirements(options.child_capacity);
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access& access) const noexcept {
    auto frame_count = task_scope_frame_count(options.child_capacity);
    if (!frame_count)
      return unexpected{runtime_component_error{frame_count.error()}};
    auto reservation = access.template get<FrameDomainKey>().try_reserve(
        *frame_count, options.maximum_frame_bytes);
    if (!reservation)
      return unexpected{runtime_component_error{reservation.error()}};
    auto prepared = object_type::try_prepare(
        region, executor_ref{access.template get<ExecutorKey>()},
        ogi::move(*reservation), options.child_capacity);
    if (!prepared) return unexpected{runtime_component_error{prepared.error()}};
    return ::new (storage) object_type{ogi::move(*prepared)};
  }

  static void stop(object_type& object) noexcept {
    (void)object.request_cancel();
  }

  static void join(object_type& object) noexcept { object.join(); }

  static void destroy(object_type& object) noexcept { object.~object_type(); }

  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    return object.snapshot();
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    runtime_detail::observe_component_resource(
        aggregate, runtime_observed_resource::task_scopes,
        aggregate.task_scopes, object.snapshot(), options.child_capacity);
  }
};

template <class T, class Key, class ExecutorKey, class FrameDomainKey,
          CoroTraits Traits = planned_cpu_trait>
  requires(!is_reference_v<T> && Traits::frame_provider::planned &&
           Traits::scheduler != scheduler_kind::inline_only)
struct runtime_task_group_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<ExecutorKey, FrameDomainKey>;
  using object_type = task_group<T, Traits>;
  using storage_tag = typename object_type::storage_tag;

  task_scope_options options{};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    if (options.maximum_frame_bytes == 0)
      return unexpected{resource_errc::unsupported_resource};
    return object_type::requirements(options.child_capacity);
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access& access) const noexcept {
    auto frame_count = task_group_frame_count(options.child_capacity);
    if (!frame_count)
      return unexpected{runtime_component_error{frame_count.error()}};
    auto reservation = access.template get<FrameDomainKey>().try_reserve(
        *frame_count, options.maximum_frame_bytes);
    if (!reservation)
      return unexpected{runtime_component_error{reservation.error()}};
    auto prepared = object_type::try_prepare(
        region, executor_ref{access.template get<ExecutorKey>()},
        ogi::move(*reservation), options.child_capacity);
    if (!prepared) return unexpected{runtime_component_error{prepared.error()}};
    return ::new (storage) object_type{ogi::move(*prepared)};
  }

  static void stop(object_type& object) noexcept {
    (void)object.request_cancel();
  }
  static void join(object_type& object) noexcept { object.join(); }
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    return object.snapshot();
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    runtime_detail::observe_component_resource(
        aggregate, runtime_observed_resource::task_groups,
        aggregate.task_groups, object.snapshot(), options.child_capacity);
  }
};

template <class T, class Key>
struct runtime_channel_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<>;
  using object_type = channel<T>;
  using storage_tag = channel_storage_tag<T>;

  channel_options options{};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    // A pre-bound executor cannot be proven to belong to this aggregate.
    // Capture mode resolves a waiter executor at suspension time and remains
    // compatible with a planned runtime-owned scheduling context.
    if (options.post_executor)
      return unexpected{resource_errc::provenance_mismatch};
    return object_type::requirements(options);
  }

  [[nodiscard]] constexpr bool sealed_safe() const noexcept {
    return !options.post_executor;
  }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access&) const noexcept {
    auto result = object_type::try_prepare(region, options);
    if (!result) return unexpected{runtime_component_error{result.error()}};
    return ::new (storage) object_type{*result};
  }

  static void stop(object_type& object) noexcept { object.close(); }
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    return object.snapshot();
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    runtime_detail::observe_component_resource(
        aggregate, runtime_observed_resource::channels, aggregate.channels,
        object.snapshot(), options.capacity);
  }
};

template <class Key, class... Services>
struct runtime_service_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<>;
  using object_type = execution_context<Services...>;
  using storage_tag = typename object_type::storage_tag;

  resource_capabilities capabilities{resource_capabilities::all()};
  // Arbitrary services can perform work the runtime cannot introspect. The
  // caller must explicitly attest that their post-seal operations obey the
  // no-backing-acquisition contract.
  bool safe_after_seal{};

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements() noexcept {
    return object_type::requirements();
  }

  [[nodiscard]] constexpr bool sealed_safe() const noexcept {
    return safe_after_seal;
  }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access&) const noexcept {
    auto result = object_type::try_prepare(region, capabilities);
    if (!result) return unexpected{runtime_component_error{result.error()}};
    return ::new (storage) object_type{*result};
  }

  static void stop(object_type& object) noexcept { object.stop(); }
  static void destroy(object_type& object) noexcept { object.~object_type(); }
};

template <class Key, class BaseKey, unsigned CapShift = 12>
struct runtime_strand_component {
  using key_type = Key;
  using dependencies = runtime_dependencies<BaseKey>;
  using object_type = strand<executor_handle, CapShift>;
  using storage_tag = typename object_type::storage_tag;

  strand_options options{};

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  requirements() const noexcept {
    return object_type::requirements(options);
  }

  [[nodiscard]] static constexpr bool sealed_safe() noexcept { return true; }

  template <class Access>
  [[nodiscard]] expected<object_type*, runtime_component_error> try_start(
      void* storage, borrowed_region<storage_tag> region,
      Access& access) const noexcept {
    auto base = access.template get<BaseKey>().share();
    auto result = object_type::try_prepare(region, ogi::move(base), options);
    if (!result)
      return unexpected{runtime_detail::from_executor_error(result.error())};
    return ::new (storage) object_type{ogi::move(*result)};
  }

  static void stop(object_type& object) noexcept { object.stop(); }
  static void destroy(object_type& object) noexcept { object.~object_type(); }
  [[nodiscard]] static resource_snapshot primary_snapshot(
      const object_type& object) noexcept {
    return object.pending_snapshot();
  }
  void observe(const object_type& object,
               runtime_observability_snapshot& aggregate) const noexcept {
    runtime_detail::observe_component_resource(
        aggregate, runtime_observed_resource::strands, aggregate.strands,
        object.pending_snapshot(), size_t{1} << CapShift);
  }
};

namespace runtime_detail {

template <class... Components>
class runtime_core {
 public:
  using plan_type = runtime_plan<Components...>;
  using storage_tag = runtime_storage_tag<Components...>;
  static constexpr size_t component_count = sizeof...(Components);
  using prepared_layout =
      prepared_resource_layout<storage_tag, component_count + 1>;

 private:
  plan_type plan_;
  tuple<component_holder<Components>...> holders_{};
  resource_requirements planned_{};
  runtime_resource_budget admitted_{};
  size_t supplied_backing_bytes_{};
  size_t unused_backing_bytes_{};
  size_t active_components_{};
  size_t prewarm_touches_{};
  size_t seal_generation_{};
  uint8_t state_{static_cast<uint8_t>(runtime_lifecycle_state::prepared)};
  runtime_observability_snapshot final_observation_{};
  uint8_t final_observation_valid_{};
  mutable size_t observation_readers_{};
  mutable spinlock lifecycle_lock_{};

  static constexpr size_t observation_closed_bit = size_t{1}
                                                   << (sizeof(size_t) * 8 - 1);
  static constexpr size_t observation_reader_mask = observation_closed_bit - 1;

  template <size_t I>
  using component_type = component_at_t<I, Components...>;

  template <size_t I>
  void bind_one(const prepared_layout& layout) noexcept {
    using tag = typename component_type<I>::storage_tag;
    auto const& raw = layout[I];
    auto typed = borrowed_region<tag>::try_make(
        raw.data(), raw.size(), raw.alignment(), raw.provenance());
    if (!typed) trap();
    auto& holder = ogi::get<I>(holders_);
    holder.region = *typed;
    auto required = plan_.template component<I>().requirements();
    if (!required) trap();
    holder.planned = *required;
  }

  template <size_t... Is>
  void bind_all(const prepared_layout& layout, index_sequence<Is...>) noexcept {
    (bind_one<Is>(layout), ...);
  }

  [[nodiscard]] runtime_lifecycle_state state_unlocked() const noexcept {
    return static_cast<runtime_lifecycle_state>(
        atomic_load(&state_, memory_order::acquire));
  }

  void set_state(runtime_lifecycle_state state) noexcept {
    atomic_store(&state_, static_cast<uint8_t>(state), memory_order::release);
  }

  [[nodiscard]] bool try_acquire_observation_reader() const noexcept {
    // One RMW gives join a total order against reader admission.  The low-bit
    // count is bounded by the number of simultaneously executing callers;
    // reaching the reserved-bit limit is an impossible platform invariant.
    auto const old = atomic_fetch_add(&observation_readers_, size_t{1},
                                      memory_order::acq_rel);
    if ((old & observation_reader_mask) == observation_reader_mask) trap();
    if ((old & observation_closed_bit) == 0) return true;
    auto const rolled_back = atomic_fetch_sub(&observation_readers_, size_t{1},
                                              memory_order::release);
    if ((rolled_back & observation_reader_mask) == 0) trap();
    return false;
  }

  void release_observation_reader() const noexcept {
    auto old = atomic_fetch_sub(&observation_readers_, size_t{1},
                                memory_order::release);
    if ((old & observation_reader_mask) == 0) trap();
  }

  void close_observation_readers() noexcept {
    auto old = atomic_fetch_or(&observation_readers_, observation_closed_bit,
                               memory_order::acq_rel);
    if ((old & observation_closed_bit) != 0) trap();
    detail::bounded_spin_until([this] noexcept {
      return (atomic_load(&observation_readers_, memory_order::acquire) &
              observation_reader_mask) == 0;
    });
  }

  [[nodiscard]] runtime_observability_snapshot final_observation()
      const noexcept {
    if (atomic_load(&final_observation_valid_, memory_order::acquire) == 0)
      trap();
    return final_observation_;
  }

  [[nodiscard]] runtime_snapshot lifecycle_snapshot_unlocked() const noexcept {
    return {
        planned_,
        planned_,
        admitted_,
        supplied_backing_bytes_,
        unused_backing_bytes_,
        atomic_load(&active_components_, memory_order::acquire),
        atomic_load(&prewarm_touches_, memory_order::acquire),
        atomic_load(&seal_generation_, memory_order::acquire),
        state_unlocked(),
        true,
    };
  }

  template <size_t I>
  void observe_one(runtime_observability_snapshot& result) const noexcept {
    auto const& holder = ogi::get<I>(holders_);
    if (!holder.active) return;
    auto const& component = plan_.template component<I>();
    ++result.observed_components;
    ++result.validation.component_plan_checks;
    bool component_valid = true;
    auto required = component.requirements();
    if (!required || *required != holder.planned ||
        holder.region.size() != holder.planned.backing_bytes ||
        holder.region.alignment() < holder.planned.alignment) {
      component_valid = false;
    }
    auto const resource_violations_before =
        result.validation.resource_plan_violations;
    // Component observation is an in-band, bounded read during both live and
    // final collection. Extension hooks must not block, allocate, mutate
    // admission state, or re-enter any snapshot API on this same runtime.
    // Re-entry would recursively invoke the hook during a live read and cannot
    // complete after join has closed the reader gate.
    if constexpr (requires { component.observe(*holder.object(), result); }) {
      component.observe(*holder.object(), result);
    } else if constexpr (requires {
                           component.primary_snapshot(*holder.object());
                         }) {
      auto primary = component.primary_snapshot(*holder.object());
      ++result.validation.resource_checks;
      if (primary.current > primary.capacity ||
          primary.high_water > primary.capacity)
        ++result.validation.capacity_violations;
      ++result.validation.resource_plan_checks;
      bool const mismatch = holder.planned.bound == resource_bound::exact
                                ? primary.capacity != holder.planned.slot_count
                                : primary.capacity > holder.planned.slot_count;
      if (mismatch) ++result.validation.resource_plan_violations;
    }
    if (result.validation.resource_plan_violations !=
        resource_violations_before)
      component_valid = false;
    if (!component_valid)
      ++result.validation.component_plan_violations;
    else if (holder.planned.bound == resource_bound::exact)
      ++result.validation.exact_components;
    else
      ++result.validation.conservative_components;
  }

  template <size_t... Is>
  [[nodiscard]] runtime_observability_snapshot collect_observation_unlocked(
      runtime_observation_epoch epoch, index_sequence<Is...>) const noexcept {
    runtime_observability_snapshot result{};
    result.lifecycle = lifecycle_snapshot_unlocked();
    result.epoch = epoch;
    result.validation.memory_checks = 3;
    if (result.lifecycle.actual != result.lifecycle.planned)
      ++result.validation.memory_violations;
    if (result.lifecycle.supplied_backing_bytes <
        result.lifecycle.planned.backing_bytes) {
      ++result.validation.memory_violations;
    } else if (result.lifecycle.supplied_backing_bytes -
                   result.lifecycle.planned.backing_bytes !=
               result.lifecycle.unused_backing_bytes) {
      ++result.validation.memory_violations;
    }
    (observe_one<Is>(result), ...);
    return result;
  }

  [[nodiscard]] runtime_observability_snapshot collect_observation_unlocked(
      runtime_observation_epoch epoch =
          runtime_observation_epoch::live) const noexcept {
    return collect_observation_unlocked(epoch,
                                        make_index_sequence<component_count>{});
  }

  static void touch_region(byte* data, size_t bytes, size_t stride,
                           size_t& touches) noexcept {
    if (bytes == 0) return;
    auto* volatile_data = reinterpret_cast<volatile uint8_t*>(data);
    for (size_t offset = 0; offset < bytes; offset += stride) {
      auto value = volatile_data[offset];
      volatile_data[offset] = value;
      ++touches;
    }
    if ((bytes - 1) % stride != 0) {
      auto value = volatile_data[bytes - 1];
      volatile_data[bytes - 1] = value;
      ++touches;
    }
  }

  template <size_t... Is>
  [[nodiscard]] expected<void, runtime_error> prewarm_selected(
      index_sequence<Is...>) noexcept {
    auto const& options = plan_.options();
    if (options.prewarm == runtime_prewarm_policy::none) return {};
    if (options.prewarm != runtime_prewarm_policy::touch_selected_pages ||
        options.prewarm_stride == 0) {
      return unexpected{runtime_error{
          .resource = resource_errc::policy_mismatch,
          .stage = runtime_prepare_stage::prewarm,
      }};
    }
    size_t touches{};
    ((options.prewarm_component_mask & (uint64_t{1} << Is)
          ? (touch_region(ogi::get<Is>(holders_).region.data(),
                          ogi::get<Is>(holders_).region.size(),
                          options.prewarm_stride, touches),
             void())
          : void()),
     ...);
    atomic_store(&prewarm_touches_, touches, memory_order::release);
    return {};
  }

  template <size_t I>
  [[nodiscard]] expected<void, runtime_error> start_one() noexcept {
    using access_type =
        dependency_view<runtime_core, typename component_type<I>::dependencies>;
    auto& component = plan_.template component<I>();
    auto& holder = ogi::get<I>(holders_);
    access_type access{*this};
    static_assert(
        noexcept(component.try_start(static_cast<void*>(holder.object_bytes),
                                     holder.region, access)),
        "runtime component start must be noexcept");
    static_assert(noexcept(component.stop(*holder.object())),
                  "runtime component stop must be noexcept");
    static_assert(noexcept(component.destroy(*holder.object())),
                  "runtime component destruction must be noexcept");
    auto const& options = plan_.options();
    if (options.before_component_start) {
      auto system_error =
          options.before_component_start(options.hook_context, I);
      if (system_error != 0) {
        return unexpected{runtime_error{
            .resource = resource_errc::injected_failure,
            .system_error = system_error,
            .stage = runtime_prepare_stage::start_component,
            .component_index = I,
        }};
      }
    }
    auto started = component.try_start(static_cast<void*>(holder.object_bytes),
                                       holder.region, access);
    if (!started) {
      auto const& error = started.error();
      return unexpected{runtime_error{
          .resource = error.resource,
          .system_error = error.system_error,
          .stage = runtime_prepare_stage::start_component,
          .component_index = I,
          .executor_stage = error.executor_stage,
      }};
    }
    if (*started != holder.object()) trap();
    holder.active = true;
    atomic_store(&holder.stopped, uint8_t{0}, memory_order::relaxed);
    atomic_fetch_add(&active_components_, size_t{1}, memory_order::release);
    return {};
  }

  template <size_t... Is>
  [[nodiscard]] expected<void, runtime_error> start_all(
      index_sequence<Is...>) noexcept {
    expected<void, runtime_error> result{};
    bool keep_starting = true;
    (
        [&] {
          if (!keep_starting) return;
          auto one = start_one<Is>();
          if (!one) {
            result = unexpected{one.error()};
            keep_starting = false;
          }
        }(),
        ...);
    return result;
  }

  template <size_t I>
  void stop_one() noexcept {
    auto& holder = ogi::get<I>(holders_);
    if (!holder.active ||
        atomic_load(&holder.stopped, memory_order::acquire) != 0)
      return;
    plan_.template component<I>().stop(*holder.object());
    atomic_store(&holder.stopped, uint8_t{1}, memory_order::release);
  }

  template <size_t I>
  void destroy_one() noexcept {
    auto& holder = ogi::get<I>(holders_);
    if (!holder.active) return;
    if (atomic_load(&holder.stopped, memory_order::acquire) == 0) stop_one<I>();
    plan_.template component<I>().destroy(*holder.object());
    holder.active = false;
    auto old =
        atomic_fetch_sub(&active_components_, size_t{1}, memory_order::release);
    if (old == 0) trap();
  }

  template <size_t I>
  void join_one() noexcept {
    auto& holder = ogi::get<I>(holders_);
    if (!holder.active) return;
    auto& component = plan_.template component<I>();
    if constexpr (requires { component.join(*holder.object()); }) {
      static_assert(noexcept(component.join(*holder.object())),
                    "runtime component join must be noexcept");
      component.join(*holder.object());
    }
  }

  template <size_t... Is>
  void stop_all_reverse(index_sequence<Is...>) noexcept {
    (stop_one<component_count - size_t{1} - Is>(), ...);
  }

  template <size_t... Is>
  void destroy_all_reverse(index_sequence<Is...>) noexcept {
    (destroy_one<component_count - size_t{1} - Is>(), ...);
  }

  template <size_t... Is>
  void join_all_reverse(index_sequence<Is...>) noexcept {
    (join_one<component_count - size_t{1} - Is>(), ...);
  }

  void rollback_start() noexcept {
    if constexpr (component_count != 0) {
      stop_all_reverse(make_index_sequence<component_count>{});
      destroy_all_reverse(make_index_sequence<component_count>{});
    }
  }

  void stop_locked() noexcept {
    auto state = state_unlocked();
    if (state == runtime_lifecycle_state::stopped ||
        state == runtime_lifecycle_state::joined ||
        state == runtime_lifecycle_state::start_failed)
      return;
    if (state == runtime_lifecycle_state::prepared) {
      set_state(runtime_lifecycle_state::stopped);
      return;
    }
    if (state != runtime_lifecycle_state::started &&
        state != runtime_lifecycle_state::sealed)
      trap();
    set_state(runtime_lifecycle_state::stopping);
    if constexpr (component_count != 0)
      stop_all_reverse(make_index_sequence<component_count>{});
    set_state(runtime_lifecycle_state::stopped);
  }

 public:
  runtime_core(const plan_type& plan, const prepared_layout& layout,
               resource_requirements planned, runtime_resource_budget admitted,
               size_t supplied_backing_bytes) noexcept
      : plan_{plan},
        planned_{planned},
        admitted_{admitted},
        supplied_backing_bytes_{supplied_backing_bytes},
        unused_backing_bytes_{layout.unused_bytes()} {
    if constexpr (component_count != 0)
      bind_all(layout, make_index_sequence<component_count>{});
  }

  runtime_core(const runtime_core&) = delete;
  runtime_core& operator=(const runtime_core&) = delete;

  ~runtime_core() noexcept {
    lifecycle_lock_.lock();
    if (state_unlocked() != runtime_lifecycle_state::joined) trap();
    if (atomic_load(&active_components_, memory_order::acquire) != 0) trap();
    lifecycle_lock_.unlock();
  }

  template <class Key>
  [[nodiscard]] auto& get() noexcept {
    constexpr auto index = key_index<Key, Components...>();
    static_assert(index < component_count,
                  "runtime key is missing or duplicated");
    auto& holder = ogi::get<index>(holders_);
    if (!holder.active) trap();
    return *holder.object();
  }

  template <class Key>
  [[nodiscard]] const auto& get() const noexcept {
    return const_cast<runtime_core*>(this)->template get<Key>();
  }

  [[nodiscard]] expected<void, runtime_error> start() noexcept {
    lifecycle_lock_.lock();
    auto state = state_unlocked();
    if (state == runtime_lifecycle_state::started ||
        state == runtime_lifecycle_state::sealed) {
      lifecycle_lock_.unlock();
      return {};
    }
    if (state != runtime_lifecycle_state::prepared) {
      lifecycle_lock_.unlock();
      return unexpected{runtime_error{
          .resource = resource_errc::policy_mismatch,
          .stage = runtime_prepare_stage::before_start,
      }};
    }
    set_state(runtime_lifecycle_state::starting);

    auto prewarmed = prewarm_selected(make_index_sequence<component_count>{});
    if (!prewarmed) {
      set_state(runtime_lifecycle_state::start_failed);
      lifecycle_lock_.unlock();
      return prewarmed;
    }

    auto const& options = plan_.options();
    if (options.before_start) {
      auto system_error = options.before_start(options.hook_context);
      if (system_error != 0) {
        set_state(runtime_lifecycle_state::start_failed);
        lifecycle_lock_.unlock();
        return unexpected{runtime_error{
            .resource = resource_errc::injected_failure,
            .system_error = system_error,
            .stage = runtime_prepare_stage::before_start,
        }};
      }
    }

    auto started = start_all(make_index_sequence<component_count>{});
    if (!started) {
      rollback_start();
      set_state(runtime_lifecycle_state::start_failed);
      lifecycle_lock_.unlock();
      return started;
    }
    set_state(runtime_lifecycle_state::started);
    lifecycle_lock_.unlock();
    return {};
  }

  [[nodiscard]] expected<void, runtime_error> seal() noexcept {
    lifecycle_lock_.lock();
    auto state = state_unlocked();
    if (state == runtime_lifecycle_state::sealed) {
      lifecycle_lock_.unlock();
      return {};
    }
    if (state != runtime_lifecycle_state::started) {
      lifecycle_lock_.unlock();
      return unexpected{runtime_error{
          .resource = resource_errc::policy_mismatch,
          .stage = runtime_prepare_stage::seal,
      }};
    }
    bool safe = true;
    [&]<size_t... Is>(index_sequence<Is...>) {
      ((safe = safe && plan_.template component<Is>().sealed_safe()), ...);
    }(make_index_sequence<component_count>{});
    if (!safe) {
      lifecycle_lock_.unlock();
      return unexpected{runtime_error{
          .resource = resource_errc::policy_mismatch,
          .stage = runtime_prepare_stage::seal,
      }};
    }
    auto generation = atomic_load(&seal_generation_, memory_order::relaxed) + 1;
    if (generation == 0) generation = 1;
    atomic_store(&seal_generation_, generation, memory_order::release);
    set_state(runtime_lifecycle_state::sealed);
#ifndef NDEBUG
    auto observation = collect_observation_unlocked();
    debug_require_valid(observation);
#endif
    lifecycle_lock_.unlock();
    return {};
  }

  [[nodiscard]] expected<void, runtime_error> stop() noexcept {
    lifecycle_lock_.lock();
    stop_locked();
#ifndef NDEBUG
    auto observation = collect_observation_unlocked();
    debug_require_valid(observation);
#endif
    lifecycle_lock_.unlock();
    return {};
  }

  [[nodiscard]] expected<void, runtime_error> join() noexcept {
    lifecycle_lock_.lock();
    if (state_unlocked() == runtime_lifecycle_state::joined) {
      lifecycle_lock_.unlock();
      return {};
    }
    stop_locked();
    if constexpr (component_count != 0) {
      join_all_reverse(make_index_sequence<component_count>{});
      final_observation_ = collect_observation_unlocked(
          runtime_observation_epoch::final_before_component_destroy);
      debug_require_valid(final_observation_);
      final_observation_.lifecycle.active_components = 0;
      final_observation_.lifecycle.state = runtime_lifecycle_state::joined;
      atomic_store(&final_observation_valid_, uint8_t{1},
                   memory_order::release);
      close_observation_readers();
      destroy_all_reverse(make_index_sequence<component_count>{});
    } else {
      final_observation_ = collect_observation_unlocked(
          runtime_observation_epoch::final_before_component_destroy);
      debug_require_valid(final_observation_);
      final_observation_.lifecycle.state = runtime_lifecycle_state::joined;
      atomic_store(&final_observation_valid_, uint8_t{1},
                   memory_order::release);
      close_observation_readers();
    }
    set_state(runtime_lifecycle_state::joined);
    lifecycle_lock_.unlock();
    return {};
  }

  [[nodiscard]] runtime_snapshot snapshot() const noexcept {
    return lifecycle_snapshot_unlocked();
  }

  [[nodiscard]] runtime_observability_snapshot observability_snapshot()
      const noexcept {
    if (atomic_load(&final_observation_valid_, memory_order::acquire) != 0)
      return final_observation_;

    auto const state = state_unlocked();
    if (state == runtime_lifecycle_state::started ||
        state == runtime_lifecycle_state::sealed ||
        state == runtime_lifecycle_state::stopping ||
        state == runtime_lifecycle_state::stopped) {
      if (!try_acquire_observation_reader()) return final_observation();
      auto result = collect_observation_unlocked();
      release_observation_reader();
      debug_require_valid(result);
      return result;
    }

    if (state == runtime_lifecycle_state::joined) return final_observation();

    // Prepared, starting, and start-failed observations are lifecycle-only.
    // They never inspect a holder that start/rollback may be constructing or
    // destroying, so the read remains bounded without taking lifecycle_lock_.
    runtime_observability_snapshot result{};
    result.lifecycle = lifecycle_snapshot_unlocked();
    result.lifecycle.state = state;
    if (state != runtime_lifecycle_state::starting)
      result.lifecycle.active_components = 0;
    result.validation.memory_checks = 3;
    if (result.lifecycle.actual != result.lifecycle.planned)
      ++result.validation.memory_violations;
    if (result.lifecycle.supplied_backing_bytes <
        result.lifecycle.planned.backing_bytes) {
      ++result.validation.memory_violations;
    } else if (result.lifecycle.supplied_backing_bytes -
                   result.lifecycle.planned.backing_bytes !=
               result.lifecycle.unused_backing_bytes) {
      ++result.validation.memory_violations;
    }
    debug_require_valid(result);
    return result;
  }

  template <class Key>
  [[nodiscard]] runtime_component_snapshot component_snapshot() const noexcept {
    constexpr auto index = key_index<Key, Components...>();
    static_assert(index < component_count,
                  "runtime key is missing or duplicated");
    runtime_component_snapshot result{};
    result.planned = ogi::get<index>(holders_).planned;
    if (atomic_load(&final_observation_valid_, memory_order::acquire) != 0) {
      result.stopped = true;
      return result;
    }

    auto const state = state_unlocked();
    if (state == runtime_lifecycle_state::started ||
        state == runtime_lifecycle_state::sealed ||
        state == runtime_lifecycle_state::stopping ||
        state == runtime_lifecycle_state::stopped) {
      if (!try_acquire_observation_reader()) {
        (void)final_observation();
        result.stopped = true;
        return result;
      }
      auto const& component = plan_.template component<index>();
      auto const& holder = ogi::get<index>(holders_);
      result.active = holder.active;
      result.stopped = atomic_load(&holder.stopped, memory_order::acquire) != 0;
      if (holder.active) {
        if constexpr (requires {
                        component.primary_snapshot(*holder.object());
                      }) {
          result.primary = component.primary_snapshot(*holder.object());
          result.has_primary = true;
        }
        if constexpr (requires {
                        component.secondary_snapshot(*holder.object());
                      }) {
          result.secondary = component.secondary_snapshot(*holder.object());
          result.has_secondary = true;
        }
        if constexpr (requires {
                        component.tertiary_snapshot(*holder.object());
                      }) {
          result.tertiary = component.tertiary_snapshot(*holder.object());
          result.has_tertiary = true;
        }
      }
      release_observation_reader();
      return result;
    }

    if (state == runtime_lifecycle_state::joined) (void)final_observation();
    result.active = false;
    result.stopped = state == runtime_lifecycle_state::start_failed ||
                     state == runtime_lifecycle_state::joined;
    return result;
  }
};

template <class... Components>
[[nodiscard]] constexpr expected<resource_layout<sizeof...(Components) + 1>,
                                 resource_errc>
make_layout(const runtime_plan<Components...>& plan,
            size_t* failed_component) noexcept {
  using core_type = runtime_core<Components...>;
  resource_layout<sizeof...(Components) + 1> layout{};
  expected<void, resource_errc> status{};
  bool compose = true;
  [&]<size_t... Is>(index_sequence<Is...>) {
    (
        [&] {
          if (!compose) return;
          auto required = plan.template component<Is>().requirements();
          if (!required) {
            if (failed_component) *failed_component = Is;
            status = unexpected{required.error()};
            compose = false;
            return;
          }
          auto appended = layout.try_append_subplan(
              static_cast<uint32_t>(Is + 1), *required);
          if (!appended) {
            if (failed_component) *failed_component = Is;
            status = unexpected{appended.error()};
            compose = false;
          }
        }(),
        ...);
  }(make_index_sequence<sizeof...(Components)>{});
  if (!status) return unexpected{status.error()};

  resource_requirements control{};
  control.backing_bytes = sizeof(core_type);
  control.metadata_bytes = sizeof(core_type);
  control.object_count = sizeof...(Components) + 1;
  control.alignment = alignof(core_type);
  auto appended = layout.try_append_subplan(
      static_cast<uint32_t>(sizeof...(Components) + 1), control);
  if (!appended) return unexpected{appended.error()};
  return layout;
}

}  // namespace runtime_detail

template <class... Components>
constexpr expected<resource_layout<sizeof...(Components) + 1>, resource_errc>
runtime_plan<Components...>::try_layout() const noexcept {
  return runtime_detail::make_layout(*this);
}

template <class... Components>
constexpr expected<void, resource_errc> runtime_plan<Components...>::validate()
    const noexcept {
  auto layout = try_layout();
  if (!layout) return unexpected{layout.error()};
  return {};
}

template <class... Components>
constexpr expected<resource_requirements, resource_errc>
runtime_plan<Components...>::requirements() const noexcept {
  auto layout = try_layout();
  if (!layout) return unexpected{layout.error()};
  return layout->requirements();
}

template <class... Components>
class runtime {
 public:
  using plan_type = runtime_plan<Components...>;
  using storage_tag = runtime_storage_tag<Components...>;
  using core_type = runtime_detail::runtime_core<Components...>;
  static constexpr size_t component_count = sizeof...(Components);

 private:
  core_type* core_{};

  struct adopt_t {};
  explicit runtime(adopt_t, core_type* core) noexcept : core_{core} {}

  [[nodiscard]] static runtime_error budget_error(
      runtime_budget_kind kind) noexcept {
    auto resource = kind == runtime_budget_kind::slots
                        ? resource_errc::insufficient_slots
                        : resource_errc::capacity_exhausted;
    return {.resource = resource,
            .stage = runtime_prepare_stage::admit_budget,
            .budget = kind};
  }

 public:
  runtime() noexcept = default;
  runtime(const runtime&) = delete;
  runtime& operator=(const runtime&) = delete;

  runtime(runtime&& other) noexcept : core_{other.core_} {
    other.core_ = nullptr;
  }

  runtime& operator=(runtime&& other) noexcept {
    if (this != &other) {
      // Replacing a live aggregate must never hide a terminal wait.  The core
      // destructor accepts only the explicitly joined state and traps on an
      // outstanding-lifetime violation.
      if (core_) core_->~core_type();
      core_ = other.core_;
      other.core_ = nullptr;
    }
    return *this;
  }

  ~runtime() noexcept {
    if (!core_) return;
    // Joining is an explicit, potentially unbounded operation.  Let the core
    // enforce the joined precondition instead of waiting in ordinary RAII.
    core_->~core_type();
    core_ = nullptr;
  }

  [[nodiscard]] static expected<runtime, runtime_error> try_prepare(
      borrowed_region<storage_tag> region, const plan_type& plan,
      runtime_resource_budget budget = {}) noexcept {
    size_t failed_component = no_runtime_component;
    auto layout = runtime_detail::make_layout(plan, &failed_component);
    if (!layout) {
      return unexpected{runtime_error{
          .resource = layout.error(),
          .stage = runtime_prepare_stage::validate_plan,
          .component_index = failed_component,
      }};
    }
    auto const& required = layout->requirements();
    if (budget.slots < required.slot_count)
      return unexpected{budget_error(runtime_budget_kind::slots)};
    if (budget.internal_kernel_handles < required.internal_kernel_handles)
      return unexpected{
          budget_error(runtime_budget_kind::internal_kernel_handles)};
    if (budget.external_kernel_admissions < required.external_kernel_admissions)
      return unexpected{
          budget_error(runtime_budget_kind::external_kernel_admissions)};

    auto bound = layout->try_bind(region);
    if (!bound) {
      return unexpected{runtime_error{
          .resource = bound.error(),
          .stage = runtime_prepare_stage::bind_backing,
      }};
    }
    auto const& control = (*bound)[component_count];
    if (control.size() != sizeof(core_type) ||
        control.alignment() < alignof(core_type)) {
      return unexpected{runtime_error{
          .resource = resource_errc::invalid_region,
          .stage = runtime_prepare_stage::construct_control,
      }};
    }
    // The caller may deliberately reuse a region from a prior runtime whose
    // allocators left free storage ASan-poisoned. Preparing the new aggregate
    // is the ownership transition back to live backing, and its layout may
    // place control/component metadata where the old layout had free blocks.
    OGI_UNPOISON(region.data(), required.backing_bytes);
    auto admitted = runtime_resource_budget::exact(required);
    auto* core = ::new (static_cast<void*>(control.data()))
        core_type{plan, *bound, required, admitted, region.size()};
    return runtime{adopt_t{}, core};
  }

  [[nodiscard]] explicit operator bool() const noexcept {
    return core_ != nullptr;
  }

  [[nodiscard]] expected<void, runtime_error> start() noexcept {
    if (!core_) trap();
    return core_->start();
  }

  [[nodiscard]] expected<void, runtime_error> seal() noexcept {
    if (!core_) trap();
    return core_->seal();
  }

  [[nodiscard]] expected<void, runtime_error> stop() noexcept {
    if (!core_) trap();
    return core_->stop();
  }

  [[nodiscard]] expected<void, runtime_error> join() noexcept {
    if (!core_) trap();
    return core_->join();
  }

  template <class Key>
  [[nodiscard]] auto& get() noexcept {
    if (!core_) trap();
    return core_->template get<Key>();
  }

  template <class Key>
  [[nodiscard]] const auto& get() const noexcept {
    if (!core_) trap();
    return core_->template get<Key>();
  }

  [[nodiscard]] runtime_snapshot snapshot() const noexcept {
    if (!core_) trap();
    return core_->snapshot();
  }

  [[nodiscard]] runtime_observability_snapshot observability_snapshot()
      const noexcept {
    if (!core_) trap();
    return core_->observability_snapshot();
  }

  template <class Key>
  [[nodiscard]] runtime_component_snapshot component_snapshot() const noexcept {
    if (!core_) trap();
    return core_->template component_snapshot<Key>();
  }
};

}  // namespace ogi
