#pragma once

#include <ogi/coro/stop_token.hpp>

namespace ogi {

// ── cancel_point ────────────────────────────────────────────────
//
// Marker type for cooperative cancellation checks.  Intercepted
// by await_transform in the task's promise when cancellation is
// active (cancel_kind::stop_token).
//
// Usage:
//   if (co_await cancel_point{}) co_return error_value;
//
// Never suspends — it is a pure check.

struct cancel_point {};

namespace detail {

struct cancel_point_awaiter {
  stop_token token;

  bool await_ready() const noexcept { return true; }
  void await_suspend(std::coroutine_handle<>) const noexcept {}
  bool await_resume() const noexcept { return token.stop_requested(); }
};

}  // namespace detail

}  // namespace ogi
