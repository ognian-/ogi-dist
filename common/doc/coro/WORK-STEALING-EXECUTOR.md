# Work-Stealing Executor

`ogi::work_stealing_executor<Traits, PageShift>` is a TMC-inspired
coroutine scheduler with per-worker work deques, targeted inboxes, a shared
fallback queue, futex parking, and per-worker coroutine destroy queues.
Workers run local work first and steal from other workers when idle.

The executor has a retained planned core. The borrowed path places the core,
shared ring, worker metadata, every finite deque generation, inboxes, destroy
lanes, pthread records, and stacks in one supplied region. The compatibility
constructor maps one aggregate root; `owned_work_stealing_executor` names that
choice explicitly. See [Executor Planning](EXECUTOR-PLANNING.md) for the common
planning, affinity, stack, typed-error, rollback, and retained-region contract.

`share()` returns the common owning `executor_handle`; `share_typed()` /
`share_work_stealing()` return the typed owning
`work_stealing_executor::handle` for priority and targeted posting. Use one of
these handles for producer threads that may race public wrapper destruction.
Direct object calls may race `stop()` only while wrapper lifetime is otherwise
guaranteed.

## Template Parameters

| Parameter | Default | Meaning |
|-----------|---------|---------|
| `Traits` | `cpu_trait` | Coroutine trait bundle |
| `PageShift` | `14` | Page shift for shared queue (16 KiB pages) |

`static_assert(Executor<work_stealing_executor<>>)`.\
`static_assert(Executor<work_stealing_executor<compute_trait>>)`.

## Construction Options

```cpp
struct work_stealing_executor_options {
  size_t shared_queue_capacity = /* 64 MiB default */;
  size_t local_deque_capacity = 1024;         // initial capacity
  size_t local_deque_max_capacity = 65536;    // finite planned maximum
  size_t spin_count = 64;
  size_t thread_inbox_capacity = 1024;
  executor_thread_options threads{};
  executor_shutdown_options shutdown{};
  executor_queue_routing routing =
      executor_queue_routing::local_inbox_shared_fallback;
};

inline constexpr size_t legacy_work_deque_capacity = size_t{1} << 16;
inline constexpr size_t legacy_wse_local_deque_capacity =
    legacy_work_deque_capacity;
inline constexpr size_t legacy_wse_spin_count = 128;
// thread_inbox::legacy_capacity == 4096

explicit work_stealing_executor(
    size_t num_workers,
    work_stealing_executor_options options = {});

static constexpr size_t default_shared_queue_capacity;
static constexpr size_t legacy_shared_queue_capacity;
static constexpr size_t default_local_deque_capacity;
static constexpr size_t default_local_deque_max_capacity;
static constexpr size_t default_spin_count;
static constexpr size_t default_thread_inbox_capacity;
static size_t minimum_shared_queue_capacity(size_t required_slots = 8) noexcept;
static expected<resource_requirements, resource_errc>
requirements(size_t workers, work_stealing_executor_options = {}) noexcept;
static expected<work_stealing_executor, executor_prepare_error>
try_prepare(borrowed_region<storage_tag>, size_t workers,
            work_stealing_executor_options = {}) noexcept;
size_t shared_queue_capacity() const noexcept;
size_t configured_local_deque_capacity() const noexcept;
size_t configured_local_deque_max_capacity() const noexcept;
size_t spin_count() const noexcept;
size_t thread_inbox_capacity() const noexcept;
executor_plan_descriptor plan_descriptor() const noexcept;
bool uses_owned_backing() const noexcept;

template <CoroTraits Traits = cpu_trait, size_t PageShift = 14>
using owned_work_stealing_executor =
    work_stealing_executor<Traits, PageShift>;

executor_handle share() noexcept;
using handle = work_stealing_executor_handle<Traits, PageShift>;
handle share_typed() noexcept;
handle share_work_stealing() noexcept;
```

`default_shared_queue_capacity` is a 64 MiB shared-queue virtual reservation.
The historical 4 GiB reservation is still available explicitly as
`work_stealing_executor<>::legacy_shared_queue_capacity`. An owning adapter
reserves it as virtual address space in its aggregate root; a borrowed caller
chooses the backing/commit policy. `ogi::queue` continuously reuses its bounded
ring without an empty/reset epoch. Tests or constrained processes can use a
smaller shared-ring region:

```cpp
ogi::work_stealing_executor_options opts{};
opts.shared_queue_capacity =
    ogi::work_stealing_executor<>::minimum_shared_queue_capacity();
ogi::work_stealing_executor<> exec{2, opts};
```

