# MPMC Queue

`ogi::queue<T, PageShift>` is a reusable bounded multi-producer,
multi-consumer ring over caller-owned mapped storage. Capacity is a live
occupancy bound, not a lifetime publication limit: slots recycle while the
queue remains continuously nonempty. Nonblocking publication and consumption
use atomics only; blocking operations park on Linux futex or FreeBSD umtx
sequence words.

## Template Parameters

| Parameter | Constraint | Default | Example |
|-----------|------------|---------|---------|
| `T` | page-compatible alignment and nothrow move assignment | | `coroutine_handle<>` |
| `PageShift` | Page shift bits | | `14` (16 KiB pages) |

## Memory Layout

The queue receives a mapped region and never acquires or grows backing storage.
The logical slot count is the largest power of two, with a minimum of four,
whose slots fit in the supplied byte count. Any trailing bytes are unused.
These helpers make that rounding explicit:

```cpp
static constexpr size_t slot_bytes;
static constexpr size_t page_bytes;
static constexpr size_t slot_capacity_for_bytes(size_t bytes) noexcept;
static size_t storage_bytes_for_slots(size_t requested_slots) noexcept;
```

The legacy pointer constructor may use a zero-filled virtual mapping whose
pages the operating system backs on normal slot access. It performs no
residency probe or speculative page touch. The prepared borrowed constructor
cannot assume zero-filled caller memory, so its exact requirements classify and
initialize the complete slot region as committed. Ordinary queue progress does
not acquire, remap, advise, or query pages. An explicit empty `try_reset()`
maintenance operation may release pages after page zero with `MADV_DONTNEED`
when the supplied region supports that advice.

Elements are stored in `slot` structs:

```cpp
struct slot {
  size_t sequence;                 // generation plus slot state
  alignas(T) char storage[sizeof(T)];
};
```

`tail_` reserves producer tickets, `head_` claims consumer tickets, and
`reclaim_` advances across the contiguous prefix whose consumers have finished
moving and destroying their values. Thus `tail_ - reclaim_` includes reserved
but unpublished producers and claimed but unfinished consumers and is the exact
live occupancy used for admission.

The low two bits of each sequence encode free, ready, or cancelled; the upper
bits encode the ticket generation. Ticket arithmetic is unsigned. Because the
logical slot count is a power of two and never exceeds the sequence domain,
indexing, occupancy subtraction, ticket wrap, and generation wrap remain
defined modulo `size_t`.

## Construction

```cpp
static expected<resource_requirements, resource_errc>
requirements(size_t requested_slots) noexcept;
static expected<prepared_storage, resource_errc> try_prepare(
    borrowed_region<queue_storage_tag<T, PageShift>>,
    size_t requested_slots) noexcept;
explicit queue(prepared_storage) noexcept;

// Compatibility path for an already validated zero-filled mapping.
explicit queue(byte* base, size_t storage_bytes) noexcept;
```

The prepared path reports invalid, misaligned, overflowing, or one-byte-short
regions before construction and retains their provenance. The pointer path
requires non-null, suitably aligned, zero-filled mapped storage and traps on an
invalid shape. Neither path owns the backing, which must outlive the queue and
every operation or waiter.

## Capacity and observation

```cpp
size_t capacity() const noexcept;       // usable logical slots
size_t storage_bytes() const noexcept;  // bytes used by those slots
size_t size() const noexcept;           // advisory live occupancy
bool empty() const noexcept;            // advisory
```

`size()` and `empty()` are concurrent snapshots, not reservation primitives.
Admission is decided atomically by the `try_*` producer operations.

## Producer API

