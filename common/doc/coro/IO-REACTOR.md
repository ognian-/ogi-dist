# I/O Reactor

`ogi::io_reactor` is the asynchronous descriptor-readiness event loop.  It is
an `Executor`, but it is separate from [`io_thread`](IO-THREAD.md): `io_thread`
offloads blocking callables to worker threads, while `io_reactor` waits for
descriptor readiness and runs one nonblocking scalar, vectored, connection, or
accept syscall for `async_file_descriptor` operations.

The current native backends are FreeBSD `kqueue` and Linux `epoll`. The Linux
backend intentionally follows the same one-native-syscall partial-operation
model as the FreeBSD backend. `io_uring` is deferred until an epoll backend
cannot satisfy a concrete requirement or a measured workload justifies the
extra backend complexity.

## Headers

```cpp
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/socket.hpp>
#include <ogi/coro/timer.hpp>
```

## io_reactor

```cpp
struct io_reactor_options {
  size_t post_queue_capacity;             // default: 64 MiB virtual queue
  size_t event_batch_size;                // default: 64
  size_t descriptor_capacity;             // default: 256 stable states
  size_t operation_capacity;              // default: 1024 live records
  size_t debug_max_pending_operations;    // default 0 = no extra debug limit
  bool speculative_io;                    // default false = readiness first
  timer_service_options timers{};         // 1024 slots, batch 64, 1 ms
  char const* thread_name;                // default nullptr = leave unnamed
  executor_thread_options threads{};
  executor_shutdown_options shutdown{};
  executor_queue_routing routing = executor_queue_routing::reactor_commands;
};

class io_reactor {
public:
  explicit io_reactor(io_reactor_options = {});
  ~io_reactor() noexcept;              // calls stop(), releases owner ref

  executor_handle share() noexcept;
  executor_handle reactor_executor() noexcept;  // alias for share()

  void stop() noexcept;
  bool try_post(std::coroutine_handle<>);
  void post(std::coroutine_handle<>);
  std::coroutine_handle<> dispatch(std::coroutine_handle<>);
  bool running_in_this_thread() const noexcept;

  static constexpr size_t default_post_queue_capacity;
  static constexpr size_t legacy_post_queue_capacity;
  static size_t minimum_post_queue_capacity(size_t required_slots = 8) noexcept;
  static expected<resource_requirements, resource_errc>
  requirements(io_reactor_options = {}) noexcept;
  static expected<io_reactor, executor_prepare_error>
  try_prepare(borrowed_region<storage_tag>, io_reactor_options = {}) noexcept;

  size_t post_queue_capacity() const noexcept;
  size_t queue_capacity() const noexcept;       // alias for post_queue_capacity()
  size_t event_batch_size() const noexcept;
  bool speculative_io_enabled() const noexcept;
  timer_awaitable sleep_until(monotonic_deadline) noexcept;
  timer_awaitable sleep_for(timer_duration) noexcept;
  io_reactor_resource_plan resource_plan() const noexcept;
  resource_snapshot descriptor_pool_snapshot() const noexcept;
  resource_snapshot operation_pool_snapshot() const noexcept;
  resource_snapshot timer_snapshot() const noexcept;
  timer_service_metrics timer_metrics() const noexcept;
  resource_snapshot duplicated_descriptor_snapshot() const noexcept;
  resource_snapshot backend_registry_snapshot() const noexcept;
  size_t debug_max_pending_operations() const noexcept;
  executor_plan_descriptor plan_descriptor() const noexcept;
  bool uses_owned_backing() const noexcept;
};

using owned_io_reactor = io_reactor;
```

The borrowed root contains the core, public post ring, destroy lane, native
event batch, generation-safe descriptor/operation/timer pools, the fixed
generation-indexed active-I/O table, timer heap and expiry batch, pthread
record, and fixed-stride stack. Kernel backend handles are opened
transactionally before the reactor thread starts and close on every failed
start. The historical constructor is the compatibility owning path;
`owned_io_reactor` names it explicitly and maps one aggregate root. See
[Executor Planning](EXECUTOR-PLANNING.md) for common plan and rollback rules.

The public wrapper owns one intrusive core reference. `share()` /
`reactor_executor()` return owning handles to that core; descriptor state and
lifetime-aware `executor_ref` values also retain it. Owner destruction stops
the core and releases only the owner reference, so handle calls and descriptor
state can reject through the stopped core without accessing a destroyed
wrapper. An owning root is unmapped only after the final retained reference; a
borrowed root must remain alive for that same complete lifetime. Direct wrapper
calls may race `stop()` only while wrapper lifetime is otherwise guaranteed.