Shared queue capacity is measured in bytes.  It must fit within the 4 GiB
mapped-region limit (`legacy_shared_queue_capacity` is the largest supported
reservation), cover at least one queue page, and provide several slots.
The usable shared slot count is the largest power of two fitting the byte
reservation; `minimum_shared_queue_capacity(required_slots)` rounds for that
rule before applying the minimum-page requirement.
The remaining policy knobs are per-worker: local deque initial capacity
(handles per priority deque), local deque maximum capacity, targeted inbox
capacity (handles), and spin count before a worker parks. Every deque doubling
generation and inbox is prepartitioned in the root. Reducing the bounds reduces
aggregate bytes. The initial deque, maximum deque, and inbox capacities must be
non-zero powers of two, and the maximum must be at least the initial capacity.
The configured `local_deque_capacity` is the initial capacity; local deques
grow into already-prepared generations as owner workers post more local work.
`local_deque_max_capacity` controls when growth stops: once that maximum is
reached, local deque `try_push()` returns `false` and WSE spills to the shared
queue. Setting the max equal to the initial capacity selects fixed-capacity/
spill mode. Zero is rejected by WSE planning because it cannot describe a
finite root. The separate low-level `owned_chase_lev_deque` retains the old
unbounded compatibility option and is not seal-safe.

## Architecture

Three-tier posting hierarchy:

```
┌───────────────────────────────────────────────────────┐
│              shared_queue (ogi::queue, fallback)       │
└──────────────────────┬────────────────────────────────┘
                       │
   ┌───────────────────┼───────────────────┐
   │                   │                   │
Worker 0            Worker 1            Worker N-1
┌──────────────┐  ┌──────────────┐  ┌──────────────┐
│ deque[0]     │  │ deque[0]     │  │ deque[0]     │
│ deque[1]     │  │ deque[1]     │  │ deque[1]     │
│   ...        │  │   ...        │  │   ...        │
│ deque[P-1]   │  │ deque[P-1]   │  │ deque[P-1]   │
│ inbox        │  │ inbox        │  │ inbox        │
│ destroy_q    │  │ destroy_q    │  │ destroy_q    │
│ futex_word   │  │ futex_word   │  │ futex_word   │
│ steal_rng    │  │ steal_rng    │  │ steal_rng    │
└──────────────┘  └──────────────┘  └──────────────┘
```

A separate `parked_words` bitmap tracks one bit per worker currently
announced as parked.

P = `num_priorities` = `max(1, Traits::priority)`.

## Per-Worker State

```cpp
struct alignas(128) worker_state {
    chase_lev_deque deques[num_priorities];  // configured initial/max capacity
    thread_inbox inbox;                      // constructed with configured capacity
    detail::worker_destroy_queue<> destroy_q;
    alignas(cache_line_size) uint32_t futex_word;  // 0=running, 1=sleeping
    uint64_t steal_rng_state;
};
```

`alignas(128)` prevents false sharing between adjacent workers.

## Work Deques

`chase_lev_deque` is a real lock-free single-owner / multi-thief Chase-Lev work
deque storing `std::coroutine_handle<>`: only the owning worker may call
`try_push`, `push`, or `pop`; any worker may call `steal`; destruction requires
all owners/thieves to be stopped and joined.

The owner push fast path is wait-free in the usual Chase-Lev sense: it takes no
lock, performs no CAS, and does not serialize with thieves.  It writes the
handle into the current circular array and then release-publishes the advanced
`bottom_`.  Owner `pop()` updates the owner end and uses the classic seq-cst
fence/CAS protocol only for the last-element race with thieves.  Thieves steal
from `top_` in FIFO order and take ownership only by winning the seq-cst CAS
that advances `top_`; failed CAS paths discard any pre-read handle.

Storage is a preplanned chain of power-of-two circular arrays indexed by
checked 64-bit counters: `top_` is monotonic, while owner-only `bottom_` is
non-modulo and moves down during `pop()`. Slots store plain `void*` coroutine
addresses and are accessed through the project atomic primitives. The v2
default initial capacity is
`work_stealing_executor<>::default_local_deque_capacity` = 1024 handles,
configurable via `work_stealing_executor_options::local_deque_capacity`; the
v1 65 536-handle initial capacity remains spellable as
`legacy_wse_local_deque_capacity`.  `capacity()` reports the current array
capacity, which may be larger than the initial capacity. The finite maximum is
configured via `local_deque_max_capacity` and must be a power of two greater
than or equal to the initial capacity. Each priority level gets its own
per-worker deque and advances through its own prepared generations.

