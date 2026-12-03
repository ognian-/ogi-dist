# Channel

`ogi::channel<T>` is an MPMC coroutine channel over a caller-owned, fixed ring.
It is spinlock-protected, supports direct handoff between waiting producers and
consumers, and stores sender/receiver waiter nodes inside the awaiters (zero
allocation). `owned_channel<T>` is the explicit compatibility adapter that
acquires the ring with `mmap`. The ring capacity is configurable; the v2
default is 1024 slots and the v1 4096-slot default remains spellable as
`legacy_channel_capacity` for owned callers that want it explicitly.

## Template parameters

| Parameter | Constraint | Meaning |
|-----------|------------|---------|
| `T` | Movable | Element type |

## Public interface

```cpp
inline constexpr size_t default_channel_capacity = 1024;
inline constexpr size_t legacy_channel_capacity = 4096;

struct channel_options {
  size_t capacity = default_channel_capacity;
  executor_ref post_executor = {};
  bool capture_waiter_executor = false;
};

template <class T>
class channel {
 public:
  static constexpr size_t default_capacity = default_channel_capacity;

  static expected<resource_requirements, resource_errc>
  requirements(channel_options options) noexcept;
  static expected<prepared_storage, resource_errc> try_prepare(
      borrowed_region<channel_storage_tag<T>>, channel_options = {}) noexcept;
  explicit channel(prepared_storage) noexcept;

  send_awaiter send(T value) noexcept;
  expected<void, resource_errc> try_send(T& value) noexcept;
  receive_awaiter receive() noexcept;
  void close() noexcept;
  size_t capacity() const noexcept;
  resource_snapshot snapshot() const noexcept;
};

template <class T>
class owned_channel : public channel<T> {
 public:
  owned_channel() noexcept;
  explicit owned_channel(channel_options) noexcept;
  explicit owned_channel(executor_ref) noexcept;
  explicit owned_channel(capture_current_executor_t) noexcept;
  explicit owned_channel(size_t capacity) noexcept;
  owned_channel(size_t capacity, executor_ref) noexcept;
  owned_channel(size_t capacity, capture_current_executor_t) noexcept;
};
```

`capacity` is measured in elements and must be a non-zero power of two because
indices wrap with a mask. Planned validation reports an invalid capacity or a
conflicting `post_executor`/`capture_waiter_executor` policy before touching
storage. The owned compatibility constructors retain trapping validation.

The exact planned requirement is `capacity * sizeof(T)` committed bytes at
`alignof(T)`. `try_prepare` rejects one-byte-short or misaligned regions without
mutation and preserves the region provenance. The borrowed region must outlive
the channel and every active call/waiter.

## Wake dispatch modes

Channel waiters use the same sync wake-target rules as the primitives in
[SYNC-PRIMITIVES](SYNC-PRIMITIVES.md):

1. **Inline mode** — an empty executor policy resumes blocked peers inline on
   the signalling thread.
2. **Bound-executor mode** — `channel_options::post_executor` posts every
   sender/receiver waiter to that one bound executor.
3. **Per-waiter capture mode** —
   `channel_options::capture_waiter_executor = true` captures each blocked
   sender/receiver's current executor and later wakes that waiter through its
   own captured target. The corresponding convenience constructors remain on
   `owned_channel`.

Capture happens only when a sender actually blocks on a full buffer or a
receiver actually blocks on an empty open channel.  Direct handoffs, buffered
sends, receives from a non-empty buffer, closed receives, and sends to a closed
channel complete synchronously and do not consult current-owner TLS.  On a
blocking enqueue path, capture mode requires a usable post-capable
`detail::current_owner()` (non-empty and not the built-in inline/destroy-only
owner); otherwise it traps instead of falling back to inline wakeup.

Shared executor cores referenced by captured/bound `executor_ref`s are retained
while the waiter is suspended and while the wake publication is made.  That
storage retention does not replace the requirement that the target executor stay
alive, accepting, and making progress until the waiter resumes.  Legacy/custom
executor refs keep their existing external-lifetime precondition.

## Design overview

Fixed-capacity ring buffer.  Two separate intrusive LIFO waiter lists are stored
under the channel lock: one for blocked senders and one for blocked receivers.
Direct handoff moves values outside the spinlock when a producer/consumer pair
is available.  Wakeups are published after releasing the lock, and the code
copies the peer's handle and wake target before posting/resuming it.

## Memory layout