`io_reactor` owns exactly one reactor thread.  Its public `post()` queue is
bounded by `post_queue_capacity`; I/O completions that target the reactor itself
use a separate internal ready list and are not rejected merely because the
public queue is full. The reactor drains public posts in one queue batch of at
most 64 per loop turn, publishing queue reclamation/capacity progress once for
that batch while preserving per-handle resume and destroy-drain ordering. The
fixed 64-handle staging array is reactor-thread stack storage and acquires no
backing. The default public post-queue reservation is 64 MiB of
virtual address space in the owning root; a borrowed caller controls backing.
The historical 4 GiB size is still available explicitly as
`io_reactor::legacy_post_queue_capacity`. The post queue is a
reusable bounded ring: its usable slot count is the largest power of two that
fits the byte reservation, and it does not require an empty/reset epoch to
recycle capacity. `event_batch_size` controls the maximum number of backend
events processed per wait (`kevent()` results on FreeBSD, `epoll_wait()` results
on Linux). The event array is the exact caller-backed batch in both backends;
it is not allocated separately.
`descriptor_capacity` bounds stable descriptor control blocks.
`operation_capacity` bounds all live operation records in every build,
including records retained briefly for stale-event retirement. Start/cancel
commands and completion links are intrusive in those records, so each has the
same finite capacity rather than another hidden queue. The active `(fd,
direction)` ownership table has the next power-of-two slot count at or above
`2 * operation_capacity`, fixing its maximum load at 50%. Entries include the
operation-pool slot and generation; backward-shift deletion avoids tombstone
growth and a stale release cannot erase a later user of the same slot.
`debug_max_pending_operations
== 0` means no extra diagnostic limit; a non-zero value must not exceed
`operation_capacity` and traps if that smaller live-operation limit is crossed.
`thread_name`, when
non-null and non-empty, is applied to the reactor pthread during construction.

`resource_plan()` exposes the derived counts for events, descriptor states,
operation records and their byte size, the shared socket-operation capacity,
bounded vector/address metadata, duplicated descriptors, start/cancel commands,
backend registrations, active-registry slots, completions, timer
slots/heap/batch, and the shared timer wake.
Timers use the existing reactor wake handle and backend wait timeout rather
than a polling thread or dedicated descriptor. Linux budgets one duplicated
poll fd and one epoll registration per operation; FreeBSD needs no duplicate
and budgets one kqueue registration. Consequently `resource_requirements`
reports
`2 * operation_capacity` external kernel admissions on Linux and
`operation_capacity` on FreeBSD. The descriptor, operation, timer, and backend
snapshots report current use, capacity, high-water, rejections, and failures
without stopping the reactor.

See [Planned timers and deadlines](TIMERS.md) for the exact timer formula,
rounding, cancellation race, shutdown, and timeout-composition contracts.

The reactor thread masks `SIGPIPE`, so closed-peer writes report syscall errno
values such as `EPIPE`/`ECONNRESET` instead of terminating the process.

`speculative_io` is an explicit transaction/latency policy. When false, the
reactor conservatively installs readiness before scalar, vectored, and accept
data transfer. When true, it first attempts that operation's one permitted
nonblocking syscall. A success or terminal errno completes without a backend
registration; `EAGAIN`/`EWOULDBLOCK` falls through to the ordinary registered
path. This does not turn a partial operation into a hidden loop, alter the
single-live-direction rule, or add storage. Applications should select it only
when their readiness distribution justifies the extra syscall on misses;
`speculative_io_enabled()` exposes the prepared choice.

## async_file_descriptor

