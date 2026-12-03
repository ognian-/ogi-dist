# Destroy Queues

Destroy queues defer `std::coroutine_handle<>::destroy()` for final-suspended
coroutine frames until an executor reaches a safe drain point.  They own only
the right to destroy already-published frames; they do **not** own executor
lifetime and are not a synchronization mechanism for racing producers.

## Types

| Type | Used by | Shape |
|------|---------|-------|
| `detail::worker_destroy_queue<CapShift>` | Planned work-stealing workers | Borrowed producer-local fast SPSC lane plus waiter/foreign MPSC lane |
| `detail::shared_destroy_queue<CapShift>` | Planned shared executors/reactors | Borrowed MPSC lane protected by per-core drain serialization |
| `detail::owned_worker_destroy_queue<CapShift>` | Transitional owned WSE core | Explicitly mapped compatibility lanes |
| `detail::owned_shared_destroy_queue<CapShift>` | Transitional owned shared cores | Explicitly mapped compatibility lane |

The planned forms publish exact `requirements()`, validate one typed borrowed
region with `try_prepare`, and reject one-byte-short input before mutation.
Result-bearing enqueue calls return `resource_errc::capacity_exhausted` and
per-lane snapshots report current/high-water/rejections. Borrowed instances
never map; owned adapters record each explicit mapping.

## Producer enqueue APIs

MPSC destroy lanes now have explicit unbounded producer waits for callers that
can guarantee queue lifetime and independent drain progress:

```cpp
void shared_destroy_queue::wait_enqueue_destroy(std::coroutine_handle<> h) noexcept;
void worker_destroy_queue::wait_enqueue_waiter(std::coroutine_handle<> h) noexcept;
```

A successful wait call publishes the handle exactly once and transfers the right
to destroy it to the queue.  These functions have no timeout and no failure
result; capacity exhaustion waits on the underlying `mpsc_queue` capacity
sequence and retries.

The existing APIs keep their meaning:

- `try_enqueue_destroy()`, `try_enqueue_waiter()`, and `try_enqueue_fast()` are
  non-blocking and return `false` without consuming `h` when their lane is full;
- `enqueue_destroy()`, `enqueue_waiter()`, and `enqueue_fast()` are
  bounded-spin/trap compatibility wrappers, not unbounded blocking waits.

`worker_destroy_queue` deliberately does not provide a normal blocking fast-lane
API.  The fast lane is producer-local: final-suspend producers are commonly the
same worker that drains it, so blocking on fast-lane capacity can wait for the
blocked thread itself to make progress.  The MPSC waiter lane may be drained by
another worker/maintenance thread, so it is the only worker lane with an
explicit wait API.

Final-suspend paths remain no-block paths.  Executor-owned final suspend must
continue to use the documented fast lane, waiter lane, bounded/trapping wrapper,
or explicit `try_*` fallback policy; it must not switch to `wait_enqueue_*` by
default.  Queue destructors perform cleanup drains, but destruction with a
producer blocked in an underlying capacity wait is invalid and is diagnosed by
the waiter-count checks.

## External and internal enqueue gates

Destroy enqueue operations follow the owning executor's two-tier lifetime
contract:

- public/handle `enqueue_destroy()` is an external submission.  It acquires the
  executor's public submit gate before publishing to a destroy queue or touching
  wake/forwarding state.  If the gate is closed, compatibility APIs trap before
  touching queues and the caller still owns the handle;
- executor-owned final suspend uses only
  `enqueue_destroy_from_final_suspend()`.  This path is guarded by a separate
  internal final-suspend gate so already accepted coroutines can enqueue their
  dying frames during the documented drain-stop window after public submissions
  have closed;
- shared-handle calls may race owner destruction only because the handle retains
  the executor core.  Direct calls may race stop/close only while object
  lifetime is otherwise guaranteed.  Legacy non-owning executor refs keep the
  old lifetime precondition.

`thread_pool`, `io_thread`, and `work_stealing_executor` use serialized drain
stop: stop closes the external submit gate first, waits for public producers,
joins/drains resident work, then closes the internal final-suspend gate, waits
for any internal enqueue that entered before close, and performs the final
serialized destroy drain before publishing stopped.

`io_reactor` has the same public/internal destroy split.  Reactor stop closes
public and operation gates before validating live I/O operations, drains
accepted public/internal-ready work, joins the reactor thread, closes the
internal final-suspend destroy gate, and final-drains.

`strand` has a close-gated shared core.  Public `enqueue_destroy()` through the
strand is an external submission and rejects/traps after close.  Strand-owned
final-suspend cleanup uses `enqueue_destroy_from_final_suspend()` while already
accepted strand work drains.  In `strand<executor_handle>` mode the strand core
also holds the base handle until the strand core is destroyed; legacy
`strand<Base>` still relies on the caller to keep the base alive and accepting
until close/idle.

## Drain serialization

`drain_destroy(n)` is a mutating maintenance operation, not a submission.
Project shared cores serialize every public call, handle call, and stop-time
final drain with the same per-core `destroy_drain_lock`/gate.  For
`work_stealing_executor`, this serialization also covers public/handle drains of
worker destroy queues so they cannot race the stop-time all-worker drain.

Callers may loop until `drain_destroy(n)` returns zero when performing
maintenance.  Handle-backed drains can outlive the public wrapper because they
operate on the retained core.  Legacy executor refs remain subject to the
underlying executor object's lifetime.

Drain implementations consume handles in fixed local chunks of at most 16.
The worker-local SPSC lane publishes its head and resource-counter release once
per chunk; MPSC lanes use `try_pop_batch`, which publishes consumer head,
capacity epoch, and counters once per chunk. Handles are still destroyed one at
a time after ownership has transferred out of the queue. The local array is
fixed stack storage, so batching neither allocates nor changes the caller's
`drain_destroy(n)` bound.

## Drain points

- `thread_pool`, `io_thread`, and `io_reactor` workers/reactor drain their
  shared destroy queue during normal progress and again during stop.
- WSE workers drain their local destroy queue after running a coroutine and
  before parking.  `work_stealing_executor::stop()` drains all worker queues
  after joining workers, closes/waits internal final-suspend producers, and
  drains again before worker state can be unmapped.
- Queue destructors perform cleanup drains, but teardown correctness comes from
  the executor submit/internal gates and drain serialization, not from the queue
  destructor racing producers.
