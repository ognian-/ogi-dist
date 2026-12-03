# Runtime architecture contract

This document states the target runtime contract. The release sign-off records
which native profiles have demonstrated it.

## Purpose

libogi is a low-level, modern, planning-first runtime framework for callers who
prefer explicit control over conventional API convenience. The caller is
expected to plan
capacity, ownership, concurrency, allocation, and failure before starting a
workload. In return, the runtime must make resource use calculable, preserve
chosen limits, expose overload rather than disguise it, and stay out of the
caller’s way on the admitted path.

This is not an attempt to reproduce the C++ standard library or to make every
operation effortless. Sharp APIs are acceptable. Silent undefined behavior,
hidden unbounded growth, unqueryable allocation, and undocumented scheduling or
syscall costs are not.

## Dependency boundary

“No dependencies” means no third-party or hosted C++ implementation in the
strict production core. libc, POSIX, pthread, the target kernel ABI, the loader
and C runtime startup, and reviewed compiler helper code are the platform
substrate; replacing libc with direct syscalls is not this project’s goal.

Each supported target triple has a closed, versioned allowlist containing:

- its interpreter/loader and libc/POSIX/pthread interfaces;
- required `crt*.o` and compiler startup objects;
- individually approved compiler-helper archive members and symbols; and
- an explicit allow/reject decision for `libatomic`, `libm`, `librt`, and
  `libdl`.

Static linkage is still a dependency. Absorbed helper objects retain provenance,
license, and symbol evidence. The strict core must not depend on hosted C++
headers, libstdc++, libsupc++, libc++, libc++abi, libunwind, a dynamically
loaded compiler support runtime, or any third-party library.

Compiler-required `std::` spellings may be supplied by in-tree shims. Every
emitted `std::`-mangled symbol must resolve to an identified in-tree definition
or an explicit language-ABI allowlist entry; it must not resolve to a hosted C++
implementation.

Tests may link sanitizer runtimes. Explicit, noninstalled comparison benchmarks
may use a platform standard library. Neither is production dependency evidence,
and neither may leak into an exported target or release artifact.

Header-only implementation is not a goal. A small project-owned support
component is preferable to an implicit external ABI dependency when its
surface, symbols, ownership, and portability can be audited.

## Planned runtime lifecycle

A strict planned runtime follows one visible lifecycle:

1. `requirements(config)` checks every count and byte calculation, then reports
   exact sizes where possible and labelled conservative bounds otherwise. It
   separates virtual address space, committed/touched bytes, metadata, stacks,
   internal kernel handles, admission slots for workload-created kernel
   objects, and alignment.
2. `prepare(plan, regions)` partitions caller-owned regions, acquires bounded
   non-running reactor/service handles, and prepares thread configurations
   transactionally.
3. `start()` creates the configured bounded workers and performs only the
   explicitly selected prewarming. A prepare/start failure rolls both stages
   back without starting user work or losing caller ownership.
4. `seal()` freezes capacity and growth. From seal through run, overload,
   cancellation, and stop, project-controlled code performs no process-address-
   space acquisition or growth: no allocating global `new`,
   `malloc`/`calloc`/`realloc`/`aligned_alloc`, `mmap`/`mremap`/`brk`, or
   equivalent path. Acquiring an already-backed frame, operation, or pool slot
   remains allowed, bounded, counted, and fallible.
5. `stop()` rejects new work according to the selected policy. Aggregate
   `runtime::join()` is the explicitly named terminal wait and can be unbounded
   when admitted user work is non-cooperative. The aggregate destructor and
   move-replacement never call `stop()` or `join()`; destroying or replacing an
   unjoined core is a programmer lifetime error and traps. `task_scope` and
   `task_group` supply the nonblocking and deadline-aware child-join forms used
   to arrange cooperation before the aggregate wait.
6. After join, teardown may release plan-accounted storage and handles with
   `delete`/`free`/`munmap`/`close`, but it may not acquire or grow resources.
   Substrate-internal pthread/libc teardown is reported separately from
   project-controlled behavior.

Externally created resources such as accepted sockets cannot be guaranteed in
advance. Their in-runtime representation and outstanding-operation capacity are
reserved by the plan; acquisition is transactional and reports the OS failure
without leaking or confusing ownership.

