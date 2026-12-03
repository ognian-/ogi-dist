# I/O Vocabulary Types

Lightweight types for I/O-aware coroutine programming: environment bundles,
error-carrying results, buffer descriptors, stream concepts, and the extended
`IoAwaitable` protocol.  The vocabulary is backend-neutral.  It is used by both
[`io_thread`](IO-THREAD.md) blocking-work offload and
[`io_reactor`](IO-REACTOR.md) descriptor awaiters.

`io_trait` is the libc-backed migration I/O-context trait bundle: it selects
`io_env` propagation, `stop_token` cancellation, errno-style `io_result`
values, and the explicitly named `hosted_frame_provider`. That provider uses
permitted libc backing and does not enable the separate `ogi::hosted` C++
compatibility policy. `planned_io_trait` preserves those choices while using
the current caller-owned frame domain. Neither makes
`io_thread` a readiness reactor; the concrete I/O facility is chosen by the
awaiter you call.

## io_env

```cpp
struct io_env {
    executor_ref executor;          // I/O executor/service context
    executor_ref compute_executor;  // preferred continuation target
    stop_token token;               // cancellation signal
    frame_domain_ref frame_domain;  // caller-owned coroutine-frame domain
};
```

Runtime context bundle propagated through the extended `IoAwaitable` protocol
and stored in `promise_fields` when `context_kind` is `io_env` or `both`.

For `io_thread::run()`, `executor` is the blocking-work offload executor and
`compute_executor` is where the coroutine resumes after the callable returns.
For `async_file_descriptor` reactor awaiters, `executor` is normally the
`io_reactor` service context and `compute_executor` is the preferred resumption
target after the I/O completion.  If `compute_executor` is absent, awaiters fall
back to `executor`; if that is also absent, reactor operations resume through
the descriptor's reactor-internal ready list.  `executor_ref` retains opted-in
shared cores when built from `ex.share()`/`executor_handle`; legacy/custom
executors remain non-owning.  In all cases, an external completion executor
must remain accepting until every reactor operation that targets it has
completed/cancelled and resumed its continuation.

`frame_domain` propagates the typed allocation domain used by planned I/O
coroutine frames and nested task creation. It may be empty for an explicitly
libc/POSIX-backed migration trait.

### Environment helpers

```cpp
io_env const* current_io_env() noexcept;

class scoped_io_env {
public:
    explicit scoped_io_env(io_env const*) noexcept;
    explicit scoped_io_env(io_env const&) noexcept;
    ~scoped_io_env() noexcept;
};

template <Executor E, class Callable>
void spawn_detached(E& exec, io_env const& env, Callable&& callable);

template <class Callable>
void spawn_detached(executor_handle const& exec,
                    io_env const& env, Callable&& callable);

template <Executor E, class Callable>
expected<void, resource_errc> try_spawn_detached(
    E& exec, io_env const& env, frame_reservation& reservation,
    Callable&& callable);
```

`scoped_io_env` installs an environment and its frame domain while constructing
or starting root I/O-context tasks, then restores both previous TLS values on
destruction.
`spawn_detached(exec, env, callable)` is the usual fire-and-forget root helper:
it installs the `io_env` pointer while invoking `callable`, captures the right
destroy owner, releases the returned task, and posts it to `exec`.  Passing an
`executor_handle` or handle-backed refs lets the task promise retain shared
executor cores.  The `io_env` object itself, its token storage, and any legacy
non-owning executors it references must still outlive every task and awaiter
that observes them.

The `try_spawn_detached` overload is the planned, fallible form. It admits a
lazy root factory only after the caller has reserved its frame, installs both
the environment and reservation during construction, and leaves the caller
owning the frame when queue submission is rejected.

## io_result

```cpp
template <class... Ts>
struct io_result {
    int ec;                    // errno-style error code (0 = native success)
    resource_errc resource;    // none, or planning/admission failure
    explicit operator bool() const noexcept;   // both channels are clear
    template <size_t I> auto& get() noexcept;
    template <size_t I> auto const& get() const noexcept;
};
```

