#pragma once

#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/frame_domain.hpp>
#include <ogi/coro/stop_token.hpp>
#include <ogi/pthread/key.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// ── io_env ───────────────────────────────────────────────────────
//
// Lightweight I/O environment bundle carrying runtime context for generic
// I/O-context coroutines, including io_thread blocking offload and reactor
// IoAwaitable implementations.  Propagated through the extended IoAwaitable
// protocol and stored in promise_fields when context_kind is io_env or both.
// The executor_ref fields are lifetime-aware when constructed from shared
// handles; the io_env object itself is still observed by pointer and must
// outlive tasks/awaiters that use it.

struct io_env {
  executor_ref executor;          // I/O executor/service context
  executor_ref compute_executor;  // preferred continuation target
  stop_token token;               // cancellation signal
  frame_domain_ref frame_domain;  // plan-owned coroutine frame domain
};

inline io_env make_io_env(executor_ref executor, stop_token token = {},
                          frame_domain_ref frame_domain = {}) noexcept {
  return io_env{ogi::move(executor), executor_ref{}, token, frame_domain};
}

inline io_env make_io_env(executor_ref executor, executor_ref compute_executor,
                          stop_token token = {},
                          frame_domain_ref frame_domain = {}) noexcept {
  return io_env{ogi::move(executor), ogi::move(compute_executor), token,
                frame_domain};
}

namespace detail {

// TLS slot used while constructing and initially/resumed-running I/O-context
// tasks.  Public code should use current_io_env() / scoped_io_env rather than
// reaching into detail.
inline process_thread_key<io_env const> tls_io_env_key_{};

}  // namespace detail

inline io_env const* current_io_env() noexcept {
  return detail::tls_io_env_key_.get();
}

class scoped_io_env {
  io_env const* previous_;
  scoped_frame_domain frame_domain_guard_;

 public:
  explicit scoped_io_env(io_env const* env) noexcept
      : previous_{current_io_env()},
        frame_domain_guard_{env ? env->frame_domain : frame_domain_ref{}} {
    detail::tls_io_env_key_.set(env);
  }

  explicit scoped_io_env(io_env const& env) noexcept : scoped_io_env{&env} {}

  scoped_io_env(scoped_io_env const&) = delete;
  scoped_io_env& operator=(scoped_io_env const&) = delete;

  ~scoped_io_env() noexcept { detail::tls_io_env_key_.set(previous_); }
};

}  // namespace ogi
