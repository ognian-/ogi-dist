#pragma once

#include <coroutine>

#include <ogi/coro/detail/done_count.hpp>
#include <ogi/coro/detail/exception_compat.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/task.hpp>

namespace ogi::detail {

// ── fork_task ────────────────────────────────────────────────────
//
// Minimal wrapper coroutine for combinator children.
// Lazy (suspend_always initial_suspend) so the caller can set
// the done_count pointer before resuming.  Final suspend does
// the done_count decrement and symmetric transfer.  Once the parent
// observes completion in await_resume(), it transfers the completed
// fork frame to the recorded destroy owner instead of destroying it
// inline.

template <CoroTraits Traits>
struct fork_task {
  struct promise_type {
    done_count* dc = nullptr;
    executor_ref owner;
    [[no_unique_address]] conditional_field_t<
        Traits::frame_provider::planned, frame_domain_ref, 18> frame_domain;
    [[no_unique_address]] conditional_field_t<Traits::frame_provider::planned,
                                              frame_reservation_ref, 19>
        frame_reservation;
    [[no_unique_address]] conditional_field_t<Traits::error_mode ==
                                                  error_kind::exception_capture,
                                              detail::captured_exception, 17>
        exception;

    promise_type() noexcept : owner{current_owner_for_traits<Traits>()} {
      if constexpr (Traits::frame_provider::planned) {
        frame_domain = current_frame_domain();
        frame_reservation = current_frame_reservation();
        if (!frame_domain ||
            (frame_reservation && frame_reservation.domain() != frame_domain))
          trap();
      }
    }

    fork_task get_return_object() noexcept {
      return fork_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    static fork_task get_return_object_on_allocation_failure() noexcept {
      return fork_task{};
    }

    static void* operator new(size_t size) noexcept {
      using provider = typename Traits::frame_provider;
      static_assert(FrameProvider<provider>);
      return provider::try_allocate(size);
    }

    static void operator delete(void* ptr, size_t size) noexcept {
      using provider = typename Traits::frame_provider;
      static_assert(FrameProvider<provider>);
      provider::deallocate(ptr, size);
    }

    struct initial_awaiter {
      promise_type* promise;

      bool await_ready() const noexcept { return false; }
      void await_suspend(std::coroutine_handle<>) const noexcept {}
      void await_resume() const noexcept {
        if constexpr (Traits::frame_provider::planned)
          detail::restore_current_frame_context(promise->frame_domain,
                                                promise->frame_reservation);
      }
    };

    initial_awaiter initial_suspend() noexcept { return {this}; }
    void return_void() noexcept {}

    void unhandled_exception() noexcept {
      if constexpr (Traits::error_mode == error_kind::fail_fast) {
        trap();
      } else if constexpr (Traits::error_mode ==
                           error_kind::exception_capture) {
        exception = detail::capture_current_exception();
      } else {
        static_assert(Traits::error_mode == error_kind::io_result);
        // Expected I/O failures are returned as values.  An exception means
        // the child did not construct its output slot, so fail before a parent
        // combinator can observe that slot.
        trap();
      }
    }

    struct decrement_awaiter {
      bool await_ready() const noexcept { return false; }
      std::coroutine_handle<> await_suspend(
          std::coroutine_handle<promise_type> h) noexcept {
        if constexpr (Traits::frame_provider::planned)
          detail::clear_current_frame_context();
        return h.promise().dc->decrement();
      }
      void await_resume() const noexcept {}
    };

    decrement_awaiter final_suspend() noexcept { return {}; }
  };

  std::coroutine_handle<promise_type> handle;

  explicit operator bool() const noexcept { return bool(handle); }
};

template <CoroTraits Traits>
void destroy_completed_fork(
    std::coroutine_handle<typename fork_task<Traits>::promise_type>
        h) noexcept {
  if (!h) return;
  auto owner = h.promise().owner;
  if (!owner) trap();
  // Combinator cleanup uses the normal destroy enqueue path inherited from the
  // recorded owner.  It must not hide blocking backpressure behind
  // wait_enqueue_* because await_resume()/cleanup may be running on the same
  // executor that needs to drain the destroy queue.
  owner.enqueue_destroy(h);
}

// ── value_fork ───────────────────────────────────────────────────
//
// Fork coroutine for non-void tasks.  co_awaits the child and
// placement-news the result into the pre-allocated slot, then
// sets the validity flag.

template <class T, CoroTraits Traits>
fork_task<Traits> value_fork(task<T, Traits> child, T* slot, bool* flag,
                             stop_token tok = {}) {
  if constexpr (Traits::cancellation == cancel_kind::stop_token) {
    child.set_parent_token(tok);
  }
  T result = co_await ogi::move(child);
  ::new (slot) T(ogi::move(result));
  *flag = true;
  co_return;
}

// ── void_fork ────────────────────────────────────────────────────
//
// Fork coroutine for void tasks.

template <CoroTraits Traits>
fork_task<Traits> void_fork(task<void, Traits> child, stop_token tok = {}) {
  if constexpr (Traits::cancellation == cancel_kind::stop_token) {
    child.set_parent_token(tok);
  }
  co_await ogi::move(child);
  co_return;
}

}  // namespace ogi::detail
