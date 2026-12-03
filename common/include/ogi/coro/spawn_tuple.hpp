#pragma once

#include <coroutine>
#include <ogi/coro/detail/exception_compat.hpp>

#include <ogi/atomic.hpp>
#include <ogi/coro/any_result.hpp>
#include <ogi/coro/fanout.hpp>
#include <ogi/coro/detail/fork_task.hpp>
#include <ogi/coro/detail/result_pack.hpp>
#include <ogi/coro/detail/start_forks.hpp>
#include <ogi/optional.hpp>
#include <ogi/tuple.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>
#include <ogi/variant.hpp>

namespace ogi {

// ── spawn_tuple_any public result helpers ────────────────────────

// Alternative used by spawn_tuple_any for a winning void element at
// original position I.
template <size_t I>
struct spawn_any_void {
  static constexpr size_t index = I;
};

// Alternative used by spawn_tuple_any for a winning non-void element
// at original position I.
template <size_t I, class T>
struct spawn_any_value {
  static constexpr size_t index = I;
  T value;
};

// Heterogeneous first-wins result.  The outer index duplicates the
// original position encoded in the active alternative so callers can
// switch cheaply while duplicate value types remain unambiguous.
template <class... Alts>
struct spawn_any_result {
  size_t index;
  ogi::variant<Alts...> value;
};

namespace detail {

// ── non_void_indices_t ────────────────────────────────────────────
//
// Given a parameter pack Ts..., produces an index_sequence of the
// positions where Ts...[I] is NOT void, in original order.  Used by
// spawn_tuple to filter void result-types out of the result_pack
// while keeping positional index mapping stable.

template <size_t I, class Acc, class... Rest>
struct nv_collect;

template <size_t I, size_t... AccIs>
struct nv_collect<I, index_sequence<AccIs...>> {
  using type = index_sequence<AccIs...>;
};

template <size_t I, size_t... AccIs, class Head, class... Rest>
struct nv_collect<I, index_sequence<AccIs...>, Head, Rest...>
    : conditional_t<is_void_v<Head>,
                    nv_collect<I + 1, index_sequence<AccIs...>, Rest...>,
                    nv_collect<I + 1, index_sequence<AccIs..., I>, Rest...>> {};

template <class... Ts>
using non_void_indices_t =
    typename nv_collect<0, index_sequence<>, Ts...>::type;

// ── pack_at ───────────────────────────────────────────────────────
//
// Type-level pack indexing wrapper (C++26 builtin via Ts...[I]).
// Used so the structure of non-void-type collection below is
// legible even when the indexing is inlined elsewhere.

template <size_t I, class... Ts>
using pack_at_t = Ts...[I];

// ── spawn_result_pack_t ───────────────────────────────────────────
//
// Given result types Rs... (possibly mixed void and non-void),
// produces result_pack<R_{i_0}, R_{i_1}, ...> where i_k enumerates
// the non-void positions in original order.  Empty if no non-void.

template <class Seq, class... Rs>
struct spawn_result_pack_impl;

template <size_t... Is, class... Rs>
struct spawn_result_pack_impl<index_sequence<Is...>, Rs...> {
  using type = result_pack<pack_at_t<Is, Rs...>...>;
};

template <class... Rs>
using spawn_result_pack_t =
    typename spawn_result_pack_impl<non_void_indices_t<Rs...>, Rs...>::type;

// ── spawn element normalisation traits ────────────────────────────
//
// Public spawn_tuple accepts either an exact-trait task<R, Traits> or a
// non-task awaitable that can be awaited by a trampoline task<..., Traits>.
// The result calculation mirrors task::await_transform: member
// operator co_await, ADL operator co_await, direct IoAwaitable (when the
// trait carries an io_env), then direct standard awaiter.

template <class T>
struct type_identity {
  using type = T;
};

template <class T>
struct spawn_is_task_impl : false_type {};

template <class R, CoroTraits Traits>
struct spawn_is_task_impl<task<R, Traits>> : true_type {};

template <class T>
inline constexpr bool spawn_is_task_v =
    spawn_is_task_impl<remove_cvref_t<T>>::value;

template <CoroTraits Traits, class T>
struct spawn_is_exact_task_impl : false_type {};

template <CoroTraits Traits, class R, CoroTraits OtherTraits>
struct spawn_is_exact_task_impl<Traits, task<R, OtherTraits>>
    : integral_constant<bool, is_same_v<Traits, OtherTraits>> {};

template <CoroTraits Traits, class T>
inline constexpr bool spawn_is_exact_task_v =
    spawn_is_exact_task_impl<Traits, remove_cvref_t<T>>::value;

template <class T>
struct spawn_is_coroutine_handle_impl : false_type {};

template <class Promise>
struct spawn_is_coroutine_handle_impl<std::coroutine_handle<Promise>>
    : true_type {};

template <class T>
inline constexpr bool spawn_is_coroutine_handle_v =
    spawn_is_coroutine_handle_impl<remove_cv_t<T>>::value;

template <class R>
concept spawn_valid_await_suspend_result =
    is_void_v<remove_cv_t<R>> || is_same_v<remove_cv_t<R>, bool> ||
    spawn_is_coroutine_handle_v<R>;

template <class Awaiter>
concept spawn_contextual_await_ready =
    requires(remove_reference_t<Awaiter>& a) { a.await_ready() ? 0 : 0; };

template <class Awaiter>
concept spawn_implicit_await_ready = requires(remove_reference_t<Awaiter>& a) {
  { a.await_ready() } -> ConvertibleTo<bool>;
};

template <class Awaiter>
concept spawn_has_await_resume =
    requires(remove_reference_t<Awaiter>& a) { a.await_resume(); };

template <class Awaiter>
using spawn_awaiter_result_t =
    decltype(ogi::declval<remove_reference_t<Awaiter>&>().await_resume());

template <CoroTraits Traits>
consteval bool spawn_task_uses_await_transform() noexcept {
  return Traits::cancellation == cancel_kind::stop_token ||
         Traits::context != context_kind::tls_only;
}

template <class Awaiter>
consteval bool spawn_await_suspend_with_erased_handle() {
  return requires(remove_reference_t<Awaiter>& a, std::coroutine_handle<> h) {
    { a.await_suspend(h) } -> spawn_valid_await_suspend_result;
  };
}

template <CoroTraits Traits, class Awaiter, class Result>
consteval bool spawn_await_suspend_with_typed_handle() {
  if constexpr (is_reference_v<Result>) {
    return false;
  } else {
    using handle_t =
        std::coroutine_handle<typename task<Result, Traits>::promise_type>;
    return requires(remove_reference_t<Awaiter>& a, handle_t h) {
      { a.await_suspend(h) } -> spawn_valid_await_suspend_result;
    };
  }
}

template <class Awaiter>
consteval bool spawn_await_suspend_with_io_env() {
  return requires(remove_reference_t<Awaiter>& a, std::coroutine_handle<> h,
                  io_env const* env) {
    { a.await_suspend(h, env) } -> spawn_valid_await_suspend_result;
  };
}

template <class Traits, class Awaiter>
concept spawn_direct_standard_awaiter =
    CoroTraits<Traits> && spawn_contextual_await_ready<Awaiter> &&
    spawn_has_await_resume<Awaiter> &&
    spawn_await_suspend_with_typed_handle<Traits, Awaiter,
                                          spawn_awaiter_result_t<Awaiter>>();

template <class Traits, class Awaiter>
concept spawn_wrapped_standard_awaiter =
    CoroTraits<Traits> && spawn_implicit_await_ready<Awaiter> &&
    spawn_has_await_resume<Awaiter> &&
    !is_reference_v<spawn_awaiter_result_t<Awaiter>> &&
    spawn_await_suspend_with_erased_handle<Awaiter>();

template <class Traits, class Awaiter>
concept spawn_standard_awaiter =
    CoroTraits<Traits> && ((!spawn_task_uses_await_transform<Traits>() &&
                            spawn_direct_standard_awaiter<Traits, Awaiter>) ||
                           (spawn_task_uses_await_transform<Traits>() &&
                            spawn_wrapped_standard_awaiter<Traits, Awaiter>));

template <class Traits, class Awaiter>
concept spawn_io_awaiter =
    CoroTraits<Traits> && Traits::context != context_kind::tls_only &&
    IoAwaitable<remove_reference_t<Awaiter>> &&
    !is_reference_v<spawn_awaiter_result_t<Awaiter>> &&
    spawn_await_suspend_with_io_env<Awaiter>();

template <class Traits, class Awaiter>
concept spawn_resolved_awaiter =
    CoroTraits<Traits> && (spawn_standard_awaiter<Traits, Awaiter> ||
                           spawn_io_awaiter<Traits, Awaiter>);

template <CoroTraits Traits, class Aw>
consteval auto spawn_awaitable_result_probe() {
  if constexpr (requires {
                  static_cast<Aw&&>(ogi::declval<Aw>()).operator co_await();
                }) {
    using awaiter_t = remove_cvref_t<
        decltype(static_cast<Aw&&>(ogi::declval<Aw>()).operator co_await())>;
    if constexpr (spawn_resolved_awaiter<Traits, awaiter_t>)
      return type_identity<spawn_awaiter_result_t<awaiter_t>>{};
  } else if constexpr (requires {
                         operator co_await(
                             static_cast<Aw&&>(ogi::declval<Aw>()));
                       }) {
    using awaiter_t = remove_cvref_t<decltype(operator co_await(
        static_cast<Aw&&>(ogi::declval<Aw>())))>;
    if constexpr (spawn_resolved_awaiter<Traits, awaiter_t>)
      return type_identity<spawn_awaiter_result_t<awaiter_t>>{};
  } else if constexpr (spawn_io_awaiter<Traits, Aw>) {
    return type_identity<spawn_awaiter_result_t<Aw>>{};
  } else if constexpr (spawn_standard_awaiter<Traits, Aw>) {
    return type_identity<spawn_awaiter_result_t<Aw>>{};
  }
}

template <CoroTraits Traits, class Aw>
using spawn_awaitable_result_t =
    typename decltype(spawn_awaitable_result_probe<Traits, Aw>())::type;

template <class Traits, class Aw>
concept spawn_awaitable_for = CoroTraits<Traits> && requires {
  typename spawn_awaitable_result_t<Traits, Aw>;
};

template <CoroTraits Traits, class A>
struct spawn_element_result;

template <CoroTraits Traits, class A>
  requires(spawn_is_exact_task_v<Traits, remove_cvref_t<A>>)
struct spawn_element_result<Traits, A> {
  using type = task_result_t<remove_cvref_t<A>>;
};

template <CoroTraits Traits, class A>
  requires(!spawn_is_task_v<remove_cvref_t<A>> &&
           spawn_awaitable_for<Traits, remove_cvref_t<A> &&>)
struct spawn_element_result<Traits, A> {
  using type = spawn_awaitable_result_t<Traits, remove_cvref_t<A>&&>;
};

template <CoroTraits Traits, class A>
using spawn_element_result_t = typename spawn_element_result<Traits, A>::type;

template <class Traits, class A>
concept spawn_task_element =
    CoroTraits<Traits> && spawn_is_exact_task_v<Traits, remove_cvref_t<A>> &&
    is_constructible_v<remove_cvref_t<A>, A>;

template <class Traits, class A>
concept spawn_promotable_element =
    CoroTraits<Traits> && !spawn_is_task_v<remove_cvref_t<A>> &&
    is_constructible_v<remove_cvref_t<A>, A> &&
    spawn_awaitable_for<Traits, remove_cvref_t<A>&&> &&
    !is_reference_v<spawn_awaitable_result_t<Traits, remove_cvref_t<A>&&>>;

template <class Traits, class A>
concept spawn_element =
    CoroTraits<Traits> &&
    (spawn_task_element<Traits, A> || spawn_promotable_element<Traits, A>);

template <CoroTraits Traits, class Stored>
task<spawn_awaitable_result_t<Traits, Stored&&>, Traits> promote_spawn_element(
    Stored stored) {
  using result_t = spawn_awaitable_result_t<Traits, Stored&&>;
  if constexpr (is_void_v<result_t>) {
    co_await ogi::move(stored);
    co_return;
  } else {
    co_return co_await ogi::move(stored);
  }
}

template <CoroTraits Traits, class A>
using spawn_normalized_task_t = task<spawn_element_result_t<Traits, A>, Traits>;

template <CoroTraits Traits, class A>
auto normalize_spawn_element(A&& a) -> spawn_normalized_task_t<Traits, A&&> {
  using raw_t = remove_cvref_t<A>;
  if constexpr (spawn_is_exact_task_v<Traits, raw_t>) {
    return raw_t{static_cast<A&&>(a)};
  } else {
    return promote_spawn_element<Traits, raw_t>(static_cast<A&&>(a));
  }
}

// ── non_void_count_v ──────────────────────────────────────────────
//
// Count how many non-void entries are in the pack.

template <class Seq>
struct seq_size;

template <size_t... Is>
struct seq_size<index_sequence<Is...>> {
  static constexpr size_t value = sizeof...(Is);
};

template <class... Rs>
inline constexpr size_t non_void_count_v =
    seq_size<non_void_indices_t<Rs...>>::value;

// ── spawn_tuple_any helpers ──────────────────────────────────────

template <size_t I, class R>
struct spawn_any_alt {
  using type = spawn_any_value<I, R>;
};

template <size_t I>
struct spawn_any_alt<I, void> {
  using type = spawn_any_void<I>;
};

template <class Seq, class... Rs>
struct spawn_any_variant_impl;

template <size_t... Is, class... Rs>
struct spawn_any_variant_impl<index_sequence<Is...>, Rs...> {
  using type = variant<typename spawn_any_alt<Is, Rs>::type...>;
};

template <class... Rs>
using spawn_any_variant_t =
    typename spawn_any_variant_impl<make_index_sequence<sizeof...(Rs)>,
                                    Rs...>::type;

template <class Seq, class... Rs>
struct spawn_any_result_impl;

template <size_t... Is, class... Rs>
struct spawn_any_result_impl<index_sequence<Is...>, Rs...> {
  using type = spawn_any_result<typename spawn_any_alt<Is, Rs>::type...>;
};

template <class... Rs>
using spawn_any_hetero_result_t =
    typename spawn_any_result_impl<make_index_sequence<sizeof...(Rs)>,
                                   Rs...>::type;

struct spawn_tuple_any_parent_stop_bridge {
  stop_source* src;

