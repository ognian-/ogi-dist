#pragma once

#include <coroutine>
#include <new>

#include <ogi/coro/detail/exception_compat.hpp>
#include <ogi/atomic.hpp>
#include <ogi/coro/detail/fork_task.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/frame_domain.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/expected.hpp>
#include <ogi/interval.hpp>
#include <ogi/resource.hpp>
#include <ogi/utility.hpp>

namespace ogi {

inline constexpr size_t default_parallel_for_chunk_count = 32;
inline constexpr size_t legacy_parallel_for_chunk_count = 16;

// The compatibility surface below retains its hosted/provider-owned handle
// array. Planned callers use try_parallel_for and make both the partitioning
// choice and maximum fanout explicit.
struct parallel_for_options {
  priority_t prio = 0;
  size_t chunk_size = 0;
  size_t target_chunk_count = default_parallel_for_chunk_count;
};

enum class parallel_for_partition_policy : uint8_t {
  static_chunks,
  // Reserved so callers cannot accidentally assume that static chunks imply
  // dynamic work stealing. This implementation rejects it as unsupported.
  dynamic_work_stealing,
};

enum class parallel_for_input_policy : uint8_t {
  // The range and every referenced element remain live, stable, and
  // multipass until completion. Non-random-access reversed ranges are a
  // caller contract violation because they are not dynamically detectable.
  borrowed_multipass_forward_range,
};

enum class parallel_for_errc : uint8_t {
  none,
  invalid_range,
  invalid_options,
  unsupported_partition,
  unsupported_priority,
  insufficient_workspace,
  fork_limit_exceeded,
  insufficient_frames,
  executor_rejected,
  cancelled,
};

struct parallel_for_error {
  parallel_for_errc code{parallel_for_errc::none};
  resource_errc resource{resource_errc::none};
  size_t fork_count{};
  size_t admitted_forks{};

