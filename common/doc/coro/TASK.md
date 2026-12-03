# task

`ogi::task<T, Traits>` is the core coroutine type.  It represents a lazy,
move-only computation that produces a value of type `T` (or `void`) when
started directly or by `co_await`.  Behaviour is selected at compile time by
`Traits`.

## Template Parameters

| Parameter | Constraint | Default | Meaning |
|-----------|------------|---------|---------|
| `T` | Movable type, or `void` | | Return type |
| `Traits` | `CoroTraits` | `cpu_trait` | Behaviour configuration |

## Design Overview

`promise_type` composes three bases:

```
promise_type
├── promise_fields<Traits>                    (owner, continuation, lifecycle state)
├── detail::return_mixin<T>                   (result storage)
└── detail::await_transform_mixin<Traits, P>  (optional co_await interception)
```

The `task` object itself owns one `std::coroutine_handle<promise_type>` until
the handle is released, awaited, or destroyed.

## Promise Fields

`promise_fields<Traits>` uses `[[no_unique_address]]` with tagged
`empty_field<Tag>` placeholders to eliminate trait-disabled members.

| Field | Type | Present when | Purpose |
|-------|------|--------------|---------|
| `owner` | `executor_ref` | Always | Creation-time destroy owner |
| `continuation` | `std::coroutine_handle<>` | Always | Awaiting parent coroutine |
| `next_destroy` | `std::coroutine_handle<>` | Always | Intrusive destroy-queue linkage |
| `final_state.word` | `uint32_t` | Always | Atomic final-suspend/waiter protocol |
| `started` | `uint8_t` | Always | Set when the initial awaiter resumes |
| `continuation_executor` | `executor_ref` | `scheduler != inline_only` | Executor used to post `continuation` |
| `continuation_dispatch` | `uint8_t` | `scheduler != inline_only` | Final suspend may dispatch this known-safe same-executor continuation |
| `stop_source_` | `stop_source` | `cancellation = stop_token` | Promise-local cancellation source |
| `token` | `stop_token` | `cancellation = stop_token` | Effective token from `stop_source_` |
| `parent_stop_callback_` | `optional<stop_callback<...>>` | `cancellation = stop_token` | Bridge from one parent/env token into `stop_source_` |
| `parent_token_state_` | `uint8_t` | `cancellation = stop_token` | Atomic pre-start parent-token configuration gate |
| `priority` | `priority_t` | `priority > 1` | Scheduling priority metadata |
| `env` | `io_env const*` | `context in {io_env, both}` | I/O environment pointer |
| `exception` | `detail::captured_exception` (`std::exception_ptr` under `ogi::hosted`) | hosted `error_mode = exception_capture` | Captured unhandled coroutine exception; strict/non-hosted layouts use an empty placeholder because the trait choice is rejected |

`executor_ref` values in the promise are lifetime-aware when they are built
from an opted-in executor or an `executor_handle`: they retain the executor core
while the promise stores them.  For legacy/custom executors that do not
specialize `executor_core_traits`, the same fields remain non-owning raw-wrapper
refs and keep the old external-lifetime precondition.

For cancellation-enabled traits, `token` is initialized from the
promise-local `stop_source_`.  Parent or `io_env` cancellation is connected by
`set_parent_token(stop_token)`, which may be used only before the task starts;
it atomically claims the parent-token configuration slot, deregisters any
previous parent bridge, ignores default/self tokens, and relies on
`stop_callback`'s immediate invocation for already-stopped parents.  Starting a
task atomically closes that configuration slot; concurrent or post-start
`set_parent_token()` use traps instead of racing final-suspend cleanup.  The
bridge is deregistered at final suspend before completion is published, so a
completed-but-not-yet-drained frame does not keep a callback registered in the
parent source.  Direct assignment to `promise.token` is implementation poking
and is not a supported way to wire cancellation.

`cpu_trait` is not a one-pointer promise: it carries the owner,
continuation, destroy linkage, final-state word, `started`, and continuation
executor storage.  The current size check is intentionally a lower bound:

```cpp
static_assert(sizeof(promise_fields<cpu_trait>) >=
              4 * sizeof(std::coroutine_handle<>));
```

## Owner Capture

The promise constructor stores `detail::current_owner_for_traits<Traits>()` in
`owner`.

- `inline_trait` tasks use a process-local inline destroy owner.
- Non-inline tasks require a current executor owner in TLS.  Executor workers
  install this owner while running.  Off-worker fire-and-forget creation should
  use `spawn_detached(exec, callable)` or `spawn_detached(exec.share(),
  callable)`, which installs the executor while the task is constructed.