  void operator()() const noexcept {
    if (src) src->request_stop();
  }
};

using spawn_tuple_any_parent_stop_callback =
    stop_callback<spawn_tuple_any_parent_stop_bridge>;

template <size_t I, class T, CoroTraits Traits, class Variant>
fork_task<Traits> spawn_any_value_fork(task<T, Traits> child,
                                       size_t* has_winner,
                                       optional<Variant>* winner,
                                       size_t* winner_index,
                                       stop_source* src = nullptr) {
  if constexpr (Traits::cancellation == cancel_kind::stop_token) {
    if (src) child.set_parent_token(src->get_token());
  }
  T result = co_await ogi::move(child);
  size_t expected = 0;
  if (atomic_compare_exchange_strong(has_winner, &expected, size_t{1},
                                     memory_order::acq_rel,
                                     memory_order::relaxed)) {
    winner->emplace(spawn_any_value<I, T>{ogi::move(result)});
    atomic_store(winner_index, I, memory_order::release);
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (src) src->request_stop();
    }
  }
  co_return;
}

template <size_t I, CoroTraits Traits, class Variant>
fork_task<Traits> spawn_any_void_value_fork(task<void, Traits> child,
                                            size_t* has_winner,
                                            optional<Variant>* winner,
                                            size_t* winner_index,
                                            stop_source* src = nullptr) {
  if constexpr (Traits::cancellation == cancel_kind::stop_token) {
    if (src) child.set_parent_token(src->get_token());
  }
  co_await ogi::move(child);
  size_t expected = 0;
  if (atomic_compare_exchange_strong(has_winner, &expected, size_t{1},
                                     memory_order::acq_rel,
                                     memory_order::relaxed)) {
    winner->emplace(spawn_any_void<I>{});
    atomic_store(winner_index, I, memory_order::release);
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (src) src->request_stop();
    }
  }
  co_return;
}

