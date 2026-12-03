# Planned runtime storage

The low-level runtime storage layer separates finite storage planning from
backing ownership. Canonical primitives publish checked `requirements(...)`,
validate a typed `borrowed_region<Tag>` with `try_prepare(...)`, and construct
only from the resulting prepared token. A failed prepare does not touch the
region. The region and its provenance remain caller-owned for the complete
object lifetime.

Compatibility paths that acquire anonymous mappings have an `owned_*` name.
They are useful during migration and in hosted convenience code, but they are
not a sealed planned-runtime path.

## Components

| Planned primitive | Explicit mapping adapter | Planned resource |
|---|---|---|
| `queue<T, PageShift>` | none; it was already nonowning | Shared MPMC ring |
| `mpsc_queue<T, CapShift>` | `owned_mpsc_queue<T, CapShift>` | MPSC ring |
| `chase_lev_deque` | `owned_chase_lev_deque` | Every finite growth generation |
| `thread_inbox` | `owned_thread_inbox` | Targeted worker inbox |
| `detail::worker_destroy_queue<N>` | `detail::owned_worker_destroy_queue<N>` | Fast and waiter lanes |
| `detail::shared_destroy_queue<N>` | `detail::owned_shared_destroy_queue<N>` | Shared destroy lane |
| `channel<T>` | `owned_channel<T>` | Channel value ring |
| `detail::strand_queue<N>` | `detail::owned_strand_queue<N>` | Strand pending ring |
| `worker_record_storage<T>` | none | Raw worker record slots |
| `thread_record_storage<T>` | none | Raw thread record slots |
| `parked_bitmap_storage` | none | Parked-worker words |
| `thread_stack_storage` | none | Fixed-stride stack regions |
| `event_batch_storage<Event>` | none | Trivial kernel event records |

Thread pool, WSE, blocking-I/O, strand, and both native reactor cores now
compose these primitives into aggregate borrowed layouts. Their explicit
owning adapters map one root and then use the same prepared forms; subcomponents
do not map independently. Reactor descriptor/operation pools remain Phase 12.

## Prepare pattern

The caller asks for the exact requirement, supplies a suitably aligned region,
and receives an unforgeable-by-convention prepared record:

```cpp
using queue_type = ogi::mpsc_queue<int, 8>;
using tag = ogi::mpsc_queue_storage_tag<int, 8>;

auto required = queue_type::requirements();
auto region = ogi::borrowed_region<tag>::try_make(
    memory, required->backing_bytes, required->alignment, provenance);
auto prepared = queue_type::try_prepare(*region);
queue_type queue{*prepared};
```

Requirements are exact. `backing_bytes` includes every internally aligned
subregion, `slot_count` identifies physical slots (for a prepartitioned deque,
the sum across generations), and the memory-kind field records what
construction touches. Passing a region one byte short returns
`resource_errc::insufficient_bytes` before any initialization. Invalid power-
of-two capacities and arithmetic overflow are values, not partial
construction.

Prepared records retain the region provenance. The live primitive exposes it
where the primitive holds one region. Destroying a borrowed primitive ends
contained object lifetimes but never releases the caller's backing.

## Finite Chase–Lev generations

Planned deques require both capacities:

```cpp
ogi::chase_lev_deque_options options{
    .initial_capacity = 64,
    .max_capacity = 1024,
};
```

`max_capacity == 0` is rejected with `resource_errc::policy_mismatch` in the
planned API. Requirements include arrays for 64, 128, 256, 512, and 1024
slots. Construction starts every array/slot lifetime before the deque is made
visible. Growth copies into the next prepared generation and publishes it; it
never maps. Old generations remain live until deque destruction so an already
running thief can finish against its sampled generation. At the finite maximum,
`try_push_result` returns `resource_errc::capacity_exhausted` without consuming
the handle.

`owned_chase_lev_deque` retains the old grow-on-demand mapping policy. Its
`max_capacity == 0` remains the compatibility spelling for no project-imposed
limit and is therefore not seal-safe.

## Typed admission and observation

The planned queue family adds result-bearing operations alongside compatibility
boolean/trapping calls:

```cpp
auto result = queue.try_push_result(value);
auto strand_result = pending.try_admit(handle);
auto channel_result = channel.try_send(value);
```

Capacity pressure returns `resource_errc::capacity_exhausted`; channel/strand
lifecycle can additionally return `closed` or `base_rejected`. A failed
nonblocking operation does not move its input.

Each bounded admission primitive maintains mandatory `resource_counters`.
Snapshots report current occupancy, configured active capacity, high-water,
rejections, failures, fallbacks, mappings, and syscalls. Borrowed construction
leaves `mappings == 0`; explicit owned adapters record their mapping. Queue
consumption releases occupancy only after ownership has transferred and the
slot has been made reusable.

The shared MPMC and MPSC queues also provide all-or-none batch admission for
nothrow-movable values:

```cpp
auto admitted = queue.try_push_batch(values, count);
size_t drained = queue.try_pop_batch(output, output_capacity);
```

The producer reserves the complete ticket interval before moving the first
value. A capacity failure moves none. Once admitted, every ticket is published
exactly once. Consumers may drain a prefix; FIFO and individual element
lifetime rules do not change.

## Records, bitmaps, stacks, and event batches

`worker_record_storage<T>` and `thread_record_storage<T>` are typed raw-slot
views. They intentionally do not start `T` lifetimes: aggregate executor
preparation validates every region first, then constructs records
transactionally.

`parked_bitmap_storage::try_prepare` validates the whole word array before
zeroing it. Mark/clear operations are atomic and reject an out-of-range worker
index as `insufficient_slots`.

`thread_stack_storage` checks the stack count, nonzero per-thread size, and
power-of-two alignment, then publishes fixed-stride typed subregions. Executor
planning validates `PTHREAD_STACK_MIN` and platform attribute support before
creating threads. The current explicit policy inserts no implicit guard pages;
the supplied spans are usable stack bytes. `event_batch_storage<Event>` accepts
only trivial event records, starts every record lifetime after complete
validation, and never owns the backing.

## Ownership and sealing rules

- A borrowed primitive never calls `mmap`, `munmap`, global allocating
  `new/delete`, or a supplied allocation domain during construction or steady
  operation.
- Its backing must outlive the primitive, all queued values, and all concurrent
  operations/waiters.
- Prepared capacity is immutable. Pressure is reported; there is no fallback
  growth.
- Blocking wait APIs still require independent consumer progress and external
  lifetime coordination. Planning memory does not make an otherwise
  self-deadlocking wait safe.
- `owned_*` adapters may map/unmap and, for an unbounded owned deque, grow.
  They must not be included in a sealed aggregate plan.

See [RESOURCE-PLANNING](RESOURCE-PLANNING.md) for the generic arithmetic,
layout, provenance, allocation-domain, and counter contracts.
