# io_thread

`ogi::io_thread` is an `Executor` used to offload blocking callables from
coroutines onto dedicated I/O workers.  It is a worker pool for blocking-work
offload, not a readiness/completion reactor and not an ownership wrapper for
kqueue, epoll, or io_uring operations.  For nonblocking descriptor readiness on
FreeBSD or Linux, use [`io_reactor`](IO-REACTOR.md) and
`async_file_descriptor`.

## API

```cpp
struct io_thread_options {
  size_t queue_capacity = /* 64 MiB default */;
  executor_thread_options threads{};
  executor_shutdown_options shutdown{};
  executor_queue_routing routing = executor_queue_routing::shared_fifo;
};

explicit io_thread(size_t workers = 4, io_thread_options options = {});
~io_thread() noexcept;

executor_handle share() noexcept;
void stop() noexcept;
bool try_post(std::coroutine_handle<> h) noexcept;
void post(std::coroutine_handle<> h) noexcept;
std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept;
bool running_in_this_thread() const noexcept;
size_t queue_capacity() const noexcept;
executor_plan_descriptor plan_descriptor() const noexcept;
bool uses_owned_backing() const noexcept;

static constexpr size_t default_queue_capacity;
static constexpr size_t legacy_queue_capacity;
static size_t minimum_queue_capacity(size_t required_slots = 8) noexcept;
static expected<resource_requirements, resource_errc>
requirements(size_t workers = 4, io_thread_options = {}) noexcept;
static expected<io_thread, executor_prepare_error>
try_prepare(borrowed_region<storage_tag>, size_t workers = 4,
            io_thread_options = {}) noexcept;

using owned_io_thread = io_thread;

template <class Fn>
auto run(Fn fn) -> task<decltype(fn()), io_trait>;
```

The borrowed path places the core, work ring, destroy lane, pthread records,
and fixed-stride stacks in one supplied region. The historical constructor is
the compatibility owning path; `owned_io_thread` names it explicitly and maps
one aggregate root. See [Executor Planning](EXECUTOR-PLANNING.md) for the common
planning, affinity, stack, typed-error, and rollback contract.

`share()` returns an owning `executor_handle` that retains the stable core. Use
this handle at API boundaries and in producer threads when the public
`io_thread` object may be stopped or destroyed concurrently. An owning root is
unmapped only after its last handle releases. A borrowed caller must keep its
region alive for that same retained lifetime. Direct object calls may race
`stop()` only while object lifetime is externally guaranteed.

`try_post` enqueues a coroutine handle while the executor is accepting.  It
returns `false` after the submit gate closes or when the configured queue's
normal work capacity is exhausted; in both cases the caller still owns `h`.
`post` calls `try_post` and traps on rejection.  `dispatch` returns `h` for
symmetric transfer when already running on this `io_thread`; otherwise it posts
and returns `std::noop_coroutine()`.

`run(Fn)` schedules the calling coroutine onto an I/O worker, invokes `fn`, and
then posts the coroutine back to the compute executor recorded in `io_env` when
one is available.  It captures lifetime-aware `executor_ref` values for the I/O
core and selected compute resume executor, so opted-in compute executors are
kept alive by the returned task state.

The callable is opaque blocking work and is not preempted by a stop request.
If cancellation arrives while an accepted callable is running, that callable
finishes, its value (or `void` completion) is delivered on the selected compute
executor, and the awaiting coroutine observes cancellation at its next explicit
`cancel_point`.  Expected operational failures should be returned as values
(normally `io_result`).  An unexpected C++ exception from the callable traps;
the `io_result` trait never treats an exception as a constructed return value.

## Typed regular-file route

Regular files are deliberately excluded from `io_reactor`: readiness APIs do
not prevent their syscalls from blocking a reactor thread. Offload exactly the
blocking syscall to a planned `io_thread` and return its native failure as a
value. The buffer remains a caller-owned borrow until the await completes.

```cpp
ogi::task<ogi::io_result<ogi::size_t>, ogi::io_trait> read_file_at(
    ogi::io_thread& blocking, int fd, ogi::mutable_buffer buffer,
    off_t offset) {
  co_return co_await blocking.run([=]() noexcept -> ogi::io_result<ogi::size_t> {
    errno = 0;
    auto n = ::pread(fd, buffer.data, buffer.count, offset);
    if (n < 0) return {errno != 0 ? errno : EIO, {0}};
    return {0, {static_cast<ogi::size_t>(n)}};
  });
}
```

This is still partial I/O: the example issues one `pread` and does not hide a
whole-buffer retry loop. The caller budgets the `io_thread` work/destroy queues,
thread records and stacks, the coroutine frame, and the buffer separately. A
service that needs a fixed number of open files or outstanding file requests
should expose those admissions as its own static runtime component rather than
growing an internal request queue.

## Queue capacity

`io_thread::default_queue_capacity` is a 64 MiB work-ring region. The
historical 4 GiB size is still available as `io_thread::legacy_queue_capacity`.
An owning adapter reserves it as virtual address space in its root mapping; a
borrowed caller controls the backing/commit policy. The queue reuses its bounded
ring while continuously nonempty. Tests or constrained processes can use a
smaller region:

```cpp
ogi::io_thread_options opts{};
opts.queue_capacity = ogi::io_thread::minimum_queue_capacity();
ogi::io_thread iot{1, opts};
```

Capacity is measured in bytes.  It must fit within the 4 GiB mapped-region
limit (`legacy_queue_capacity` is the largest supported reservation), cover at
least one queue page, and provide several normal work slots plus one reserved
stop-token slot per worker.  Normal posts and destroy wake tokens leave that
stop-token slack unused; `stop()` consumes it when appending worker exit tokens.
`queue_capacity()` reports the configured reservation.
`minimum_queue_capacity(required_slots)` takes a total slot count; for exact
small reservations, include both desired normal work slots and worker stop-token
slots. It rounds the requested count to the ring's next power-of-two logical
capacity before applying the minimum-page rule.

## Shutdown contract

`io_thread` uses permit-gated serialized drain stop.  `stop()` is idempotent and
waitable; concurrent callers wait until the stop owner has joined workers,
closed internal final-suspend producers, final-drained destroy queues, and
published stopped.  Calling `stop()` from an I/O worker is unsupported and
traps.

Stop order:

1. close the external submit gate and wait for active public/handle
   `try_post()`/`enqueue_destroy()` publishers;
2. append one null exit token per worker after already accepted FIFO work and
   wake the complete queue consumer wait set;
3. join workers;
4. drain the shared destroy queue under the per-core drain lock;
5. close/wait the internal final-suspend destroy gate;
6. perform the final serialized drain and publish stopped.

Work accepted before the gate closes may run while stop is in progress.  It
must not rely on posting fresh continuations back to the same `io_thread` after
the gate has closed.  Executor-internal final-suspend destroy enqueueing,
including an `io_thread`-owned task finishing on a foreign worker, remains valid
until stop closes the internal gate.

After stop, direct calls made while wrapper lifetime is guaranteed and calls
through retained handles/refs both reject: `try_post()` returns `false`, while
`post()` and the posting path of `dispatch()` trap.  After owner destruction,
only retained handles/refs are valid; they operate on the stopped core and do
not touch destroyed wrapper storage.

## Destroy queue

`io_thread` uses `detail::shared_destroy_queue<>`.  Workers drain it after each
resumed coroutine, and stop performs serialized final drains after workers join
and after the internal final-suspend gate closes.  Public `enqueue_destroy()` is
external and gate-protected; final suspend uses the separate internal path so
accepted tasks can still publish their dying frames during the stop drain
window.
