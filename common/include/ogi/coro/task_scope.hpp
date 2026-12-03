#pragma once

#include <errno.h>
#include <new>
#include <time.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/frame_domain.hpp>
#include <ogi/coro/stop_token.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/expected.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

template <CoroTraits Traits>
struct task_scope_storage_tag {};

enum class task_scope_join_status : uint8_t {
  joined,
  deadline_reached,
  clock_failure,
};

struct task_scope_options {
  size_t child_capacity{};
  size_t maximum_frame_bytes{};
};

namespace task_scope_detail {

#ifdef OGI_TASK_SCOPE_TEST_HOOKS
// Translation-unit-only regression instrumentation; absent from production.
inline void (*completion_pause_hook)() noexcept{};
#endif

enum class record_state : uint8_t { free, preparing, active };

template <CoroTraits Traits>
struct state;

template <CoroTraits Traits>
struct record {
  state<Traits>* owner{};
  record* next{};
  record_state status{record_state::free};
};

template <CoroTraits Traits>
struct state {
  executor_ref executor;
  frame_reservation reservation;
  stop_source stop;
  resource_counters counters;
  spinlock admission_lock;
  spinlock records_lock;
  record<Traits>* records{};
  record<Traits>* free_head{};
  size_t capacity{};
  size_t successful_spawns{};
  size_t completions{};
  uint32_t completion_epoch{};
  bool closed{};

