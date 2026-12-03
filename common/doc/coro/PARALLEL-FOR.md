# Planned `parallel_for`

`try_parallel_for<Traits>` is bounded static data parallelism. The caller
chooses the maximum number of forks, supplies the handle workspace, and passes
a one-shot frame reservation before any element may be touched.

```cpp
struct planned_parallel_for_options {
  priority_t prio = 0;
  size_t chunk_size = 0;
  size_t target_chunk_count = 32;
  size_t maximum_forks = 32;
  parallel_for_partition_policy partition =
      parallel_for_partition_policy::static_chunks;
  parallel_for_input_policy input =
      parallel_for_input_policy::borrowed_multipass_forward_range;
};

template <CoroTraits Traits = planned_cpu_trait, class Range, class F>
auto try_parallel_for(
    executor_ref executor,
    frame_reservation_ref frames,
    borrowed_region<parallel_for_workspace_tag<Traits>> workspace,
    Range&& range,
    F&& function,
    planned_parallel_for_options options);
```

Typed executor and `executor_handle` overloads preserve the same contract.
The returned awaitable produces `expected<void, parallel_for_error>`.

## Planning

For a declared maximum `M`:

```cpp
auto workspace = parallel_for_workspace_requirements<Traits>(M);
auto frames = parallel_for_frame_count(M);          // M fork frames
auto with_root = parallel_for_frame_count(M, true); // M + one calling task
```

The exact workspace is `M * sizeof(fork_handle)` bytes aligned for the typed
fork handle. Its requirement record reports `M` metadata objects and slots.
The frame helper uses checked arithmetic and does not guess frame byte size;
the caller selects a frame-domain class with `maximum_frame_bytes` when it
creates the reservation.

`runtime_parallel_for_component<Key, FrameDomainKey, Traits>` registers both
parts with an aggregate plan: its component region is the exact handle
workspace, and startup atomically reserves `M` frames from the named domain.
The resulting `runtime_parallel_for_resources` exposes `workspace()`,
`frames()`, `maximum_forks()`, and `remaining_frames()`.

Reservations are one-shot admission tokens. Completed fork frames return their
blocks to the domain, but their credits are not reusable inside the same
reservation. One component therefore represents one bounded fanout batch.

## Validation and admission order

The awaiter validates before writing the workspace, constructing a fork, or
invoking the element function:

1. executor, reservation, options, partition, input, and priority capability;
2. exact workspace size/alignment;
3. range size and reversed random-access ranges;
4. chunk calculation and `maximum_forks`; and
5. currently remaining frame credits.

Every fork frame and chunk boundary is then constructed under the explicit
reservation before the first executor submission. A frame failure destroys all
unstarted forks and starts no element work. A one-short workspace or frame
budget leaves the range untouched.

Static chunk sizing is:

- explicit mode: `chunk_size`, clamped down to the nonempty range size;
- automatic mode: `ceil(total / target_chunk_count)`; and
- fork count: `ceil(total / effective_chunk_size)`.

Zero target count in automatic mode is invalid. Empty ranges succeed with zero
forks and consume no frame credit. `dynamic_work_stealing` is a named but
currently unsupported partition policy; selecting it returns
`unsupported_partition` rather than silently presenting static chunks as a
dynamic scheduler.

## Input and callable contract

`borrowed_multipass_forward_range` means the range object, iterator traversal,
every referenced element, and the callable's captures remain live and stable
until the await completes. Random-access negative distance is rejected as
`invalid_range`. A reversed/cyclic non-random-access range cannot be discovered
portably and remains a caller precondition.

The range must be multipass because non-random-access input is counted once and
then traversed again to form chunks. The callable may run concurrently on
several executor threads. It is responsible for synchronization between shared
captures and for ensuring separate element operations may overlap safely.

## Scheduling, cancellation, and errors

All forks use the executor's fallible post path. Typed executors that expose
`try_post(handle, priority)` support nonzero priority. Type-erased or other
executors return `unsupported_priority`; priority is never silently ignored and
invalid priority never traps.

An executor may accept earlier forks and reject a later one. Unsubmitted forks
are destroyed without starting; accepted forks remain accounted and the parent
waits for them before returning `executor_rejected`. `parallel_for_error`
reports both total `fork_count` and `admitted_forks`, making any partial element
effects explicit. Rejection of the first fork starts no body.

For stop-token traits, the parent task's effective token is bridged through
`set_parent_token`. Each static chunk checks it before every element. Once any
chunk observes cancellation, all forks still reach completion and the awaiter
returns `cancelled`; completed element calls are not rolled back. A callable
that does not return is non-cooperative and can keep the parent outstanding.

`parallel_for_errc` distinguishes invalid range/options, unsupported partition
or priority, insufficient workspace, fork-limit excess, insufficient frames,
executor rejection, and cancellation. The accompanying `resource_errc` names
the underlying planning resource where applicable. With
`exception_capture` traits (available only with explicit `ogi::hosted`), the
first captured fork exception in index order is re-thrown after every fork is
cleaned up; expected domain failures should be returned or recorded by the
callable itself.

## Allocation, blocking, and complexity

The planned path performs no project backing allocation, mapping, or workspace
growth. It may use executor synchronization while posting and while workers
run; the combinator itself uses the allocation-free N+1 completion counter and
does not block a destructor. Destroying the surrounding task before completion
is a task-lifetime violation and traps.

| Operation | Cost |
|---|---:|
| Random-access range validation | O(1) |
| Forward range validation | O(n) counting pass |
| Fork construction/submission | O(forks) |
| Element work | O(n), distributed over static chunks |
| Await-resume cleanup | O(forks) destroy enqueues |

## Provider-owned compatibility surface

`parallel_for<Traits>` remains for libc/POSIX-provider migration and retains
its provider-owned handle array plus the historical overloads. It is
constrained to traits whose frame provider is not planned. Planned traits must use
`try_parallel_for`, so caller-backed runtime code cannot accidentally hide a
management allocation or turn validation failure into a trap.