```
borrowed region (capacity * sizeof(T) bytes)
┌──────┬──────┬──────┬───────┬───────────────┐
│ T[0] │ T[1] │ T[2] │  ...  │ T[capacity-1] │
└──────┴──────┴──────┴───────┴───────────────┘
  ^head_                              ^tail_
```

Indices wrap via `& (capacity - 1)`.  `count_` tracks the number of live
elements. Mandatory counters track the same occupancy, high-water, and typed
capacity rejection. A borrowed channel reports zero mappings; an
`owned_channel` records its explicit mapping.

## channel_result

```cpp
template <class T>
struct channel_result {
  union { T value; };
  bool closed;
};
```

`receive()` returns `channel_result<T>`.  The caller must check `closed` before
accessing `value`.  The result is move-only, and the union avoids default
constructing `T` when the receive completes closed.

## send

```cpp
send_awaiter send(T value) noexcept;
```

`await_suspend(h)` runs under the spinlock until it can decide the operation:

1. **Closed** — release the lock and return `false`; the value is dropped.
2. **Waiting receiver** — detach one receiver, copy its wake target and handle,
   release the lock, move the value into the receiver's result slot, mark it not
   closed, wake the receiver, and return `false`.
3. **Buffer has space** — move the value into the ring buffer under the lock,
   release the lock, and return `false`.
4. **Buffer full** — store the sender handle, value pointer, and wake target in
   the sender node; enqueue it on `send_waiters_`; release the lock; return
   `true`.

## receive

```cpp
receive_awaiter receive() noexcept;
```

`await_suspend(h)` runs under the spinlock until it can decide the operation:

1. **Buffer has data** — dequeue a value under the lock.  If a sender is
   waiting, move that sender's value into the newly freed ring slot, copy the
   sender's wake target and handle, release the lock, wake the sender, and
   return `false`.
2. **Buffer empty, sender waiting** — detach one sender, copy its wake target,
   handle, and value pointer, release the lock, move the sender's value into the
   receiver result slot, wake the sender, and return `false`.
3. **Empty and closed** — set the awaiter's closed flag, release the lock, and
   return `false`.
4. **Empty and open** — store the receiver handle, result slot, closed flag
   pointer, and wake target in the receiver node; enqueue it on
   `recv_waiters_`; release the lock; return `true`.

`await_resume()` returns `channel_result<T>`.

## Immediate typed send

`try_send(T&)` performs a direct handoff or buffers immediately. A full ring
returns `resource_errc::capacity_exhausted`; a closed channel returns
`resource_errc::closed`. Both failures leave the value untouched and increment
the mandatory rejection counter. Unlike `send`, this operation never installs
a waiter.

## close

```cpp
void close() noexcept;
```

`close()` is idempotent.  Under the spinlock it sets `closed_ = true` and
detaches both waiter lists.  After releasing the spinlock it:

- marks all detached receivers closed and wakes each through its stored target;
- wakes all detached senders, whose sends complete as dropped/cancelled.

No channel lock is held while a waiter is resumed or posted.

## Destruction

The destructor calls `close()` first, then destroys any buffered values. A
borrowed channel returns no backing; `owned_channel` then unmaps its explicit
mapping. Normal concurrent `send()`, `receive()`, and `close()`
calls are synchronized by the channel lock, but destruction requires external
quiescence: the destructor must not race with active `send()`, `receive()`, or
`close()` calls.

For bound-executor and capture-mode channels, wake target executors must remain
alive, accepting posts, and making progress until waiters woken by `close()` or
by the destructor resume.  Coroutines woken by the destructor must not touch the
channel again during or after destruction.

## Thread safety

The spinlock serialises channel state mutations.  Value moves happen outside the
lock in direct-handoff cases, and wakeups are always published outside the lock.
Concurrent `send()`, `receive()`, and `close()` are safe subject to the
destruction quiescence rule above.  Channel sync wakeups use normal non-blocking
`executor_ref::post()` publication in bound/capture mode; they do not use any
blocking `wait_*` backpressure API.

## Complexity

| Operation | Time |
|-----------|------|
| `send` (buffer has space) | O(1) |
| `send` (direct handoff) | O(1) |
| `send` (blocks) | O(1) |
| `receive` (buffer has data) | O(1) |
| `receive` (direct handoff) | O(1) |
| `receive` (blocks) | O(1) |
| `close` | O(k), k = total detached waiters |
| Borrowed construction | O(1) after checked prepare |
| Owned construction | O(1) + mmap |
| Borrowed destruction | O(count + k) |
| Owned destruction | O(count + k) + munmap |
