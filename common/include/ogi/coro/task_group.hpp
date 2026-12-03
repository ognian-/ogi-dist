#pragma once

#include <coroutine>
#include <new>

#include <ogi/atomic.hpp>
#include <ogi/coro/task_scope.hpp>
#include <ogi/expected.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

template <class T, CoroTraits Traits>
struct task_group_storage_tag {};

enum class task_group_errc : uint8_t {
  invalid_index,
  not_ready,
  child_failed,
  result_already_taken,
};

struct task_group_error {
  task_group_errc code{task_group_errc::not_ready};
  resource_errc resource{resource_errc::none};
  size_t index{};

  constexpr bool operator==(task_group_error const&) const noexcept = default;
};

namespace task_group_detail {

enum class slot_state : uint8_t {
  empty,
  claimed,
  ready,
  failed,
  consumed,
};

inline uint8_t state_value(slot_state state) noexcept {
  return static_cast<uint8_t>(state);
}

template <class T>
struct slot {
  union {
    T value;
  };
  resource_errc failure{resource_errc::none};
  uint8_t state{state_value(slot_state::empty)};

  slot() noexcept {}
  slot(slot const&) = delete;
  slot& operator=(slot const&) = delete;

  ~slot() noexcept {
    if (atomic_load(&state, memory_order::acquire) ==
        state_value(slot_state::ready))
      value.~T();
  }
};

template <>
struct slot<void> {
  resource_errc failure{resource_errc::none};
  uint8_t state{state_value(slot_state::empty)};
};

template <class T>
struct failure_guard {
  slot<T>* target;

  ~failure_guard() noexcept {
    if (atomic_load(&target->state, memory_order::acquire) ==
        state_value(slot_state::claimed)) {
      target->failure = resource_errc::base_rejected;
      atomic_store(&target->state, state_value(slot_state::failed),
                   memory_order::release);
    }
  }
};

template <class T>
struct claim_guard {
  slot<T>* target;
  bool armed{true};

  explicit claim_guard(slot<T>& claimed) noexcept : target{&claimed} {}

  claim_guard(claim_guard const&) = delete;
  claim_guard& operator=(claim_guard const&) = delete;

  ~claim_guard() noexcept {
    if (!armed) return;
    target->failure = resource_errc::none;
    uint8_t expected = state_value(slot_state::claimed);
    (void)atomic_compare_exchange_strong(
        &target->state, &expected, state_value(slot_state::empty),
        memory_order::release, memory_order::acquire);
  }

  void release() noexcept { armed = false; }
};

template <class T, CoroTraits Traits>
task<void, Traits> result_runner(slot<T>* target, task<T, Traits> child) {
  failure_guard<T> guard{target};
  if constexpr (is_void_v<T>) {
    co_await ogi::move(child);
    atomic_store(&target->state, state_value(slot_state::ready),
                 memory_order::release);
  } else {
    T result = co_await ogi::move(child);
    ::new (&target->value) T(ogi::move(result));
    atomic_store(&target->state, state_value(slot_state::ready),
                 memory_order::release);
  }
  co_return;
}

template <class Candidate, class T, class Traits>
struct matching_result_task : false_type {};

template <class T, CoroTraits Traits>
struct matching_result_task<task<T, Traits>, T, Traits> : true_type {};

template <class Factory, class T, class Traits>
concept result_factory = CoroTraits<Traits> && requires(Factory&& factory) {
  requires matching_result_task<
      remove_cvref_t<decltype(static_cast<Factory&&>(factory)())>, T,
      Traits>::value;
};

template <class Factory, class T, class Traits>
concept indexed_result_factory =
    CoroTraits<Traits> && requires(Factory& factory, size_t index) {
      requires matching_result_task<remove_cvref_t<decltype(factory(index))>, T,
                                    Traits>::value;
    };

}  // namespace task_group_detail

[[nodiscard]] constexpr expected<size_t, resource_errc> task_group_frame_count(
    size_t child_count, bool include_calling_root = false) noexcept {
  if (child_count == 0) return unexpected{resource_errc::insufficient_slots};
  size_t result{};
  if (!resource_detail::checked_multiply(child_count, size_t{2}, result) ||
      (include_calling_root &&
       !resource_detail::checked_add(result, size_t{1}, result)))
    return unexpected{resource_errc::arithmetic_overflow};
  return result;
}

