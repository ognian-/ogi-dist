# Async Synchronisation Primitives

Coroutine-aware synchronisation types in `ogi` are zero-allocation: a
suspended coroutine's awaiter object is also the intrusive waiter node stored by
the primitive.  Wakeups are published after any primitive lock is released, and
wake code copies the waiter handle, wake target, and next pointer before
resuming/posting so it never reads a waiter node after the coroutine may have
run or been destroyed.

This page covers `async_mutex`, `async_event`, `async_semaphore`,
`async_barrier`, and `async_latch`.  `channel<T>` uses the same wake-target
machinery and is documented separately in [CHANNEL](CHANNEL.md).

## Wake dispatch modes

Every primitive covered here supports three explicit wake modes:

1. **Inline mode** — constructors without `executor_ref` or
   `capture_current_executor_t` store an empty wake target and resume waiters
   inline on the thread that performs the signalling operation (`set()`,
   `unlock()`, `release()`, `arrive_and_wait()` as the last arriver, or
   `count_down()`).
2. **Bound-executor mode** — constructors that take `executor_ref` post every
   suspended waiter to that one primitive-wide executor.  This intentionally
   migrates waiters that originally suspended on some other executor.  Shared
   executor cores are retained by `executor_ref`; legacy/custom executor refs
   keep their existing external-lifetime precondition.
3. **Per-waiter capture mode** — constructors that take
   `capture_current_executor_t` capture the executor currently running the
   waiter on the primitive's enqueue path and store that `executor_ref` in the
   waiter's node.  Each waiter is later posted back to its own captured target.

The public tag lives in `<ogi/coro/sync_wake.hpp>` and is also available by
including any capture-aware primitive header:

```cpp
struct capture_current_executor_t {
  explicit capture_current_executor_t() = default;
};
inline constexpr capture_current_executor_t capture_current_executor{};
```

Capture mode is opt-in and fail-fast.  On a path that must enqueue a waiter, the
implementation calls `detail::current_owner()` and requires a non-empty,
post-capable owner that is not the built-in inline/destroy-only owner.  If no
usable current owner is installed, the primitive traps instead of silently
falling back to inline wakeup.  Executors that support capture mode install this
TLS with `detail::current_owner_guard` while running user coroutines.

Ready or otherwise synchronous paths do **not** capture an executor:

- `async_event::wait()` on an already-set event;
- `async_mutex::lock()` that acquires on the fast path or the locked-state
  recheck path;
- `async_semaphore::acquire()` when a count is available;
- the last `async_barrier::arrive_and_wait()` arriver;
- `async_latch::wait()` on a ready latch.

`async_event` is the one exception to the stricter "capture only when the
awaiter will suspend" rule: because it keeps a lock-free CAS waiter stack,
capture happens on the enqueue-attempt path after `await_ready()` has observed
not-set but before the waiter node is published.  A racing `set()` can still win
and make `await_suspend()` return `false`; capture may already have happened,
and a missing current owner traps on that attempt.

### Constructors

```cpp
async_event() noexcept;
explicit async_event(executor_ref exec) noexcept;
explicit async_event(capture_current_executor_t) noexcept;

async_mutex() noexcept;
explicit async_mutex(executor_ref exec) noexcept;
explicit async_mutex(capture_current_executor_t) noexcept;

explicit async_semaphore(size_t initial) noexcept;
async_semaphore(size_t initial, executor_ref exec) noexcept;
async_semaphore(size_t initial, capture_current_executor_t) noexcept;

explicit async_barrier(size_t expected) noexcept;
async_barrier(size_t expected, executor_ref exec) noexcept;
async_barrier(size_t expected, capture_current_executor_t) noexcept;

explicit async_latch(size_t count) noexcept;
explicit async_latch(size_t count, executor_ref exec) noexcept;
explicit async_latch(size_t count, capture_current_executor_t) noexcept;
```

`async_barrier` requires `expected > 0`; every constructor traps immediately
for zero, before any waiter can be published.  An `async_latch` may start at
zero (already ready), but `count_down(n)` requires `n <=` the current count.
Over-counting traps instead of silently clamping the count.

`channel<T>` participates in the same wake-mode API with
`channel(capture_current_executor_t)`,
`channel(size_t, capture_current_executor_t)`, and the trailing
`channel_options::capture_waiter_executor` field; see [CHANNEL](CHANNEL.md).

Bound-executor mode and capture mode are mutually exclusive.  The listed
primitive constructors do not expose a way to request both; lower-level helper
code traps if both a bound executor and capture mode are supplied.  For
`channel_options`, setting both `post_executor` and `capture_waiter_executor`
traps during construction.

## Lifetime and destruction rules

The primitives are non-copyable and non-movable.  Their destructors must not race
with active operations.

