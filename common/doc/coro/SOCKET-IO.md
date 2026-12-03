# Bounded socket and scatter/gather I/O

`async_file_descriptor` exposes raw, partial socket operations without an
allocating protocol layer. The caller chooses connection, buffering, retry,
framing, and backpressure policy; the reactor supplies one bounded native
operation at a time.

```cpp
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/socket.hpp>

inline constexpr ogi::size_t maximum_io_vectors_per_operation = 8;

struct socket_address {
  sockaddr_storage storage;
  socklen_t length;

  static expected<socket_address, resource_errc>
  try_copy(sockaddr const*, socklen_t) noexcept;
};

struct socket_accept_result {
  int ec;
  resource_errc resource;
  async_file_descriptor descriptor;
  socket_address peer;
  explicit operator bool() const noexcept;
};

auto async_file_descriptor::accept() noexcept;
auto async_file_descriptor::connect(socket_address) noexcept;
auto async_file_descriptor::readv(span<mutable_buffer const>) noexcept;
auto async_file_descriptor::writev(span<const_buffer const>) noexcept;
```

## Planning and admission

All four operations use the reactor's existing finite operation pool and the
same single-read-side/single-write-side registry as scalar I/O. `accept` and
`readv` occupy the read side; `connect` and `writev` occupy the write side.
There is no deeper hidden queue.

`io_reactor::resource_plan()` publishes:

- `operation_record_bytes`, the fixed bytes reserved for each operation slot;
- `socket_operation_records`, the shared operation-slot count (not an
  additional pool);
- `scatter_gather_vectors_per_operation`, currently eight;
- `socket_address_bytes_per_operation`, currently
  `sizeof(sockaddr_storage)`.

Each operation record owns one `sockaddr_storage` and eight native `iovec`
records. The address/vector costs are therefore already included in
`io_reactor::requirements()` and in a `runtime_io_reactor_component`; callers
must not add them a second time. Linux also uses its already-planned duplicate
descriptor and epoll-registration admissions. FreeBSD uses its already-planned
kqueue registration.

An outstanding `accept` additionally reserves one descriptor-state slot
before the native accept syscall can run. Descriptor-pool exhaustion returns
`ec == EAGAIN` with `resource == resource_errc::capacity_exhausted` and leaves
the connection in the listen queue. On success that reservation becomes the
returned owning `async_file_descriptor`; on error or cancellation it is
released. The accepted native descriptor is created atomically nonblocking and
close-on-exec with `accept4`.

## Metadata and byte ownership

`socket_address::try_copy` converts a native address borrow into a bounded
owning value. `connect` copies that value into its awaiter and then into the
operation record, so caller address storage need not remain alive.

`readv` and `writev` copy the vector array immediately into the awaiter and
again into the operation record. They reject more than eight vectors, a null
metadata/data pointer with nonzero length, or a total length greater than
`SSIZE_MAX` before operation submission. The bytes referenced by those copied
vectors remain caller-owned and must stay alive and unmoved until completion.
This is a scoped borrow contract, not dynamically checked lifetime tracking.

Zero total length completes immediately without consuming an operation slot.
Planning failures use the `resource` channel; native syscall failures use the
`ec` channel.

## Partial and cancellation semantics

Each successful `readv` or `writev` completion represents exactly one native
syscall. A short byte count is success and is never followed by a hidden retry.
A zero-byte `readv` is ordinary EOF. Callers that need a whole message must
write their own loop and therefore choose its cancellation, deadline,
backpressure, and fairness rules explicitly.

`accept`, `readv`, and scalar reads share `cancel_read()`;
`connect`, `writev`, and scalar writes share `cancel_write()`. Stop-token and
descriptor cancellation return `ECANCELED` through the same single-winner
protocol as scalar operations. Cancelling `connect` stops observation; it
cannot undo a kernel connection-state transition that already began. The
original descriptor remains owned by its wrapper, and the caller must inspect
or close it before reuse.

Move assignment, close, reset, release, and destruction still require no live
operation. Cancel, await the terminal result, then close. Reactor stop likewise
requires all descriptor operations to have completed and resumed.

## Deliberate exclusions

Readiness reactors do not handle regular files because readiness does not make
their reads and writes nonblocking. Use the planned, typed
[`io_thread::run()`](IO-THREAD.md) route for regular-file syscalls.

Name resolution and signal delivery are not disguised as socket operations.
They remain future fixed-capacity service packs with their own storage,
kernel-admission, cancellation, and shutdown plans.