  constexpr bool operator==(parallel_for_error const&) const noexcept = default;
};

struct planned_parallel_for_options {
  priority_t prio = 0;
  size_t chunk_size = 0;
  size_t target_chunk_count = default_parallel_for_chunk_count;
  size_t maximum_forks = default_parallel_for_chunk_count;
  parallel_for_partition_policy partition =
      parallel_for_partition_policy::static_chunks;
  parallel_for_input_policy input =
      parallel_for_input_policy::borrowed_multipass_forward_range;
};

template <CoroTraits Traits>
struct parallel_for_workspace_tag {};

template <CoroTraits Traits>
[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
parallel_for_workspace_requirements(size_t maximum_forks) noexcept {
  if (maximum_forks == 0) return unexpected{resource_errc::insufficient_slots};
  using fork_handle =
      std::coroutine_handle<typename detail::fork_task<Traits>::promise_type>;
  size_t bytes{};
  if (!resource_detail::checked_multiply(maximum_forks, sizeof(fork_handle),
                                         bytes))
    return unexpected{resource_errc::arithmetic_overflow};
  resource_requirements result{};
  result.backing_bytes = bytes;
  result.metadata_bytes = bytes;
  result.object_count = maximum_forks;
  result.slot_count = maximum_forks;
  result.alignment = alignof(fork_handle);
  return result;
}

[[nodiscard]] constexpr expected<size_t, resource_errc>
parallel_for_frame_count(size_t maximum_forks,
                         bool include_calling_root = false) noexcept {
  if (maximum_forks == 0) return unexpected{resource_errc::insufficient_slots};
  size_t result = maximum_forks;
  if (include_calling_root &&
      !resource_detail::checked_add(result, size_t{1}, result))
    return unexpected{resource_errc::arithmetic_overflow};
  return result;
}

namespace detail {

// ── chunk_fork ──────────────────────────────────────────────────
//
// Fork coroutine that processes elements [first, last) by calling
// f(*it) on each.  No internal scheduling — the caller posts this
// fork's handle to the executor.

template <CoroTraits Traits, class It, class F>
fork_task<Traits> chunk_fork(It first, It last, F& f) {
  for (auto it = first; it != last; ++it) f(*it);
  co_return;
}

// ── parallel_for_awaitable ──────────────────────────────────────
//
// Splits [first, last) into chunks, creates a fork_task per chunk,
// posts each to the executor (with optional priority) using ordinary post()
// semantics, and waits for all to complete via done_count (N+1 pattern, same
// as when_all).  This combinator does not use wait_post()/wait_* backpressure
// behind the generic scheduling surface.
//
// Range sizing: when the iterator supports subtraction (pointers,
// integer wrappers), size is O(1).  Otherwise a single counting
// pass runs first — this is cheaper than the alternative of one
// atomic increment per fork, since the counting pass is just
// iterator increments with no memory fences.
//
// The compatibility fork-handle array uses the same trait-selected provider as
// task and fork frames, so that hosted path includes one management allocation
// in addition to its fork frames. Planned callers use the separate
// caller-workspace implementation below.

template <CoroTraits Traits, class E, class It, class F>
struct parallel_for_awaitable {
  // Legacy/non-owning target for non-opted-in executors.  If such an executor
  // exposes post(handle, priority), the priority is forwarded exactly as in the
  // pre-D16b raw-reference path; otherwise it is ignored for compatibility.
  E& exec;
  It first;
  It last;
  F func;
  priority_t prio;
  size_t chunk_size;
  size_t target_chunk_count;

  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;
  using provider = typename Traits::frame_provider;

  done_count dc_{};
  fork_handle* forks_ = nullptr;
  size_t num_forks_ = 0;
  size_t forks_bytes_ = 0;

  bool await_ready() const noexcept { return first == last; }

  std::coroutine_handle<> await_suspend(
      std::coroutine_handle<> parent) noexcept {
    // Count elements — O(1) for random-access iterators.
    size_t total;
    if constexpr (requires(It a, It b) { a - b; }) {
      total = static_cast<size_t>(last - first);
    } else {
      total = 0;
      for (auto it = first; it != last; ++it) {
        if (total == resource_detail::max_size) trap();
        ++total;
      }
    }

    // Determine chunk size and count.
    auto cs = chunk_size;
    if (cs == 0) {
      if (target_chunk_count == 0) trap();
      cs = total / target_chunk_count;
      if (total % target_chunk_count != 0) ++cs;
    }
    if (cs > total) cs = total;
    num_forks_ = total / cs + (total % cs != 0 ? size_t{1} : size_t{0});
    if (!resource_detail::checked_multiply(num_forks_, sizeof(fork_handle),
                                           forks_bytes_))
      trap();

    // Allocate fork handle array.
    forks_ = static_cast<fork_handle*>(provider::try_allocate(forks_bytes_));
    if (!forks_) trap();

    // N+1 pattern: prevents premature parent resumption if forks
    // complete synchronously during the posting loop.
    dc_.parent = parent;
    if (!resource_detail::checked_add(num_forks_, size_t{1}, dc_.count)) trap();

    // Create and post forks.
    auto it = first;
    for (size_t i = 0; i < num_forks_; ++i) {
      auto chunk_begin = it;
      size_t remaining = total - i * cs;
      size_t this_chunk = remaining < cs ? remaining : cs;
      for (size_t j = 0; j < this_chunk; ++j) ++it;

      auto cf = chunk_fork<Traits>(chunk_begin, it, func);
      if (!cf) trap();
      forks_[i] = cf.handle;
      cf.handle = {};
      forks_[i].promise().dc = &dc_;

      if constexpr (requires(E& e, fork_handle h, priority_t p) {
                      e.post(h, p);
                    }) {
        exec.post(forks_[i], prio);
      } else {
        exec.post(forks_[i]);
      }
    }

    return dc_.decrement();
  }

  void await_resume() noexcept(Traits::error_mode !=
                               error_kind::exception_capture) {
    if constexpr (Traits::error_mode == error_kind::exception_capture) {
      detail::captured_exception exception;
      for (size_t i = 0; i < num_forks_; ++i) {
        if (!exception && forks_[i].promise().exception)
          exception = forks_[i].promise().exception;
      }
      for (size_t i = 0; i < num_forks_; ++i)
        destroy_completed_fork<Traits>(forks_[i]);
      provider::deallocate(forks_, forks_bytes_);
      if (exception) detail::rethrow_captured_exception(exception);
    } else {
      for (size_t i = 0; i < num_forks_; ++i)
        destroy_completed_fork<Traits>(forks_[i]);
      provider::deallocate(forks_, forks_bytes_);
    }
  }
};

template <class Core>
concept parallel_for_priority_core =
    requires(Core& core, std::coroutine_handle<> h, priority_t prio) {
      core.post(h, prio);
    };

// Shared-handle/ref path for the common Executor API.  The executor_ref retains
// opted-in shared cores while this combinator awaiter is stored in a coroutine
// frame; legacy refs remain intentionally non-owning.  Type-erased refs/handles
// cannot expose priority lanes, so non-zero priority traps unless the typed
// shared overload installs a core-priority post thunk.
template <CoroTraits Traits, class It, class F>
struct parallel_for_ref_awaitable {
  using priority_post_fn = void (*)(void*, std::coroutine_handle<>,
                                    priority_t) noexcept;

  executor_ref exec;
  void* priority_impl;
  priority_post_fn priority_post;
  priority_t prio;
  It first;
  It last;
  F func;
  size_t chunk_size;
  size_t target_chunk_count;

  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;
  using provider = typename Traits::frame_provider;

  done_count dc_{};
  fork_handle* forks_ = nullptr;
  size_t num_forks_ = 0;
  size_t forks_bytes_ = 0;

  bool await_ready() const noexcept { return first == last; }

  std::coroutine_handle<> await_suspend(
      std::coroutine_handle<> parent) noexcept {
    if (!priority_post && prio != 0) trap();

    size_t total;
    if constexpr (requires(It a, It b) { a - b; }) {
      total = static_cast<size_t>(last - first);
    } else {
      total = 0;
      for (auto it = first; it != last; ++it) {
        if (total == resource_detail::max_size) trap();
        ++total;
      }
    }

    auto cs = chunk_size;
    if (cs == 0) {
      if (target_chunk_count == 0) trap();
      cs = total / target_chunk_count;
      if (total % target_chunk_count != 0) ++cs;
    }
    if (cs > total) cs = total;
    num_forks_ = total / cs + (total % cs != 0 ? size_t{1} : size_t{0});
    if (!resource_detail::checked_multiply(num_forks_, sizeof(fork_handle),
                                           forks_bytes_))
      trap();

    forks_ = static_cast<fork_handle*>(provider::try_allocate(forks_bytes_));
    if (!forks_) trap();

    dc_.parent = parent;
    if (!resource_detail::checked_add(num_forks_, size_t{1}, dc_.count)) trap();

    auto it = first;
    for (size_t i = 0; i < num_forks_; ++i) {
      auto chunk_begin = it;
      size_t remaining = total - i * cs;
      size_t this_chunk = remaining < cs ? remaining : cs;
      for (size_t j = 0; j < this_chunk; ++j) ++it;

      auto cf = chunk_fork<Traits>(chunk_begin, it, func);
      if (!cf) trap();
      forks_[i] = cf.handle;
      cf.handle = {};
      forks_[i].promise().dc = &dc_;
      if (priority_post)
        priority_post(priority_impl, forks_[i], prio);
      else
        exec.post(forks_[i]);
    }

    return dc_.decrement();
  }

  void await_resume() noexcept(Traits::error_mode !=
                               error_kind::exception_capture) {
    if constexpr (Traits::error_mode == error_kind::exception_capture) {
      detail::captured_exception exception;
      for (size_t i = 0; i < num_forks_; ++i) {
        if (!exception && forks_[i].promise().exception)
          exception = forks_[i].promise().exception;
      }
      for (size_t i = 0; i < num_forks_; ++i)
        destroy_completed_fork<Traits>(forks_[i]);
      provider::deallocate(forks_, forks_bytes_);
      if (exception) detail::rethrow_captured_exception(exception);
    } else {
      for (size_t i = 0; i < num_forks_; ++i)
        destroy_completed_fork<Traits>(forks_[i]);
      provider::deallocate(forks_, forks_bytes_);
    }
  }
};

// Planned static partitioning uses a caller-owned handle array and a
// pre-acquired frame reservation. Every fork frame is constructed before the
// first executor submission, so resource failure cannot start partial work.
template <CoroTraits Traits, class It, class F>
fork_task<Traits> planned_chunk_fork(It first, It last, F& f, stop_token token,
                                     size_t* cancellation_observed) {
  for (auto it = first; it != last; ++it) {
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (token.stop_requested()) {
        atomic_store(cancellation_observed, size_t{1}, memory_order::release);
        co_return;
      }
    }
    f(*it);
  }
  co_return;
}

template <CoroTraits Traits, class It, class F>
  requires(Traits::frame_provider::planned)
class planned_parallel_for_awaitable {
 public:
  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;
  using priority_try_post_fn = bool (*)(void*, std::coroutine_handle<>,
                                        priority_t) noexcept;
  using workspace_tag = parallel_for_workspace_tag<Traits>;

 private:
  executor_ref executor_;
  void* priority_impl_{};
  priority_try_post_fn priority_try_post_{};
  frame_reservation_ref frames_;
  borrowed_region<workspace_tag> workspace_;
  It first_;
  It last_;
  F func_;
  planned_parallel_for_options options_{};
  done_count done_{};
  fork_handle* forks_{};
  size_t fork_count_{};
  size_t admitted_forks_{};
  size_t cancellation_observed_{};
  parallel_for_error error_{};
  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_token, 24> parent_token_;

  [[nodiscard]] std::coroutine_handle<> fail(
      std::coroutine_handle<> parent, parallel_for_errc code,
      resource_errc resource = resource_errc::none) noexcept {
    error_ = {code, resource, fork_count_, admitted_forks_};
    return parent;
  }

  void destroy_unstarted(size_t begin, size_t end) noexcept {
    for (size_t i = begin; i < end; ++i) {
      if (forks_[i]) {
        forks_[i].destroy();
        forks_[i] = {};
      }
    }
  }

  [[nodiscard]] stop_token effective_token() const noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      return parent_token_;
    else
      return {};
  }

 public:
  planned_parallel_for_awaitable(executor_ref executor, void* priority_impl,
                                 priority_try_post_fn priority_try_post,
                                 frame_reservation_ref frames,
                                 borrowed_region<workspace_tag> workspace,
                                 It first, It last, F func,
                                 planned_parallel_for_options options) noexcept
      : executor_{ogi::move(executor)},
        priority_impl_{priority_impl},
        priority_try_post_{priority_try_post},
        frames_{frames},
        workspace_{workspace},
        first_{ogi::move(first)},
        last_{ogi::move(last)},
        func_{ogi::move(func)},
        options_{options} {}

  planned_parallel_for_awaitable(planned_parallel_for_awaitable const&) =
      delete;
  planned_parallel_for_awaitable& operator=(
      planned_parallel_for_awaitable const&) = delete;

  void set_parent_token(stop_token token) noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    parent_token_ = token;
  }