Grow is owner-only.  When the active interval fills the current array,
`try_push()` selects the next prepared doubled array, copies `[top_, bottom_)`,
release-publishes it, and only then publishes the pushed element by advancing
`bottom_`. No mapping or allocation occurs. Old generations remain live until
destruction, so thieves that captured an older
`top_`/`bottom_`/array tuple can finish safely without hazard pointers or epochs.
If the configured maximum has been reached, `try_push()` returns `false` without
consuming or publishing the handle; the WSE local-post path uses that result to
spill work to the shared queue.

The manual `ogi_common_bench_chase_lev_deque` target measures the deque and
work-stealing executor.

```
         ┌─── top_ (thief steals FIFO from here)
         ▼
buf: [ . | h0 | h1 | h2 | h3 | . . . ]
                               ▲
                               └─── bottom_ (owner pushes/pops LIFO)
```

| Operation | Caller | End | Description |
|-----------|--------|-----|-------------|
| `try_push(h)` | Owner | `bottom_` / LIFO | Store at `bottom_`; grow if needed; return `false` only at configured max |
| `push(h)` | Owner | `bottom_` / LIFO | Compatibility wrapper; traps if `try_push` returns `false` |
| `pop()` | Owner | `bottom_` / LIFO | Remove newest handle; CAS only for the last-element race |
| `steal()` | Thief | `top_` / FIFO | Read at `top_` and win the CAS that advances `top_` |

## Thread Inbox

Bounded MPSC circular buffer for targeted thread-to-thread posting.
Default capacity is 1024 handles, configurable via
`work_stealing_executor_options::thread_inbox_capacity`; the v1 4096-handle
capacity remains spellable as `thread_inbox::legacy_capacity`.  Capacity must
be a non-zero power of two.  Flag-per-slot pattern (same as `ogi::queue`).

| Operation | Caller | Description |
|-----------|--------|-------------|
| `push(h)` | Any producer | CAS on `write_`, store handle, set flag to `READY` |
| `pop(h&)` | Owner only | Check flag at `read_`, move handle, advance |

Returns `false` on full (push) or empty (pop).  `write_` and `read_` are
each `alignas(cache_line_size)`.

## Posting (Three-Tier)

### `try_post(h)` / `post(h)`

`try_post(h)` acquires the external submit gate before touching worker-local
state, the shared queue, or wake state.  If the gate is closed it returns
`false` without consuming `h`.  While accepting:

1. If the caller is a worker of this executor, try to push to the worker's local
   deque at priority 0.  The owner fast path enqueues locally; if the current
   array is full, the owner may grow it first up to the configured maximum.
2. If that local deque cannot grow because the configured maximum has been
   reached, spill to the shared queue.
3. If the caller is not a worker of this executor, push to the shared queue.
4. Wake one sleeping worker and return `true`.

If the local deque, target inbox, or shared queue has no final capacity,
`try_post` returns `false` without publishing work, waking a worker, or
consuming the handle.  `post(h)` is the compatibility wrapper required by the
`Executor` concept: it calls `try_post(h)` and traps on after-stop or capacity
rejection.

Direct calls may race `stop()` only while object lifetime is held.  Calls
through `executor_handle` or the typed WSE handle retain the core and may race
owner destruction.

### `try_post(h, prio)` / `post(h, prio)`

Same as `try_post(h)` / `post(h)` but the local worker path chooses
`deques[prio_idx]`, where `prio_idx` is clamped to `[0, num_priorities)`.  If
the selected local deque has reached its configured maximum and cannot grow,
the handle spills to the shared queue.  When the caller is not a worker of this
executor, both priority and non-priority posting use the shared queue, which has
no priority ordering.  The `prio` parameter is therefore only meaningful for
on-worker posts.

Priority posting is available on the concrete executor and on the typed owning
`work_stealing_executor::handle` returned by `share_typed()` /
`share_work_stealing()`.

### `try_post_to(h, target)` / `post_to(h, target)`

`try_post_to(h, target)` validates `target` first.  Invalid targets return
`false` without acquiring the submit gate and without consuming `h`.  Valid
targets acquire the external submit gate before touching the target inbox or
wake state:

1. Try the target worker's inbox.  If accepted, wake that specific worker.
2. If the inbox is full, fall back to the shared queue and wake any worker.
3. If the fallback is also full, return `false` with `h` still owned by the
   caller and with no wake performed.

