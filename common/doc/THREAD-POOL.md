# Thread Pool

`ogi::thread_pool<PageShift>` is a coroutine-based worker pool backed by
`ogi::queue`.  Workers consume `std::coroutine_handle<>` tasks from a shared
MPMC queue and resume them.

## Template parameters

| Parameter | Default | Meaning |
|-----------|---------|---------|
| `PageShift` | `14` | Page shift for the backing queue (16 KiB pages) |

## Construction / destruction

```cpp
struct thread_pool_options {
  size_t queue_capacity = /* 64 MiB default */;
  executor_thread_options threads{};
  executor_shutdown_options shutdown{};
  executor_queue_routing routing = executor_queue_routing::shared_fifo;
};

explicit thread_pool(size_t num_workers,
                     thread_pool_options options = {});
~thread_pool() noexcept;

executor_handle share() noexcept;
void stop() noexcept;

static expected<resource_requirements, resource_errc>
requirements(size_t workers, thread_pool_options = {}) noexcept;
static expected<thread_pool, executor_prepare_error>
try_prepare(borrowed_region<storage_tag>, size_t workers,
            thread_pool_options = {}) noexcept;

template <size_t PageShift = 14>
using owned_thread_pool = thread_pool<PageShift>;
```

The borrowed path places the core, work ring, destroy lane, pthread records,
and fixed-stride stacks in one supplied region. `requirements()` validates the
complete layout; `try_prepare()` rejects a short or unsupported plan before
creating a thread and rolls back a partial thread start before returning.

The historical constructor is the compatibility owning path;
`owned_thread_pool` names that choice explicitly. It maps one aggregate root,
not one allocation per component. `uses_owned_backing()` reports which path a
live wrapper uses. See [Executor Planning](coro/EXECUTOR-PLANNING.md) for the
common topology, affinity, stack, error, and rollback contract.

The public wrapper owns one intrusive core reference. `share()` returns an
owning `executor_handle` that retains it. Owner destruction calls `stop()` and
releases only the owner reference; retained handles and lifetime-aware
`executor_ref` copies can outlive the wrapper and reject through the stopped
core. An owning root is unmapped only after the last retained handle releases.
For borrowed construction, the caller must keep the supplied region alive for
that same complete retained lifetime.

Direct object calls may race `stop()` only while the `thread_pool` object's
lifetime is otherwise guaranteed.  Use `pool.share()` for producer threads that
may race owner destruction.

Copy is deleted. Move transfers the stable core pointer; concurrent calls
through the moved-from wrapper are not supported.

## Queue capacity

`thread_pool<>::default_queue_capacity` is a 64 MiB shared-ring region. The
historical 4 GiB size is still available as
`thread_pool<>::legacy_queue_capacity`. An owning adapter reserves this as
virtual address space in its root mapping; a borrowed caller chooses the
backing/commit policy. The bounded ring continuously reuses slots without
requiring the queue to become empty. Smaller regions are useful in tests or
constrained processes:

```cpp
ogi::thread_pool_options opts{};
opts.queue_capacity = ogi::thread_pool<>::minimum_queue_capacity();
ogi::thread_pool<> pool{1, opts};
```

Capacity is measured in bytes.  It must fit within the 4 GiB mapped-region
limit (`legacy_queue_capacity` is the largest supported reservation), cover at
least one queue page, and provide several normal work slots plus one reserved
stop-token slot per worker.  Normal posts and destroy wake tokens leave that
stop-token slack unused; `stop()` consumes it when appending worker exit tokens.
The usable slot count is the largest power of two that fits the byte
reservation, so `minimum_queue_capacity(required_slots)` performs the required
rounding rather than treating every partial byte quotient as usable capacity.

```cpp
static constexpr size_t default_queue_capacity;
static constexpr size_t legacy_queue_capacity;
static size_t minimum_queue_capacity(size_t required_slots = 8) noexcept;
size_t queue_capacity() const noexcept;
```

`required_slots` is a total queue-slot count.  For exact small reservations,
include both desired normal work slots and `num_workers` stop-token slots.

## Scheduling

```cpp
bool try_post(std::coroutine_handle<> h) noexcept;
void post(std::coroutine_handle<> h) noexcept;
void push(std::coroutine_handle<> h) noexcept;  // alias for post
std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept;
```

`try_post` acquires the external submit gate before touching the queue.  It
returns `false` if the gate has closed or the configured normal work capacity is
exhausted; in both cases the caller still owns `h`.  `post`/`push` call
`try_post` and trap on rejection.  `dispatch` returns `h` for symmetric transfer
when the caller is already a pool worker; otherwise it follows the normal
posting path and returns `std::noop_coroutine()`.

```cpp
struct schedule_awaitable {
  bool await_ready() const noexcept;    // always false
  void await_suspend(std::coroutine_handle<> h);  // posts h
  void await_resume() const noexcept;   // no-op
};

schedule_awaitable schedule() noexcept;
```

`schedule()` stores a lifetime-aware `executor_ref` for the pool core and posts
the current coroutine for resumption on a worker.

Each worker deliberately claims one shared-FIFO handle per scheduling turn.
Per-handle claiming preserves work distribution and stop-token fairness. The
queue avoids shared operation-state mutation on a known-empty scan. The pool's
separate destroy queue drains in fixed batches.

## Shutdown contract

`thread_pool` uses permit-gated serialized drain stop.  `stop()` is idempotent
and waitable; concurrent callers wait until the stop owner has completed all
teardown.  Calling `stop()` from a pool worker is unsupported and traps.

Stop order:

1. close the external submit gate and wait for active public/handle
   `try_post()`/`enqueue_destroy()` publishers;
2. append one null exit token per worker after already accepted FIFO work and
   wake the complete queue consumer wait set;
3. join workers;
4. drain the shared destroy queue under the per-core drain lock;
5. close/wait the internal final-suspend destroy gate;
6. perform the final serialized drain and publish stopped.

Work accepted before the gate closes is ahead of poison and is not stranded
behind worker exit tokens.  Accepted work may run while stop is in progress, but
it must not rely on posting fresh continuations back to this pool after the gate
has closed.  Executor-internal final-suspend destroy enqueueing, including a
pool-owned task finishing on a foreign worker, remains valid until stop closes
the internal gate.

After stop, direct calls made while wrapper lifetime is guaranteed and calls
through retained handles/refs both reject: `try_post()` returns `false`, while
`post()`/`push()` and the posting branch of `dispatch()` trap.  After owner
destruction, only retained handles/refs are valid; they operate on the stopped
core and reject without touching destroyed wrapper storage.

## Destroy queue

Workers drain the shared destroy queue after each resumed coroutine.  Public
`enqueue_destroy()` is an external submission and is protected by the same
submit gate as `try_post()`.  Final suspend uses the separate internal path so
pool-owned tasks can still enqueue frame destruction during the stop drain
window.  Public/handle `drain_destroy(n)` and stop-time final drains serialize
through the same per-core drain lock.

## Queries

```cpp
bool running_in_this_thread() const noexcept;
size_t queue_capacity() const noexcept;
executor_plan_descriptor plan_descriptor() const noexcept;
bool uses_owned_backing() const noexcept;
static size_t hardware_concurrency() noexcept;
```

`running_in_this_thread()` is true for pool worker threads.
`hardware_concurrency()` returns `sysconf(_SC_NPROCESSORS_ONLN)`, or 1 if
unavailable.