  [[nodiscard]] bool await_ready() const noexcept { return false; }

  [[nodiscard]] std::coroutine_handle<> await_suspend(
      std::coroutine_handle<> parent) noexcept {
    if (!executor_ || !frames_)
      return fail(parent, parallel_for_errc::invalid_options,
                  resource_errc::invalid_region);
    if (options_.maximum_forks == 0 ||
        (options_.chunk_size == 0 && options_.target_chunk_count == 0))
      return fail(parent, parallel_for_errc::invalid_options,
                  resource_errc::policy_mismatch);
    if (options_.partition != parallel_for_partition_policy::static_chunks)
      return fail(parent, parallel_for_errc::unsupported_partition,
                  resource_errc::unsupported_resource);
    if (options_.input !=
        parallel_for_input_policy::borrowed_multipass_forward_range)
      return fail(parent, parallel_for_errc::invalid_options,
                  resource_errc::policy_mismatch);
    if (options_.prio != 0 && !priority_try_post_)
      return fail(parent, parallel_for_errc::unsupported_priority,
                  resource_errc::unsupported_resource);

    auto required =
        parallel_for_workspace_requirements<Traits>(options_.maximum_forks);
    if (!required)
      return fail(parent, parallel_for_errc::invalid_options, required.error());
    if (workspace_.size() < required->backing_bytes)
      return fail(parent, parallel_for_errc::insufficient_workspace,
                  resource_errc::insufficient_bytes);
    auto const workspace_address =
        reinterpret_cast<uintptr_t>(workspace_.data());
    if (workspace_.alignment() < required->alignment ||
        (workspace_address & (required->alignment - 1)) != 0)
      return fail(parent, parallel_for_errc::insufficient_workspace,
                  resource_errc::invalid_alignment);

    size_t total{};
    if constexpr (requires(It a, It b) { a - b; }) {
      auto distance = last_ - first_;
      using distance_type = remove_cv_t<decltype(distance)>;
      if constexpr (is_signed_v<distance_type>) {
        if (distance < 0)
          return fail(parent, parallel_for_errc::invalid_range,
                      resource_errc::invalid_region);
      }
      total = static_cast<size_t>(distance);
      if constexpr (is_integral_v<distance_type>) {
        if (static_cast<distance_type>(total) != distance)
          return fail(parent, parallel_for_errc::invalid_range,
                      resource_errc::arithmetic_overflow);
      }
    } else {
      for (auto it = first_; it != last_; ++it) {
        if (total == resource_detail::max_size)
          return fail(parent, parallel_for_errc::invalid_range,
                      resource_errc::arithmetic_overflow);
        ++total;
      }
    }

    if (total == 0) return parent;

    size_t chunk_size = options_.chunk_size;
    if (chunk_size == 0) {
      chunk_size = total / options_.target_chunk_count;
      if (total % options_.target_chunk_count != 0) ++chunk_size;
    }
    if (chunk_size > total) chunk_size = total;
    fork_count_ = total / chunk_size;
    if (total % chunk_size != 0) ++fork_count_;
    if (fork_count_ > options_.maximum_forks)
      return fail(parent, parallel_for_errc::fork_limit_exceeded,
                  resource_errc::capacity_exhausted);
    if (frames_.remaining() < fork_count_)
      return fail(parent, parallel_for_errc::insufficient_frames,
                  resource_errc::insufficient_slots);
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (parent_token_.stop_requested())
        return fail(parent, parallel_for_errc::cancelled);
    }

