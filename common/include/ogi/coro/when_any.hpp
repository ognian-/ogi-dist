#pragma once

#include <coroutine>
#include <ogi/coro/detail/exception_compat.hpp>

#include <ogi/coro/any_result.hpp>
#include <ogi/coro/fanout.hpp>
#include <ogi/coro/detail/fork_task.hpp>
#include <ogi/coro/detail/result_pack.hpp>
#include <ogi/coro/detail/start_forks.hpp>
#include <ogi/coro/stop_token.hpp>
#include <ogi/optional.hpp>
#include <ogi/tuple.hpp>

namespace ogi {

namespace detail {

struct when_any_parent_stop_bridge {
  stop_source* src;

  // operator() is part of the stop-callback no-block contract: request only
  // the awaitable-local sibling-cancellation source.  request_stop() may invoke
  // callbacks already registered on that source synchronously; those callback
  // bodies are also required to be non-blocking and must not call wait_* APIs.
  void operator()() const noexcept {
    if (src) src->request_stop();
  }
};

using when_any_parent_stop_callback =
    stop_callback<when_any_parent_stop_bridge>;

// ── any_fork (non-void) ──────────────────────────────────────────
//
// Fork coroutine for when_any children.  After the child completes,
// CAS on has_winner to claim first place.  Winner stores its result
// and index.  All forks decrement done_count at final_suspend.

template <class T, CoroTraits Traits>
fork_task<Traits> any_fork(task<T, Traits> child, size_t* has_winner,
                           T* winner_slot, bool* winner_flag,
                           size_t* winner_index, size_t my_index,
                           stop_source* src = nullptr) {
  if constexpr (Traits::cancellation == cancel_kind::stop_token) {
    if (src) child.set_parent_token(src->get_token());
  }
  T result = co_await ogi::move(child);
  size_t expected = 0;
  if (atomic_compare_exchange_strong(has_winner, &expected, size_t{1},
                                     memory_order::acq_rel,
                                     memory_order::relaxed)) {
    ::new (winner_slot) T(ogi::move(result));
    *winner_flag = true;
    atomic_store(winner_index, my_index, memory_order::release);
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (src) src->request_stop();
    }
  }
  co_return;
}

// ── any_fork (void) ──────────────────────────────────────────────

template <CoroTraits Traits>
fork_task<Traits> any_void_fork(task<void, Traits> child, size_t* has_winner,
                                size_t* winner_index, size_t my_index,
                                stop_source* src = nullptr) {
  if constexpr (Traits::cancellation == cancel_kind::stop_token) {
    if (src) child.set_parent_token(src->get_token());
  }
  co_await ogi::move(child);
  size_t expected = 0;
  if (atomic_compare_exchange_strong(has_winner, &expected, size_t{1},
                                     memory_order::acq_rel,
                                     memory_order::relaxed)) {
    atomic_store(winner_index, my_index, memory_order::release);
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (src) src->request_stop();
    }
  }
  co_return;
}

// ── when_any_awaitable (non-void) ────────────────────────────────
//
// All tasks must return the same type T.  Tasks are stored until
// await_suspend, then fork coroutines are created.  First task to
// complete wins via CAS.  Parent resumes only after ALL forks
// complete (cleanup guarantee).
//
// When cancellation is active, the parent stop token is bridged to the
// awaitable's internal stop_source before forks start.  Parent cancellation
// and the winner both call request_stop() to signal children/siblings to check
// their cancel_points.

template <CoroTraits Traits, bool Scheduled, class T, class... Tasks>
struct when_any_awaitable {
  static constexpr size_t N = sizeof...(Tasks);
  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;

  tuple<Tasks...> tasks_;
  done_count dc_{};
  size_t has_winner_{0};
  size_t winner_index_{0};
  union {
    T winner_value_;
  };
  bool winner_valid_ = false;
  fork_handle forks_[N]{};

  [[no_unique_address]] conditional_field_t<Traits::error_mode ==
                                                error_kind::exception_capture,
                                            fanout_options, 22> options_;

  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_source, 5> stop_source_;

  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_token, 13> parent_token_;

  [[no_unique_address]] conditional_field_t<
      Traits::cancellation == cancel_kind::stop_token,
      optional<when_any_parent_stop_callback>, 14> parent_stop_callback_;

  // Explicit constructor — cannot aggregate-init with uninitialised union.
  explicit when_any_awaitable(fanout_options options, Tasks... tasks) noexcept
      : tasks_{ogi::move(tasks)...},
        has_winner_{0},
        winner_index_{0},
        winner_valid_{false} {
    if constexpr (Traits::error_mode == error_kind::exception_capture)
      options_ = options;
  }

  ~when_any_awaitable() {
    reset_parent_callback();
    if (winner_valid_) winner_value_.~T();
  }

