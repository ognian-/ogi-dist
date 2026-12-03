# Runtime observability

`<ogi/coro/runtime.hpp>` exposes fixed-shape, allocation-free observation for
the aggregate planned runtime. Observation is part of the capacity contract:
it reconciles the plan with live or terminal resource use without adding a
dynamic registry, allocating a report, or stopping worker/reactor progress.

This document describes the public snapshot APIs added to the component APIs
documented by [Aggregate runtime planning](RUNTIME-PLANNING.md),
[Executor planning](EXECUTOR-PLANNING.md), and
[Planned coroutine frame domains](FRAME-ALLOCATORS.md).

## Snapshot vocabulary

`resource_snapshot` is the common eight-field record:

| Field | Meaning |
|---|---|
| `current` | Units currently admitted by the observed owner |
| `capacity` | Finite simultaneous-admission limit |
| `high_water` | Greatest admitted value published so far |
| `rejections` | Rejected admission attempts, as defined by that owner |
| `failures` | Failures after admission or from the underlying facility |
| `fallbacks` | Uses of an explicitly configured alternate route |
| `mappings` | Project-controlled backing mappings attributed to the owner |
| `syscalls` | Material native calls attributed to the owner |

Counters are unsigned. Cumulative event counters and aggregate additions
saturate instead of wrapping; live occupancy is bounded by `capacity`. There is
no reset operation. A snapshot performs an acquire load of each mutable field;
each field was current at some point during the call, but the record is not a
multiword atomic transaction. In particular, a concurrent admission can
publish `current` before it finishes publishing `high_water`. Do not infer a
linearized history by comparing fields from one snapshot.

The mandatory counters are always present on planned admission resources.
Fine-grained WSE and reactor event metrics are opt-in through the component's
`collect_metrics` option. When disabled, their metric fields remain zero and
`metrics_enabled` is false; capacity/current/high-water accounting remains
enabled.

## Public API matrix

| API | Result and intended use | Availability and lifetime |
|---|---|---|
| `runtime::snapshot()` | `runtime_snapshot`: aggregate requirements, admitted budgets, root-byte margin, lifecycle state, component count, prewarm touches, and seal generation | Valid on a non-moved-from wrapper from successful prepare until wrapper destruction |
| `runtime::observability_snapshot()` | `runtime_observability_snapshot`: lifecycle plus every recognized resource family, event metrics, plan reconciliation, and observation epoch | Lifecycle-only before components are fully started or after a failed start; complete and `live` while started/sealed/stopping/stopped; frozen terminal aggregate after join |
| `runtime::component_snapshot<Key>()` | `runtime_component_snapshot`: one component's planned requirements and up to three native resource snapshots | Live component counters are available only while the component is active; after join use the terminal aggregate observation |
| `work_stealing_executor::snapshot()` | Queue/deque/inbox/destroy-lane resources, worker/priority shape, post/execute/steal/park/wake activity | Wrapper or retained executor core must remain alive |
| `io_reactor::snapshot()` | Queue/pool/duplicate/registry resources, timer activity, and attributed backend/data-path events | The called wrapper must remain valid; retained handles do not make a moved-from wrapper callable, and normal operation-lifetime rules still apply |
| `frame_domain_ref::snapshot()` | Aggregate frame slots, including configured fallback admission | The caller root and domain state must outlive the reference and every frame |
| `frame_domain_ref::class_snapshot(i)` | Class index, usable bytes, stride, alignment, and exact class-slot counters | Returns `invalid_region` for an empty reference and `insufficient_slots` for an out-of-range class |
| `queue`, `mpsc_queue`, `channel`, `task_scope`, and `task_group` `snapshot()` methods | The bounded resource owned by that object | The object and its caller backing must remain alive |

All snapshot records are values. Copying a record retains no owner, pointer, or
borrow, and later activity does not mutate the copy. Calling a member through a
default-constructed or moved-from runtime/executor/reactor wrapper is a
programmer error and traps.

## Aggregate plan reconciliation

For child requirements `R[0..N)`, `runtime_plan` places each complete child in
declaration order and appends the runtime control block:

```text
offset[0]  = 0
offset[i]  = align_up(offset[i-1] + R[i-1].backing_bytes,
                      R[i].alignment)
control    = align_up(offset[N-1] + R[N-1].backing_bytes,
                      alignof(runtime::core_type))
root bytes = control + sizeof(runtime::core_type)
```

The other requirement fields are checked sums. The control contribution is
`sizeof(runtime::core_type)` metadata bytes and `N + 1` objects. The aggregate
alignment is the maximum child/control alignment. Empty plans use the control
segment alone. Overflow or invalid alignment is a value error; exact fit is
accepted, and a one-byte-short root is rejected before component construction.