Destroying a primitive with waiter nodes still queued/linked in that primitive
is invalid and traps.  For `async_mutex`, a posted-but-not-yet-resumed owner
keeps the mutex logically locked, so destruction also traps until that owner
resumes and eventually calls `unlock()`.

For one-shot or broadcast wake operations that have already detached waiters and
returned (`async_event::set()`, `async_semaphore::release()`, barrier last
arrival, `async_latch::count_down()`), the posted waiters may still be
coroutine-suspended but no longer need to read the primitive object.  In bound or
capture mode, however, their target executors
must remain alive, accepting posts, and making progress until those waiters
resume.  Custom `executor_ref` implementations retain their documented external
lifetime requirements.

## async_mutex

`async_mutex` is a fair FIFO coroutine mutex.  It preserves an uncontended
atomic fast path and uses a short spinlock-protected FIFO queue for contended
waiters.

State representation:

| State | Meaning |
|-------|---------|
| `locked_ == 0` | Unlocked, no logical owner |
| `locked_ == 1` | Locked by a running owner or by a posted-but-not-yet-resumed owner |
| `wait_head_` / `wait_tail_` | Oldest/newest queued waiters, protected by `queue_lock_` |

### lock

```cpp
[[nodiscard]] lock_awaiter lock() noexcept;
```

- **`await_ready()`** — fast path: CAS `locked_` from 0 to 1 with acquire
  ordering.  On success, the lock is acquired without suspension and no wake
  target is captured.
- **`await_suspend(h)`** — under `queue_lock_`:
  - if no waiters are queued and the mutex became free, acquire it by CAS and
    return `false`;
  - otherwise store the coroutine handle, initialize the handoff word to 0,
    resolve the wake target (bound, captured, or empty), append the awaiter to
    the FIFO tail, and return `true`.
- **`await_resume()`** — for queued waiters only, acquire-loads the handoff word
  set by `unlock()` before entering the critical section.

Once a waiter is queued, later contended arrivals append behind it.  A waiter
posted to a delayed executor still owns the mutex logically after `unlock()`
selects it; new arrivals cannot overtake it.

### unlock

```cpp
void unlock() noexcept;
```

Under `queue_lock_`:

- if the mutex is not locked, trap;
- if the FIFO queue is empty, store `locked_ = 0` with release ordering and
  return;
- otherwise pop the oldest waiter, leave `locked_ = 1`, store that waiter's
  handoff word with release ordering, copy the waiter's wake target and handle,
  release the queue lock, and wake/post the waiter.

No coroutine is resumed or posted while `queue_lock_` is held.

## async_event

One-shot coroutine signal.  `set()` is sticky until `reset()` succeeds.  Waiter
management is lock-free and encoded in one atomic `uintptr_t`:

| Value | Meaning |
|-------|---------|
| `0` | Not set, no waiters |
| `1` | Set; future waits complete immediately |
| `ptr > 1` | Not set, head of a singly-linked waiter stack |

### wait

```cpp
wait_awaiter wait() noexcept;
```

- **`await_ready()`** — acquire-loads the state and returns `true` if it is set.
- **`await_suspend(h)`** — resolves the wake target in capture mode on the
  enqueue-attempt path, then CAS-pushes the waiter node unless a racing `set()`
  has made the event ready.  If set wins before publication, returns `false`.

### set

```cpp
void set() noexcept;
```

`set()` atomically exchanges the state to set, detaches the current waiter list,
and wakes each detached waiter through the target stored in that waiter node.
Future waits complete synchronously until `reset()` changes the state back to
not-set.

### reset

```cpp
void reset() noexcept;
```

Attempts to change the state from set to not-set.  It is a no-op if the event is
already not-set or currently has waiters.

## async_semaphore

Counting semaphore protected by a spinlock.

```cpp
explicit async_semaphore(size_t initial) noexcept;
async_semaphore(size_t initial, executor_ref exec) noexcept;
async_semaphore(size_t initial, capture_current_executor_t) noexcept;
```

### acquire

```cpp
acquire_awaiter acquire() noexcept;
```

- **`await_ready()`** — under the spinlock, if `count_ > 0`, decrement it and
  return `true`.
- **`await_suspend(h)`** — recheck under the spinlock.  If a count became
  available, decrement it and return `false`; otherwise resolve the wake target,
  push the awaiter node, and return `true`.

### release

```cpp
void release(size_t n = 1) noexcept;
```

Under the spinlock, increment `count_` by `n` and detach up to `n` satisfiable
waiters, decrementing the count for each detached waiter.  After releasing the
spinlock, wake each detached waiter through its stored target.  No wake is
performed while the spinlock is held.

## async_barrier

N-party reusable barrier protected by a spinlock.  The Nth arriver completes the
phase, resumes the prior N-1 arrivers, and itself continues without suspending.
The barrier then resets for the next phase.

