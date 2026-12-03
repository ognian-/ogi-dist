# CoroTraits

`ogi::CoroTraits` is a concept that defines the compile-time configuration
of a coroutine. Seven required trait dimensions control scheduling,
cancellation, context propagation, error handling, frame allocation,
synchronisation primitives, and priority levels. An optional eighth dimension
selects awaited-task continuation placement. Five migration bundles and five
planning-first variants cover the common workload profiles. The separately
selected `ogi::hosted` policy controls hosted C++ exception compatibility; it
is not implied by choosing a libc/POSIX frame provider.

## Enums

All enums use `magic::uint8_t` as their underlying type.

| Enum | Values | Meaning |
|------|--------|---------|
| `scheduler_kind` | `work_stealing` | Per-worker deques with steal |
| | `shared_queue` | Single MPMC queue |
| | `inline_only` | Never post; resume inline |
| `continuation_policy` | `scheduled` | Always publish an awaited parent through its selected executor |
| | `same_executor_dispatch` | Permit direct dispatch only for a homogeneous, non-priority same-executor edge |
| `cancel_kind` | `none` | No cancellation support |
| | `stop_token` | Cooperative stop_token |
| `context_kind` | `tls_only` | Thread-local is the truth |
| | `io_env` | io_env propagated through co_await |
| | `both` | TLS + io_env |
| `error_kind` | `fail_fast` | `magic::trap()` on unhandled exception |
| | `exception_capture` | Under explicit `ogi::hosted`, store `exception_ptr` and rethrow from await-resume paths |
| | `io_result` | Errors are values |
| `sync_kind` | `minimal` | mutex + event only |
| | `rich` | All sync primitives + channel |

## priority_t

```cpp
using priority_t = magic::int32_t;
```

Priority level for work-stealing executors.  0 is highest priority.
Only meaningful when `Traits::priority > 1`.

## CoroTraits Concept

```cpp
template <class T>
concept CoroTraits = requires {
    { T::scheduler }       -> SameAs<const scheduler_kind&>;
    { T::priority }        -> SameAs<const priority_t&>;
    { T::cancellation }    -> SameAs<const cancel_kind&>;
    { T::context }         -> SameAs<const context_kind&>;
    { T::error_mode }      -> SameAs<const error_kind&>;
    typename T::frame_provider;
    requires FrameProvider<typename T::frame_provider>;
    { T::sync_level }      -> SameAs<const sync_kind&>;
    requires(magic::hosted_cxx_runtime ||
             T::error_mode != error_kind::exception_capture);
};
```

A conforming type provides six required `static constexpr` value dimensions
and one `frame_provider` type validated by `FrameProvider`. Continuation policy
is deliberately optional for source compatibility:

```cpp
coro_continuation_policy<T>()
```

returns `T::continuation` when that member has exactly type
`continuation_policy`, and otherwise returns the conservative `scheduled`
policy. Custom and legacy traits therefore do not silently acquire symmetric
continuation transfer merely by recompiling.

`exception_capture` is a valid trait choice only when the translation unit
selects `ogi::hosted` (`OGI_HOSTED_CXX_RUNTIME=1`). In strict and ordinary
non-hosted builds, `hybrid_trait` selects `fail_fast`; with `ogi::hosted` it
selects `exception_capture`. Selecting strict and hosted together is rejected
before a trait can be instantiated.

## Trait DAG Validation

`validate_coro_trait_dag<T>()` is a `consteval` function that enforces
four implication rules at compile time.  Invalid combinations fail
`static_assert`.

| Rule | Antecedent | Consequent | Rationale |
|------|-----------|------------|-----------|
| 1 | `cancellation = stop_token` | `context != tls_only` | io_env carries the token |
| 2 | `error_mode = io_result` | `cancellation = stop_token` | I/O errors need cancellation |
| 3 | `priority > 1` | `scheduler = work_stealing` | shared_queue has no priority |
| 4 | `scheduler = inline_only` | `priority = 1` | inline has no scheduling |

## Predefined Bundles

| Bundle | scheduler | continuation | priority | cancellation | context | error_mode | frame_provider | sync_level | Use case |
|--------|-----------|--------------|----------|-------------|---------|-----------|----------------|------------|----------|
| `cpu_trait` | work_stealing | same-executor dispatch | 1 | none | tls_only | fail_fast | hosted POSIX 64-byte | minimal | Pure CPU-bound work |
| `io_trait` | shared_queue | same-executor dispatch | 1 | stop_token | io_env | io_result | hosted libc | minimal | I/O-context tasks, cancellable |
| `hybrid_trait` | work_stealing | scheduled | 8 | stop_token | both | `exception_capture` with `ogi::hosted`; otherwise `fail_fast` | hosted libc | rich | Mixed CPU + I/O |
| `compute_trait` | work_stealing | scheduled | 16 | none | tls_only | fail_fast | hosted POSIX page | rich | HPC, batch compute |
| `inline_trait` | inline_only | same-executor dispatch | 1 | none | tls_only | fail_fast | hosted POSIX 64-byte | minimal | Tests, synchronous chains |

All five pass `static_assert(validate_coro_trait_dag<X>())`.

The `hosted_*_frame_provider` names make libc/POSIX migration allocation
explicit; they do not select the `ogi::hosted` C++ runtime policy. The aliases
`planned_cpu_trait`, `planned_io_trait`, `planned_hybrid_trait`,
`planned_compute_trait`, and `planned_inline_trait` preserve the corresponding
row's other dimensions—including `hybrid_trait`'s mode-dependent error
policy—while selecting `planned_frame_provider`. Their
domain and reservation behavior is documented in
[FRAME-ALLOCATORS](FRAME-ALLOCATORS.md).

These adapters make a different continuation cost policy explicit at the trait
type:

```cpp
scheduled_continuation_trait<Base>
dispatch_continuation_trait<Base>
```

`same_executor_dispatch` is permission, not a blanket inline guarantee. Both
parent and child traits must select it, both must have one priority level, both
owners must resolve to the same executor core, and the parent promise must be a
known `ogi::task` promise. Unknown parents, legacy traits, cross-executor edges,
and every priority-capable edge remain scheduled.

`io_trait` and `planned_io_trait` configure coroutine tasks for generic
I/O-context work: `io_env`
propagation, stop-token cancellation, and errno-style results.  It is used by
both `io_thread` blocking-work offload and `io_reactor` descriptor awaiters.
The trait itself is not a backend and does not make `io_thread` a
readiness/completion reactor; the concrete awaiter chooses the I/O facility.

## Design Principles

**Struct over template parameters.** Multiple boolean/enum template
parameters on `task` would create an unreadable interface and prevent
named access.  A single trait struct makes intent clear at the call
site (`task<int, io_trait>`) and allows bundles to be composed and
validated as units.

**Zero cost for unused features.** Each required trait dimension gates code
paths via `if constexpr` and conditionally includes promise fields via
`[[no_unique_address]]`. The continuation choice is compile-time; its promise
state is one byte only for non-inline tasks. The task lifecycle still requires
owner, continuation, destroy linkage, final-state, and start state independently
of optional cancellation, I/O context, exception capture, and priority fields.

**DAG validation.**  The four implication rules form a directed acyclic
graph of dependencies.  Violating any rule produces a compile-time
error, preventing runtime surprises from nonsensical trait combinations.
