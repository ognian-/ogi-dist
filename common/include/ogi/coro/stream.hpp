#pragma once

#include <coroutine>

#include <ogi/coro/buffer.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/concepts.hpp>

namespace ogi {

// ── IoAwaitable ──────────────────────────────────────────────────
//
// Extends the standard awaitable protocol with a two-argument
// await_suspend(handle, io_env const*).  The io_env pointer
// is injected by the promise's await_transform when context_kind
// is io_env or both.

template <class A>
concept IoAwaitable =
    requires(A& a, std::coroutine_handle<> h, io_env const* env) {
      { a.await_ready() } -> SameAs<bool>;
      { a.await_suspend(h, env) };
      { a.await_resume() };
    };

// ── AsyncReadStream / AsyncWriteStream ───────────────────────────
//
// Protocol concepts for I/O awaitables.  On FreeBSD, async_file_descriptor
// provides readiness-backed partial read_some()/write_some(); io_thread remains
// blocking callable offload rather than a readiness/completion backend.

template <class S>
concept AsyncReadStream = requires(S& s, mutable_buffer buf) {
  { s.read_some(buf) } -> IoAwaitable;
};

template <class S>
concept AsyncWriteStream = requires(S& s, const_buffer buf) {
  { s.write_some(buf) } -> IoAwaitable;
};

}  // namespace ogi
