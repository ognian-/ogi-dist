# Executor Planning

The executor family has one aggregate planning contract. A borrowed executor
gets its core, queues, worker metadata, pthread records, and stacks from one
typed caller-owned region. Existing convenience constructors remain available,
but their acquisition is made explicit by the `owned_*` aliases.

## Common plan vocabulary

```cpp
struct executor_thread_options {
  size_t stack_bytes = size_t{8} << 20;
  size_t stack_alignment = 4096;
  executor_affinity_policy affinity = executor_affinity_policy::inherit;
  cpu_set const* affinity_sets = nullptr;
  size_t affinity_count = 0;
};

struct executor_shutdown_options {
  size_t destroy_batch = 16;
};

struct executor_plan_descriptor {
  executor_topology topology;
  executor_queue_routing routing;
  size_t worker_count;
  thread_stack_options stacks;
  executor_affinity_policy affinity;
  executor_shutdown_bounds shutdown;
};
```

`executor_plan_descriptor` is the normalized, queryable result. Its shutdown
bounds include the selected destroy batch and the maximum terminal worker
wakes/tokens. Topology and routing are validated against the concrete executor;
they are not advisory labels.

The supported affinity policies are inherited affinity and one explicit
`cpu_set` per worker. The array must contain exactly `worker_count` entries
and stay alive until construction finishes. Each pthread attribute copies its
entry before the thread starts. A requested capability is rejected before the
first thread is created when the configured platform lacks attribute-based
affinity.

`before_create(context, index)` is an optional deterministic admission hook
on `executor_thread_options`. A nonzero return rejects that indexed creation
with a typed error. It exists for resource providers and failure-injection
tests; the callback and context must remain valid through construction.

The root supplies fixed-size writable stack spans to `pthread_create`. There
is no implicit stack mapping or guard-page insertion in the borrowed path.
`stack_bytes` is usable stack space, must satisfy `PTHREAD_STACK_MIN`, and
is rounded to `stack_alignment` for layout stride. An owning adapter places
the same spans inside its one aggregate anonymous mapping.

## Borrowed construction

Every public wrapper exposes the same shape:

```cpp
using pool_type = ogi::thread_pool<>;

ogi::thread_pool_options options{};
options.queue_capacity = pool_type::minimum_queue_capacity(32);
options.threads.stack_bytes = 512 * 1024;

auto required = pool_type::requirements(4, options);
auto region =
    ogi::borrowed_region<pool_type::storage_tag>::try_make(
        memory, required->backing_bytes, required->alignment, provenance);
auto pool = pool_type::try_prepare(*region, 4, options);
```

`requirements` validates counts, finite capacities, stack policy, routing,
affinity capability, and checked aggregate arithmetic. `try_prepare` validates
and partitions the complete region before it starts any thread. It then
placement-constructs the core and starts workers transactionally. Failure
returns `executor_prepare_error`; already-created workers are stopped and
joined, object lifetimes are ended exactly once, and the caller still owns a
reusable region.

Advanced code may call the concrete `*_core::try_prepare` and
`*_core::try_construct` stages separately. Pointers in thread options must
remain valid through the latter call.

## Aggregate contents

| Executor | Root-planned state |
|---|---|
| `thread_pool` | Core, shared work ring, shared destroy lane, pthread records, stacks |
| `io_thread` | Core, blocking-work ring, shared destroy lane, pthread records, stacks |
| `work_stealing_executor` | Core, shared ring, worker records, parked bitmap, pthread records/stacks, every per-priority deque generation, inboxes, destroy lanes |
| `io_reactor` | Core, public post ring, destroy lane, native event batch, generation-safe descriptor/operation pools, pthread record/stack |
| `strand` | Core and pending MPSC ring |

Reactor kernel handles are acquired transactionally before its thread starts
and are closed on every rejected start. Descriptor and per-operation state is
partitioned into exact finite generation pools in the same root. Intrusive
start/cancel/completion records are bounded by the operation count; Linux also
accounts one duplicated descriptor and one epoll registration per operation,
while FreeBSD accounts one kqueue registration. The strand's compiler-created persistent drain frame is
already part of its borrowed root through a one-slot planned frame domain; core
and pending-queue backing are caller-owned as well.

WSE planned mode requires a finite power-of-two
`local_deque_max_capacity`. The default is 65,536 handles per priority deque.
All doubling generations are included in the root before workers start.
`max_capacity == 0` is rejected; it remains only on the separately named
low-level `owned_chase_lev_deque` compatibility adapter.

## Owning adapters

```cpp
ogi::owned_thread_pool<> pool{4, options};
ogi::owned_io_thread blocking_io{2};
ogi::owned_work_stealing_executor<> compute{4};
ogi::owned_io_reactor reactor;
```

The historical unprefixed constructors currently select the same compatibility
path for source migration. Each owning adapter obtains exactly one root mapping
before thread creation and runs the same aggregate preparation as the borrowed
path. Subcomponents do not map independently. `uses_owned_backing()`
distinguishes this path at runtime.

The wrapper owns one intrusive core reference. `share()`, typed WSE handles,
and lifetime-aware `executor_ref` copies retain the core. Destroying the
wrapper stops the executor and releases only the owner reference. A borrowed
region must therefore outlive every retained handle, not just the wrapper.
Owning root backing is unmapped only when the last retained handle releases.

## Errors and rollback

`executor_prepare_error` reports:

- a `resource_errc` category;
- the preparation stage;
- a native system error when one exists; and
- the failing worker index.

Stages distinguish validation, root binding, queue/metadata/stack preparation,
platform setup, pthread creation, and reactor kernel-state creation.
One-byte-short roots and unsupported options reject before mutation. A failure
after commit performs stop/join/destruction rollback before returning.

## Shutdown bounds

`executor_shutdown_options::destroy_batch` controls periodic and final
destroy-lane draining and must be nonzero. The normalized descriptor reports
the terminal wake/token bound: one per worker for pools/WSE, one for a reactor,
and one conservative terminal scheduling bound for a strand.

These are runtime work bounds, not wall-clock guarantees. A worker executing
non-cooperative user code can still delay join. The deadline-aware shutdown
surface is added with structured concurrency in later phases.

`work_stealing_executor::snapshot()` is an allocation- and syscall-free bounded
scan of the fixed worker/priority topology. It reports mandatory shared/local,
inbox, and destroy-lane resources. Event counters are collected only when
`work_stealing_executor_options::collect_metrics` is true; the snapshot states
that policy through `metrics_enabled`. Sums of independent worker high-waters
are conservative and need not equal their planned capacity. See
[Runtime observability](RUNTIME-OBSERVABILITY.md) for lifetime, concurrency,
and aggregate reconciliation rules.

## Complete runtime composition

Executor roots can be used independently as described above. A complete
application runtime should compose them with reactor, frame, channel, strand,
service, and extension requirements through `runtime_plan`. That layer keeps
`prepare` free of thread/kernel startup, orders typed dependencies, defines the
seal boundary, and performs reverse aggregate rollback. See
[Aggregate Runtime Planning](RUNTIME-PLANNING.md).