    forks_ = reinterpret_cast<fork_handle*>(workspace_.data());
    auto it = first_;
    size_t remaining = total;
    size_t created{};
    {
      current_owner_guard owner_guard{executor_};
      scoped_frame_reservation frame_guard{frames_};
      for (; created < fork_count_; ++created) {
        auto chunk_begin = it;
        auto this_chunk = remaining < chunk_size ? remaining : chunk_size;
        for (size_t j = 0; j < this_chunk; ++j) ++it;
        remaining -= this_chunk;

        auto fork = planned_chunk_fork<Traits>(
            chunk_begin, it, func_, effective_token(), &cancellation_observed_);
        if (!fork) {
          auto const resource = frame_guard.failed()
                                    ? frame_guard.error()
                                    : resource_errc::capacity_exhausted;
          destroy_unstarted(0, created);
          fork_count_ = created;
          return fail(parent, parallel_for_errc::insufficient_frames, resource);
        }
        forks_[created] = fork.handle;
        fork.handle = {};
        forks_[created].promise().dc = &done_;
      }
    }

    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (parent_token_.stop_requested()) {
        destroy_unstarted(0, fork_count_);
        return fail(parent, parallel_for_errc::cancelled);
      }
    }

    done_.parent = parent;
    if (!resource_detail::checked_add(fork_count_, size_t{1}, done_.count)) {
      destroy_unstarted(0, fork_count_);
      return fail(parent, parallel_for_errc::invalid_options,
                  resource_errc::arithmetic_overflow);
    }

    for (size_t i = 0; i < fork_count_; ++i) {
      bool accepted =
          priority_try_post_
              ? priority_try_post_(priority_impl_, forks_[i], options_.prio)
              : executor_.try_post(forks_[i]);
      if (accepted) {
        ++admitted_forks_;
        continue;
      }

      error_ = {parallel_for_errc::executor_rejected,
                resource_errc::base_rejected, fork_count_, admitted_forks_};
      for (size_t j = i; j < fork_count_; ++j) {
        forks_[j].destroy();
        forks_[j] = {};
        (void)done_.decrement();
      }
      break;
    }
    return done_.decrement();
  }

  [[nodiscard]] expected<void, parallel_for_error> await_resume() noexcept(
      Traits::error_mode != error_kind::exception_capture) {
    if (forks_) {
      if constexpr (Traits::error_mode == error_kind::exception_capture) {
        detail::captured_exception exception;
        for (size_t i = 0; i < fork_count_; ++i) {
          if (forks_[i] && !exception && forks_[i].promise().exception)
            exception = forks_[i].promise().exception;
        }
        for (size_t i = 0; i < fork_count_; ++i)
          destroy_completed_fork<Traits>(forks_[i]);
        forks_ = nullptr;
        if (exception) detail::rethrow_captured_exception(exception);
      } else {
        for (size_t i = 0; i < fork_count_; ++i)
          destroy_completed_fork<Traits>(forks_[i]);
        forks_ = nullptr;
      }
    }

    if (error_.code != parallel_for_errc::none) return unexpected{error_};
    if (atomic_load(&cancellation_observed_, memory_order::acquire) != 0)
      return unexpected{parallel_for_error{parallel_for_errc::cancelled,
                                           resource_errc::none, fork_count_,
                                           admitted_forks_}};
    return {};
  }
};

}  // namespace detail