```cpp
explicit async_barrier(size_t expected) noexcept;
async_barrier(size_t expected, executor_ref exec) noexcept;
async_barrier(size_t expected, capture_current_executor_t) noexcept;
```

### arrive_and_wait

```cpp
arrive_and_wait_awaiter arrive_and_wait() noexcept;
```

`await_ready()` always returns `false`; the decision is made in
`await_suspend(h)` under the spinlock:

- **Nth arriver** — reset the arrival count to zero, detach the waiter list,
  release the spinlock, wake all prior arrivers through their stored targets,
  and return `false`.  The last arriver is not posted anywhere.
- **Not last** — resolve the wake target, enqueue the awaiter node, release the
  spinlock, and return `true`.

## async_latch

Countdown latch protected by a spinlock.  Once the count reaches zero it remains
ready permanently.

```cpp
explicit async_latch(size_t count) noexcept;
explicit async_latch(size_t count, executor_ref exec) noexcept;
explicit async_latch(size_t count, capture_current_executor_t) noexcept;
```

### wait

```cpp
wait_awaiter wait() noexcept;
```

- **`await_ready()`** — acquire-loads `count_`; if it is zero, return `true`.
- **`await_suspend(h)`** — recheck under the spinlock.  If the latch is ready,
  return `false`; otherwise resolve the wake target, enqueue the awaiter node,
  and return `true`.

### count_down

```cpp
void count_down(size_t n = 1) noexcept;
```

Under the spinlock, decrement the count with saturation at zero and publish the
new count with release ordering.  If the count reaches zero, detach all waiters.
After releasing the spinlock, wake detached waiters through their stored targets.

`count_down_on_final_suspend(async_latch&)` returns a final-suspend awaiter that
calls `count_down()` when a coroutine completes.

## State encoding summary

| Primitive | Primary state | Waiter storage | Locking |
|-----------|---------------|----------------|---------|
| `async_mutex` | `uint8_t locked_` plus FIFO head/tail | FIFO queue | Atomic fast path + spinlock queue |
| `async_event` | atomic `uintptr_t` 0/1/pointer | LIFO stack in state word | Lock-free CAS |
| `async_semaphore` | `size_t count_` | Intrusive stack | Spinlock |
| `async_barrier` | `size_t arrived_` | Intrusive stack | Spinlock |
| `async_latch` | `size_t count_` | Intrusive stack | Spinlock plus atomic ready load |

## Memory ordering

### async_mutex

| Operation | Ordering / edge |
|-----------|-----------------|
| Fast or recheck acquire (`locked_` 0→1 CAS) | acquire |
| No-waiter unlock (`locked_ = 0`) | release |
| Waiter handoff (`handoff_ready_ = 1`) | release |
| Resumed waiter `await_resume()` load of `handoff_ready_` | acquire |

The handoff word is the explicit synchronization edge between the previous owner
and a queued next owner.  It makes writes before `unlock()` visible to the next
owner even when that owner is posted to another executor.

### async_event

| Operation | Ordering |
|-----------|----------|
| State load in `await_ready()` | acquire |
| CAS publishing a waiter node | release |
| `set()` exchange to set | acq_rel |
| `reset()` CAS set→not-set | release |

### Spinlock-based primitives

The semaphore, barrier, latch waiter lists, and mutex FIFO queue are protected by
spinlocks.  Locks acquire and unlocks release the protected pointer/state
updates.  `async_latch` additionally publishes `count_` with a release store and
uses acquire loads for the ready fast path.

## Thread safety

All five primitives are safe for concurrent use from multiple coroutines on
multiple threads, subject to each destructor's external quiescence contract.
Spinlocks are held only for short state/list manipulation and never across a
suspension point or wake publication.  Sync wakeups use normal non-blocking
`executor_ref::post()` publication in bound/capture mode; they do not route
through any blocking `wait_*` backpressure API.

## Complexity

| Primitive | Operation | Time |
|-----------|-----------|------|
| `async_mutex` | lock (uncontended) | O(1) |
| `async_mutex` | lock (enqueue) | O(1) |
| `async_mutex` | unlock | O(1) |
| `async_event` | wait (already set) | O(1) |
| `async_event` | wait (enqueue attempt) | lock-free CAS loop |
| `async_event` | set | O(k), k = detached waiters |
| `async_semaphore` | acquire (count > 0) | O(1) |
| `async_semaphore` | release(n) | O(min(n, k)) |
| `async_barrier` | arrive_and_wait (not last) | O(1) |
| `async_barrier` | arrive_and_wait (last) | O(N) |
| `async_latch` | wait (already ready) | O(1) |
| `async_latch` | count_down (reaches zero) | O(k) |