  state(executor_ref target, frame_reservation&& frames, size_t count) noexcept
      : executor{ogi::move(target)},
        reservation{ogi::move(frames)},
        counters{count},
        capacity{count} {}
};

template <class Candidate, CoroTraits Traits>
struct matching_task : false_type {};

template <class T, CoroTraits Traits>
struct matching_task<task<T, Traits>, Traits> : true_type {};

template <class Factory, class Traits>
concept scope_factory = CoroTraits<Traits> && requires(Factory&& factory) {
  requires matching_task<
      remove_cvref_t<decltype(static_cast<Factory&&>(factory)())>,
      Traits>::value;
};

inline bool valid_deadline(::timespec deadline) noexcept {
  return deadline.tv_sec >= 0 && deadline.tv_nsec >= 0 &&
         deadline.tv_nsec < 1'000'000'000L;
}

inline bool deadline_reached(::timespec now, ::timespec deadline) noexcept {
  return now.tv_sec > deadline.tv_sec ||
         (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec);
}

inline unsigned remaining_milliseconds(::timespec now,
                                       ::timespec deadline) noexcept {
  auto seconds = static_cast<uint64_t>(deadline.tv_sec - now.tv_sec);
  int64_t nanos = static_cast<int64_t>(deadline.tv_nsec) -
                  static_cast<int64_t>(now.tv_nsec);
  if (nanos < 0) {
    --seconds;
    nanos += 1'000'000'000LL;
  }
  auto const maximum = static_cast<uint64_t>(static_cast<unsigned>(-1));
  if (seconds > maximum / uint64_t{1'000})
    return static_cast<unsigned>(maximum);
  uint64_t milliseconds = seconds * uint64_t{1'000};
  milliseconds += static_cast<uint64_t>(nanos) / uint64_t{1'000'000};
  if ((nanos % int64_t{1'000'000}) != 0) ++milliseconds;
  if (milliseconds == 0) milliseconds = 1;
  return static_cast<unsigned>(milliseconds > maximum ? maximum : milliseconds);
}

}  // namespace task_scope_detail

// A one-shot, capacity-bounded nursery. The caller supplies both the stable
// child-record region and a frame reservation with at least one task frame per
// admitted child. try_spawn serializes only admission/factory construction;
// child completion and execution remain fully concurrent.
template <CoroTraits Traits = planned_cpu_trait>
  requires(Traits::frame_provider::planned &&
           Traits::scheduler != scheduler_kind::inline_only)
class task_scope {
  using state_type = task_scope_detail::state<Traits>;
  using record_type = task_scope_detail::record<Traits>;

  state_type* state_{};

  struct admission_guard {
    state_type* state;

    explicit admission_guard(state_type& owner) noexcept : state{&owner} {
      state->admission_lock.lock();
    }

    admission_guard(admission_guard const&) = delete;
    admission_guard& operator=(admission_guard const&) = delete;

    ~admission_guard() noexcept { state->admission_lock.unlock(); }
  };

  struct record_guard {
    state_type* state;
    record_type* record;

    record_guard(state_type& owner, record_type& claimed) noexcept
        : state{&owner}, record{&claimed} {}

    record_guard(record_guard const&) = delete;
    record_guard& operator=(record_guard const&) = delete;

    ~record_guard() noexcept {
      if (record) return_record(*state, *record);
    }

    void release() noexcept { record = nullptr; }
  };

  struct adopt_t {};
  explicit task_scope(adopt_t, state_type* state) noexcept : state_{state} {}

  static void complete_record(void* object) noexcept {
    auto* record = static_cast<record_type*>(object);
    auto* state = record->owner;
    if (!state) trap();

    state->records_lock.lock();
    if (record->status != task_scope_detail::record_state::active) trap();
    record->status = task_scope_detail::record_state::free;
    record->next = state->free_head;
    state->free_head = record;
    if (state->completions != resource_detail::max_size) ++state->completions;
    state->counters.release();

#ifdef OGI_TASK_SCOPE_TEST_HOOKS
    if (task_scope_detail::completion_pause_hook)
      task_scope_detail::completion_pause_hook();
#endif
    atomic_fetch_add(&state->completion_epoch, uint32_t{1},
                     memory_order::release);
    detail::futex_wake_all(&state->completion_epoch);
    // reset() acquires this lock before destroying/reusing the state. Its
    // current==0 observation alone does not cover this publication tail.
    state->records_lock.unlock();
  }

  static void return_record(state_type& state, record_type& record) noexcept {
    state.records_lock.lock();
    if (record.status == task_scope_detail::record_state::free) trap();
    record.status = task_scope_detail::record_state::free;
    record.next = state.free_head;
    state.free_head = &record;
    state.counters.release();
    atomic_fetch_add(&state.completion_epoch, uint32_t{1},
                     memory_order::release);
    detail::futex_wake_all(&state.completion_epoch);
    state.records_lock.unlock();
  }

  [[nodiscard]] bool close_and_is_empty() noexcept {
    auto& state = *state_;
    state.records_lock.lock();
    state.closed = true;
    auto empty = state.counters.snapshot().current == 0;
    state.records_lock.unlock();
    return empty;
  }

  void reset() noexcept {
    if (!state_) return;
    auto snapshot = state_->counters.snapshot();
    if (snapshot.current != 0) trap();
    state_->records_lock.lock();
    state_->closed = true;
    state_->records_lock.unlock();
    state_->~state_type();
    state_ = nullptr;
  }

 public:
  using traits_type = Traits;
  using storage_tag = task_scope_storage_tag<Traits>;

  task_scope() noexcept = default;
  task_scope(task_scope const&) = delete;
  task_scope& operator=(task_scope const&) = delete;

  task_scope(task_scope&& other) noexcept
      : state_{ogi::exchange(other.state_, nullptr)} {}

  task_scope& operator=(task_scope&& other) noexcept {
    if (this != &other) {
      reset();
      state_ = ogi::exchange(other.state_, nullptr);
    }
    return *this;
  }

  // Never joins. Outstanding children are a lifetime violation and trap.
  ~task_scope() noexcept { reset(); }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t child_capacity) noexcept {
    if (child_capacity == 0)
      return unexpected{resource_errc::insufficient_slots};

    size_t offset = sizeof(state_type);
    if (!resource_detail::checked_align_up(offset, alignof(record_type),
                                           offset))
      return unexpected{resource_errc::arithmetic_overflow};
    size_t record_bytes{};
    if (!resource_detail::checked_multiply(sizeof(record_type), child_capacity,
                                           record_bytes) ||
        !resource_detail::checked_add(offset, record_bytes, offset))
      return unexpected{resource_errc::arithmetic_overflow};

    resource_requirements result{};
    result.backing_bytes = offset;
    result.metadata_bytes = offset;
    if (!resource_detail::checked_add(child_capacity, size_t{1},
                                      result.object_count))
      return unexpected{resource_errc::arithmetic_overflow};
    result.slot_count = child_capacity;
    result.alignment = alignof(state_type) > alignof(record_type)
                           ? alignof(state_type)
                           : alignof(record_type);
    return result;
  }

  [[nodiscard]] static expected<task_scope, resource_errc> try_prepare(
      borrowed_region<storage_tag> region, executor_ref executor,
      frame_reservation&& reservation, size_t child_capacity) noexcept {
    auto required = requirements(child_capacity);
    if (!required) return unexpected{required.error()};
    if (!executor) return unexpected{resource_errc::invalid_region};
    if (!reservation || reservation.reserved() < child_capacity)
      return unexpected{resource_errc::insufficient_slots};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};

    auto* state = ::new (region.data())
        state_type{ogi::move(executor), ogi::move(reservation), child_capacity};
    size_t records_offset{};
    if (!resource_detail::checked_align_up(
            sizeof(state_type), alignof(record_type), records_offset))
      trap();
    state->records =
        reinterpret_cast<record_type*>(region.data() + records_offset);
    for (size_t i = child_capacity; i > 0; --i) {
      auto* record = ::new (state->records + (i - 1)) record_type{};
      record->owner = state;
      record->next = state->free_head;
      state->free_head = record;
    }
    return task_scope{adopt_t{}, state};
  }

  [[nodiscard]] explicit operator bool() const noexcept {
    return state_ != nullptr;
  }

  template <class Factory>
    requires task_scope_detail::scope_factory<Factory, Traits>
  [[nodiscard]] expected<void, resource_errc> try_spawn_with_frame_cost(
      size_t frame_cost, Factory&& factory) {
    if (!state_) return unexpected{resource_errc::invalid_region};
    if (frame_cost == 0) return unexpected{resource_errc::policy_mismatch};
    auto& state = *state_;
    admission_guard admission{state};

    state.records_lock.lock();
    if (state.closed || state.stop.stop_requested()) {
      state.records_lock.unlock();
      state.counters.record_rejection();
      return unexpected{resource_errc::closed};
    }
    if (!state.counters.try_acquire()) {
      state.records_lock.unlock();
      return unexpected{resource_errc::capacity_exhausted};
    }
    auto* record = state.free_head;
    if (!record) trap();
    state.free_head = record->next;
    record->next = nullptr;
    record->status = task_scope_detail::record_state::preparing;
    state.records_lock.unlock();
    record_guard claimed{state, *record};

    auto before = state.reservation.remaining();
    detail::current_owner_guard owner_guard{state.executor};
    auto created = try_invoke_frame_factory(state.reservation.reference(),
                                            static_cast<Factory&&>(factory));
    if (!created) return unexpected{created.error()};
    auto after = state.reservation.remaining();
    if (before < frame_cost || after >= before ||
        before - after != frame_cost) {
      state.counters.record_failure();
      return unexpected{resource_errc::policy_mismatch};
    }

    auto child = ogi::move(*created);
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      child.set_parent_token(state.stop.get_token());
    child.set_final_completion({record, &task_scope::complete_record});

    state.records_lock.lock();
    if (state.closed) {
      state.records_lock.unlock();
      return unexpected{resource_errc::closed};
    }
    record->status = task_scope_detail::record_state::active;
    if (state.successful_spawns != resource_detail::max_size)
      ++state.successful_spawns;
    state.records_lock.unlock();

    // Transfer both owners before posting. An accepting executor may let a
    // worker complete the child before try_post returns, so neither this
    // stack task nor the unwind guard may retain ownership across that call.
    auto handle = child.release();
    claimed.release();
    if (!state.executor.try_post(handle)) {
      handle.destroy();
      state.counters.record_rejection();
      state.records_lock.lock();
      if (state.successful_spawns == 0) trap();
      --state.successful_spawns;
      record->status = task_scope_detail::record_state::preparing;
      state.records_lock.unlock();
      return_record(state, *record);
      return unexpected{resource_errc::base_rejected};
    }
    return {};
  }

  template <class Factory>
    requires task_scope_detail::scope_factory<Factory, Traits>
  [[nodiscard]] expected<void, resource_errc> try_spawn(Factory&& factory) {
    return try_spawn_with_frame_cost(size_t{1},
                                     static_cast<Factory&&>(factory));
  }

  void close() noexcept {
    if (!state_) return;
    state_->records_lock.lock();
    state_->closed = true;
    state_->records_lock.unlock();
  }

  [[nodiscard]] bool request_cancel() noexcept {
    if (!state_) return false;
    close();
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      return state_->stop.request_stop();
    else
      return false;
  }

  [[nodiscard]] bool try_join() noexcept {
    if (!state_) return true;
    return close_and_is_empty();
  }

  // Explicit unbounded join. This is never called by the destructor.
  void join() noexcept {
    if (!state_) return;
    close();
    for (;;) {
      if (state_->counters.snapshot().current == 0) return;
      auto observed =
          atomic_load(&state_->completion_epoch, memory_order::acquire);
      if (state_->counters.snapshot().current == 0) return;
      (void)detail::wait_word_equal(&state_->completion_epoch, observed);
    }
  }

  [[nodiscard]] task_scope_join_status join_until(
      ::timespec monotonic_deadline) noexcept {
    if (!state_) return task_scope_join_status::joined;
    close();
    if (!task_scope_detail::valid_deadline(monotonic_deadline))
      return task_scope_join_status::clock_failure;

    for (;;) {
      if (state_->counters.snapshot().current == 0)
        return task_scope_join_status::joined;
      ::timespec now{};
      if (::clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        state_->counters.record_failure();
        return task_scope_join_status::clock_failure;
      }
      if (task_scope_detail::deadline_reached(now, monotonic_deadline))
        return task_scope_join_status::deadline_reached;
      auto observed =
          atomic_load(&state_->completion_epoch, memory_order::acquire);
      if (state_->counters.snapshot().current == 0)
        return task_scope_join_status::joined;
      auto wait_ms =
          task_scope_detail::remaining_milliseconds(now, monotonic_deadline);
      auto rc = detail::futex_wait_timed(&state_->completion_epoch, observed,
                                         wait_ms);
      if (rc < 0 && errno != ETIMEDOUT &&
          !detail::futex_wait_errno_is_ordinary(errno)) {
        state_->counters.record_failure();
        return task_scope_join_status::clock_failure;
      }
    }
  }

  [[nodiscard]] size_t capacity() const noexcept {
    return state_ ? state_->capacity : 0;
  }

  [[nodiscard]] size_t successful_spawns() const noexcept {
    if (!state_) return 0;
    state_->records_lock.lock();
    auto result = state_->successful_spawns;
    state_->records_lock.unlock();
    return result;
  }

  [[nodiscard]] size_t completions() const noexcept {
    if (!state_) return 0;
    state_->records_lock.lock();
    auto result = state_->completions;
    state_->records_lock.unlock();
    return result;
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return state_ ? state_->counters.snapshot() : resource_snapshot{};
  }
};

[[nodiscard]] constexpr expected<size_t, resource_errc> task_scope_frame_count(
    size_t child_capacity) noexcept {
  if (child_capacity == 0) return unexpected{resource_errc::insufficient_slots};
  return child_capacity;
}

}  // namespace ogi
