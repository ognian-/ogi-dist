# Executor

`ogi::Executor` is the common scheduling surface for coroutine executors.
`ogi::executor_ref` type-erases that surface for coroutine promises, I/O
environments, callbacks, and combinators.  Executors that opt in to the shared
core ABI can also publish owning `ogi::executor_handle` values for calls that
may outlive the public wrapper object.

## Executor concept

```cpp
template <class E>
concept Executor = requires(E& e, std::coroutine_handle<> h, size_t n) {
    { e.post(h) };
    { e.dispatch(h) } -> SameAs<std::coroutine_handle<>>;
    { e.running_in_this_thread() } -> SameAs<bool>;
    { e.enqueue_destroy(h) };
    { e.drain_destroy(n) } -> SameAs<size_t>;
};
```

| Operation | Semantics |
|-----------|-----------|
| `post(h)` | Enqueue `h` for later execution while the executor is accepting.  Never resumes inline.  This is a publication operation: short internal queue locks are allowed, but it must not wait for queued work to run, executor progress, or user code.  Compatibility wrappers trap on rejection. |
| `try_post(h)` | Non-throwing extension on project executors and `executor_handle`: return `true` only when `h` was accepted.  `false` leaves the caller owning `h`. |
| `dispatch(h)` | If the caller is already running on this executor, return `h` for symmetric transfer.  Otherwise follow the normal posting path, trap on `post` rejection, and return `std::noop_coroutine()`. |
| `running_in_this_thread()` | Query whether the calling thread is an executor-owned worker/reactor/strand drain thread. |
| `enqueue_destroy(h)` | Public/external enqueue of a final-suspended coroutine frame for executor-side destruction. |
| `enqueue_destroy_from_final_suspend(h)` | Internal final-suspend destroy path used by executor-owned coroutine final suspend; not part of the minimal concept but provided by project executors/refs. |
| `drain_destroy(n)` | Destroy up to `n` queued frames and return the count drained.  This is maintenance, not a work submission. |

Destroy-queue operations are part of the executor surface because `task` final
suspend and completed task/awaiter cleanup use the owner executor to reclaim
coroutine frames. Ordinary destruction of a live started task traps and never
waits. Custom executors used with `task` must provide equivalent support.

Blocking producer backpressure is not part of the Executor concept.  `post()`
is a short publication operation and compatibility wrappers trap on rejection;
they must not wait for queue capacity by blocking until executor progress frees
a slot.  Optional component-specific wait APIs are documented separately, such
as `mpsc_queue::wait_push()` / `wait_emplace()`, destroy-queue MPSC-lane
`wait_enqueue_*()`, and direct-object `strand::wait_post()`.  These extensions
are opt-in, have their own lifetime and independent-consumer-progress
preconditions, and are not exposed through generic `executor_ref` or
`executor_handle` scheduling.

### Resumption invariant

The handle-return dispatch contract enforces the resumption invariant: every
resume of a suspended coroutine is either a symmetric transfer (compiler-driven,
from an awaiter's `await_suspend` return value) or a queued `post` (executor
worker/reactor/drain pulls and resumes).  No executor implementation calls
`h.resume()` inline on an arbitrary caller's stack.

`dispatch(h)` first checks `running_in_this_thread()`.  The same-executor path
is not a submission, acquires no submit permit, and may return `h`.  The
off-executor path is a normal submission and follows the same close/rejection
policy as `post(h)`.

## Two-tier lifetime contract

The shutdown model now distinguishes object lifetime from executor-core
lifetime.

### Direct object calls

Direct calls such as `pool.try_post(h)` or `reactor.stop()` may race
`stop()`/`close()` only while the caller has an independent guarantee that the
public object is still alive and its most-derived destructor has not begun.  A
raw pointer/reference is never a valid way to race owner destruction.

For direct calls made while object lifetime is held:

- external submissions acquire a submit gate before touching queues, command
  queues, wake state, inboxes, or public destroy queues;
- the first stopper/closer closes the relevant submit gate(s), waits for active
  submitters, and only then publishes poison/stop wakes, joins threads, drains
  destroy queues, or tears down storage;
- concurrent `stop()`/`close()` callers wait until the stop owner finishes
  teardown rather than returning during teardown;
- calling `stop()`/`close()` from an executor-owned worker, reactor thread, or
  strand drain coroutine is unsupported and traps in this pass.

### Shared handle calls

`ex.share()` returns an owning `ogi::executor_handle` for every project executor
that opts in to the shared-core ABI. A handle retains the stable planned
executor core directly; it does not retain or dereference the public wrapper
object. Borrowed core backing must remain live through the final handle release;
an owning adapter reclaims its root at that point.
Handles may therefore race owner destruction when the handle was acquired before
destruction could begin.