```cpp
bool try_push(const T& value);
bool try_push(T&& value);
expected<void, resource_errc> try_push_result(const T& value);
expected<void, resource_errc> try_push_result(T&& value);
expected<size_t, resource_errc> try_push_batch(T* values, size_t count);
bool try_push_reserved(size_t reserved_slots, const T& val);
bool try_push_reserved(size_t reserved_slots, T&& val);

template <class... Args>
bool try_emplace(Args&&... args);
template <class... Args>
bool try_emplace_reserved(size_t reserved_slots, Args&&... args);

void wait_push(const T& value);
void wait_push(T&& value);
void wait_push_reserved(size_t reserved_slots, const T& value);
void wait_push_reserved(size_t reserved_slots, T&& value);
template <class... Args>
void wait_emplace(Args&&... args);
template <class... Args>
void wait_emplace_reserved(size_t reserved_slots, Args&&... args);

void push_or_trap(const T& value);
void push_or_trap(T&& value);
template <class... Args>
void emplace_or_trap(Args&&... args);

// Compatibility spellings for the must-succeed tier.
void push(const T& value);
void push(T&& value);
template <class... Args>
void emplace(Args&&... args);
```

The `try_*` tier is nonblocking. `false` means no ticket was reserved and an
rvalue argument was not moved from. The reserved variants admit at most
`capacity() - reserved_slots` live tickets, leaving control-record capacity for
executor stop tokens. Supplying `reserved_slots >= capacity()` returns false.

The `wait_*` tier is explicit unbounded backpressure. It waits on a separate
capacity sequence and retries until it reserves and publishes. The caller must
guarantee queue lifetime and independent consumer progress; waiting on the only
thread capable of consuming can deadlock. The `_or_trap` tier is the explicit
must-succeed policy. The legacy `push` and `emplace` names are aliases for that
tier and do not throw a capacity exception.

The result-bearing tier distinguishes a frozen queue (`closed`) from capacity
pressure (`capacity_exhausted`). Batch admission reserves the complete ticket
interval before moving the first nothrow-movable value; failure moves none.
`try_pop_batch` drains an available FIFO prefix. Mandatory snapshots expose
current occupancy, high-water, rejections, and a zero mapping count for this
always-borrowed queue.

After reservation, a scalar producer constructs the value, release-publishes
the ready sequence, and advances the work sequence once. A batch constructs and
release-publishes its complete admitted interval before advancing that sequence
once for the batch. Either path wakes one consumer only when a consumer is
registered as a possible sleeper. If a
throwing constructor fails, it release-publishes a cancelled tombstone before
rethrowing. Consumers skip that ticket, so a failed constructor cannot block
later FIFO entries or permanently consume capacity.

## Consumer API

### `try_pop` (lock-free)

```cpp
bool try_pop(T& out) noexcept;
```

`try_pop` first compares the head and tail snapshots. A known-empty result
returns without entering the shared freeze/operation counter. Otherwise it
returns false if the next reserved FIFO ticket is not yet published. On success
it claims the ticket, move-assigns `out`,
destroys the stored value, release-publishes the slot's next free generation,
and advances `reclaim_` across every contiguous completed consumer with one CAS.
That reclamation advances the capacity epoch once. It wakes one producer for a
single newly reusable slot, or performs one wake-all when a contiguous batch
makes multiple slots reusable, so multiple blocked producers cannot remain
stranded behind available capacity. Before returning a value it advances the
work sequence and conditionally wakes one consumer as a baton. This is required
because a later ticket may publish first and spend its wake while the FIFO head
is still unavailable; consuming the head must make that already-ready successor
discoverable. Cancelled tickets are reclaimed internally and are never reported
as values.

`try_pop_batch` uses one operation admission, claims up to the requested FIFO
prefix, publishes one contiguous reclamation/capacity epoch, and advances one
consumer-baton epoch. A zero-sized or known-empty batch returns without shared
operation-counter mutation.

### `pop` (blocking)

```cpp
void pop(T& out) noexcept;
```

`pop` uses a sequence-based prepare/recheck/sleep loop:

1. snapshot the work sequence and try to pop;
2. register as a consumer waiter with a sequentially consistent increment;
3. re-read the sequence in that same total order; if it changed, unregister and
   retry the queue predicate;