// Homogeneous runtime-count fanout. The caller supplies child records, typed
// result slots, and an atomically acquired 2*N frame reservation (one child
// task plus one result runner per position). Each lazy factory is invoked only
// after the complete reservation exists and before its child can start.
template <class T, CoroTraits Traits = planned_cpu_trait>
  requires(!is_reference_v<T> && Traits::frame_provider::planned &&
           Traits::scheduler != scheduler_kind::inline_only)
class task_group {
  using scope_type = task_scope<Traits>;
  using slot_type = task_group_detail::slot<T>;

  scope_type scope_{};
  slot_type* slots_{};
  size_t count_{};

  struct adopt_t {};
  task_group(adopt_t, scope_type&& scope, slot_type* slots,
             size_t count) noexcept
      : scope_{ogi::move(scope)}, slots_{slots}, count_{count} {}

  void reset_results() noexcept {
    if (!slots_) return;
    if (scope_.snapshot().current != 0) trap();
    for (size_t i = 0; i < count_; ++i) slots_[i].~slot_type();
    slots_ = nullptr;
    count_ = 0;
  }

 public:
  using value_type = T;
  using traits_type = Traits;
  using storage_tag = task_group_storage_tag<T, Traits>;

  task_group() noexcept = default;
  task_group(task_group const&) = delete;
  task_group& operator=(task_group const&) = delete;

  task_group(task_group&& other) noexcept
      : scope_{ogi::move(other.scope_)},
        slots_{ogi::exchange(other.slots_, nullptr)},
        count_{ogi::exchange(other.count_, size_t{})} {}

  task_group& operator=(task_group&& other) noexcept {
    if (this != &other) {
      reset_results();
      scope_ = ogi::move(other.scope_);
      slots_ = ogi::exchange(other.slots_, nullptr);
      count_ = ogi::exchange(other.count_, size_t{});
    }
    return *this;
  }

