#pragma once

namespace ogi {

// Tag selecting per-waiter current-executor capture for coroutine sync
// primitives that provide a capture-mode constructor/options field.  Capture
// mode is explicit: unbound constructors/options (no executor_ref and no
// capture tag/flag) keep inline wakeups, and executor_ref constructors/options
// keep one primitive-wide bound executor.
struct capture_current_executor_t {
  explicit capture_current_executor_t() = default;
};

inline constexpr capture_current_executor_t capture_current_executor{};

}  // namespace ogi