`post_to(h, target)` preserves the historical invalid-target `false` result,
but traps on valid-target after-stop or capacity rejection.

### `push(h)`

Alias for `post(h)`.

### `dispatch(h)`

Returns `h` if `running_in_this_thread()` — the caller symmetric-transfers
into the handle.  Otherwise calls `post(h)` and returns
`std::noop_coroutine()`.  It never calls `h.resume()` itself; see the
`Executor` concept docs for the resumption invariant.

### `schedule()`

Returns a `schedule_awaitable` that suspends and calls `post(h)`.

## Worker Loop

```
loop:
  h = find_work(ws, idx)
  if h: h.resume(); drain local destroy queue; continue

  if stopped_:
    h = find_work(ws, idx)      // fresh post-stop scan
    if !h: break
    h.resume(); drain local destroy queue; continue

  // spin phase (options.spin_count iterations; default 64)
  found = false
  for spin in 0..spin_count-1:
    h = find_work(ws, idx)
    if h: h.resume(); drain local destroy queue; found = true; break
    if stopped_:
      h = find_work(ws, idx)    // fresh post-stop scan
      if !h: exit
      h.resume(); drain local destroy queue; found = true; break

  if found: continue

  // park phase
  drain local destroy queue
  store futex_word = 1 (release)
  set this worker's parked bitmap bit
  sequentially consistent fence
  h = find_work(ws, idx)        // double-check after announcing sleep
  if !h and stopped_:
    h = find_work(ws, idx)      // fresh post-stop scan
  if h:
    store futex_word = 0; clear parked bit
    h.resume(); drain local destroy queue; continue
  if stopped_:
    store futex_word = 0; clear parked bit
    break

  futex_wait(&futex_word, 1)
  store futex_word = 0; clear parked bit
```

### `find_work` scan order

1. Own deques — LIFO pop, highest priority (index 0) first.
2. Own inbox — FIFO pop.
3. Steal from other workers — FIFO steal using a randomized permutation:
   random start plus a stride coprime to `num_workers_`, so each other worker
   is visited at most once per scan.  All priority levels are scanned per
   victim.
4. Shared queue — `try_pop`.

## Destroy Queues

Each worker has a `detail::worker_destroy_queue<>`.  While the executor is
accepting, worker-owned final suspend paths enqueue into the current worker's
fast lane.  Foreign final suspend paths choose a worker queue with
`destroy_waiter_cursor_` and wake that worker.

Public/external `enqueue_destroy()` is an external submission and acquires the
same submit gate as posting before touching worker destroy queues or wake state;
after close it traps before consuming the handle.  Task final suspend uses the
separate internal `enqueue_destroy_from_final_suspend()` path, which remains
valid during the stop drain window until `stop()` closes internal producers and
performs the final drain.  If a foreign worker is already in that internal path
while stop closes, `stop()` waits for it before the final drain.

Workers drain their destroy queue after running a coroutine and before parking.
Public/handle `drain_destroy(n)` serializes with stop's all-worker final drains
through the per-core drain lock.  `stop()` joins workers, drains all worker
destroy queues, closes the internal final-suspend path, waits for any internal
enqueue that acquired its permit before close, and drains the queues again
before worker state can be unmapped.  Destroy queues are not a synchronization
mechanism for external producers; the submit/internal gates provide that cutoff.

## Wake Protocol

- Each worker has one bit in the executor's parked-worker bitmap. A worker
  stores `futex_word = 1`, sets its bit, executes a sequentially consistent
  fence, then performs the normal double-check for work/stop before calling
  `futex_wait`. When it wakes or aborts parking, it stores `futex_word = 0` and
  clears its bit.
- **`wake_one_worker()`** — after its caller has published work, execute a
  sequentially consistent fence, load the parked bitmap, claim one set bit with an
  atomic clear, CAS that worker's `futex_word` from 1 to 0 (`acq_rel`), then
  `futex_wake_one`.  Stale-bit races fall back to a rare futex-word scan so a
  concurrent clear cannot strand a sleeper.
- **`wake_worker(idx)`** — after the targeted inbox/local/destroy publication,
  execute the same fence, then clear
  that worker's parked bit before attempting the `futex_word` 1→0 transition;
  it never clears after making a worker runnable, because that could erase a
  later park generation.

The common wake-one path no longer scans every worker; it examines the bitmap
word(s) that summarize parked workers.