- Missing owner information for non-inline traits traps rather than producing a
  task with unknown destroy ownership.

When the current owner is an `executor_handle` or an opted-in project executor,
the stored owner `executor_ref` retains the shared core directly and may outlive
the public wrapper.  When the current owner is a legacy/custom executor that has
not opted in, the owner ref is non-owning and that executor object must outlive
tasks whose frames may still complete or be destroyed through it.

## Result Storage

For non-void `T`, `detail::return_mixin<T>` stores the result in
`ogi::optional<T>` and `return_value` emplaces into that storage.  For `void`,
the mixin provides `return_void()` only.

## Lifecycle

```cpp
explicit task(std::coroutine_handle<promise_type> h) noexcept;
task(task&& o) noexcept;
task& operator=(task&& o) noexcept;
~task();
task(const task&) = delete;
task& operator=(const task&) = delete;

std::coroutine_handle<promise_type> handle() const noexcept;
std::coroutine_handle<promise_type> release() noexcept;
void join_and_destroy() noexcept;           // explicit unbounded compatibility join
void set_final_completion(final_completion) noexcept; // pre-start scope hook
void set_parent_token(stop_token) noexcept; // stop-token traits only
bool request_cancel() noexcept;             // stop-token traits only

template <class T, CoroTraits Traits = cpu_trait>
class joining_task; // explicitly blocking compatibility owner
```

Tasks are lazy: `initial_suspend()` always suspends.  The initial awaiter's
`await_resume()` marks `started = 1` and restores `io_env` TLS for
`io_env`/`both` context traits.

For stop-token traits, `set_parent_token(tok)` is the supported way to link an
unstarted child task to a parent cancellation domain.  It is a no-op on a
moved-from task, may be called repeatedly before start, and traps on concurrent
or post-start use.  `request_cancel()` requests the promise-local source and
returns `true` only for the first successful request; it returns `false` for a
moved-from task or an already-requested source.  Calling `request_cancel()`
before start is valid: the later-started coroutine observes the request through
`cancel_point` and stop-token-aware awaiters.

Destroying or overwriting a `task` releases its owned handle via the current
final-state protocol:

- Never-started tasks are destroyed immediately.
- Destroying a started, unfinished task is a lifetime-contract violation and
  traps. Ordinary task destruction never requests cancellation or waits.
- Completed async tasks are destroyed by the executor destroy queue.  If no
  waiter was installed, final suspend enqueues the frame.  If a waiter was
  installed, the awaiter/task release path enqueues it after reading the result.
- Inline-only tasks use the inline destroy owner and may destroy synchronously.

`join_and_destroy()` is the explicit compatibility escape hatch: it requests
cooperative cancellation where available and may wait forever before enqueueing
destruction. `joining_task<T, Traits>` owns a task and calls that operation in
its deliberately named destructor. New planned code should instead transfer a
child into `task_scope`, `task_group`, an rvalue `co_await`, or a detached root;
scope joins make outstanding state and deadlines observable.

A task that is scheduled as a detached/root coroutine by posting its raw handle
must transfer ownership with `release()`; use `spawn_detached()` for the common
callable-to-executor path.  If an async root is started while a `task` object
still owns the handle and no waiter is installed, final suspend enqueues the
frame for destruction.  The remaining `task` object is safe to destroy only
before the owner drains that destroy queue; after the frame is drained, retaining
or destroying that handle-owning object would access a dangling coroutine
handle.  Awaiting a task installs the waiter protocol and avoids this no-waiter
root ownership case.

## `co_await` Protocol

```cpp
awaiter operator co_await() && noexcept;
```

The awaiter performs symmetric transfer into the child body:

1. `await_ready()` returns `false`.
2. `await_suspend(parent)` stores `parent` in the child's `continuation`.
   For non-inline traits it also selects `continuation_executor` from the
   parent promise owner when available, otherwise from the child owner, chooses
   the continuation policy described below, and installs the final-state waiter
   protocol.
3. `await_suspend` returns the child handle, allowing the compiler to transfer
   directly into the child coroutine body.
4. Final suspend publishes the done state before it posts the continuation, so
   `await_resume()` performs an acquire check and never waits. Under explicit
   `ogi::hosted`, `error_mode = exception_capture` rethrows any captured child
   exception; otherwise it moves the result from the child promise. For `void`,
   it returns nothing when no exception is rethrown.
