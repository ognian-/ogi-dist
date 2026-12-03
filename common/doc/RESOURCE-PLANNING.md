# Resource planning vocabulary

`ogi/resource.hpp`, `ogi/resource_counters.hpp`, and
`ogi/resource_domain.hpp` define the allocation-free vocabulary used by the
planned runtime. They do not acquire backing storage and do not make an owning
runtime convenient by hiding allocation. A caller calculates, supplies, and
retains ownership of every region.

## Requirements and layouts

`resource_requirements` separates:

- caller-provided backing bytes, including composition padding;
- reserved virtual-address bytes and committed/touched bytes;
- metadata and stack bytes;
- object and slot counts;
- kernel handles acquired internally during prepare; and
- admission counts reserved for externally created kernel objects.

Every record carries its maximum alignment and is tagged `exact` or
`conservative_upper_bound`. `try_compose()` aligns the next subplan before
adding it, and `try_scale()` accounts for the stride between repeated plans.
Every field uses checked arithmetic. Invalid alignment and overflow are value
errors, never wraparound or partially updated output.

`resource_layout<N>` is a fixed-capacity sequence of aligned memory entries.
Append and count composition are transactional. `try_bind()` partitions one
typed borrowed region into a `prepared_resource_layout` only when the entire
layout fits, the root's declared alignment is sufficient, and any required
provenance matches. The prepared result reports unused margin and preserves
the exact/upper-bound tag. `one_byte_short()` and `one_slot_short()` support
repeatable boundary tests.

`try_append_subplan()` adds one already-composed requirements record as a
stable logical segment. Its layout entry has `aggregate` memory kind, while
the total retains the child's precise virtual/committed/metadata/stack and
object/admission fields. Ordinary `try_append()` rejects `aggregate`; callers
cannot accidentally flatten a nested plan into an imprecise leaf category.
This is the composition primitive used by `runtime_plan`.

`borrowed_region<Tag>` is nonowning. The tag prevents accidental exchange of
unrelated region roles at compile time; the runtime provenance value detects
cross-domain exchange where the same tag is intentionally shared. Creation
validates nullability, power-of-two alignment, address alignment, and address
range overflow. Subregion construction is checked. A separate validator
rejects overlaps before a compound prepare operation mutates anything.

`resource_capabilities` validates a requirements record against the resources
a platform/provider can supply. Unsupported virtual/committed/stack backing,
internal handles, external-object admission, or alignment is rejected before
construction.

## Allocation domains and deterministic failure

`allocation_domain_ref` is a nonowning context plus plain function pointers;
it has no virtual base, allocation, or ownership. It carries runtime
provenance and one explicit policy:

- `borrowed_monotonic`: caller backing, allocation advances, release validates
  but does not reclaim;
- `borrowed_recycling`: caller backing with bounded reuse;
- `prepared_bounded`: backing acquired before seal and bounded thereafter; or
- `owned_growable`: an explicit convenience domain that is not seal-safe.

The initial `monotonic_region_provider` implements the first policy for
transactional preparation and tests. Its capacity/current counters measure
consumed arena bytes, including alignment padding. Exact-fit requests succeed;
exhaustion leaves the cursor unchanged. `failure_injection_provider` wraps an
existing domain without owning it and rejects exactly one numbered allocation
attempt before consulting the upstream provider. The wrapper forwards policy,
provenance, deallocation, and statistics.

## Observability and concurrency

`resource_counters` is mandatory runtime/admission telemetry. It exposes
capacity, current use, high water, rejections, failures, fallbacks, mappings,
and syscalls. Admission is a compare/exchange operation; release is checked;
event counters saturate. A snapshot performs one acquire load per mutable
field. It is allocation-free and each field is individually current, but the
whole snapshot is not a multiword atomic transaction. High-water publication
is complete before a successful `try_acquire()` returns.

Detailed container telemetry is opt-in through
`optional_resource_counters<Enabled>`. The disabled specialization is an empty
one-byte type whose operations are constant no-ops and contain no atomic
bookkeeping. Containers continue to expose their inherent size/capacity even
when optional telemetry is disabled.

Snapshots are cumulative and have no reset operation. Event fields saturate at
`size_t(-1)` instead of wrapping. A concurrent successful admission can publish
`current` before its high-water update completes, so a reader must not treat
the eight fields as one linearized transaction. A copied snapshot owns no
resource and remains valid independently of the observed object's lifetime.

The complete runtime composes these records into a fixed registry, reconciles
observed capacity against the compiled plan, labels sums of independent peaks
as conservative, and retains a final pre-destruction observation after join.
See [Runtime observability](coro/RUNTIME-OBSERVABILITY.md).

The manual `ogi_common_bench_resource_counters` benchmark runs fifty million
uncontended `try_acquire(1)` and `release(1)` pairs. It prints a TSV row and
checks a 50 ns budget. Record CPU affinity and the native environment when
comparing runs.

## Cost and failure contract

- Requirement calculation, layout construction/binding, snapshots, and
  domain-reference binding allocate nothing and make no syscalls.
- Invalid plans, unsupported resources, exhaustion, and injected failure are
  typed values.
- Indexing a prepared layout out of bounds, releasing more admitted units than
  are current, and an internally inconsistent provider are programmer
  invariants and trap.
- A borrowed region never releases, maps, commits, or otherwise changes caller
  ownership.
- None of these types licenses growth after seal. A caller can query
  `is_sealed_safe()` and must reject `owned_growable` while validating a
  planned runtime.