The publication/park proof is the store→fence→load pattern in the portable C++
atomic model. Let `W` be any work publication sequenced before the producer
fence and `P` be the worker's parked-bit store sequenced before the worker
fence. The producer subsequently loads `P`; the worker subsequently rescans and
loads the queue/deque/inbox state containing `W`. The two sequentially
consistent fences have one total order. If the producer fence is first, the
worker's post-fence rescan cannot observe the pre-publication state for `W`. If
the worker fence is first, the producer's post-fence bitmap load cannot observe
the pre-announcement state for `P`. Thus the producer cannot miss the parked
worker while that worker also misses the work and enters the kernel.

Every external/shared-queue post and foreign destroy enqueue reaches
`wake_one_worker()` after publication. Targeted inbox publication reaches
`wake_worker()`. A worker self-push publishes to its local deque before the same
wake path, so an idle peer either observes the deque on its rescan or is
observed and woken as parked. Hook-controlled tests force both the external
publish/park and self-push/peer-park interleavings.

## Priority Support

When `Traits::priority > 1`, each worker has N deques (one per priority
level).  `find_work` scans from index 0 (highest priority) to N-1 (lowest).
`post(h, prio)` selects the target deque for on-worker posts.

When `Traits::priority == 1`, `num_priorities` is 1 and no priority overhead
exists beyond the single deque.

## Construction / Stop / Destruction

**Construction:**

1. Validate topology, finite capacities, affinity support, stack layout, and
   the exact aggregate requirement.
2. Partition the supplied root into shared queue, worker/parked/thread records,
   stacks, all deque generations, inboxes, and destroy lanes.
3. Placement-construct each `worker_state` and seed its steal RNG from worker
   index plus time/address salt.
4. Create workers with their supplied stack spans. Any partial create failure
   stops and joins the created prefix, destroys all records, and returns the
   root to the caller.

**`stop()` / destruction (permit-gated serialized drain stop):**

1. Elect one stop owner with the stop latch.  Concurrent callers wait for the
   owner to finish.  Calling `stop()` from a WSE worker traps.
2. Close the external submit gate and wait for active producers that entered
   before close.  This covers local-deque, inbox, shared-queue, destroy-queue,
   and wake publication.
3. Publish `stopping` and wake all sleeping workers.
4. Workers continue running handles already resident in local deques, inboxes,
   or the shared queue until they observe stopped and then complete a fresh
   empty `find_work()` scan, then exit.
5. Join all threads.
6. Drain all worker destroy queues under the per-core drain lock.
7. Close the internal final-suspend destroy path, wait for any internal enqueue
   that acquired its permit before close, and drain worker destroy queues again.
8. Publish stopped. The destructor then ends worker/core lifetimes. A borrowed
   root is never released; an owning adapter unmaps its one aggregate root only
   after the last retained core reference is released.

The submit gate is the external submission cutoff.  The `stopped_` word is the
worker wake/exit signal and a diagnostic state, not a lifetime permit by itself.

## Memory Ordering

### Lock-Free Chase-Lev Work Deque

The deque uses the classic Chase-Lev publication and last-element ownership
protocol, with an owner-only grow path layered on top.

| Operation / edge | Ordering | Purpose |
|------------------|----------|---------|
| Owner slot store before advancing `bottom_` | relaxed slot store, then release `bottom_` store | Publishes the initialized handle to thieves. |
| Thief non-empty decision | acquire `bottom_` load | Synchronizes with the owner push before the thief reads the array and slot. |
| Thief array load after `bottom_` | acquire `array_` load after the acquire `bottom_` load | A thief that observes a post-grow `bottom_` cannot index the pre-grow array for that slot. |
| Owner grow publication | release `array_` store before release `bottom_` store | Makes the copied grown array visible before any new `bottom_` exposes indices requiring it. |
| Owner `pop()` empty/pre-decrement checks | acquire `top_` load, release `bottom_` stores | Avoids unsigned underflow and restores `bottom_` on empty-after-decrement or last-element CAS loss. |
| Last-element owner/thief race | owner seq-cst fence + seq-cst `top_` CAS; thief seq-cst fence + seq-cst `top_` CAS | Gives a single total order so exactly one side owns the final handle. |
| CAS failure paths | relaxed failure ordering, discard pre-read handle | Ownership transfers only to the successful `top_` CAS. |
| Owner-only state | relaxed loads/stores where annotated | Safe because the owner is the only `bottom_` writer and only grower; thieves still consume through acquire/CAS paths. |

