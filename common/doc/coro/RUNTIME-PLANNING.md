# Aggregate runtime planning

`ogi::runtime_plan` is the planning-first composition boundary for a complete
runtime. It combines typed executors, a reactor, frame domains, bounded task
scopes/groups, parallel workspaces, channels, strands, static services, and
application-specific reservations into one checked layout. The caller supplies
the root and retains ownership; this path has no implicit owning adapter.

The API deliberately separates commitment from activation:

1. `plan.validate()` checks every component and aggregate arithmetic.
2. `runtime::try_prepare()` checks the finite admission budget, binds the
   complete root, and constructs only the aggregate control block.
3. `runtime.start()` constructs components in declared order and starts their
   threads or kernel state.
4. `runtime.seal()` records the boundary after which the planned workload may
   not acquire or grow project-controlled backing.
5. `runtime.stop()` stops components in reverse order.
6. `runtime.join()` invokes any component's explicit join hook in reverse
   order, then ends component lifetimes in reverse order. It is idempotent and
   is the only aggregate terminal wait. The runtime wrapper destructor and
   move-replacement never call `stop()` or `join()`; they trap if the owned core
   was not explicitly joined.

`prepare` starts no worker, reactor thread, or user task. A start failure stops
and destroys every already-started component in reverse dependency order. A
failed start is terminal for that wrapper; after `join` and wrapper destruction
the caller can prepare the same root again.

## Typed production composition

Each component has a unique key type. Dependencies name keys, not runtime
strings, and must precede their consumers. Missing, duplicate, reversed, and
cyclic graphs fail at compile time. The following shows a representative
production shape; option and backing construction are application policy. The
complete, compiled caller-region lifecycle and requirement-formula example is
[`planned_runtime.cpp`](../../examples/planned_runtime.cpp); its formula and
observation assertions are mirrored by
[`test_runtime_documentation.cpp`](../../test/test_runtime_documentation.cpp).
The example includes a real planned frame-domain service while remaining
backend-neutral; the production sketch below shows where WSE/reactor components
join the same typed plan.

```cpp
struct compute_key {};
struct reactor_key {};
struct frames_key {};
struct strand_key {};
struct scratch_key {};

using compute = ogi::runtime_work_stealing_component<compute_key>;
using reactor = ogi::runtime_io_reactor_component<reactor_key>;
using frames = ogi::runtime_frame_domain_component<frames_key>;
using serial = ogi::runtime_strand_component<strand_key, compute_key>;
using scratch = ogi::runtime_resource_component<
    scratch_key, ogi::runtime_dependencies<frames_key>>;

ogi::runtime_plan plan{
    compute{4, work_options},
    reactor{reactor_options},
    frames{frame_options},
    serial{strand_options},
    scratch{scratch_requirements},
};

auto required = plan.requirements();
auto root = ogi::borrowed_region<decltype(plan)::storage_tag>::try_make(
    memory, required->backing_bytes, required->alignment, provenance);
auto runtime = decltype(plan)::runtime_type::try_prepare(
    *root, plan, ogi::runtime_resource_budget::exact(*required));

if (!runtime) return runtime.error();
if (auto started = runtime->start(); !started) {
  auto error = started.error();
  (void)runtime->join();
  return error;
}
if (auto sealed = runtime->seal(); !sealed) {
  auto error = sealed.error();
  (void)runtime->stop();
  (void)runtime->join();
  return error;
}

auto& compute_executor = runtime->get<compute_key>();
auto& frame_domain = runtime->get<frames_key>();

// Admit and drain application work here.
if (auto stopped = runtime->stop(); !stopped) {
  auto error = stopped.error();
  (void)runtime->join();
  return error;
}
if (auto joined = runtime->join(); !joined) return joined.error();
```

Real error handling must also call `join()` on a successfully prepared wrapper
after a failed `start()` or `seal()` before destroying it. The executable
example contains that full cleanup shape. `join()` can wait without a bound
when user work is non-cooperative. Use `task_scope`/`task_group` try/deadline
joins to enforce child-work policy before the aggregate terminal join.