4. otherwise make one kernel wait attempt against the original sequence;
5. unregister and repeat after every wake, mismatch, interruption, or spurious
   return.

The publisher increments the sequence and reads the waiter count in the same
sequentially consistent order. If it reads zero before a racing registration,
that registration is ordered after the sequence increment and its epoch recheck
cannot still match. If registration is ordered first, the publisher observes a
possible sleeper and wakes it. The kernel's compare-and-wait covers publication
after the epoch recheck. This rules out the state where the publisher skips the
wake while the consumer sleeps on the old epoch, without paying a syscall when
there is no waiter.

Shutdown/control paths that publish one token per consumer can explicitly
advance the sequence and wake the complete consumer wait set after all tokens
are visible:

```cpp
void notify_consumer_waiters() noexcept;
```

This notification does not publish an item or close the queue.

## Freeze and optional reset

```cpp
bool try_reset() noexcept;
```

Normal recycling never calls or depends on reset. `try_reset()` serializes
maintenance callers, freezes new queue operations, wakes blocked waiters, waits
for all operations admitted before the freeze, and then checks
`tail_ == head_ == reclaim_`. If the queue is not completely quiescent it
unfreezes without changing tickets or storage and returns false. If it is
quiescent, it restores generation-zero metadata, advises pages after page zero
away, rebases all tickets to zero, unfreezes, and returns true.

Waiter registration is deliberately separate from operation admission, so a
freeze can wake sleepers and prevent their next queue operation without waiting
for a thread that is parked outside an admitted operation. Destruction still
requires external quiescence and traps if operations or waiters remain.

## Thread Safety

- Producer `try_*` and `try_pop` are MPMC-safe and do not take the maintenance
  mutex.
- Blocking `pop` and producer `wait_*` are MPMC-safe but require the stated
  lifetime and independent-progress preconditions.
- `try_reset()` may race ordinary operations, but maintenance callers must not
  race one another through the same queue's destruction.
- Observation methods are advisory under concurrency.

## Memory Ordering

| Operation | Ordering |
|-----------|---------|
| Producer ticket CAS | acquire-release |
| Ready/cancelled sequence publication | release |
| Consumer sequence observation | acquire |
| Consumer ticket CAS | acquire-release |
| Next-free sequence publication | release |
| Reclaimer sequence observation / ticket CAS | acquire / acquire-release |
| Work/capacity sequence increments | sequentially consistent |
| Work/capacity sequence snapshots | acquire normally; sequentially consistent after waiter registration |
| Consumer/producer waiter registration and publisher waiter test | sequentially consistent |
| Operation admission / freeze | sequentially consistent CAS / RMW |
| Operation departure | release |
| Freeze quiescence observation | sequentially consistent acquire load |

The freeze proof uses one atomic `operation_state_` word: its high bit is
frozen and its low bits count admitted operations. In the single sequentially
consistent order, an admission CAS is either before the freeze RMW, in which
case its count is included and reset waits for its release departure, or after
the freeze RMW, in which case it observes the high bit and cannot enter. There
is no independent `active_`/`tail_` store-buffering outcome. The acquire
observation of the final release-decrement orders admitted operations before
storage reset; publication, consumption, and reclamation retain their own
per-slot release/acquire edges.

# MPSC Queue

`ogi::mpsc_queue<T, CapShift>` is a bounded, caller-backed multiple-producer,
single-consumer ring queue used by strand pending queues and destroy-queue MPSC
lanes.  Producers reserve ordered slots by CASing `tail_` only while
`tail - head_public_ < capacity`; the consumer publishes `head_public_` after
emptying the next FIFO slot.  A reserved-but-not-ready slot still counts
against capacity, so producers never wait on individual slot flags.