### Thread Inbox

| Operation | Ordering |
|-----------|----------|
| `write_` CAS (push) | `acq_rel` |
| `write_` load (push, capacity check) | `acquire` |
| `read_` load (push, capacity check) | `acquire` |
| `flag` store (push, READY) | `release` |
| `read_` load (pop) | `relaxed` |
| `flag` load (pop) | `acquire` |
| `flag` store (pop, EMPTY) | `relaxed` |
| `read_` store (pop) | `release` |

### Executor

| Operation | Ordering | Purpose |
|-----------|----------|---------|
| submit-gate acquire/release | `acq_rel` entry, `release` exit, closer acquire-waits | Publishes accepted queue/wake writes before stop teardown. |
| stop-latch accepting→stopping election / stopped publish | `acq_rel` election, `release` finish, acquire waiters | Ensures concurrent stop callers return only after teardown. |
| `stopped_` accepting→stopping exchange / final closed store | `acq_rel` / `release` | Publishes the worker exit state after external producers are drained. |
| `stopped_` load | `acquire` | Workers observe stop and perform the fresh empty scan. |
| parked bitmap load (wake) | `acquire` | Observe parked workers. |
| parked bitmap claim/clear | `acq_rel` | Claim a sleeper before waking it. |
| parked bitmap mark | `release` | Publish that a worker is parkable. |
| publication→bitmap-load / park-mark→work-rescan fence | sequentially consistent | Forbid producer-misses-park and worker-misses-work simultaneously. |
| `futex_word` CAS (wake) | `acq_rel` | Transfer a worker from sleeping to runnable. |
| `futex_word` store (park) | `release` | Publish park state. |
| `futex_word` store (after wake/park) | `release` | Publish leave-park state. |

## Shutdown contract

`work_stealing_executor` uses permit-gated serialized drain stop.

- Direct object calls may race `stop()` only while public wrapper lifetime is
  otherwise guaranteed.
- Calls through `executor_handle` or `work_stealing_executor::handle` retain the
  core and may race owner destruction if the handle was acquired before
  destruction began.
- Concurrent `stop()` calls are waitable and return only after the stop owner
  has joined workers and final-drained destroy queues.
- `stop()` from a WSE worker is unsupported and traps.

After the external submit gate closes:

- `try_post()` / priority `try_post()` / valid-target `try_post_to()` return
  `false` without touching queue/wake state;
- `post()` and `push()` trap on rejection;
- `post_to()` still returns `false` for invalid targets, but traps on
  valid-target after-close or capacity rejection;
- external `enqueue_destroy()` traps before publishing to a destroy queue.

Workers may drain handles that were already resident in local deques, target
inboxes, or the shared queue when stop began.  This is not an unrestricted
continuation-drain guarantee: accepted work that is still in flight during stop
must not rely on posting new continuations back to this executor after the
submit gate closes.  Task final suspend may still enqueue the dying frame
through the internal `enqueue_destroy_from_final_suspend()` path until `stop()`
closes that path and performs the final destroy-queue drain.

## Thread safety

- Public/handle `try_post`, `post`, priority post, `try_post_to`, `post_to`,
  `push`, and posting-path `dispatch`: safe from any producer while the core is
  alive; direct wrapper use still requires wrapper lifetime.
- `stop`: waitable/idempotent from external threads; may race producers that use
  the gated APIs.
- `running_in_this_thread`, capacity/accessor queries, and identity checks: safe
  while the referenced core/object is alive.
- `drain_destroy(n)`: serialized with other public/handle drains and stop-time
  final drains.
- `find_work`: internal, called only by workers.

## Complexity

| Operation | Expected |
|-----------|----------|
| `post` (on-worker, local deque fast path) | O(1), no lock/CAS in owner push |
| `post` (on-worker, local deque grow) | O(active handles), owner-only, no allocation |
| `post` (on-worker, configured deque max reached) | O(1) shared-queue spill |
| `post` (off-worker) | O(1) amortised (shared queue + bitmap wake) |
| `post_to` | O(1) |
| `wake_one_worker` | O(1) common for one bitmap word; rare O(W) race fallback |
| `dispatch` (inline) | O(1) |
| `find_work` (own deque hit) | O(1) |
| `find_work` (steal, W workers, P priorities) | O(W * P) worst case |
| Construction | O(W * P * generations) initialization + pthread creation; owning adapter adds one mapping |
| Destruction | O(W) + join + destroy-queue drain |