  when_any_awaitable(const when_any_awaitable&) = delete;
  when_any_awaitable& operator=(const when_any_awaitable&) = delete;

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
    register_parent_callback();
    create_forks<0>();
    if constexpr (Scheduled)
      return start_forks_scheduled<Traits>(forks_, dc_);
    else
      return start_forks_inline(forks_, dc_);
  }

  any_result<T> await_resume() noexcept(Traits::error_mode !=
                                        error_kind::exception_capture) {
    reset_parent_callback();
    if constexpr (Traits::error_mode == error_kind::exception_capture) {
      detail::captured_exception exception;
      for (size_t i = 0; i < N; ++i) {
        if (!exception && forks_[i].promise().exception)
          exception = forks_[i].promise().exception;
      }
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
      auto const has_winner = atomic_load(&has_winner_, memory_order::acquire);
      if (exception &&
          (options_.errors == fanout_error_policy::any_child_error ||
           has_winner != 1)) {
        if (winner_valid_) {
          winner_value_.~T();
          winner_valid_ = false;
        }
        detail::rethrow_captured_exception(exception);
      }
    } else {
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
    }
    auto const has_winner = atomic_load(&has_winner_, memory_order::acquire);
    auto const winner_index =
        atomic_load(&winner_index_, memory_order::acquire);
    if (has_winner != 1 || !winner_valid_ || winner_index >= N) trap();
    any_result<T> r{winner_index, ogi::move(winner_value_)};
    winner_value_.~T();
    winner_valid_ = false;
    return r;
  }

 private:
  void register_parent_callback() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      parent_stop_callback_.emplace(parent_token_,
                                    when_any_parent_stop_bridge{&stop_source_});
    }
  }

  void reset_parent_callback() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      parent_stop_callback_.reset();
    }
  }

  stop_source* get_stop_source_ptr() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      return &stop_source_;
    else
      return nullptr;
  }

  template <size_t I>
  void create_forks() noexcept {
    if constexpr (I < N) {
      auto f = any_fork<T, Traits>(ogi::move(ogi::get<I>(tasks_)), &has_winner_,
                                   &winner_value_, &winner_valid_,
                                   &winner_index_, I, get_stop_source_ptr());
      if (!f) trap();
      forks_[I] = f.handle;
      f.handle = {};
      forks_[I].promise().dc = &dc_;
      create_forks<I + 1>();
    }
  }
};

// ── when_any_void_awaitable ──────────────────────────────────────
//
// Stores tasks and creates forks in await_suspend to ensure
// pointers to has_winner_ / winner_index_ are valid.

template <CoroTraits Traits, bool Scheduled, class... Tasks>
struct when_any_void_awaitable {
  static constexpr size_t N = sizeof...(Tasks);
  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;

  tuple<Tasks...> tasks_;
  done_count dc_{};
  size_t has_winner_{0};
  size_t winner_index_{0};
  fork_handle forks_[N]{};

  [[no_unique_address]] conditional_field_t<Traits::error_mode ==
                                                error_kind::exception_capture,
                                            fanout_options, 23> options_;

  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_source, 6> stop_source_;

  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_token, 15> parent_token_;

  [[no_unique_address]] conditional_field_t<
      Traits::cancellation == cancel_kind::stop_token,
      optional<when_any_parent_stop_callback>, 16> parent_stop_callback_;

  explicit when_any_void_awaitable(fanout_options options,
                                   Tasks... tasks) noexcept
      : tasks_{ogi::move(tasks)...}, has_winner_{0}, winner_index_{0} {
    if constexpr (Traits::error_mode == error_kind::exception_capture)
      options_ = options;
  }

  ~when_any_void_awaitable() { reset_parent_callback(); }

  when_any_void_awaitable(const when_any_void_awaitable&) = delete;
  when_any_void_awaitable& operator=(const when_any_void_awaitable&) = delete;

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
    register_parent_callback();
    create_forks<0>();
    if constexpr (Scheduled)
      return start_forks_scheduled<Traits>(forks_, dc_);
    else
      return start_forks_inline(forks_, dc_);
  }

  any_result<void> await_resume() noexcept(Traits::error_mode !=
                                           error_kind::exception_capture) {
    reset_parent_callback();
    if constexpr (Traits::error_mode == error_kind::exception_capture) {
      detail::captured_exception exception;
      for (size_t i = 0; i < N; ++i) {
        if (!exception && forks_[i].promise().exception)
          exception = forks_[i].promise().exception;
      }
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
      auto const has_winner = atomic_load(&has_winner_, memory_order::acquire);
      if (exception &&
          (options_.errors == fanout_error_policy::any_child_error ||
           has_winner != 1))
        detail::rethrow_captured_exception(exception);
    } else {
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
    }
    auto const has_winner = atomic_load(&has_winner_, memory_order::acquire);
    auto const winner_index =
        atomic_load(&winner_index_, memory_order::acquire);
    if (has_winner != 1 || winner_index >= N) trap();
    return {winner_index};
  }

 private:
  void register_parent_callback() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      parent_stop_callback_.emplace(parent_token_,
                                    when_any_parent_stop_bridge{&stop_source_});
    }
  }

  void reset_parent_callback() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      parent_stop_callback_.reset();
    }
  }

  stop_source* get_stop_source_ptr() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token)
      return &stop_source_;
    else
      return nullptr;
  }

  template <size_t I>
  void create_forks() noexcept {
    if constexpr (I < N) {
      auto f =
          any_void_fork<Traits>(ogi::move(ogi::get<I>(tasks_)), &has_winner_,
                                &winner_index_, I, get_stop_source_ptr());
      if (!f) trap();
      forks_[I] = f.handle;
      f.handle = {};
      forks_[I].promise().dc = &dc_;
      create_forks<I + 1>();
    }
  }
};

}  // namespace detail