5. The awaiter's destructor enqueues the child frame for destruction when the
   waiter protocol made it responsible for that enqueue. For an admitted
   same-executor dispatch edge, the resumed parent instead destroys the now
   final-suspended child directly; this avoids a destroy-queue operation on
   every homogeneous task edge. Destroying an awaiter while its child is still
   in flight traps; it never hides a join.

For non-inline tasks, direct dispatch is selected only when both the parent and
child are known `ogi::task` promises, both traits explicitly select
`continuation_policy::same_executor_dispatch`, both traits have exactly one
priority level, and both owners identify the same executor core. A scheduled
policy on either side, an unknown/custom parent promise, a priority-capable
trait, or different executor identity forces the normal post path. This makes
affinity, priority, and fairness transitions observable choices rather than an
accidental property of the completing thread.

## `final_suspend`

`final_awaiter<Traits>` publishes coroutine completion and coordinates
continuation posting and frame destruction.

For non-inline scheduler traits:

1. Copy `owner`, `continuation`, `continuation_executor`, and
   `final_completion_` out of the promise.
2. Release-publish the done bit in `final_state.word`. If no waiter owns the
   frame, enqueue it on `owner`. If an awaiter owns it, leave destruction to
   that awaiter. A native futex wake is issued only when the separate
   sleeper-present bit says an explicit blocking join may be parked.
3. Fire `final_completion_` after done publication and no-waiter ownership
   transfer. A scope completion observer can therefore release its record
   without racing an unpublished task frame.
4. If there is a continuation, call `dispatch()` only for the explicitly
   admitted same-executor policy above. Otherwise post it to
   `continuation_executor` when set, or to `owner`.
5. Return the handle selected by `dispatch()` or `std::noop_coroutine()`.
   `Executor::dispatch()` preserves the executor resumption invariant: it may
   return the handle for symmetric transfer only while already executing in
   that same executor, and otherwise schedules it.

The executor references used here retain shared cores when their targets opted
in to the shared-core ABI; legacy refs remain non-owning.  Posting a
continuation requires the selected executor to still be accepting.  Concrete
drain-stop executors separately allow internal final-suspend destroy enqueueing
during their stop drain window, including from a foreign worker, until their
internal final-suspend gate closes.

For `inline_only` traits, `final_awaiter` updates the same state word, performs
any inline result transfer/destruction, fires completion, and returns the
continuation handle for symmetric transfer.

The final-state word encodes:

| State | Meaning |
|-------|---------|
| `0` | Body in flight, no waiter |
| `1` | Body in flight, waiter installed |
| `2` | Body done, no waiter |
| `3` | Body done, waiter installed |

Bit 2 (value `4`) is a transient sleeper-present flag used only by
`join_and_destroy()` and `joining_task`. A blocking join atomically registers
that flag before attempting a kernel wait and clears it after every return.
Thus `5` means waiter-owned/in-flight/may-sleep and `7` means
waiter-owned/done/may-sleep during the completion race; neither is a stable
post-join state. Completion wakes exactly when it observes the flag. Completion
before registration is instead detected by the joiner's atomic state update,
so it cannot sleep on a stale value and requires no wake syscall.

## Error Handling

`unhandled_exception()` behaviour is gated by `Traits::error_mode`:

| Mode | Current action |
|------|----------------|
| `fail_fast` | `trap()` immediately |
| `exception_capture` | Available only with `ogi::hosted`; store `std::current_exception()` and rethrow from task/combinator await-resume paths |
| `io_result` | Expected errors are values; an unexpected C++ exception traps before inactive result storage can be observed |

`CoroTraits` rejects `exception_capture` unless
`OGI_HOSTED_CXX_RUNTIME=1`. The predefined `hybrid_trait` therefore uses
`fail_fast` in strict/default builds and changes to `exception_capture` only
for a consumer that explicitly links `ogi::hosted`. The compatibility wrapper
does not declare or reference `std::exception_ptr` in strict artifacts.

## Frame Allocators

`promise_type::operator new` and `operator delete` delegate to
`Traits::frame_provider`. The planning-first `planned_frame_provider` consumes
the current caller-owned `frame_domain` or `frame_reservation`; its allocation
footer returns frames to that domain from any thread. Allocation failure creates
an empty `task`, so lazy factory APIs can return a typed resource error without
executing a coroutine body.

The named `planned_cpu_trait`, `planned_io_trait`, `planned_hybrid_trait`,
`planned_compute_trait`, and `planned_inline_trait` bundles select that
provider. The unprefixed bundles use explicitly named libc/POSIX-backed
`hosted_*_frame_provider` types as migration adapters. Those provider names do
not enable the separate `ogi::hosted` C++ compatibility policy. See
[Frame Allocators](FRAME-ALLOCATORS.md) for exact
requirements, reservations, oversize policies, and admission accounting.