```cpp
enum class async_fd_ownership { borrowed, owned };

class async_file_descriptor {
public:
  async_file_descriptor() noexcept;
  async_file_descriptor(io_reactor&, int fd,
                        async_fd_ownership = async_fd_ownership::owned);
  static async_file_descriptor borrowed(io_reactor&, int fd);
  static expected<async_file_descriptor, async_fd_admission_error>
  try_adopt(io_reactor&, int fd,
            async_fd_ownership = async_fd_ownership::owned) noexcept;
  static expected<async_file_descriptor, async_fd_admission_error>
  try_borrowed(io_reactor&, int fd) noexcept;
  static io_result<> set_nonblocking(int fd) noexcept;

  int native_handle() const noexcept;
  int get() const noexcept;
  explicit operator bool() const noexcept;
  bool owns_native_handle() const noexcept;
  bool supported() const noexcept;
  int validation_error() const noexcept;

  void reset() noexcept;
  void reset(io_reactor&, int fd,
             async_fd_ownership = async_fd_ownership::owned);
  expected<void, async_fd_admission_error>
  try_reset(io_reactor&, int fd,
            async_fd_ownership = async_fd_ownership::owned) noexcept;
  expected<void, async_fd_admission_error>
  try_assign(io_reactor&, int fd,
             async_fd_ownership = async_fd_ownership::owned) noexcept;
  void close() noexcept;
  int release() noexcept;

  bool cancel_read() noexcept;
  bool cancel_write() noexcept;
  bool cancel() noexcept;

  io_reactor* reactor() const noexcept;          // deprecated shim, nullptr
  executor_handle reactor_executor() const noexcept;

  auto wait_readable() noexcept;
  auto wait_writable() noexcept;
  auto read_some(mutable_buffer) noexcept;
  auto write_some(const_buffer) noexcept;
  auto accept() noexcept;
  auto connect(socket_address) noexcept;
  auto readv(span<mutable_buffer const>) noexcept;
  auto writev(span<const_buffer const>) noexcept;
};
```

The fd-taking constructor obtains the reactor core from the `io_reactor&` and
stores it in a stable descriptor-pool slot. The descriptor therefore may
outlive the public reactor wrapper after a clean stop; operations submitted
through a stopped retained core trap before taking coroutine/operation
ownership.  Constructing or resetting a descriptor from a raw `io_reactor&`
still requires the wrapper to be alive for that call.

The checked `try_adopt()`/`try_borrowed()` forms are the planning-first API.
They transfer ownership only after both a descriptor slot and native
validation succeed. `async_fd_admission_error` carries a `resource_errc` plus
the native validation errno; capacity failure and `fstat`/`fcntl`/capability
failure leave the fd untouched with the caller. `try_reset()` first admits and
validates the replacement, then atomically swaps wrapper state, so a strong
transactional reset requires one spare descriptor slot during the transition.
On failure the incumbent wrapper and incoming fd are both unchanged.

The legacy fd-taking constructor owns the native descriptor and closes it from
`close()`, `reset()`, or destruction. It traps on descriptor-pool pressure and
retains the historical inspectable unsupported-descriptor state. Use
`borrowed()` or `async_fd_ownership::borrowed` for its observing form; these are
compatibility conveniences over the checked APIs.

The fd must already be nonblocking.  `set_nonblocking(fd)` is a convenience
helper.  Attachment validates the descriptor with `fstat()`/`fcntl()` and
records whether it is reactor-capable.  Supported descriptors are nonblocking
sockets and pipes/FIFOs; the Linux backend also treats Linux `eventfd` handles
as supported.  Regular files and other descriptor kinds remain the job of
`io_thread::run()` and complete reactor operations with an errno-style error
such as `EOPNOTSUPP` or `EINVAL`.

`async_file_descriptor` is movable but not copyable. Operation state points to
stable generation-owned descriptor state, so move construction of a wrapper with
pending operations is safe.  Move assignment, `reset()`, `close()`, `release()`,
and destruction require no live operations.  A live operation includes both
pending kernel/reactor work and completed-but-not-yet-resumed coroutine work.
Violating that precondition traps.

`async_file_descriptor::reactor()` is retained only as a source-compatibility
shim and currently returns `nullptr` because descriptors no longer retain public
wrapper identity.  Use `reactor_executor()` for the lifetime-safe executor
access path.

## Awaiters and results

| Operation | Result | Notes |
|-----------|--------|-------|
| `wait_readable()` | `io_result<>` | Completes when the read side is ready. |
| `wait_writable()` | `io_result<>` | Completes when the write side is ready. |
| `read_some(buf)` | `io_result<size_t>` | Performs one nonblocking partial `::read`; EOF is success with byte count `0`. |
| `write_some(buf)` | `io_result<size_t>` | Performs one nonblocking partial `::write`; it does not loop to consume the whole buffer. |
| `accept()` | `socket_accept_result` | Reserves a descriptor slot before one `accept4`; success transfers an owning nonblocking/CLOEXEC descriptor and copied peer address. |
| `connect(address)` | `io_result<>` | Copies an owning bounded address and observes one nonblocking connect transition. |
| `readv(buffers)` | `io_result<size_t>` | Copies at most eight vector records, then performs one partial `::readv`; EOF is success with byte count `0`. |
| `writev(buffers)` | `io_result<size_t>` | Copies at most eight vector records, then performs one partial `::writev`. |

