#pragma once

#include <coroutine>
#include <ogi/coro/detail/exception_compat.hpp>

#include <ogi/coro/detail/fork_task.hpp>
#include <ogi/coro/detail/result_pack.hpp>
#include <ogi/coro/detail/start_forks.hpp>
#include <ogi/tuple.hpp>

namespace ogi {

namespace detail {

// ── when_all_awaitable (non-void results) ────────────────────────
//
// Stores tasks until await_suspend, then creates fork coroutines
// pointing to result slots in this awaitable.  The N+1 counter
// pattern prevents premature parent resumption when forks complete
// synchronously during the resume loop.
//
// When cancellation is active, the parent's stop token is bridged
// to all children via set_parent_token() / await_transform.

template <CoroTraits Traits, bool Scheduled, class... Ts>
struct when_all_awaitable {
  static constexpr size_t N = sizeof...(Ts);
  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;

  tuple<task<Ts, Traits>...> tasks_;
  done_count dc_{};
  result_pack<Ts...> results_{};
  fork_handle forks_[N]{};

  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_token, 7> parent_token_;

  void set_parent_token(stop_token tok) noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    parent_token_ = tok;
  }

  bool await_ready() const noexcept { return false; }

  std::coroutine_handle<> await_suspend(
      std::coroutine_handle<> parent) noexcept {
    dc_.parent = parent;
    dc_.count = N + 1;
    create_forks<0>();
    if constexpr (Scheduled)
      return start_forks_scheduled<Traits>(forks_, dc_);
    else
      return start_forks_inline(forks_, dc_);
  }

  result_pack<Ts...> await_resume() noexcept(Traits::error_mode !=
                                             error_kind::exception_capture) {
    if constexpr (Traits::error_mode == error_kind::exception_capture) {
      detail::captured_exception exception;
      for (size_t i = 0; i < N; ++i) {
        if (!exception && forks_[i].promise().exception)
          exception = forks_[i].promise().exception;
      }
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
      if (exception) detail::rethrow_captured_exception(exception);
    } else {
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
    }
    if (!results_.all_valid()) trap();
    return ogi::move(results_);
  }

 private:
  stop_token get_parent_token() const noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      return parent_token_;
    else
      return {};
  }

  template <size_t I>
  void create_forks() noexcept {
    if constexpr (I < N) {
      auto f = value_fork<Ts...[I], Traits>(
          ogi::move(ogi::get<I>(tasks_)), results_.template slot_ptr<I>(),
          results_.template flag_ptr<I>(), get_parent_token());
      if (!f) trap();
      forks_[I] = f.handle;
      f.handle = {};
      forks_[I].promise().dc = &dc_;
      create_forks<I + 1>();
    }
  }
};

// ── when_all_void_awaitable (all void results) ───────────────────
//
// Stores tasks until await_suspend, then creates fork coroutines.
// Restructured from eager fork creation so that the parent's stop
// token (set by await_transform) is available before forks start.

template <CoroTraits Traits, bool Scheduled, class... Tasks>
struct when_all_void_awaitable {
  static constexpr size_t N = sizeof...(Tasks);
  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;

  tuple<Tasks...> tasks_;
  done_count dc_{};
  fork_handle forks_[N]{};

  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_token, 8> parent_token_;

  void set_parent_token(stop_token tok) noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    parent_token_ = tok;
  }

  bool await_ready() const noexcept { return false; }

  std::coroutine_handle<> await_suspend(
      std::coroutine_handle<> parent) noexcept {
    dc_.parent = parent;
    dc_.count = N + 1;
    create_forks<0>();
    if constexpr (Scheduled)
      return start_forks_scheduled<Traits>(forks_, dc_);
    else
      return start_forks_inline(forks_, dc_);
  }

  void await_resume() noexcept(Traits::error_mode !=
                               error_kind::exception_capture) {
    if constexpr (Traits::error_mode == error_kind::exception_capture) {
      detail::captured_exception exception;
      for (size_t i = 0; i < N; ++i) {
        if (!exception && forks_[i].promise().exception)
          exception = forks_[i].promise().exception;
      }
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
      if (exception) detail::rethrow_captured_exception(exception);
    } else {
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
    }
  }

 private:
  stop_token get_parent_token() const noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      return parent_token_;
    else
      return {};
  }

  template <size_t I>
  void create_forks() noexcept {
    if constexpr (I < N) {
      auto f =
          void_fork<Traits>(ogi::move(ogi::get<I>(tasks_)), get_parent_token());
      if (!f) trap();
      forks_[I] = f.handle;
      f.handle = {};
      forks_[I].promise().dc = &dc_;
      create_forks<I + 1>();
    }
  }
};

}  // namespace detail

// ── when_all (non-void) ──────────────────────────────────────────
//
// co_await when_all<Traits>(task_a, task_b, task_c)
//
// Returns a result_pack supporting structured bindings:
//   auto [a, b, c] = co_await when_all<Traits>(...);
//
// Error handling is trait-gated via fork_task::unhandled_exception.

template <CoroTraits Traits, class... Tasks>
  requires(sizeof...(Tasks) > 0 && ((!is_void_v<task_result_t<Tasks>>) && ...))
auto when_all_inline(Tasks... tasks) {
  return detail::when_all_awaitable<Traits, false, task_result_t<Tasks>...>{
      {ogi::move(tasks)...}, {}, {}, {}, {}};
}

// ── when_all (all void) ──────────────────────────────────────────

template <CoroTraits Traits, class... Tasks>
  requires(sizeof...(Tasks) > 0 && ((is_void_v<task_result_t<Tasks>>) && ...))
auto when_all_inline(Tasks... tasks) {
  return detail::when_all_void_awaitable<Traits, false, Tasks...>{
      {ogi::move(tasks)...}, {}, {}, {}};
}

template <CoroTraits Traits, class... Tasks>
  requires(Traits::scheduler != scheduler_kind::inline_only &&
           sizeof...(Tasks) > 0 && ((!is_void_v<task_result_t<Tasks>>) && ...))
auto when_all_scheduled(Tasks... tasks) {
  return detail::when_all_awaitable<Traits, true, task_result_t<Tasks>...>{
      {ogi::move(tasks)...}, {}, {}, {}, {}};
}

template <CoroTraits Traits, class... Tasks>
  requires(Traits::scheduler != scheduler_kind::inline_only &&
           sizeof...(Tasks) > 0 && ((is_void_v<task_result_t<Tasks>>) && ...))
auto when_all_scheduled(Tasks... tasks) {
  return detail::when_all_void_awaitable<Traits, true, Tasks...>{
      {ogi::move(tasks)...}, {}, {}, {}};
}

// Compatibility spelling: the historical operation is explicitly the
// inline-start policy. New code should choose an *_inline or *_scheduled name.
template <CoroTraits Traits, class... Tasks>
auto when_all(Tasks... tasks)
    -> decltype(when_all_inline<Traits>(ogi::move(tasks)...)) {
  return when_all_inline<Traits>(ogi::move(tasks)...);
}

}  // namespace ogi