When `OGI_CORO_DEBUG_ALLOC` is defined, an atomic `coro_alloc_count` is
incremented on allocation and decremented on deallocation.

## TLS Restoration and `await_transform`

When cancellation is enabled or `context != tls_only`,
`await_transform_mixin` intercepts `co_await` expressions.

It provides:

1. Exact `cancel_point` interception when `cancellation = stop_token`.
2. Parent-token bridging for awaitables that provide `set_parent_token`.
3. Standard awaiter resolution (`operator co_await` member, ADL, or direct).
4. TLS restoration wrappers for non-`tls_only` contexts:
   - `tls_restore_awaiter` for ordinary awaitables;
   - `io_transform_awaiter` for `IoAwaitable`, passing `io_env const*` into
     the awaiter's two-argument `await_suspend`.

Both wrappers restore `tls_io_env_key_` in `await_resume()` when an environment
pointer is present. For planned traits they also restore the promise's captured
frame domain, including after a cross-thread resume, so nested coroutine
creation stays attributed to the same runtime. For stop-token I/O tasks, the
`IoAwaitable` may receive a frame-local `io_env` copy whose token is the
promise-local effective token; TLS restoration still uses the original
environment pointer.

## HALO (Heap Allocation Elision)

```cpp
#if __has_cpp_attribute(clang::coro_await_elidable)
#define OGI_CORO_AWAIT_ELIDABLE [[clang::coro_await_elidable]]
#endif
```

The `task` class is annotated when the compiler supports the attribute.  The
compiler may then elide heap allocation for directly awaited temporary child
tasks.

## Shutdown / progress contract

A task frame may use its stored executors in two places:

- final suspend posts a continuation and/or enqueues the completed frame for
  destruction;
- explicit `join_and_destroy()` or `joining_task` may wait for final suspend and
  then enqueue through the owner.

The stored `executor_ref` values own lifetime only for targets that opted in to
`executor_core_traits` or were supplied through `executor_handle`; legacy/custom
executors remain non-owning.

Therefore:

- destroying a never-started task is immediate and does not require executor
  progress;
- destroying a completed task object before its frame has been drained is O(1)
  plus any required destroy-queue enqueue; a no-waiter async root whose frame
  was already drained must have transferred ownership with `release()`;
- destroying a started, unfinished ordinary task traps immediately; only the
  explicitly named compatibility join APIs may block indefinitely;
- a retained core prevents use-after-free, but it does not make continuation
  posting to a stopped executor succeed.  Drain-stop executors may drain
  already accepted work and allow internal final-suspend destroy enqueueing
  during their documented window, but they still reject new external
  continuation posts after the submit gate closes;
- `spawn_detached(ex.share(), callable)` and `spawn_detached(handle, env, ...)`
  are the preferred root-spawning APIs when the public executor wrapper may be
  destroyed before the task frame is destroyed;
- Stop-token promises own a local `stop_source`; parent/env tokens may request
  it before start, `task::request_cancel()` requests it explicitly, and the
  compatibility join owner requests it before its unbounded join.

Do not race task destruction or task final-suspend progress with executor
stop/destruction beyond the owning executor's documented drain contract.  Use
shared handles/refs for lifetime, and still await/join or otherwise arrange for
continuation posts to occur before their target executor stops accepting.

## Thread Safety

`task` is move-only and single-owner.  Concurrent access to the same `task`
object is undefined behaviour.  After `release()` or rvalue `co_await`, the
`task` object no longer owns the handle.

## Complexity

| Operation | Time |
|-----------|------|
| Construction | O(1) |
| Move | O(1) plus release of the old destination handle |
| Same-executor admitted `co_await` edge | O(1), one dispatch/symmetric transfer, no continuation queue or futex wake, inline child-frame destruction |
| Scheduled/cross-executor `co_await` edge | O(1), plus one continuation post; no futex wake unless an explicit blocking join registered a sleeper |
| Never-started destruction | O(1) |
| Started unfinished ordinary destruction | O(1) fail-fast trap; never waits |
| `join_and_destroy()` / `joining_task` cleanup | Unbounded compatibility join; stop-token tasks request cancellation first; requires owner executor progress |
| Completed destruction | O(1), plus executor destroy-queue enqueue when the task/awaiter owns that enqueue |