Error-carrying result for I/O operations. Plain `int` preserves the native
errno channel (freestanding — no `std::error_code`), while `resource` reports
planning pressure without conflating it with an OS error. Variadic values use
inline recursive `io_result_storage`; the result owns no backing.

| Type | Fields | Use case |
|------|--------|----------|
| `io_result<>` | `ec` + `resource` | Operations with no return value |
| `io_result<size_t>` | `ec` + byte count + `resource` | Read/write byte counts |
| `io_result<A, B, ...>` | `ec` + positional values + `resource` | Multi-value results |

Access values by index: `result.get<0>()`.

`resource_errc::none` is the normal value. Reactor operation-pool exhaustion
returns `ec == EAGAIN` and `resource == resource_errc::capacity_exhausted` so
legacy errno-only callers still see an error and planning-aware callers can
apply their selected backpressure policy. `operator bool()` is true only when
`ec == 0` and `resource == resource_errc::none`.

## Buffers

```cpp
using mutable_buffer = span<byte>;
using const_buffer = span<byte const>;
```

Buffers are non-owning spans with `.data` and `.count` fields (plus normal
`span` helpers such as `size()` and `subspan()`).  Reactor read/write awaiters
require the pointed-to memory to remain valid until the await completes.

`async_file_descriptor::readv` and `writev` accept a span of these descriptors.
They copy at most eight descriptors before suspension, but the referenced byte
ranges remain caller-owned. See [Bounded socket and scatter/gather
I/O](SOCKET-IO.md).

## IoAwaitable Concept

```cpp
template <class A>
concept IoAwaitable =
    requires(A& a, std::coroutine_handle<> h, io_env const* env) {
        { a.await_ready() } -> SameAs<bool>;
        { a.await_suspend(h, env) };
        { a.await_resume() };
    };
```

Extends the standard C++20 awaitable protocol with a two-argument
`await_suspend(handle, io_env const*)`.  The `io_env` pointer is injected by the
promise's `await_transform` when `context_kind` is `io_env` or `both`.

This allows I/O awaitables to receive the executor, stop token, and frame
allocator without storing them in user code — the environment flows through the
coroutine chain.

Cancellable awaiters that race an OS completion against a stop request use
`detail::race_state` in [STOP-TOKEN](STOP-TOKEN.md) as the single-winner CAS
building block.  Reactor readiness/read/write awaiters use it to ensure
completion and cancellation never post two continuations.

## AsyncReadStream / AsyncWriteStream

```cpp
template <class S>
concept AsyncReadStream = requires(S& s, mutable_buffer buf) {
    { s.read_some(buf) } -> IoAwaitable;
};

template <class S>
concept AsyncWriteStream = requires(S& s, const_buffer buf) {
    { s.write_some(buf) } -> IoAwaitable;
};
```

Protocol concepts for partial read/write awaiters.  On FreeBSD and Linux,
`async_file_descriptor` satisfies both concepts for validated nonblocking
sockets and pipes/FIFOs; Linux also supports `eventfd`.  Unsupported descriptor
kinds, including regular files, should use `io_thread::run()` for blocking
offload instead.

Each operation returns an `IoAwaitable` that reports a partial byte count via
`io_result<size_t>`.

The raw socket extensions intentionally remain concrete
`async_file_descriptor` operations rather than pretending that every stream can
accept, connect, or scatter/gather. Higher-level protocol concepts can compose
those facilities when they also specify address, ownership, and retry policy.

## Integration with task

When `context_kind != tls_only`, the task's `await_transform_mixin` detects
whether a `co_await`ed expression resolves to an `IoAwaitable` or a plain
awaiter:

- **IoAwaitable** → wrapped with `io_transform_awaiter`, which passes
  `io_env const*` to the two-argument `await_suspend` and restores TLS in
  `await_resume`.
- **Plain awaitable** → wrapped with `tls_restore_awaiter`, which only restores
  TLS in `await_resume`.