Self-owning convenience may exist only through clearly named `owned_*`
adapters outside the strict planned core. It is never selected implicitly and
publishes the same requirements and statistics.

## API doctrine

The public vocabulary distinguishes four cases:

- A violated programmer invariant or precondition may trap, before observable
  mutation.
- Resource, capacity, allocation, or OS exhaustion returns a value through a
  `try_*` or result API.
- Waiting is performed only by an explicitly named wait/async operation.
- A must-succeed operation is explicitly named `_or_trap` (or equivalently
  unmistakable) and is a thin wrapper over the fallible operation.

Caller-proven fast paths use explicit evidence such as a `noalias` token or an
`unchecked` name. The checked path remains available. Compound admission is
all-or-nothing unless partial progress is the stated purpose of the operation.
Capacity measures simultaneous live occupancy, not cumulative traffic since an
incidental empty state.

Inline and scheduled execution are distinct named policies. Allocation,
blocking, scheduling, cancellation, invalidation, complexity, and material
syscall behavior belong in each public API’s cost contract.

## Resource accounting

Every variable-sized component exposes checked requirements and finite capacity
in planned mode. Runtime services, admission pools, and allocation domains also
expose current use, high-water use, and rejection/failure counts without
allocating to collect them.

Ordinary containers expose size, capacity, and requirements. Detailed
per-container telemetry is allocator-level or opt-in so always-on counters do
not quietly add contended state to every operation. Telemetry overhead is
measured and budgeted.

Resource failure identifies the exhausted budget. Exact-capacity construction
must succeed; one-byte, one-slot, and injected internal-resource-short cases
must fail before partial admission or ownership transfer. Future kernel object
availability is tested through admission and OS-failure injection, not claimed
as reservable.

## Concurrency and lifetime

Executors outlive their admitted tasks, buffers outlive operations that borrow
them, allocator regions outlive their allocators, and allocators outlive their
containers. These relations are machine-checked where possible and otherwise
represented by scoped ownership/borrow tokens.

Socket addresses and vector metadata are copied into bounded records; vector
bytes remain explicit caller borrows. Accept reserves descriptor ownership
before consuming a connection, while connect cancellation never claims to undo
a native transition that may already have begun.

Structured task scopes are the normal owner of concurrent children. Admission
uses lazy factories and reservation tokens because receiving an already-created
coroutine is too late to guarantee its frame budget. Cancellation and shutdown
complete each operation at most once and release every reference/slot exactly
once.

Container mutation remains single-threaded unless its type explicitly states a
concurrent contract.

## Platform contract

The target release contract is native FreeBSD and native Linux on the
architectures proven by the release matrix. Linux capability selection is by
compile/configure feature tests and distinguishes glibc from musl. An optional
facility either returns a typed unsupported result or is excluded by a concept;
an OS-family macro alone is not a capability proof.

FreeBSD kqueue and Linux epoll are peer readiness backends with shared lifecycle,
cancellation, ownership, and completion-affinity semantics. Backend-specific
costs remain documented. `io_uring` is measurement-gated and is not required
while epoll satisfies the contract.

## Non-goals

- C++ standard-library API or ABI compatibility.
- Transparent unbounded growth in the planned core.
- A syscall-only/no-libc runtime.
- A networking convenience layer, TLS, GUI loop, resolver, or signal service in
  the current frontier plan.
- Hiding partial nonblocking I/O behind implicit retry loops.
- Landing SIMD or a second reactor backend without a predeclared measured win.

## Proof obligations

The contract is a release property only when all of the following are
reproduced from installed artifacts on the claimed native matrix:

- strict header/include provenance and link/archive/symbol audits find no
  hosted C++ implementation;
- representative caller-region workloads perform no project-controlled backing
  acquisition or growth from seal through stop/drain;
- exact and one-short resource tests agree with every requirements calculation;
- correctness, deterministic race, lifecycle, sanitizer, and soak suites pass;
- structured fanout, timers/deadlines, and reactor operations compose under
  overload, cancellation, and shutdown; and
- native performance records include latency/throughput, memory, allocation,
  page-fault, wake, and backend syscall counts under frozen decision rules.