template <size_t I, CoroTraits Traits>
fork_task<Traits> spawn_any_void_index_fork(task<void, Traits> child,
                                            size_t* has_winner,
                                            size_t* winner_index,
                                            stop_source* src = nullptr) {
  if constexpr (Traits::cancellation == cancel_kind::stop_token) {
    if (src) child.set_parent_token(src->get_token());
  }
  co_await ogi::move(child);
  size_t expected = 0;
  if (atomic_compare_exchange_strong(has_winner, &expected, size_t{1},
                                     memory_order::acq_rel,
                                     memory_order::relaxed)) {
    atomic_store(winner_index, I, memory_order::release);
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      if (src) src->request_stop();
    }
  }
  co_return;
}

// ── spawn_tuple_awaitable (mixed void / non-void) ─────────────────
//
// Holds tasks until await_suspend, then creates value_fork /
// void_fork coroutines per original position.  Non-void positions
// write into slots in results_, addressed by the position within
// the non-void subsequence (= pack-index in spawn_result_pack_t).
// Void positions just wait for completion.
//
// Positions are processed in original order so result_pack slot
// order = non-void subsequence order.  The N+1 done_count pattern
// matches when_all_awaitable.

template <CoroTraits Traits, class... Tasks>
struct spawn_tuple_awaitable {
  static constexpr size_t N = sizeof...(Tasks);
  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;

