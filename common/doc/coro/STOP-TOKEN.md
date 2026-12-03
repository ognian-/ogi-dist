# Cancellation: stop_token and stop_source

Freestanding cooperative cancellation primitives.  `stop_source` owns the shared
stop state inline.  `stop_token` is a one-pointer non-owning observer.
`stop_callback<Callback>` provides zero-allocation RAII callback registration.

## Memory layout

`stop_state` is owned inline by `stop_source` (never heap-allocated):

```text
stop_state
┌───────────┬──────────┬────────────┐
│ stopped_  │ lock_    │ callbacks_ │
│ uint8     │ spinlock │ list head  │
└───────────┴──────────┴────────────┘
```

Each registered callback object stores its intrusive node inline:

```text
stop_callback_base
┌────────┬─────────┬────────┐
│ next_  │ invoke_ │ state_ │
└────────┴─────────┴────────┘
```

`state_` is per callback node:

- `registered` — linked in `stop_state::callbacks_`.
- `deregistered` — erased before stop or never linked.
- `committed` — drained by `request_stop()` and will be invoked.
- `running` — currently inside `Callback::operator()`.
- `done` — invocation complete.

There is no global "some callback is invoking" byte.  Destructor decisions are
keyed to the callback object's own node state.

## stop_source

```cpp
class stop_source {
    stop_source() noexcept;
    ~stop_source() noexcept;
    bool request_stop() noexcept;
    bool stop_requested() const noexcept;
    stop_token get_token() noexcept;
};
```

Non-copyable, non-movable (tokens point to `&state_`).  Destroying a source
while callbacks are still registered in its list is a lifetime bug and traps.
Outstanding `stop_token`s are non-owning and cannot be detected by the source
destructor.

### request_stop

1. Acquire the spinlock.
2. If already stopped, release and return `false`.
3. Set `stopped_` to 1 (release).
4. Drain the entire callback list.
5. While still under the lock, mark every drained node `committed`.
6. Release the spinlock.
7. Walk the drained list sequentially.  For each node: mark `running`, invoke
   the callback, then mark `done`.
8. Return `true`.

Callbacks are invoked **outside** the spinlock to prevent stop-state deadlock.
Because every drained node is first marked `committed` under the lock, a racing
callback destructor cannot return before a later sequential invocation uses that
callback object's inline storage.

## stop_token

```cpp
class stop_token {
    stop_token() noexcept;
    explicit stop_token(detail::stop_state* s) noexcept;
    bool stop_requested() const noexcept;
    bool stop_possible() const noexcept;
};
```

One pointer.  `sizeof(stop_token) == sizeof(void*)`.  Cheap to copy.
`stop_requested()` performs an atomic acquire load on `stopped_`.
`stop_possible()` returns `true` if the token was created from a source
(non-null state pointer).

## stop_callback

```cpp
template <class Callback>
class stop_callback {
    template <class C>
    explicit stop_callback(stop_token tok, C&& cb) noexcept;
    ~stop_callback() noexcept;
};
```

Zero-allocation RAII registration.  Derives from `stop_callback_base`
(intrusive singly-linked list node with type-erased `invoke_` pointer).

### Constructor

- If the token is default/null, the node remains `deregistered`.
- Otherwise acquire the source spinlock.
- If the source is already stopped: release the lock, invoke the callback
  synchronously, mark this node `done`, and do not link it.
- Otherwise mark this node `registered` and link it at the head of the callback
  list.

The already-stopped-token path is covered by the same callback-body no-block
contract as invocation from `request_stop()`.

### Destructor

- If this node is already `deregistered` or `done`, return without touching the
  source.
- If this node appears `registered`, acquire the source spinlock.  If it is
  still registered and can be erased from the list, mark it `deregistered`,
  release the lock, and return.
- Otherwise the node was drained by `request_stop()`.  Wait only for this node's
  state to become `done`.

Once `done` is visible, the destructor does not consult `stop_state`; this lets
post-drain callback objects outlive the source.  A destructor for a committed
but not-yet-invoked node may still wait behind earlier callbacks in
`request_stop()`'s sequential order.  The wait is bounded/trapping so a callback
that blocks indefinitely is diagnosed instead of spinning forever.

## Callback-body no-block contract

`stop_callback` stores the callback object inline, so once `request_stop()` has
committed to invoking a node, that object must remain alive until its own
invocation reaches `done`.  To keep RAII destruction bounded in valid programs,
all library stop-callback bodies obey this contract, and user callbacks passed
to this zero-allocation type are expected to do the same:

- Do not wait for task completion, executor/reactor progress, another stop
  operation to finish, condition variables, sleeps, or joins.
- Do not stop executors/reactors from the callback body.
- Do not resume user coroutines inline and do not call arbitrary user code.
- Do not acquire locks that can be held by the stopped operation while it is
  suspended or by user code called from that operation.  Short internal
  publication locks are permitted only when they protect in-memory publication
  state, are never held across waits/executor progress/I/O completion/user code,
  and do not depend on the stopped operation running to release them.
- Prefer atomic state publication and `try_*`/coalescing queue publication when
  failure can be represented.
- Calling another `stop_source::request_stop()` is acceptable only when every
  callback registered on that source also satisfies this no-block contract.

A callback that posts a handle may use fail-fast `post()` when rejection is
already a shutdown/lifetime contract violation and there is no callback-local
failure path.  `resume_via_post` and `resume_via_post_ref` call the executor's
`post()` implementation; for legacy/custom executors this is user-provided
`E::post()`, so using those callbacks relies on the `Executor` post contract:
enqueue-only, no inline resume, and no waits on executor progress or user code.

The reactor descriptor I/O stop callback is a publication callback: it may take
short internal mutexes for the descriptor pending slot and cancel-command queue,
but those locks are not held across I/O completion, executor progress, stop
completion, or user code.  It publishes or coalesces cancellation and returns;
it does not wait for the I/O operation to complete.

## resume_via_post

```cpp
template <Executor E = executor_ref>
struct resume_via_post {
    executor_ref ex;
    std::coroutine_handle<> h;

    resume_via_post(E& executor, std::coroutine_handle<> h) noexcept;
    resume_via_post(E* executor, std::coroutine_handle<> h) noexcept;
    resume_via_post(executor_ref executor, std::coroutine_handle<> h) noexcept;

    void operator()() const noexcept;  // ex.post(h)
};
```

Stop callback that posts a coroutine handle through an `executor_ref`.  It never
resumes inline, waits for queued work, or stops an executor, which prevents
reentrancy and TLS corruption when used from within `request_stop()`.  It does
call the executor's `post()` implementation; for legacy/custom executors that do
not specialize `executor_core_traits`, this is user-provided `E::post()` and the
stored ref remains non-owning with the old external-lifetime precondition.
`post()` is intentionally fail-fast here: a rejected resume has no callback-local
error path and indicates a violated executor shutdown/lifetime contract.

`resume_via_post_ref` is the fixed `executor_ref` variant with the same
callback-body contract.

## cancel_point

```cpp
struct cancel_point {};
```

Marker type intercepted by `await_transform` in the task's promise when
`cancellation = stop_token`.  Usage:

```cpp
if (co_await cancel_point{}) co_return error_value;
```

The resolved `cancel_point_awaiter` never suspends (`await_ready()` returns
`true`).  `await_resume()` returns `bool`: `token.stop_requested()`.

## race_state

```cpp
enum class race_state : magic::uint8_t {
    idle = 0,
    completed = 1,
    cancelled = 2
};

bool race_claim(magic::uint8_t* state, race_state desired) noexcept;
```

CAS-based race resolution for cancellable I/O awaiters.  `io_thread` remains
blocking-work offload, not an OS readiness/completion backend, but
`io_reactor` descriptor awaiters consume `race_state` directly.  Normal
backend/syscall completion and stop-token or descriptor cancellation both
attempt CAS from `idle`; the loser becomes a no-op, preventing double-resume
and duplicate continuation posts.

## Thread safety

- `stop_requested()` — lock-free atomic load, safe from any thread.
- `request_stop()` — serialized by the source spinlock for stop publication and
  list drain; callback bodies run outside that lock.
- `stop_callback` constructor/destructor — serialized with list mutation by the
  source spinlock.
- Callback invocation lifetime — serialized with the callback object's
  destructor by that node's own `state_` word.

## Memory ordering

| Operation | Ordering | Rationale |
|-----------|----------|-----------|
| `stopped_` load (`stop_requested`) | acquire | See prior `request_stop` |
| `stopped_` store (`request_stop`) | release | Publish stop to observers |
| spinlock acquire/release | acquire/release | Protect callback list mutation |
| node `state_` store | release | Publish registration/invocation progress |
| node `state_` load | acquire | Observe deregistration or invocation completion |
| `race_claim` CAS | acq_rel | Linearization point |