`runtime_resource_plan_snapshot` reconciles one logical resource family:

- `observations` is the number of component observations contributing to it;
- `planned_capacity` is the checked sum of component plan capacities;
- `observed_capacity` and `observed_high_water` are saturating sums of the
  corresponding snapshots;
- `capacity_bound` and `high_water_bound` say whether equality is meaningful or
  the aggregate is a conservative upper bound;
- `violations` counts capacity/shape mismatches, while `capacity_margin()` and
  `high_water_margin()` report unused plan units without unsigned underflow.

A per-instance high-water is exact. Adding independent instance/worker peaks
does not mean they occurred simultaneously, so multi-instance and multi-worker
aggregate peaks are labelled `conservative_upper_bound`. Never require such a
peak to equal capacity. `runtime_budget_validation::within_plan()` checks
memory, capacity, resource-plan, and component-plan consistency; nonzero
workload rejection/failure counters do not themselves violate the plan.

The fixed `runtime_observed_resource` registry covers WSE shared/local/inbox and
destroy lanes; reactor post/destroy/descriptor/operation/timer/duplicate/backend
resources; static reservations; frame domains; parallel workspaces; task
scopes/groups; channels; and strands. An extension with a custom `observe()`
hook may update only its declared fixed aggregate fields. The hook must be
bounded, nonblocking, allocation-free, nonmutating, and must not re-enter a
snapshot API on the same runtime.

## Ownership, shutdown, and concurrency

The runtime wrapper owns only the control lifetime; the caller owns its root.
The root must outlive the wrapper and every handle borrowed or retained from a
component. Aggregate shutdown is deliberately explicit:

1. stop admitting work and arrange cooperative child completion;
2. call `runtime::stop()`;
3. call `runtime::join()` and handle its result;
4. destroy the joined wrapper; then release/reuse the root.

`runtime::join()` is the terminal wait and can be unbounded when admitted user
code does not cooperate. The runtime destructor and move-replacement never call
`stop()` or `join()`; destroying or replacing a non-joined core is a programmer
lifetime error and traps. `task_scope` and `task_group`, not the aggregate
owner, provide nonblocking/deadline-aware child-join operations.

Live aggregate observation admits a bounded reader while join may be closing
components. Join waits for already admitted readers before destroying component
objects. A reader that arrives after closure receives the frozen final
observation. The final snapshot is captured immediately before reverse
component destruction, is tagged
`final_before_component_destroy`, and remains readable until the joined runtime
wrapper is destroyed. Consequently terminal `current` may intentionally include
static or one-shot reservations held until component destruction.

Snapshot calls do not schedule, cancel, wake, or otherwise mutate workload
state. They neither make borrowed payload buffers safe nor extend descriptor,
frame, coroutine, executor, or root lifetime. Concurrent mutation is permitted
only where the observed component already documents it.

## Allocation, blocking, complexity, and syscalls

All APIs in the matrix allocate no memory, acquire/map/advise no backing, and
make no direct kernel call. They do not wait for worker or reactor progress.
`runtime::observability_snapshot()` and `component_snapshot<Key>()` use a
bounded reader gate only to coordinate component destruction; the potentially
unbounded operation is the caller's explicit `join()`, not observation.

Complexity is bounded by the compiled plan:

- `resource_counters::snapshot()` and `runtime::snapshot()` are O(1);
- ordinary component resource snapshots are O(1);
- a WSE snapshot is O(workers x priorities), because it sums fixed per-worker
  queues and metrics;
- `frame_domain_ref::class_snapshot(i)` is O(1);
- aggregate observation is O(components + frame classes + WSE worker-priority
  lanes).

Reactor event counters describe calls made by workload execution, not by
snapshot collection. They distinguish wake requests/calls/drains, backend
waits, registry add/modify/delete records and syscalls, duplicate/close and
validation calls, scalar/vector data reads/writes, completion posts, registry
probes, and speculative attempts/hits/misses. Timer metrics separately report
expiration/cancellation/clock outcomes, expiry batching, backend waits,
zero-timeout waits, and wake requests.

## Executable example

[`common/examples/planned_runtime.cpp`](../../examples/planned_runtime.cpp) is
the complete application-facing caller-root example. In addition to two typed
reservations, it composes and exercises a real finite `frame_domain` service.
[`common/test/test_runtime_documentation.cpp`](../../test/test_runtime_documentation.cpp)
and its mutation-sensitive TSV validator are the documentation-formula witness.
They check the aligned child/control formula, every summed requirement category
used by the witness, exact-fit preparation, one-byte-short rejection, typed
dependency ordering, the complete prepare/start/seal/stop/join sequence,
live/component/final observations, and root release only after joined wrapper
destruction.