Shared handle rules:

- `executor_handle` is copyable/movable and type-erased.
- `executor_handle::stop()` is mandatory, idempotent, waitable, and safe to
  race with owner destruction, other handle `stop()` calls, and direct
  `stop()` calls made while wrapper lifetime is guaranteed.
- `try_post()` through a handle returns `false` after stop or owner destruction.
  `post()` and the posting branch of `dispatch()` trap on the same rejection.
- Queries (`running_in_this_thread`, identity, capacity accessors on typed
  handles) and serialized `drain_destroy(n)` operate on the retained core and
  are not submit-gate rejections.
- Calls through a handle after owner destruction never touch wrapper storage or
  unmapped queue/worker memory; they operate on the retained stopped core.

Example producer pattern when the owner may be destroyed concurrently:

```cpp
ogi::thread_pool<> pool{4};
ogi::executor_handle workers = pool.share();

std::thread producer{[workers] {
  while (auto h = make_coroutine_handle()) {
    if (!workers.try_post(h)) {
      h.destroy();            // still owned by this thread on false
      break;
    }
  }
}};

// Another thread may call pool.stop() or destroy pool.  The producer holds the
// core alive and will eventually observe try_post() == false.
```

## Submission cutoff and rejection

A submit gate protects only short publication critical sections.  No permit is
held while user coroutine code runs.

| Term | Meaning |
|------|---------|
| Accepted submission | The call acquired the external submit permit before the gate closed and will finish queue/command/wake publication before stop proceeds. |
| Closed-gate rejection | The call observed the gate closed and returns `false` in `try_*` APIs, or traps in compatibility APIs such as `post()`, without touching queues/wake state and without consuming the handle. |
| Capacity rejection | The call acquired a permit and may inspect/probe queue state, but final capacity was unavailable.  It unwinds, publishes no work, performs no wake, returns `false`, and leaves the handle owned by the caller. |

Gate-acquiring APIs are public/handle `try_post`, `post`, off-executor
`dispatch`, WSE priority and targeted posting, public `enqueue_destroy`, reactor
public posts, reactor I/O start commands, reactor descriptor-cancel commands and
stop callbacks that publish commands, and strand `try_post`/close sequencing.

Non-gated paths include executor worker loops, stealing, queue popping,
parking/wake consumption, queries, identity comparisons, public/handle
`drain_destroy(n)`, and executor-internal final-suspend destroy enqueueing.

## Stop modes

All project executors use waitable drain-style shutdown.  Stop rejects new
external submissions after the close linearization point but may run already
accepted/resident work during the documented drain window.  In-flight user work
must not rely on posting fresh continuations back to the same executor after its
submit gate has closed; use `try_post()` and handle `false`.

| Component | Lifetime support | Stop/close summary |
|-----------|------------------|--------------------|
| `thread_pool` | `share() -> executor_handle`; lifetime-aware `executor_ref` | First stopper closes the external gate, waits active publishers, appends worker exit tokens after accepted FIFO work, joins workers, drains, closes/waits the internal final-suspend destroy gate, final-drains, then publishes stopped. |
| `io_thread` | `share() -> executor_handle`; `run()` captures lifetime-aware refs | Same drain-stop shape as `thread_pool` for blocking-work offload.  Accepted `run()` work may finish and hop back to its captured compute executor. |
| `work_stealing_executor` | `share() -> executor_handle`; `share_typed()` / `share_work_stealing()` return `work_stealing_executor::handle` | First stopper closes the external gate before publishing `stopping`, wakes all workers, workers drain resident deque/inbox/shared-queue work through a fresh post-stop empty scan, then stop joins and drains worker destroy queues. |
| `io_reactor` | `share()` / `reactor_executor() -> executor_handle`; descriptor state retains reactor core | Stop closes public and operation gates, waits submitters, traps if live I/O operations remain, wakes the reactor for final drain, joins, closes/waits internal final-suspend destroy, and final-drains. |
| `strand` | `share() -> executor_handle`; `strand<executor_handle>` owns its base handle | Close closes the strand gate, waits active posters, waits for the persistent drain coroutine to become idle, then destroys it.  `stop()` is an alias for `close()`. |

## Shared-core ABI

The public opt-in point is `ogi::executor_core_traits<remove_cv_t<E>>`.  The
primary template is disabled; custom executors keep legacy non-owning behaviour
unless they specialize this trait.

An enabled specialization provides:

```cpp
static constexpr bool enabled = true;
using core_type = /* stable retained core */;
static core_type* core(E&) noexcept;
static executor_core_vtable const* vtable() noexcept;
```

The vtable operates on the retained core pointer and contains retain/release,
stable identity, `try_post`, `post`, `dispatch`, `running_in_this_thread`,
public `enqueue_destroy`, internal `enqueue_destroy_from_final_suspend`,
serialized `drain_destroy(n)`, and mandatory waitable `stop()` hooks.

Shared cores use intrusive strong references.  The public wrapper owns one
strong reference.  Handles and lifetime-aware `executor_ref` copies retain the
same core.  Owner destruction stops/closes the core and releases only the owner
reference; the core is destroyed after the last owner, handle, and ref release.

## `executor_handle`

```cpp
class executor_handle {
public:
    executor_handle() noexcept;

    template <SharedExecutorCore E>
    explicit executor_handle(E& ex) noexcept;

    bool try_post(std::coroutine_handle<>) const noexcept;
    void post(std::coroutine_handle<>) const noexcept;
    std::coroutine_handle<> dispatch(std::coroutine_handle<>) const noexcept;
    bool running_in_this_thread() const noexcept;
    void enqueue_destroy(std::coroutine_handle<>) const noexcept;
    void enqueue_destroy_from_final_suspend(std::coroutine_handle<>) const noexcept;
    size_t drain_destroy(size_t) const noexcept;
    void stop() const noexcept;
    explicit operator bool() const noexcept;
};
```

The generic handle exposes the common unprioritized executor API.  WSE-specific
priority and targeted posting are intentionally on the typed owning
`work_stealing_executor<Traits, PageShift>::handle`, not on
`executor_handle`.

## `executor_ref`

`executor_ref` remains two pointers in size, but it is no longer always
non-owning.

```cpp
struct executor_ref {
    executor_ref() noexcept;
    executor_ref(executor_handle const&) noexcept;
    template <Executor E> executor_ref(E& ex) noexcept;

    void post(std::coroutine_handle<> h) const;
    std::coroutine_handle<> dispatch(std::coroutine_handle<> h) const;
    bool running_in_this_thread() const noexcept;
    void enqueue_destroy(std::coroutine_handle<> h) const;
    void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) const;
    size_t drain_destroy(size_t n) const;
    template <Executor E> bool refers_to(E const& ex) const noexcept;
    explicit operator bool() const noexcept;
};
```

- For executors that specialize `executor_core_traits`, construction stores the
  stable core pointer and retains it.  Copies/moves/destruction adjust the core
  reference count.  This is the path used by task promise owners,
  continuation executors, `io_env`, callbacks, and combinators.
- For `executor_handle` and typed owning handles, construction retains the
  underlying core directly; it never stores the address of the handle wrapper.
- For legacy/custom executors that do not opt in, construction stores the
  wrapper address and retain/release are no-ops.  Those refs keep the old
  external-lifetime precondition.

`same_executor(a, b)` and `executor_ref::refers_to()` compare stable identity
keys.  Opted-in executors compare core identity; legacy refs compare wrapper
address plus legacy type domain.  Reactor completion-target selection uses this
core-aware identity so a retained reactor core is recognized even if a public
wrapper has moved or been destroyed.

## `schedule_on` and `dispatch_on`

```cpp
schedule_on(ex);
dispatch_on(ex);
```

For `executor_handle`, `executor_ref`, and opted-in concrete executors, these
helpers store an `executor_ref` in the awaiter.  That ref retains the target
only when it is handle-backed or shared-core-backed; an `executor_ref` wrapping
a legacy executor remains non-owning.  Legacy non-opted-in `E&` overloads still
store a raw reference and require the executor object to outlive the awaiter and
posted continuation.

`schedule_on` always posts.  `dispatch_on` uses the same symmetric-transfer
`dispatch` semantics described above.

## Concrete executors

| Type | Header | Notes |
|------|--------|-------|
| `thread_pool<PageShift>` | `thread_pool.hpp` | Shared MPMC queue; shared core; permit-gated drain stop |
| `io_thread` | `coro/io_thread.hpp` | Blocking-work offload pool; shared core; permit-gated drain stop |
| `io_reactor` | `coro/io_reactor.hpp` | FreeBSD kqueue / Linux epoll reactor/executor; shared reactor core; public and operation gates |
| `work_stealing_executor<Traits, PageShift>` | `coro/work_stealing_executor.hpp` | WSE with shared core plus typed owning handle for priority/targeted APIs |
| `strand<Base, CapShift>` | `coro/strand.hpp` | Serialized adapter; shared strand core; `strand<executor_handle>` owns the base handle |