  // Never waits; the embedded scope traps if children remain outstanding.
  ~task_group() noexcept { reset_results(); }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t child_count) noexcept {
    auto scope_required = scope_type::requirements(child_count);
    if (!scope_required) return unexpected{scope_required.error()};

    size_t offset{};
    if (!resource_detail::checked_align_up(scope_required->backing_bytes,
                                           alignof(slot_type), offset))
      return unexpected{resource_errc::arithmetic_overflow};
    size_t slots_bytes{};
    if (!resource_detail::checked_multiply(sizeof(slot_type), child_count,
                                           slots_bytes) ||
        !resource_detail::checked_add(offset, slots_bytes, offset))
      return unexpected{resource_errc::arithmetic_overflow};

    auto result = *scope_required;
    auto extra_bytes = offset - scope_required->backing_bytes;
    result.backing_bytes = offset;
    if (!resource_detail::checked_add(result.metadata_bytes, extra_bytes,
                                      result.metadata_bytes) ||
        !resource_detail::checked_add(result.object_count, child_count,
                                      result.object_count) ||
        !resource_detail::checked_add(result.slot_count, child_count,
                                      result.slot_count))
      return unexpected{resource_errc::arithmetic_overflow};
    if (alignof(slot_type) > result.alignment)
      result.alignment = alignof(slot_type);
    return result;
  }

  [[nodiscard]] static expected<task_group, resource_errc> try_prepare(
      borrowed_region<storage_tag> region, executor_ref executor,
      frame_reservation&& reservation, size_t child_count) noexcept {
    auto required = requirements(child_count);
    if (!required) return unexpected{required.error()};
    auto frames = task_group_frame_count(child_count);
    if (!frames) return unexpected{frames.error()};
    if (!reservation || reservation.reserved() < *frames)
      return unexpected{resource_errc::insufficient_slots};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};

    auto scope_required = scope_type::requirements(child_count);
    if (!scope_required) trap();
    auto scope_region =
        borrowed_region<typename scope_type::storage_tag>::try_make(
            region.data(), scope_required->backing_bytes,
            scope_required->alignment, region.provenance());
    if (!scope_region) trap();
    auto scope = scope_type::try_prepare(*scope_region, ogi::move(executor),
                                         ogi::move(reservation), child_count);
    if (!scope) return unexpected{scope.error()};

    size_t slots_offset{};
    if (!resource_detail::checked_align_up(scope_required->backing_bytes,
                                           alignof(slot_type), slots_offset))
      trap();
    auto* slots = reinterpret_cast<slot_type*>(region.data() + slots_offset);
    for (size_t i = 0; i < child_count; ++i) ::new (slots + i) slot_type{};
    return task_group{adopt_t{}, ogi::move(*scope), slots, child_count};
  }

  [[nodiscard]] explicit operator bool() const noexcept {
    return slots_ != nullptr;
  }

  [[nodiscard]] size_t size() const noexcept { return count_; }

  template <class Factory>
    requires task_group_detail::result_factory<Factory, T, Traits>
  [[nodiscard]] expected<void, resource_errc> try_spawn(size_t index,
                                                        Factory&& factory) {
    if (!slots_ || index >= count_)
      return unexpected{resource_errc::invalid_region};
    auto& slot = slots_[index];
    uint8_t expected =
        task_group_detail::state_value(task_group_detail::slot_state::empty);
    if (!atomic_compare_exchange_strong(
            &slot.state, &expected,
            task_group_detail::state_value(
                task_group_detail::slot_state::claimed),
            memory_order::acq_rel, memory_order::acquire))
      return unexpected{resource_errc::policy_mismatch};
    task_group_detail::claim_guard<T> claim{slot};

    auto root_factory = [&]() -> task<void, Traits> {
      auto child = static_cast<Factory&&>(factory)();
      if (!child) return {};
      return task_group_detail::result_runner<T, Traits>(&slot,
                                                         ogi::move(child));
    };
    auto result = scope_.try_spawn_with_frame_cost(size_t{2}, root_factory);
    if (!result) return result;
    claim.release();
    return {};
  }

  void close() noexcept { scope_.close(); }

  [[nodiscard]] bool request_cancel() noexcept {
    return scope_.request_cancel();
  }

  [[nodiscard]] bool try_join() noexcept { return scope_.try_join(); }

  void join() noexcept { scope_.join(); }

  [[nodiscard]] task_scope_join_status join_until(
      ::timespec monotonic_deadline) noexcept {
    return scope_.join_until(monotonic_deadline);
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return scope_.snapshot();
  }

  [[nodiscard]] expected<T, task_group_error> take_result(
      size_t index) noexcept {
    if (!slots_ || index >= count_)
      return unexpected{task_group_error{task_group_errc::invalid_index,
                                         resource_errc::invalid_region, index}};
    auto& slot = slots_[index];
    auto state = static_cast<task_group_detail::slot_state>(
        atomic_load(&slot.state, memory_order::acquire));
    if (state == task_group_detail::slot_state::claimed ||
        state == task_group_detail::slot_state::empty)
      return unexpected{task_group_error{task_group_errc::not_ready,
                                         resource_errc::none, index}};
    if (state == task_group_detail::slot_state::failed)
      return unexpected{
          task_group_error{task_group_errc::child_failed, slot.failure, index}};
    if (state == task_group_detail::slot_state::consumed)
      return unexpected{task_group_error{task_group_errc::result_already_taken,
                                         resource_errc::none, index}};
    if (state != task_group_detail::slot_state::ready) trap();

    if constexpr (is_void_v<T>) {
      atomic_store(&slot.state,
                   task_group_detail::state_value(
                       task_group_detail::slot_state::consumed),
                   memory_order::release);
      return {};
    } else {
      T result{ogi::move(slot.value)};
      slot.value.~T();
      atomic_store(&slot.state,
                   task_group_detail::state_value(
                       task_group_detail::slot_state::consumed),
                   memory_order::release);
      return result;
    }
  }
};

// Convenience spelling for the common runtime-count when_all shape. Frame
// admission was already all-or-nothing at task_group preparation. A later
// per-child queue/factory rejection cancels already-accounted siblings and is
// returned; the caller retains the group and must still join it.
template <class T, CoroTraits Traits, class Factory>
  requires task_group_detail::indexed_result_factory<Factory, T, Traits>
[[nodiscard]] expected<void, resource_errc> try_runtime_when_all(
    task_group<T, Traits>& group, Factory&& factory) {
  struct admission_guard {
    task_group<T, Traits>* group;
    bool armed{true};

    explicit admission_guard(task_group<T, Traits>& owner) noexcept
        : group{&owner} {}

    ~admission_guard() noexcept {
      if (armed) (void)group->request_cancel();
    }

    void release() noexcept { armed = false; }
  } rollback{group};

  for (size_t i = 0; i < group.size(); ++i) {
    auto result = group.try_spawn(i, [&factory, i] { return factory(i); });
    if (!result) return result;
  }
  group.close();
  rollback.release();
  return {};
}

}  // namespace ogi
