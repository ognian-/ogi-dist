# Bounded structured concurrency

`task_scope<Traits>` and `task_group<T, Traits>` are the planning-first owners
for runtime-count child work. They replace implicit detached lifetime and
destructor joins with caller-backed records, one-shot frame admission, explicit
close/cancel, and observable joins.

Both types require a planned frame provider and a non-inline scheduler. Their
storage and frame budgets are separate:

| Owner | Caller-backed metadata/result region | One-shot frame reservation |
|---|---:|---:|
| `task_scope<Traits>` | `task_scope<Traits>::requirements(N)` | `task_scope_frame_count(N) == N` |
| `task_group<T, Traits>` | `task_group<T, Traits>::requirements(N)` | `task_group_frame_count(N) == 2*N` |

`task_group_frame_count(N, true)` additionally counts one calling root. Checked
formulas reject zero capacity and arithmetic overflow. A reservation selects a
single frame class through `maximum_frame_bytes`; every child/fork frame must
fit that class.

Frame reservations are admission tokens, not recycling quotas. Constructing a
frame consumes one credit. Destroying that frame returns its block to the frame
domain but does not mint a new credit in the same reservation. A prepared scope
or group is consequently a finite one-shot batch owner.

## `task_scope`

Preparation consumes the metadata region and moves in the complete reservation:

```cpp
auto metadata = ogi::task_scope<traits>::requirements(max_children);
auto frames = domain.try_reserve(
    *ogi::task_scope_frame_count(max_children), maximum_frame_bytes);
auto scope = ogi::task_scope<traits>::try_prepare(
    region, ogi::executor_ref{executor}, ogi::move(*frames), max_children);
```

The region and its provenance remain caller-owned and must outlive the scope.
The frame domain, reservation state, executor destroy owner, and every object
captured by a child must remain live through child completion and destroy-queue
drain.

`try_spawn(factory)` is intentionally lazy. Admission is serialized and follows
this order:

1. reject a closed/cancelled or full scope;
2. claim one caller-backed child record;
3. invoke the factory under the scope's frame reservation and executor-owner
   context;
4. connect the scope stop source and final-completion record;
5. submit through `executor_ref::try_post`; and
6. leave executor/frame ownership transferred only when submission succeeds.

A capacity rejection never invokes the factory. Frame or executor rejection
starts no child body and returns a `resource_errc`. `try_spawn_with_frame_cost`
exists for wrappers, such as task-group result runners, that consume a known
number of frames; an observed cost mismatch is `policy_mismatch`.
In an exception-enabled compatibility build, an exception thrown directly by
a factory is rethrown after the claimed record, slot, and admission lock are
rolled back. The strict planned core does not use exceptions for expected
factory failure; it returns an empty task or a value error.

`close()` prevents new admission. `request_cancel()` closes first and then
requests the shared stop source for stop-token traits. Cancellation is
cooperative: children must reach `cancel_point` or another stop-token-aware
operation. Cancellation-disabled traits still close but return `false` from
`request_cancel()`.

Joins are explicit:

| Operation | Blocking | Result |
|---|---|---|
| `try_join()` | Never | `true` only when no child remains; also closes |
| `join_until(monotonic_deadline)` | Bounded by the absolute deadline | `joined`, `deadline_reached`, or `clock_failure` |
| `join()` | Potentially unbounded | Returns only after all children complete |

`join_until` uses `CLOCK_MONOTONIC` and a futex-style wait on the completion
epoch. A timeout leaves the same scope owning the outstanding records, so the
caller may cancel and join later. No API abandons or destroys a live frame.
Non-cooperative work can therefore remain outstanding indefinitely; destroying
that scope traps instead of pretending cancellation completed.

The destructor never waits. It destroys an empty scope in bounded
O(unused reservation credits) time while returning unused blocks; a live child
is a fail-fast lifetime violation. Concurrent
calls on the same scope object during its destruction are unsupported.

`snapshot()` reports current/high-water admission, rejection, failure, and
fallback counters without allocation. `capacity()`, `successful_spawns()`, and
`completions()` provide stable batch totals.

## `task_group`

`task_group<T, Traits>` embeds a scope and adds one caller-backed typed result
slot per runtime index. Each admitted index consumes exactly two frames: the
lazy `task<T, Traits>` returned by the factory and a result runner owned by the
scope.

```cpp
auto admitted = ogi::try_runtime_when_all(
    group, [&](ogi::size_t index) { return make_child(index); });
if (!admitted) {
  // Already-accounted siblings were cancelled. The group still owns them.
  group.join();
}
```

Preparation reserves the complete `2*N` frame budget before any indexed factory
can run. `try_spawn(index, factory)` claims each index once. Invalid/repeated
indices and factory/frame/queue rejection are values. The convenience
`try_runtime_when_all` visits indices in order, closes after complete admission,
and requests cancellation if a later index is rejected or its factory throws.
Previously submitted siblings remain accounted and must still be joined.

After join, `take_result(index)` moves a value exactly once. It distinguishes an
invalid index, not-ready slot, child failure, and already-consumed result with
`task_group_error`. For exception-capturing traits an unexpected child exception
does not escape a detached runner; the slot becomes `child_failed` with
`base_rejected`. Applications that need domain failures should return them in
`T`, for example `task<expected<Value, Error>, Traits>`.

Cancellation, joins, snapshots, destruction, and lifetime rules are inherited
from the embedded scope. Result slots remain valid until consumed or group
destruction. Destroying a group with live children traps; destroying an empty
group destroys any unconsumed values and never waits.

## Aggregate runtime components

`runtime_task_scope_component` and `runtime_task_group_component` depend on a
named executor and frame-domain component. Startup atomically reserves their
complete frame counts before constructing metadata. Reverse stop closes and
cancels them before the executor drains; runtime join explicitly joins them
before destruction.

`runtime_parallel_for_component` provides the analogous caller-backed handle
workspace and one-shot fork reservation for planned `try_parallel_for`. These
components make scope, runtime fanout, and algorithm workspace visible in
`runtime_plan::requirements()` and fail startup transactionally when the named
frame domain is one block short.

## Scheduling and syscall contract

Scope and group submission uses the selected executor's normal fallible post
path; child bodies never run before successful admission. Completion performs
atomic record publication, a completion-epoch wake for possible joiners, and
normal executor-owned frame destruction. `try_join()` performs no syscall.
`join()`/`join_until()` may use futex waits, and the timed form also reads the
monotonic clock. No operation allocates or maps project backing after prepare.

## Async deadlines

`task_scope::join_until` bounds a synchronous observer wait; it does not create
an asynchronous deadline. Reactor-backed `sleep_until`, `sleep_for`,
`with_deadline`, and `with_timeout` provide that separate primitive. The
deadline combinators use scheduled `when_any`, propagate one stop source to
both children, and wait for the loser to finish before returning. Their frame
formula and timer admission are therefore explicit rather than hidden inside a
scope. See [Planned timers and deadlines](TIMERS.md).