Scalar and vectored transfers store the byte count in `result.get<0>()` when
`result.ec == 0`.  Buffer memory must remain valid until the await completes;
storage in the awaiting coroutine frame satisfies this naturally.

Vector metadata is copied immediately, but referenced bytes remain a scoped
caller borrow. Counts above `maximum_io_vectors_per_operation`, invalid
nonempty buffers, and total lengths above `SSIZE_MAX` reject before submission.
`connect` owns its copied address. `accept` reserves its returned descriptor
state before consuming a queued connection, so descriptor capacity rejection
cannot leak or ambiguously transfer a native fd. See [Bounded socket and
scatter/gather I/O](SOCKET-IO.md) for the complete contract.

Every `io_result` also carries `result.resource`. Normal native success and
errno failures use `resource_errc::none`. If the finite operation pool cannot
admit an await, the coroutine does not suspend and receives `EAGAIN` together
with `resource_errc::capacity_exhausted`; older errno-only handling therefore
still observes failure while planning-aware code can distinguish pressure from
an OS `EAGAIN`.

Completions and cancellations never resume user coroutines inline from arbitrary
threads.  The completion target is selected from the inherited `io_env`:

1. `env->compute_executor`, if present;
2. otherwise `env->executor`, if present;
3. otherwise the descriptor's reactor.

When the selected target is the same reactor core, delivery uses the reactor's
intrusive internal ready list rather than the bounded public `post()` queue or
a backend wake syscall. Otherwise
the selected executor is stored as an `executor_ref`: it retains opted-in shared
cores, or remains legacy non-owning for custom executors that do not specialize
`executor_core_traits`.  Regardless of lifetime, an external completion target
must remain accepting until every operation targeting it has completed or been
cancelled and its continuation has resumed; posting a completion to a stopped
compute executor is a contract violation.

Stop-token cancellation and descriptor `cancel_*()` complete asynchronously with
`ECANCELED`. Accept/readv use the read cancellation slot; connect/writev use
the write slot. A second live operation on the same native `(fd, read/write
filter)` in the same reactor completes the later operation asynchronously with
`EALREADY` or `EBUSY`.  Opposite directions are independent, so one read-side
and one write-side operation may be pending on the same socket.  Use `dup()` if
you need intentionally distinct native fd identities.

Operation records, cancellation commands, backend registrations, duplicate
poll fds, and completion links all come from the prepared finite plan. A
terminal backend reference is retired before the continuation is dispatched,
while the awaiter reference still protects the record. This preserves stale
event/fd-reuse safety and lets a sequential coroutine reuse a one-record pool
without a transient false rejection.

Submitting a descriptor awaiter after the reactor has entered its stopped state
is a contract violation and traps before the awaiter stores the continuation,
increments live counts, reserves descriptor/registry state, installs callbacks,
or publishes commands.

## Submit gates and stop ordering

The reactor has two external submit gates:

- the public gate protects normal executor `try_post()` and public
  `enqueue_destroy()` queue/wake publication;
- the operation gate protects I/O operation starts and descriptor cancel command
  publication.

`stop()` is waitable and idempotent.  The elected stop owner:

1. closes and waits both gates so accepted public posts, starts, and cancels
   finish publishing before validation/teardown;
2. checks `live_io_operations_` and traps if nonzero;
3. publishes stopping, wakes the backend for final drain, drains accepted
   public/internal-ready work and commands, and joins the reactor thread;
4. closes/waits the internal final-suspend destroy gate;
5. final-drains the destroy queue and publishes stopped.

Descriptor cancellation APIs and stop-token callbacks that observe the closed
operation gate release any temporary operation reference and return/no-op
without touching reactor command queues or waking the backend.  Cancellation
after stop begins is not a hidden escape hatch around the no-live-operation
stop precondition.

Calling `stop()` from the reactor thread is unsupported and traps.

## Backend strategy

The portable public contract is one live read-side operation and one live
write-side operation per native fd in a reactor.  Duplicate same-direction
submissions complete asynchronously with `EALREADY` or `EBUSY`; opposite
directions are independent.  FreeBSD `kqueue` and Linux `epoll` both implement
that contract, including descriptor cancellation, stop-token cancellation,
stale event/fd reuse protection, and compute-executor completion delivery.

