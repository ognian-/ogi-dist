# Strand

`ogi::strand<Base, CapShift>` is an executor adapter that serialises coroutine
execution through an underlying base executor.  Tasks posted to a strand never
run concurrently, even when the base has multiple worker threads.

## Template Parameters

| Parameter | Constraint | Default | Meaning |
|-----------|------------|---------|---------|
| `Base` | `Executor` | | Underlying executor type |
| `CapShift` | | `12` | log2 capacity of the internal MPSC queue |

All `strand<Base, CapShift>` instantiations satisfy `Executor` and opt in to
the shared-core ABI.  The shared-core reference keeps the strand core alive; it
only keeps the base alive in the owning-base `strand<executor_handle>` mode.
Direct object calls may race `close()` only while the public strand wrapper's
lifetime is otherwise guaranteed; use `s.share()` for producers that may race
owner destruction.

## Lifetime modes

- `strand<Base> s{base}` keeps the historical source-compatible constructor.
  Handles/references retain the strand core, but the base target is still
  non-owning: the caller must keep the base object alive and accepting until the
  strand is closed and idle.
- `strand<executor_handle> s{base.share()}` is the shared-lifetime mode.  The
  strand core stores an owning base `executor_handle`, and `s.share()` returns an
  owning handle to the strand core.  External producer threads should use that
  handle when they may race strand owner destruction.
- A shared base handle keeps base memory alive, but it does not make stopping the
  base first a normal fallback path.  If a stopped base prevents strand drain
  scheduling before the strand is closed/idle, the strand traps rather than
  silently stranding queued work.

## Storage planning

```cpp
struct strand_options {
  executor_shutdown_options shutdown{};
  executor_queue_routing routing = executor_queue_routing::serialized_base;
  size_t drain_frame_bytes = 4096;
  size_t drain_frame_alignment = 4096;
  size_t maximum_drain_batch = 64;
};

static expected<resource_requirements, resource_errc>
requirements(strand_options = {}) noexcept;

static expected<strand, executor_prepare_error>
try_prepare(borrowed_region<storage_tag>, Base&,
            strand_options = {}) noexcept;

template <Executor Base, unsigned CapShift = 12>
using owned_strand = strand<Base, CapShift>;
```

The borrowed root contains the core, exact pending-ring storage, and a one-slot
frame domain for the persistent drain coroutine. `drain_frame_bytes` and
`drain_frame_alignment` are checked parts of the aggregate requirements. The
compiler frame must fit the declared usable size; an undersized class makes
`try_prepare` return a typed `unsupported_resource` result and rolls the
partially constructed core back without acquiring backing. The
historical constructors are compatibility owning paths; `owned_strand` names
that choice explicitly and maps one aggregate root. `uses_owned_backing()`
reports the live choice. A supplied region must outlive the wrapper and every
retained strand handle. See [Executor Planning](EXECUTOR-PLANNING.md) for the
common region, retained-lifetime, error, and rollback rules.

## Design Overview

The mutable strand state lives in a planned core: borrowed pending MPSC queue,
close submit gate, state word, persistent drain coroutine, and base scheduling
target. The public wrapper owns one intrusive core reference; handles and
lifetime-aware `executor_ref` copies retain the same core.

A persistent drain coroutine pops handles from the FIFO queue and resumes them
one at a time, setting TLS to identify the strand. It resumes at most
`maximum_drain_batch` pending handles in one base-executor turn. If the budget
is exhausted, it reposts its persistent frame to the base and suspends while
remaining logically active; an unrelated base runnable therefore gets a
scheduling opportunity no later than one configured batch. When the queue
empties, the drain atomically releases the strand lock and suspends idle.

The pending-ring storage policy is explicit. `detail::strand_queue<N>` is the
caller-backed primitive with exact requirements, typed-region prepare,
`try_admit`, and mandatory occupancy/high-water/rejection counters. Both root
modes use that borrowed primitive; only the owning root performs a mapping.
The compiler-created persistent drain frame uses the strand root's planned
one-slot frame domain. Construction therefore performs no global coroutine
allocation, and close returns that frame before the borrowed root may expire.

`maximum_drain_batch` is a required nonzero progress budget. It does not change
the strand root byte requirement, but it is part of the runtime plan: zero is
rejected as `resource_errc::insufficient_slots`, and
`maximum_drain_batch()` reports the accepted value.

### State Encoding

Single atomic `uintptr_t state_`:

- **0** — idle, drain suspended and no coroutine executing.
- **1** — drain coroutine running, queue may be empty.
- **2** — drain running and a new push occurred since the last check.
- **3** — starting, an idle poster is probing base capacity before publishing
  its handle.
- **4** — publishing, an active poster is publishing while the pending flag is
  clear.
- **5** — publishing+pending, an active poster is publishing while the pending
  flag is already set.

`try_post()` runs under the strand submit gate.  The first post that observes
state `0` transitions to `3` and probes the base executor before publishing the
user handle; base capacity rejection can therefore return `false` without
consuming the handle.  After the drain schedule is accepted, the poster
publishes the handle and marks state `2`.  Posts that observe an active drain
first transition state to `4` or `5`, then publish to the queue, then restore
state `2` (or `1` on capacity rejection).  This prevents the drain from
suspending between a producer's state observation and queue publication.

