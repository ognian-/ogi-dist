#pragma once

#include <coroutine>

#include <ogi/coro/detail/done_count.hpp>
#include <ogi/coro/traits.hpp>

namespace ogi::detail {

// Explicit inline-start policy: every lazy fork is resumed by the awaiting
// thread in index order. This exposes the historical when_all/when_any cost
// model rather than making it look scheduled or parallel.
template <class ForkHandle, size_t N>
std::coroutine_handle<> start_forks_inline(ForkHandle (&forks)[N],
                                           done_count& dc) noexcept {
  static_assert(N > 0);
  for (size_t i = 0; i < N; ++i) forks[i].resume();
  return dc.decrement();
}

// Explicit scheduled-start policy. Inline-only traits have no scheduler and
// therefore retain direct resumption. Other traits post every non-candidate,
// dispatch the final same-executor candidate, and then publish the parent's
// N+1 decrement.
template <CoroTraits Traits, class ForkHandle, size_t N>
std::coroutine_handle<> start_forks_scheduled(ForkHandle (&forks)[N],
                                              done_count& dc) noexcept {
  static_assert(N > 0);
  if constexpr (Traits::scheduler == scheduler_kind::inline_only) {
    return start_forks_inline(forks, dc);
  } else {
    constexpr size_t candidate_index = N - 1;
    for (size_t i = 0; i < N; ++i) {
      if (i == candidate_index) continue;
      auto fork = forks[i];
      auto owner = fork.promise().owner;
      owner.post(fork);
    }

    auto candidate = forks[candidate_index];
    auto owner = candidate.promise().owner;
    auto dispatched = owner.dispatch(candidate);
    auto parent_result = dc.decrement();
    if (dispatched.address() == candidate.address()) return dispatched;
    return parent_result;
  }
}

}  // namespace ogi::detail