Data-transfer registrations are persistent across a readiness race that ends
in `EAGAIN`: Linux uses level-triggered epoll and FreeBSD uses `EV_CLEAR`.
Neither backend performs a per-observation rearm in that case. Connect retains
one-shot/rearm semantics. FreeBSD drains queued start/cancel commands into a
fixed 64-record stack changelist and requests `EV_RECEIPT`, so one `kevent`
submission can install/delete the whole drained batch with per-record errno
handling. Reactor wake requests are coalesced behind one outstanding
eventfd/`EVFILT_USER` notification; work published under that notification is
drained before the reactor can sleep again.

Linux remains epoll-first.  `io_uring` is not part of the initial Linux backend
because the reached epoll implementation satisfies the current portability
criteria without adding a second lifetime/cancellation backend.  Re-open
`io_uring` only when epoll cannot meet a specific requirement or broad
measurements show an epoll limitation that justifies the additional surface.

## Known limitations

- Implemented readiness backends are FreeBSD `kqueue` and Linux `epoll`.
  `io_uring` is intentionally deferred.
- Each `io_reactor` owns exactly one reactor thread.
- Descriptor support is intentionally narrow: validated nonblocking sockets,
  pipes/FIFOs, plus Linux `eventfd`.  Regular files and unsupported descriptor
  kinds still use `io_thread::run()` blocking offload.
- At most one read-side and one write-side operation may be live for a native fd
  in a reactor.  A duplicate same-direction operation completes with
  `EALREADY` or `EBUSY`.
- `close()`, `release()`, `reset()`, move assignment, and destruction require no
  live operations.  A live operation includes completed I/O whose coroutine has
  not resumed yet.
- Reactor stop still requires no live I/O operations.  Descriptor cancellation
  remains the way to reach a clean zero-live-operation state before stop.
- Zero-copy and regular-file async backends are out of scope. Timers and
  bounded scatter/gather plus `accept`/`connect` are implemented; resolver and
  signal delivery remain future static service packs.

## Root I/O task example

```cpp
#if defined(__FreeBSD__) || defined(__linux__)
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/latch.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/thread_pool.hpp>
#include <unistd.h>

ogi::task<void, ogi::io_trait> read_once(
    ogi::async_file_descriptor& stream, ogi::async_latch& done) {
  co_await ogi::count_down_on_final_suspend(done);

  ogi::byte buf[4096]{};          // lives in the coroutine frame
  auto r = co_await stream.read_some(ogi::mutable_buffer{buf, sizeof buf});
  if (r) {
    auto n = r.get<0>();          // bytes in buf[0..n)
    (void)n;
  } else {
    int ec = r.ec;                // errno-style error, e.g. ECANCELED
    (void)ec;
  }
}

void read_with_reactor(int fd) {
  auto nb = ogi::async_file_descriptor::set_nonblocking(fd);
  if (!nb) {
    (void)::close(fd);
    return;
  }

  ogi::thread_pool<> compute{1};
  ogi::io_reactor reactor;
  auto compute_exec = compute.share();
  auto reactor_exec = reactor.share();
  ogi::stop_source stop;
  ogi::async_latch done{1};

  ogi::io_env env{ogi::executor_ref{reactor_exec},
                  ogi::executor_ref{compute_exec}, stop.get_token(), nullptr};
  ogi::async_file_descriptor stream{reactor, fd};

  ogi::spawn_detached(reactor_exec, env,
      [&] { return read_once(stream, done); });

  // Wait for the read task to finish before closing the descriptor or stopping
  // either executor.  If shutdown is requested before data arrives, call
  // stop.request_stop(); the reactor awaiter completes with ECANCELED and the
  // final-completion latch still reaches ready.
  while (!done.is_ready()) ::usleep(1000);

  stream.close();
  reactor_exec.stop();
  compute_exec.stop();
}
#endif
```

The `spawn_detached(handle, env, callable)` overload installs `env` while the
root `task<..., io_trait>` is constructed.  The executor refs in `env` retain
shared cores when built from handles; the `io_env` object itself is still passed
by pointer and must outlive tasks/awaiters that observe it.

## Shutdown checklist

A safe reactor shutdown with an external compute executor is:

1. request cancellation through the parent `stop_source` or descriptor
   `cancel_*()` APIs;
2. wait for every I/O task to observe completion/cancellation and resume;
3. close or destroy `async_file_descriptor` wrappers;
4. stop or destroy the `io_reactor` (or call `reactor_exec.stop()`);
5. stop or destroy completion executors referenced by `io_env.compute_executor`.

Public posts through retained handles may race owner destruction and will reject
after stop.  Descriptor operations may not be live at reactor stop; calling
`io_reactor::stop()` while any reactor operation is still live traps with a
diagnostic that includes both total live operations and live operations whose
continuations target external executors.
