#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/coro/detail/promise_fields.hpp>

namespace ogi {

// ── final_completion ───────────────────────────────────────────────
//
// Optional one-shot callback fired from task final_suspend after the
// continuation/executor have been copied, done has been published, and any
// no-waiter frame has transferred to its destroy owner. Callers use this for
// fire-and-forget completion signals whose waiters may release surrounding
// scope state immediately after observing completion.

struct final_completion {
  void* object = nullptr;
  void (*complete)(void*) noexcept = nullptr;
};

struct final_completion_awaiter {
  final_completion completion;

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> h) const noexcept {
    h.promise().final_completion_ = completion;
    return false;
  }

  void await_resume() const noexcept {}
};

// ── final_awaiter ─────────────────────────────────────────────────
//
// Async traits copy every needed promise field, publish the §7.2 R6 done state,
// transfer no-waiter destruction ownership, and only then fire
// final_completion or post the continuation. A completion observer therefore
// never sees a live frame that is still owned by final_suspend, and a resumed
// parent never needs to block waiting for publication.
//
// The copied executor_ref values retain opted-in shared executor cores and are
// legacy non-owning refs otherwise.  Legacy owner and continuation executors
// must remain alive for this final-suspend path.  Posting a continuation
// requires the selected executor to still be accepting; concrete
// drain-stop executors may separately allow internal final-suspend destroy
// enqueueing during their stop drain window, including from a foreign worker.
// Final suspend is a no-block context: a named same-executor policy may use
// Executor::dispatch() for symmetric transfer; all other continuations use
// ordinary Executor::post(). Frame reclamation uses
// enqueue_destroy_from_final_suspend(); this path must not call
// strand::wait_post() or destroy-queue wait_enqueue_* APIs.
//
// inline_trait keeps symmetric transfer and uses the inline owner to destroy
// synchronously before returning the continuation handle.  The task awaiter
// copies any needed result out of the child promise before this point.

template <CoroTraits Traits>
struct final_awaiter {
  bool await_ready() const noexcept { return false; }

  template <class P>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<P> h) noexcept {
    auto& promise = h.promise();

    // The parent/env stop bridge is only needed while the coroutine body can
    // still observe cancellation.  Deregister it before publishing completion
    // so an external parent stop_source may outlive task completion without
    // waiting for this frame to be drained from the destroy queue.
    if constexpr (requires { promise.reset_parent_token(); }) {
      promise.reset_parent_token();
    }

    // A planned promise installed its captured domain/reservation for the
    // running body. Do not leave that admission context attached to an
    // executor thread after this frame transfers control or publishes done.
    if constexpr (Traits::frame_provider::planned)
      detail::clear_current_frame_context();

    // Release coroutine-body writes before the R6 done publication.  Waiters
    // acquire the state word before reading result storage.
    atomic_thread_fence(memory_order::release);

    auto owner = promise.owner;
    auto cont = promise.continuation;
    auto completion = promise.final_completion_;
    auto const dispatch_continuation = promise.continuation_dispatch != 0;

    auto publish_done = [&]() noexcept -> uint32_t {
      auto const old = atomic_fetch_or(&promise.final_state.word, uint32_t{2},
                                       memory_order::release);
      if ((old & uint32_t{2}) != 0 || (old & ~uint32_t{5}) != 0 ||
          ((old & uint32_t{4}) != 0 && (old & uint32_t{1}) == 0))
        trap();
      if ((old & uint32_t{4}) != 0)
        detail::futex_wake_one(&promise.final_state.word);
      return old;
    };

    if constexpr (Traits::scheduler == scheduler_kind::inline_only) {
      auto const old = publish_done();
      if ((old & uint32_t{1}) == 0) {
        if constexpr (requires { promise.inline_consume_before_destroy(); }) {
          if (promise.inline_consume_before_destroy()) {
            if (!owner) trap();
            owner.enqueue_destroy_from_final_suspend(h);
          }
        }
      }
      if (completion.complete) completion.complete(completion.object);
      return cont ? cont : std::noop_coroutine();
    } else {
      auto exec =
          promise.continuation_executor ? promise.continuation_executor : owner;

      auto const old = publish_done();
      if ((old & uint32_t{1}) == 0) {
        if (!owner) trap();
        owner.enqueue_destroy_from_final_suspend(h);
      }
      if (completion.complete) completion.complete(completion.object);
      if (cont) {
        if (!exec) trap();
        if (dispatch_continuation) return exec.dispatch(cont);
        exec.post(cont);
      }
      return std::noop_coroutine();
    }
  }

  void await_resume() const noexcept {}
};

}  // namespace ogi