The canonical type is constructed from `try_prepare` over
`borrowed_region<mpsc_queue_storage_tag<T, CapShift>>`. Its exact requirements
cover all slots and one-byte-short preparation is non-mutating.
`owned_mpsc_queue<T, CapShift>` is the explicit compatibility adapter that
acquires/releases an anonymous mapping.

## Producer API

```cpp
bool try_push(const T& value) noexcept;
bool try_push(T&& value) noexcept;
template <class... Args> bool try_emplace(Args&&... args) noexcept;
expected<void, resource_errc> try_push_result(const T& value) noexcept;
expected<void, resource_errc> try_push_result(T&& value) noexcept;
expected<size_t, resource_errc> try_push_batch(T* values,
                                                size_t count) noexcept;

void push(const T& value) noexcept;
void push(T&& value) noexcept;

void wait_push(const T& value) noexcept;
void wait_push(T&& value) noexcept;
template <class... Args> void wait_emplace(Args&&... args) noexcept;
```

`try_*` is non-blocking.  `false` means no slot was reserved, no value was
published, and an rvalue argument was not moved from.  `push()` is only the
compatibility wrapper: it retries for bounded consumer progress and traps if the
queue stays full.  It is not an unbounded blocking backpressure API.

The typed/batch variants follow the shared queue rules. Mandatory snapshots
report exact active capacity, current/high-water occupancy, rejections, and
mapping calls. Borrowed instances report zero mappings; owned adapters report
their explicit mapping.

`wait_push()` / `wait_emplace()` are the explicit unbounded producer
backpressure APIs.  They return only after one slot has been reserved and one
value has been published.  Capacity exhaustion is handled by waiting and
retrying; there is no timeout and no failure result.  The rvalue overload does
not move from its argument until reservation succeeds.

## Capacity wait sequence

Each queue has a 32-bit `capacity_seq_` word, separated from the producer and
consumer indices. The single consumer release-publishes a new `head_public_`,
then increments the epoch with sequentially consistent ordering. A scalar pop
wakes one registered producer; a batch pop advances the epoch once and performs
one wake-all when it frees multiple slots. Higher-level
close paths that need blocked producers to re-check their own closed predicate
may call `notify_capacity_waiters()`, which increments the same sequence and
wakes all registered producer waiters; this does not close the queue by itself.

Low-level helpers expose the same protocol:

```cpp
uint32_t capacity_epoch() const noexcept;
void wait_capacity_change(uint32_t epoch) noexcept;
void notify_capacity_waiters() noexcept;
uint32_t producer_waiter_count() const noexcept;
```

Producer wait loops use snapshot/retry/wait:

1. try to publish normally;
2. on full, snapshot `capacity_epoch()`;
3. retry the non-blocking operation once;
4. if still full and the epoch is unchanged, call
   `wait_capacity_change(epoch)`, which registers and rechecks the epoch before
   entering the kernel;
5. after every return, including `EINTR`, `EAGAIN`, or a spurious wake, re-check
   the queue-full and any higher-level closed predicates.

`wait_capacity_change()` increments `producer_waiters_` while it may sleep so
lifetime code can diagnose blocked producers.  Destroying an `mpsc_queue` with
producer waiters still present is invalid and traps when detected.

The epoch and waiter count use the same sequentially consistent handshake as
the MPMC queue: a consumer that observes no waiter is ordered before the
waiter's registration, so the waiter's post-registration epoch check observes
the capacity publication; a registration ordered first is visible to the
consumer, which performs the wake. Consequently no-waiter scalar or batch pops
make zero native wake calls without admitting a lost-wake execution.

## Preconditions

`wait_*` is a bare queue primitive.  Callers must guarantee that the queue
storage outlives all blocked producers and that an independent consumer can run
to publish head progress.  Calling `wait_*` from the only thread that can drain
the queue can deadlock.  Use `try_*` or the bounded/trapping compatibility
wrappers in final-suspend paths, stop callbacks, and other no-block contexts.