// ── try_parallel_for (planned surface) ──────────────────────────

template <CoroTraits Traits = planned_cpu_trait, class Range, class F>
  requires(Traits::frame_provider::planned)
auto try_parallel_for(
    executor_ref executor, frame_reservation_ref frames,
    borrowed_region<parallel_for_workspace_tag<Traits>> workspace,
    Range&& range, F&& func, planned_parallel_for_options options) {
  using awaitable_type =
      detail::planned_parallel_for_awaitable<Traits, decltype(range.begin()),
                                             remove_reference_t<F>>;
  return awaitable_type{
      ogi::move(executor), nullptr,     nullptr,          frames, workspace,
      range.begin(),       range.end(), forward<F>(func), options};
}

template <CoroTraits Traits = planned_cpu_trait, class Range, class F>
  requires(Traits::frame_provider::planned)
auto try_parallel_for(
    executor_handle const& executor, frame_reservation_ref frames,
    borrowed_region<parallel_for_workspace_tag<Traits>> workspace,
    Range&& range, F&& func, planned_parallel_for_options options) {
  return try_parallel_for<Traits>(executor_ref{executor}, frames, workspace,
                                  forward<Range>(range), forward<F>(func),
                                  options);
}

template <CoroTraits Traits = planned_cpu_trait, Executor E, class Range,
          class F>
  requires(Traits::frame_provider::planned && SharedExecutorCore<E> &&
           !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
auto try_parallel_for(
    E& executor, frame_reservation_ref frames,
    borrowed_region<parallel_for_workspace_tag<Traits>> workspace,
    Range&& range, F&& func, planned_parallel_for_options options) {
  using awaitable_type =
      detail::planned_parallel_for_awaitable<Traits, decltype(range.begin()),
                                             remove_reference_t<F>>;
  using core_type = detail::executor_core_type_t<E>;
  typename awaitable_type::priority_try_post_fn priority_try_post{};
  void* priority_impl{};
  if constexpr (requires(core_type& core, std::coroutine_handle<> h,
                         priority_t priority) {
                  { core.try_post(h, priority) } -> SameAs<bool>;
                }) {
    priority_impl = static_cast<void*>(detail::executor_core_ptr(executor));
    priority_try_post = [](void* object, std::coroutine_handle<> handle,
                           priority_t priority) noexcept {
      return static_cast<core_type*>(object)->try_post(handle, priority);
    };
  }
  return awaitable_type{executor_ref{executor},
                        priority_impl,
                        priority_try_post,
                        frames,
                        workspace,
                        range.begin(),
                        range.end(),
                        forward<F>(func),
                        options};
}

template <CoroTraits Traits = planned_cpu_trait, Executor E, class Range,
          class F>
  requires(Traits::frame_provider::planned && !SharedExecutorCore<E> &&
           !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
auto try_parallel_for(
    E& executor, frame_reservation_ref frames,
    borrowed_region<parallel_for_workspace_tag<Traits>> workspace,
    Range&& range, F&& func, planned_parallel_for_options options) {
  using awaitable_type =
      detail::planned_parallel_for_awaitable<Traits, decltype(range.begin()),
                                             remove_reference_t<F>>;
  typename awaitable_type::priority_try_post_fn priority_try_post{};
  void* priority_impl{};
  if constexpr (requires(E& target, std::coroutine_handle<> h,
                         priority_t priority) {
                  { target.try_post(h, priority) } -> SameAs<bool>;
                }) {
    priority_impl = static_cast<void*>(&executor);
    priority_try_post = [](void* object, std::coroutine_handle<> handle,
                           priority_t priority) noexcept {
      return static_cast<E*>(object)->try_post(handle, priority);
    };
  }
  return awaitable_type{executor_ref{executor},
                        priority_impl,
                        priority_try_post,
                        frames,
                        workspace,
                        range.begin(),
                        range.end(),
                        forward<F>(func),
                        options};
}

// ── parallel_for ────────────────────────────────────────────────
//
// co_await parallel_for<Traits>(exec, range, f)
//
// Splits the range into chunks, posts one fork per chunk to the
// executor, and waits for all to complete.  Default chunk count
// is at most 32; override with explicit chunk_size or options.
//
// Priority: prio = 0 (default) is highest priority in work-stealing
// executors.  Higher values = lower priority.  Typed shared-core executors
// whose core exposes post(handle, priority) keep priority and lifetime; plain
// executor_ref/executor_handle are type-erased and reject non-zero priority.

template <CoroTraits Traits = cpu_trait, class Range, class F>
  requires(!Traits::frame_provider::planned)
auto parallel_for(executor_ref ex, Range&& range, F&& f,
                  parallel_for_options options) {
  return detail::parallel_for_ref_awaitable<Traits, decltype(range.begin()),
                                            remove_reference_t<F>>{
      ogi::move(ex),
      nullptr,
      nullptr,
      options.prio,
      range.begin(),
      range.end(),
      forward<F>(f),
      options.chunk_size,
      options.target_chunk_count};
}

template <CoroTraits Traits = cpu_trait, class Range, class F>
  requires(!Traits::frame_provider::planned)
auto parallel_for(executor_handle const& ex, Range&& range, F&& f,
                  parallel_for_options options) {
  return parallel_for<Traits>(executor_ref{ex}, forward<Range>(range),
                              forward<F>(f), options);
}

template <CoroTraits Traits = cpu_trait, Executor E, class Range, class F>
  requires(!Traits::frame_provider::planned && SharedExecutorCore<E> &&
           !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
auto parallel_for(E& ex, Range&& range, F&& f, parallel_for_options options) {
  using core_type = detail::executor_core_type_t<E>;
  using awaitable_type =
      detail::parallel_for_ref_awaitable<Traits, decltype(range.begin()),
                                         remove_reference_t<F>>;

  typename awaitable_type::priority_post_fn priority_post = nullptr;
  void* priority_impl = nullptr;
  if constexpr (detail::parallel_for_priority_core<core_type>) {
    priority_impl = static_cast<void*>(detail::executor_core_ptr(ex));
    priority_post = [](void* p, std::coroutine_handle<> h,
                       priority_t prio) noexcept {
      static_cast<core_type*>(p)->post(h, prio);
    };
  }

  return awaitable_type{
      executor_ref{ex}, priority_impl,      priority_post,
      options.prio,     range.begin(),      range.end(),
      forward<F>(f),    options.chunk_size, options.target_chunk_count};
}

template <CoroTraits Traits = cpu_trait, Executor E, class Range, class F>
  requires(!Traits::frame_provider::planned && !SharedExecutorCore<E> &&
           !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
auto parallel_for(E& ex, Range&& range, F&& f, parallel_for_options options) {
  return detail::parallel_for_awaitable<Traits, E, decltype(range.begin()),
                                        remove_reference_t<F>>{
      ex,
      range.begin(),
      range.end(),
      forward<F>(f),
      options.prio,
      options.chunk_size,
      options.target_chunk_count};
}

template <CoroTraits Traits = cpu_trait, class Range, class F>
  requires(!Traits::frame_provider::planned)
auto parallel_for(
    executor_ref ex, Range&& range, F&& f, priority_t prio = 0,
    size_t chunk_size = 0,
    size_t target_chunk_count = default_parallel_for_chunk_count) {
  parallel_for_options options{};
  options.prio = prio;
  options.chunk_size = chunk_size;
  options.target_chunk_count = target_chunk_count;
  return parallel_for<Traits>(ogi::move(ex), forward<Range>(range),
                              forward<F>(f), options);
}

template <CoroTraits Traits = cpu_trait, class Range, class F>
  requires(!Traits::frame_provider::planned)
auto parallel_for(
    executor_handle const& ex, Range&& range, F&& f, priority_t prio = 0,
    size_t chunk_size = 0,
    size_t target_chunk_count = default_parallel_for_chunk_count) {
  parallel_for_options options{};
  options.prio = prio;
  options.chunk_size = chunk_size;
  options.target_chunk_count = target_chunk_count;
  return parallel_for<Traits>(executor_ref{ex}, forward<Range>(range),
                              forward<F>(f), options);
}

template <CoroTraits Traits = cpu_trait, Executor E, class Range, class F>
  requires(!Traits::frame_provider::planned &&
           !SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
auto parallel_for(
    E& ex, Range&& range, F&& f, priority_t prio = 0, size_t chunk_size = 0,
    size_t target_chunk_count = default_parallel_for_chunk_count) {
  parallel_for_options options{};
  options.prio = prio;
  options.chunk_size = chunk_size;
  options.target_chunk_count = target_chunk_count;
  return parallel_for<Traits>(ex, forward<Range>(range), forward<F>(f),
                              options);
}

}  // namespace ogi
