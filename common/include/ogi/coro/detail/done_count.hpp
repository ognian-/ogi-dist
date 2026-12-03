#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/type_traits.hpp>
namespace ogi::detail {

// ── done_count ───────────────────────────────────────────────────
//
// Atomic completion counter for group coordination (when_all,
// when_any).  Each child calls decrement() on completion.  The
// child whose decrement reaches zero resumes the parent via
// symmetric transfer.

struct done_count {
  size_t count;
  std::coroutine_handle<> parent;

  std::coroutine_handle<> decrement() noexcept {
    auto prev = atomic_fetch_sub(&count, size_t{1}, memory_order::acq_rel);
    if (prev == 1) return parent;
    return std::noop_coroutine();
  }
};

}  // namespace ogi::detail