  using result_types_sequence = non_void_indices_t<task_result_t<Tasks>...>;
  using results_t = spawn_result_pack_t<task_result_t<Tasks>...>;

  tuple<Tasks...> tasks_;
  done_count dc_{};
  results_t results_{};
  fork_handle forks_[N]{};

  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_token, 9> parent_token_;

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
    create_forks<0, 0>();
    return start_forks();
  }

  // Non-void return path: at least one position is non-void.
  auto await_resume() noexcept(Traits::error_mode !=
                               error_kind::exception_capture)
    requires(non_void_count_v<task_result_t<Tasks>...> > 0)
  {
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

  // All-void return path (or empty pack): collapse to void.
  void await_resume() noexcept(Traits::error_mode !=
                               error_kind::exception_capture)
    requires(non_void_count_v<task_result_t<Tasks>...> == 0)
  {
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

  // Two-index recursion: I walks original positions, S walks
  // non-void-subsequence positions.  For each I, if task_result_t
  // is non-void, allocate a value_fork writing into results_ slot S
  // and bump S; otherwise allocate a void_fork and keep S.  Creation
  // is separated from starting so every fork has its dc pointer wired
  // before any fork can run.
  template <size_t I, size_t S>
  void create_forks() noexcept {
    if constexpr (I < N) {
      using ResultT = task_result_t<Tasks...[I]>;
      if constexpr (is_void_v<ResultT>) {
        auto f = void_fork<Traits>(ogi::move(ogi::get<I>(tasks_)),
                                   get_parent_token());
        if (!f) trap();
        forks_[I] = f.handle;
        f.handle = {};
        forks_[I].promise().dc = &dc_;
        create_forks<I + 1, S>();
      } else {
        auto f = value_fork<ResultT, Traits>(
            ogi::move(ogi::get<I>(tasks_)), results_.template slot_ptr<S>(),
            results_.template flag_ptr<S>(), get_parent_token());
        if (!f) trap();
        forks_[I] = f.handle;
        f.handle = {};
        forks_[I].promise().dc = &dc_;
        create_forks<I + 1, S + 1>();
      }
    }
  }

  std::coroutine_handle<> start_forks() noexcept {
    return start_forks_scheduled<Traits>(forks_, dc_);
  }
};

// ── spawn_tuple_any_awaitable ────────────────────────────────────
//
// First-wins sibling of spawn_tuple.  It shares the same normalised
// task storage and bulk-start helper, but forks race on has_winner_.
// The parent still resumes only after every fork reaches final_suspend.

template <CoroTraits Traits, class... Tasks>
struct spawn_tuple_any_awaitable {
  static constexpr size_t N = sizeof...(Tasks);
  static constexpr bool all_void = (is_void_v<task_result_t<Tasks>> && ...);

  using fork_promise = typename fork_task<Traits>::promise_type;
  using fork_handle = std::coroutine_handle<fork_promise>;
  using variant_t = spawn_any_variant_t<task_result_t<Tasks>...>;
  using hetero_result_t = spawn_any_hetero_result_t<task_result_t<Tasks>...>;

  tuple<Tasks...> tasks_;
  done_count dc_{};
  size_t has_winner_{0};
  size_t winner_index_{N};
  [[no_unique_address]] conditional_field_t<!all_void, optional<variant_t>, 18>
      winner_;
  fork_handle forks_[N]{};

  [[no_unique_address]] conditional_field_t<Traits::error_mode ==
                                                error_kind::exception_capture,
                                            fanout_options, 22> options_;

  // stop_source_ must outlive parent_stop_callback_.  Members are
  // destroyed in reverse declaration order, so keep callback last.
  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_source, 19> stop_source_;

  [[no_unique_address]] conditional_field_t<Traits::cancellation ==
                                                cancel_kind::stop_token,
                                            stop_token, 20> parent_token_;

  [[no_unique_address]] conditional_field_t<
      Traits::cancellation == cancel_kind::stop_token,
      optional<spawn_tuple_any_parent_stop_callback>, 21> parent_stop_callback_;

  explicit spawn_tuple_any_awaitable(fanout_options options,
                                     Tasks... tasks) noexcept
      : tasks_{ogi::move(tasks)...}, has_winner_{0}, winner_index_{N} {
    if constexpr (Traits::error_mode == error_kind::exception_capture)
      options_ = options;
  }

  ~spawn_tuple_any_awaitable() { reset_parent_callback(); }

  spawn_tuple_any_awaitable(const spawn_tuple_any_awaitable&) = delete;
  spawn_tuple_any_awaitable& operator=(const spawn_tuple_any_awaitable&) =
      delete;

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
    return start_forks_scheduled<Traits>(forks_, dc_);
  }

  hetero_result_t await_resume() noexcept(Traits::error_mode !=
                                          error_kind::exception_capture)
    requires(!all_void)
  {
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
        winner_.reset();
        detail::rethrow_captured_exception(exception);
      }
    } else {
      for (size_t i = 0; i < N; ++i) destroy_completed_fork<Traits>(forks_[i]);
    }

    auto const has_winner = atomic_load(&has_winner_, memory_order::acquire);
    auto index = atomic_load(&winner_index_, memory_order::acquire);
    if (has_winner != 1 || !winner_ || index >= N) trap();
    hetero_result_t result{index, ogi::move(*winner_)};
    winner_.reset();
    return result;
  }

  any_result<void> await_resume() noexcept(Traits::error_mode !=
                                           error_kind::exception_capture)
    requires(all_void)
  {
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
    auto const index = atomic_load(&winner_index_, memory_order::acquire);
    if (has_winner != 1 || index >= N) trap();
    return {index};
  }

 private:
  void register_parent_callback() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      parent_stop_callback_.emplace(
          parent_token_, spawn_tuple_any_parent_stop_bridge{&stop_source_});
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

  void install_fork(size_t i, fork_task<Traits>& f) noexcept {
    forks_[i] = f.handle;
    f.handle = {};
    forks_[i].promise().dc = &dc_;
  }

  template <size_t I>
  void create_forks() noexcept {
    if constexpr (I < N) {
      using result_t = task_result_t<Tasks...[I]>;
      if constexpr (is_void_v<result_t>) {
        if constexpr (all_void) {
          auto f = spawn_any_void_index_fork<I>(ogi::move(ogi::get<I>(tasks_)),
                                                &has_winner_, &winner_index_,
                                                get_stop_source_ptr());
          if (!f) trap();
          install_fork(I, f);
        } else {
          auto f = spawn_any_void_value_fork<I>(
              ogi::move(ogi::get<I>(tasks_)), &has_winner_, &winner_,
              &winner_index_, get_stop_source_ptr());
          if (!f) trap();
          install_fork(I, f);
        }
      } else {
        auto f = spawn_any_value_fork<I>(ogi::move(ogi::get<I>(tasks_)),
                                         &has_winner_, &winner_, &winner_index_,
                                         get_stop_source_ptr());
        if (!f) trap();
        install_fork(I, f);
      }
      create_forks<I + 1>();
    }
  }
};

}  // namespace detail