The built-in work-stealing component defaults to `planned_cpu_trait`; it does
not silently select a hosted frame provider. A channel component rejects an
already-bound external post executor because the aggregate cannot prove its
ownership. Capture-at-suspension mode remains available. A service component
is arbitrary user code and therefore requires an explicit
`safe_after_seal = true` attestation before `seal` succeeds.

Arrays referenced by component options, including frame classes and affinity
sets, must remain valid through `start`. Components copy the facts they need
into caller backing during startup.

## Requirements, layout, and budgets

`runtime_plan::try_layout()` exposes one logical aggregate segment per
component followed by the runtime control segment. Adding a component at the
end cannot move any earlier component segment. Composition preserves the full
`resource_requirements` record:

- reserved backing bytes and maximum alignment;
- virtual, committed, metadata, and stack bytes separately;
- object and bounded slot counts;
- internal kernel handles; and
- future workload-created kernel admissions.

Every addition uses checked alignment and arithmetic. The control segment is
last specifically so extending a plan does not invalidate prior component
offsets.

`runtime_resource_budget` is an availability envelope distinct from byte
backing. A one-slot, internal-handle, or external-admission shortage returns a
`runtime_error` identifying the exhausted class before the root is touched.
External admissions are finite permission slots, not a claim that an OS can
reserve all future descriptors or registrations. Actual operations still
report native failure transactionally.

## Seal and prewarm

Seal is an explicit policy boundary, not a memory allocator toggle. The
supported planned components already use fixed caller backing. From seal
through stop/drain, admitted workloads must not invoke project-controlled
`mmap`, `mremap`, `brk`, backing `madvise`/locking, global `new`, or pool growth.
Bounded queue, frame, descriptor, operation, and kernel-admission failures
remain ordinary typed runtime events. Workload-created pipes, sockets, files,
and registrations are kernel objects governed by their declared admissions;
they are not backing pre-reservations.

Prewarming is off by default. `touch_selected_pages` requires an explicit
component bit mask and stride. This avoids presenting a large sparse virtual
reservation as physically committed cost or faulting it accidentally.

The Phase 13 qualification test combines deterministic deny/trap wrapper hooks
with an in-process native syscall trace over two markers. Wrapper counters
catch known project call sites; tracing also catches libc-internal or direct
syscalls. Release after the end marker is separately attributable and allowed.

## Snapshots and errors

`runtime.snapshot()` is allocation-free and does not stop the runtime. It
reports the planned and actually bound aggregate requirements, the exact
admitted capacities, supplied/unused root bytes, active component count,
prewarm touches, seal generation, lifecycle state, and caller-backed status.
Here, `actual` means the resources committed by successful root binding; live
usage and high water are reported by component counters.

`runtime.component_snapshot<Key>()` adds the component requirements and, where
available, primary, secondary, and tertiary resource counters. The reactor
publishes descriptor, operation, and timer pools; frame domains, channels, and
strands publish their corresponding bounded pools.

`runtime.observability_snapshot()` adds fixed-shape aggregate resource families,
WSE/reactor/timer event metrics, exact-versus-conservative plan reconciliation,
and a live/final epoch. It is allocation-free and syscall-free. Live readers
are serialized only against component destruction; after `join()` it returns a
frozen snapshot captured immediately before reverse destruction. See
[Runtime observability](RUNTIME-OBSERVABILITY.md) for field semantics,
concurrency, formulas, and cost bounds.

`runtime_error` identifies the lifecycle stage, component index, resource
category, budget class, native error, and nested executor preparation stage.
Validation, byte/budget admission, prewarm policy, injected startup, component
startup, and invalid lifecycle transitions are distinguishable values.

## Structured-work components

Three components register Phase 15's dynamic-work budgets without a runtime
registry:

```cpp
using scope = runtime_task_scope_component<
    scope_key, executor_key, frame_key, planned_hybrid_trait>;
using group = runtime_task_group_component<
    result_type, group_key, executor_key, frame_key, planned_hybrid_trait>;
using parallel = runtime_parallel_for_component<
    parallel_key, frame_key, planned_hybrid_trait>;
```

Scope and group components depend on both their executor and frame domain.
Their `task_scope_options` select child count and maximum frame bytes; startup
reserves `N` or `2*N` frames before constructing caller-backed records/results.
Reverse stop closes and requests cancellation, the executor then drains, and
reverse join waits explicitly before the nonblocking scope/group destructors
run.

The parallel component depends only on its frame domain because the executor is
chosen at each algorithm call. It contributes the exact maximum-fork handle
workspace and reserves the same number of fork frames at startup. Its exposed
resource object is passed directly to `try_parallel_for`. All three components
are one-shot admission owners: returned blocks re-enter the domain, but consumed
reservation credits do not grow again.

See [Bounded structured concurrency](STRUCTURED-CONCURRENCY.md) and
[Planned parallel_for](PARALLEL-FOR.md) for lifetime and failure contracts.

## Extension protocol

Container capacity and algorithm workspace records use the same protocol as
runtime services. For example:

```cpp
struct text_capacity_key {};
struct multiply_workspace_key {};

auto text_required = text_view::requirements_for_capacity(maximum_bytes);
auto multiply_required = ogi::spmm_workspace_requirements(lhs, rhs);

ogi::runtime_plan plan{
    /* executor/reactor/frame components... */
    ogi::runtime_resource_component<text_capacity_key>{*text_required},
    ogi::runtime_resource_component<multiply_workspace_key>{
        *multiply_required},
};
```

The same reservation-only component accepts `chain`, `small_vector`,
`hash_map`, `flat_map`, Fenwick, sort, triplet, transpose, SpMM, and addition
requirements. Their unique key types retain separate layout/provenance even
when a requirement is zero bytes. The aggregate composition test registers all
of those Phase 14 records together and verifies that each segment and every
resource counter reaches the final total.

The reactor component already composes its timer operation pool, min-heap,
expiry batch, and shared wake policy into its exact requirements. Its tertiary
snapshot exposes timer admission independently of descriptor and I/O-operation
pressure. Bounded accept/connect/readv/writev records reuse the same finite
I/O-operation pool; `resource_plan()` publishes their fixed record bytes,
vector bound, address bytes, and shared slot count. Accepted connections also
consume a pre-reserved descriptor-pool slot. Resolver or signal services, when
added, must be separate static components rather than hidden reactor growth.
There is no dynamic registry. A component supplies:

```cpp
using key_type = my_key;
using dependencies = ogi::runtime_dependencies<other_key>;
using storage_tag = my_storage_tag;
using object_type = my_runtime_state;

expected<resource_requirements, resource_errc> requirements() const noexcept;
bool sealed_safe() const noexcept;

template <class RuntimeAccess>
expected<object_type*, runtime_component_error> try_start(
    void* object_slot, borrowed_region<storage_tag>, RuntimeAccess&) const
    noexcept;

void stop(object_type&) noexcept;
void join(object_type&) noexcept; // optional explicit drain hook
void destroy(object_type&) noexcept;
```

`try_start` may access only already-declared dependencies through
`access.get<Key>()`. On success it must construct exactly in `object_slot`. On
failure it must leave no live object and roll back any partial native state.
`stop` must be allocation-free, `noexcept`, and idempotent. `destroy` is
allocation-free and `noexcept`; the runtime invokes it exactly once for each
successfully started object.

For a reservation-only extension, use `runtime_resource_component`. Its typed
`runtime_resource_view` exposes the exact child region, provenance, and full
requirements record without acquiring or managing backing.

The root must outlive the runtime and every handle retained from one of its
components. Close descriptors and release external executor handles before
`join`; reusing caller backing while a retained handle still refers into it is
invalid. Destruction and move-replacement are deliberately not cleanup APIs:
they never call `stop()` or `join()`, and a non-joined owned core traps.