// ── when_any (non-void, same type) ───────────────────────────────
//
// co_await when_any<Traits>(task_a, task_b, task_c)
//
// All tasks must return the same type T.
// Returns any_result<T>{index, value}.

template <CoroTraits Traits, class... Tasks>
  requires(sizeof...(Tasks) > 0 && ((!is_void_v<task_result_t<Tasks>>) && ...))
auto when_any_inline(fanout_options options, Tasks... tasks) {
  using T = task_result_t<Tasks...[0]>;
  static_assert((is_same_v<T, task_result_t<Tasks>> && ...),
                "when_any requires all tasks to return the same type");

  return detail::when_any_awaitable<Traits, false, T, Tasks...>{
      options, ogi::move(tasks)...};
}

template <CoroTraits Traits, class... Tasks>
  requires(sizeof...(Tasks) > 0 && ((!is_void_v<task_result_t<Tasks>>) && ...))
auto when_any_inline(Tasks... tasks) {
  return when_any_inline<Traits>(fanout_options{}, ogi::move(tasks)...);
}

// ── when_any (all void) ──────────────────────────────────────────

template <CoroTraits Traits, class... Tasks>
  requires(sizeof...(Tasks) > 0 && ((is_void_v<task_result_t<Tasks>>) && ...))
auto when_any_inline(fanout_options options, Tasks... tasks) {
  return detail::when_any_void_awaitable<Traits, false, Tasks...>{
      options, ogi::move(tasks)...};
}

template <CoroTraits Traits, class... Tasks>
  requires(sizeof...(Tasks) > 0 && ((is_void_v<task_result_t<Tasks>>) && ...))
auto when_any_inline(Tasks... tasks) {
  return when_any_inline<Traits>(fanout_options{}, ogi::move(tasks)...);
}

template <CoroTraits Traits, class... Tasks>
  requires(Traits::scheduler != scheduler_kind::inline_only &&
           sizeof...(Tasks) > 0 && ((!is_void_v<task_result_t<Tasks>>) && ...))
auto when_any_scheduled(fanout_options options, Tasks... tasks) {
  using T = task_result_t<Tasks...[0]>;
  static_assert((is_same_v<T, task_result_t<Tasks>> && ...),
                "when_any_scheduled requires equal result types");
  return detail::when_any_awaitable<Traits, true, T, Tasks...>{
      options, ogi::move(tasks)...};
}

template <CoroTraits Traits, class... Tasks>
  requires(Traits::scheduler != scheduler_kind::inline_only &&
           sizeof...(Tasks) > 0 && ((!is_void_v<task_result_t<Tasks>>) && ...))
auto when_any_scheduled(Tasks... tasks) {
  return when_any_scheduled<Traits>(fanout_options{}, ogi::move(tasks)...);
}

template <CoroTraits Traits, class... Tasks>
  requires(Traits::scheduler != scheduler_kind::inline_only &&
           sizeof...(Tasks) > 0 && ((is_void_v<task_result_t<Tasks>>) && ...))
auto when_any_scheduled(fanout_options options, Tasks... tasks) {
  return detail::when_any_void_awaitable<Traits, true, Tasks...>{
      options, ogi::move(tasks)...};
}

template <CoroTraits Traits, class... Tasks>
  requires(Traits::scheduler != scheduler_kind::inline_only &&
           sizeof...(Tasks) > 0 && ((is_void_v<task_result_t<Tasks>>) && ...))
auto when_any_scheduled(Tasks... tasks) {
  return when_any_scheduled<Traits>(fanout_options{}, ogi::move(tasks)...);
}

template <CoroTraits Traits, class... Tasks>
auto when_any(Tasks... tasks)
    -> decltype(when_any_inline<Traits>(ogi::move(tasks)...)) {
  return when_any_inline<Traits>(ogi::move(tasks)...);
}

template <CoroTraits Traits, class... Tasks>
auto when_any(fanout_options options, Tasks... tasks)
    -> decltype(when_any_inline<Traits>(options, ogi::move(tasks)...)) {
  return when_any_inline<Traits>(options, ogi::move(tasks)...);
}

}  // namespace ogi