// ── spawn_tuple ──────────────────────────────────────────────────
//
//   co_await ogi::spawn_tuple<Traits>(task_a, raw_awaitable, task_c);
//
// Heterogeneous fan-out combinator.  Each argument is either an
// exact task<Ri, Traits> or a non-task awaitable promoted through a
// trampoline task<Ri, Traits>.  Per-argument Ri may independently be
// void or non-void.  The result is result_pack<RNs...> where RNs...
// are the non-void Ri in original order (empty pack collapses to void).
//
// See common/doc/coro/COMBINATORS.md for design rationale,
// trait-homogeneity justification, awaitable-promotion rules, and
// bulk-start notes.

template <CoroTraits Traits, class... As>
  requires(sizeof...(As) > 0 && (detail::spawn_element<Traits, As &&> && ...))
auto spawn_tuple(As&&... awaitables) {
  using awaitable_t = detail::spawn_tuple_awaitable<
      Traits, detail::spawn_normalized_task_t<Traits, As&&>...>;
  return awaitable_t{{detail::normalize_spawn_element<Traits>(
                         ogi::forward<As>(awaitables))...},
                     {},
                     {},
                     {},
                     {}};
}

// ── spawn_tuple_any ──────────────────────────────────────────────
//
// First-wins sibling of spawn_tuple.  It accepts the same exact-trait
// tasks and promoted non-task awaitables.  All-void calls return
// any_result<void>; calls with at least one non-void element return
// spawn_any_result<spawn_any_void<I>/spawn_any_value<I, T>...>.

template <CoroTraits Traits, class... As>
  requires(sizeof...(As) > 0 && (detail::spawn_element<Traits, As &&> && ...))
auto spawn_tuple_any(As&&... awaitables) {
  using awaitable_t = detail::spawn_tuple_any_awaitable<
      Traits, detail::spawn_normalized_task_t<Traits, As&&>...>;
  return awaitable_t{fanout_options{}, detail::normalize_spawn_element<Traits>(
                                           ogi::forward<As>(awaitables))...};
}

template <CoroTraits Traits, class... As>
  requires(sizeof...(As) > 0 && (detail::spawn_element<Traits, As &&> && ...))
auto spawn_tuple_any(fanout_options options, As&&... awaitables) {
  using awaitable_t = detail::spawn_tuple_any_awaitable<
      Traits, detail::spawn_normalized_task_t<Traits, As&&>...>;
  return awaitable_t{options, detail::normalize_spawn_element<Traits>(
                                  ogi::forward<As>(awaitables))...};
}

}  // namespace ogi