## Scheduling

### `try_post(h)` / `post(h)`

`try_post()` acquires the strand submit gate before touching the pending queue
or scheduling the drain coroutine.  If the strand is closed, the bounded strand
queue is full, or an idle drain cannot be scheduled because the base currently
rejects the schedule, it returns `false` without consuming `h`.  `post()` traps
on the same rejection.

The owning-base mode keeps base memory alive, but the base must still remain
accepting enough for required drain scheduling.  If an already-published handle
could otherwise be stranded by a base-stopped-first violation, the strand traps
rather than silently losing work.

That progress obligation includes fairness reposts. From the first accepted
strand post until close observes the strand idle, the base must remain accepting
and its bounded admission plan must leave one slot available for each active
strand drain that can exhaust its batch. A fairness repost failure is a planning
contract violation and traps because the strand already owns published user
handles and cannot return them to callers. When composing several strands over
one bounded base, reserve the corresponding base admissions in advance.

`try_post_result(h)` exposes the same ownership-preserving operation with typed
errors: `closed`, `capacity_exhausted`, or `base_rejected`. The boolean
`try_post` remains the compatibility projection.

### `wait_post(h)`

`wait_post()` is a direct-object-only blocking capacity extension:

```cpp
bool wait_post(std::coroutine_handle<> h) noexcept;
```

It is intentionally not part of `Executor`, `executor_ref`, or
`executor_handle`.  `true` means the handle was accepted and ownership
transferred to the strand.  `false` means the handle was not accepted because
the strand was closed or because scheduling the persistent drain coroutine on
the base executor was rejected; on `false`, the caller still owns `h` and must
reschedule or destroy it.  A full strand pending queue is not a `false` result:
`wait_post()` waits on the pending queue's capacity sequence and retries until
capacity is available or a close/base rejection is observed.

The wait loop never holds a strand submit permit while sleeping for capacity.
It acquires the permit only for the short publication/schedule attempt, releases
it on capacity rejection, snapshots the queue capacity epoch, retries, and then
waits only if the epoch is unchanged.

Calling from the strand drain preserves the non-blocking accepted fast path.  If
the pending queue is full and progress would require the same drain coroutine to
pop work, `wait_post()` traps instead of self-deadlocking.

### `dispatch(h)`

Returns `h` if `running_in_this_thread()` is true, allowing symmetric transfer
from inside the strand without acquiring a submit permit.  Otherwise it follows
the normal posting path and traps on `post()` rejection.

The drain budget counts pending FIFO handles, not arbitrary coroutine work
performed inside one handle. A chain that explicitly selects same-executor task
dispatch may symmetrically transfer within that turn. Workloads that require a
scheduling boundary at every awaited edge should select
`scheduled_continuation_trait<BaseTrait>`; that policy remains observably
posted and therefore participates in the base/strand queue budget.

### Destroy queues

Public `enqueue_destroy(h)` is treated as an external submission and is rejected
after close.  Executor-internal final-suspend destruction uses
`enqueue_destroy_from_final_suspend(h)` and forwards to the base final-suspend
path only while already accepted strand work is draining; after close has
completed the internal path traps instead of touching a legacy non-owning base.

`drain_destroy(n)` is not a strand submission.  While the strand is still open
or closing it forwards to the base executor; after close has completed it returns
0 so retained handles do not need to touch a legacy non-owning base.

## Close / destruction

`close()` is idempotent and waitable.  The close owner:

1. closes the strand submit gate;
2. waits for active posters to finish queue/wake publication;
3. advances the pending queue capacity sequence and wakes blocked
   `wait_post()` callers so they can observe closure;
4. waits until the drain coroutine publishes idle (`state_ == 0`);
5. destroys the persistent drain coroutine.

Concurrent direct `close()` callers wait for the close owner.  Calling
`close()` from the strand drain coroutine is unsupported and traps.

The wrapper destructor calls `close()`, waits for any direct close or
`wait_post()` calls that had already entered while wrapper lifetime was
guaranteed, then releases the wrapper's owner reference.  A retained shared core
defensively closes in its destructor before releasing an owning base handle.

After close, `try_post()` returns `false`, `wait_post()` returns `false` with
handle ownership retained by the caller, and `post()` traps.  Calls through a
strand `executor_handle` after wrapper destruction operate on the retained core
and reject through the closed gate without dereferencing the destroyed wrapper;
those generic handles do not expose `wait_post()`.

A capacity wake is not, by itself, waiter quiescence.  The public wrapper tracks
direct `wait_post()` calls that entered before destruction and waits for them to
return after `close()` before releasing the owner reference.  Callers that may
race owner destruction must nevertheless keep the `strand` wrapper alive while
calling this direct-object API and join/quiesce those calls before allowing
destruction to begin, or use only retained generic handles and their
non-blocking `try_post()` surface.

## Thread Safety

All posted coroutines execute serially.  Concurrent `try_post()` calls are safe
while the strand core is alive; use `strand::share()` for producers that may race
owner destruction.  `wait_post()` is direct-object-only and requires the wrapper
lifetime to be held for the duration of the call.  Legacy/non-owning-base use
still requires the base to outlive and remain accepting until the strand is
closed and idle.
