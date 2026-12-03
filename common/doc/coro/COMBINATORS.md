# Combinators: when_all, when_any, spawn_tuple, spawn_tuple_any

`ogi::when_all`, `ogi::when_any`, `ogi::spawn_tuple`, and
`ogi::spawn_tuple_any` coordinate multiple concurrent operations.  All four use
the N+1 done_count pattern and fork_task coroutines for safe group completion.

| Combinator | Input homogeneity | Result shape | Typical use |
|------------|-------------------|--------------|-------------|
| `when_all`    | all `task<Ti, Traits>`, same Traits; all-void OR all-non-void | `result_pack<Ts...>` or `void` | symmetric fan-out of tasks |
| `when_any`    | all `task<T, Traits>`, same Traits AND same T (or all-void) | `any_result<T>` or `any_result<void>` | race; first-to-complete |
| `spawn_tuple` | one `Traits`; per-element awaitable or task; per-element void or non-void | `result_pack<Ts*>` (non-void positions only) | heterogeneous await; mixed void + non-void |
| `spawn_tuple_any` | same as `spawn_tuple` | `any_result<void>` or `spawn_any_result<...>` | heterogeneous first-wins race |

## Start policy is part of the API

Fixed-arity homogeneous combinators expose two distinct start contracts:

```cpp
co_await when_all_inline<Traits>(tasks...);
co_await when_all_scheduled<Traits>(tasks...); // non-inline schedulers only
co_await when_any_inline<Traits>(tasks...);
co_await when_any_scheduled<Traits>(tasks...); // non-inline schedulers only
```

The inline forms resume every lazy fork on the awaiting thread in argument
order. They may still suspend later if a child explicitly schedules, but their
initial call-stack cost is sequential and visible to the caller. The scheduled
forms submit all non-candidate forks through their recorded owners and dispatch
the final candidate; child bodies therefore begin through the scheduler.

The compatibility names `when_all` and `when_any` retain inline-start semantics.
Code that expects actual parallel start must spell `*_scheduled`. `spawn_tuple`
and `spawn_tuple_any` use scheduled start for non-inline traits and ordered
inline start for inline-only traits.

## when_all

```cpp
template <CoroTraits Traits, class... Tasks>
auto when_all(Tasks... tasks);
```

Waits for all tasks to complete.  Returns an awaitable.

**Non-void tasks** — returns `result_pack<Ts...>` supporting
structured bindings:

```cpp
auto [a, b, c] = co_await when_all<Traits>(task_a, task_b, task_c);
```

**Void tasks** — returns void:

```cpp
co_await when_all<Traits>(void_task_a, void_task_b);
```

All tasks must have the same `Traits`.  Non-void and void cannot
be mixed in the same call.

## when_any

```cpp
template <CoroTraits Traits, class... Tasks>
auto when_any(Tasks... tasks);

template <CoroTraits Traits, class... Tasks>
auto when_any(fanout_options options, Tasks... tasks);
```

Waits for the first task to complete.  All tasks must return the
same type `T` (or all void).

**Non-void** — returns `any_result<T>`:

```cpp
auto [idx, val] = co_await when_any<Traits>(task_a, task_b, task_c);
// idx: index of the winner (0-based)
// val: the winner's result
```

**Void** — returns `any_result<void>` (only `index`).

The parent resumes only after ALL forks complete, not just the
winner.  This provides a cleanup guarantee: no fork is still
running when the parent accesses the result.

## N+1 Done Count Pattern

```cpp
struct done_count {
    magic::size_t count;             // atomic
    std::coroutine_handle<> parent;

    std::coroutine_handle<> decrement() noexcept;
};
```

Prevents premature parent resumption when forks complete synchronously
during the resume loop in `await_suspend`:

1. Set `count` to N + 1 (N forks + 1 parent decrement).
2. Create and resume each fork.  Each fork decrements on completion.
3. The parent itself decrements once (the "+1").
4. The child (or parent) whose `decrement()` reaches zero resumes
   the parent via symmetric transfer.

`decrement()` uses `atomic_fetch_sub(&count, 1, acq_rel)`.  If the
previous value was 1 (now zero), returns `parent`.  Otherwise returns
`std::noop_coroutine()`.

## fork_task

```cpp
template <CoroTraits Traits>
struct fork_task {
    struct promise_type {
        done_count* dc = nullptr;
        // ...
        decrement_awaiter final_suspend() noexcept;
    };
    std::coroutine_handle<promise_type> handle;
};
```

Minimal wrapper coroutine for combinator children.  Lazy start
(`suspend_always` initial_suspend) so the caller can set `dc`
before resuming.

`final_suspend` returns a `decrement_awaiter` that calls
`dc->decrement()` and returns the resulting handle (symmetric
transfer to parent or noop_coroutine).

Both task and fork frames allocate through `Traits::frame_provider`. A planned
fork captures the current domain and stable reservation reference, restores
them on its first resume (including on another worker), and returns through the
footer-recorded domain destroy path.

## Planned admission

Already-created task arguments have already allocated their frames, so they
cannot provide atomic group admission. For a planned trait, first calculate and
reserve the complete group budget, then invoke lazy child factories and the
root factory under that reservation. `task_fanout_frame_count(N)` returns the
common one-root + N-child + N-fork budget. Fixed-arity handles live in the
awaitable frame, so they add no dynamic management block. Runtime-count fanout
uses caller-backed `task_group` records and results instead; see
[Bounded structured concurrency](STRUCTURED-CONCURRENCY.md).

`try_with_frame_reservation` does not invoke its callback when either frame
capacity or the domain's finite reservation-record capacity is exhausted.
Promises retain a stable reference to the record even if the move-only token is
moved into a group object. The token must outlive all admitted promises. Every
nested coroutine creation consumes that same reservation after suspension or a
thread hop; an empty task from exhaustion is propagated as a typed
`resource_errc` before starting another child. See
[Frame Allocators](FRAME-ALLOCATORS.md).

### value_fork

```cpp
template <class T, CoroTraits Traits>
fork_task<Traits> value_fork(task<T, Traits> child, T* slot,
                             bool* flag, stop_token tok = {});
```

Awaits the child task, placement-news the result into `slot`, sets
`*flag = true`.  When `cancellation = stop_token`, bridges the token
to the child.

### void_fork

```cpp
template <CoroTraits Traits>
fork_task<Traits> void_fork(task<void, Traits> child,
                            stop_token tok = {});
```

Awaits the child task (void result).

## result_pack

```cpp
template <class... Ts>
struct result_pack;
```

Recursive heterogeneous storage for when_all results.  Uses anonymous
unions so values are not default-constructed — fork coroutines activate
each slot via placement new.

| Operation | Description |
|-----------|-------------|
| `get<I>()` | Access I-th element (by reference or rvalue reference) |
| `slot_ptr<I>()` | Pointer to I-th union storage (for fork_task) |
| `flag_ptr<I>()` | Pointer to I-th validity flag |

Supports structured bindings via `std::tuple_size` and
`std::tuple_element` specialisations.

Move construction transfers each valid element and clears the source
flag.  The destructor calls `~T()` only on valid elements.

## any_result

```cpp
template <class T>
struct any_result {
    magic::size_t index;
    T value;
};

template <>
struct any_result<void> {
    magic::size_t index;
};
```

Aggregate supporting structured bindings.

## CAS-Based Winner Selection (when_any and spawn_tuple_any)

First-wins combinators contain:

- `magic::size_t has_winner_` — atomic, initially 0.
- winner storage — a union slot for homogeneous `when_any`, or an
  unengaged `ogi::optional<ogi::variant<...>>` for heterogeneous
  `spawn_tuple_any`.
- `magic::size_t winner_index_` — atomic.

Each fork coroutine, after its child completes:

1. CAS `has_winner_` from 0 to 1 (acq_rel).
2. **Winner**: construct the result storage, store `winner_index_`
   (release), and, if cancellation is active, call
   `stop_source_.request_stop()`.
3. **Loser**: no-op.

All forks still decrement `done_count` at `final_suspend` regardless
of winner/loser status.

Before returning, `when_any` and `spawn_tuple_any` require exactly one winner,
a valid in-range winner index, and active value storage when the result is
non-void.  `when_all` and `spawn_tuple` track every result-pack slot
independently and require all expected slots to be active.  Moving and
destroying result packs touches only active slots.

For `io_result` traits, ordinary I/O failures are explicit return values.  An
unexpected C++ exception is not an I/O result and traps before any inactive
result slot can be read. The `exception_capture` policy, available only with
explicit `ogi::hosted`, records and rethrows such exceptions before returning
a partial pack.

First-wins combinators additionally accept `fanout_options`:

```cpp
enum class fanout_error_policy {
  any_child_error,          // default: any captured exception dominates
  winner_over_loser_error, // a successful winner dominates loser exceptions
};
```

Both policies wait for every fork before deciding, so ignored loser exceptions
never imply detached cleanup. Under `winner_over_loser_error`, a committed
successful winner is returned; if no child succeeds, the first captured
exception in argument order is rethrown. The same rule applies to homogeneous
`when_any` and heterogeneous `spawn_tuple_any`, including all-void races.

## Stop Token Bridging

When `Traits::cancellation == cancel_kind::stop_token`, the token supplied by a
parent task's `await_transform` is the parent's effective promise-local token.
Combinators forward that token with `task::set_parent_token()`; they do not
write child promise token fields directly.

- **when_all**: the parent's stop token is bridged to all children
  via `set_parent_token()`, called by `await_transform` on the
  awaitable before `await_suspend`.

- **when_any** and **spawn_tuple_any**: own an internal `stop_source`.
  `set_parent_token()` stores the parent's token, and `await_suspend()`
  registers an inline `stop_callback` that requests the internal source if the
  parent is cancelled.  The winner also calls `stop_source_.request_stop()`,
  which signals siblings to check their `cancel_point`s and exit early.  Child
  forks receive the internal source's token, so both parent cancellation and
  winner cancellation propagate through each child's own promise-local source.

- **spawn_tuple**: forwards the parent's token directly to every child fork,
  like `when_all`.

Awaitables conditionally include their token/source/callback storage using
`conditional_field_t`.

## spawn_tuple

```cpp
template <CoroTraits Traits, class... As>
auto spawn_tuple(As&&... awaitables);
```

Heterogeneous fan-out combinator.  Unlike `when_all`, `spawn_tuple`
accepts a mix of void and non-void element kinds within a single
non-empty call:

- **Element type**: each argument is either an exact-trait
  `task<Ti, Traits>` or a non-task awaitable/awaiter promoted through
  a trampoline `task<Ti, Traits>`.  Promotion uses the same awaiter
  lookup that `task` uses: member `operator co_await`, ADL
  `operator co_await`, direct `IoAwaitable` injection when the trait
  carries `io_env`, then direct standard awaiter.
- **Result kind**: each `Ti` independently may be void or non-void.
  Non-void results are packed in original-position order into
  `result_pack<NonVoidTs...>`; void positions contribute
  completion-waiting only.  Non-task awaitables whose
  `await_resume()` returns a reference are rejected.
- **Traits homogeneity**: `Traits` is uniform across the call.
  A single trait bundle controls fork-coroutine scheduling, error
  mode, frame allocation, cancellation, context propagation, and
  promoted trampoline tasks.  `task<T, OtherTraits>` elements are
  rejected rather than wrapped.  Per-element traits are **not**
  supported (see "Why trait-homogeneous" below).

**Example: all non-void, all tasks** — behaves like `when_all`:

```cpp
auto [a, b, c] = co_await ogi::spawn_tuple<cpu_trait>(
    task_returning_int(),
    task_returning_string(),
    task_returning_mytype());
```

**Example: mixed void + non-void tasks/awaitables** —
`result_pack` contains only the non-void positions, preserving
original index order:

```cpp
auto [a, c] = co_await ogi::spawn_tuple<cpu_trait>(
    task_returning_int(),            // position 0, non-void
    raw_void_awaiter(),              // position 1, void, not in pack
    raw_awaitable_returning_mytype()); // position 2, non-void
// a is the int from position 0
// c is the MyType from position 2
```

**Example: raw IoAwaitables** — a promoted element still runs inside
`task<T, Traits>`, so `io_env` and the effective stop token are
supplied by the normal task promise machinery:

```cpp
auto [n] = co_await ogi::spawn_tuple<io_trait>(
    stream.read_some(buffer));        // direct IoAwaitable
```

**Example: all-void** — returns `void`:

```cpp
co_await ogi::spawn_tuple<io_trait>(
    flush_channel_a(),
    raw_flush_awaiter());
```

### Result pack shape

The result type is computed at compile time:

- Let `R_i` be the exact task result for a `task<R_i, Traits>`
  element, or the `await_resume()` result of the promoted non-task
  element when awaited as an rvalue from its trampoline frame.
- Let `NonVoidIs = { i : R_i is not void }`.
- If `NonVoidIs` is empty, `spawn_tuple` returns `void`.
- Otherwise `spawn_tuple` returns `result_pack<R_{i_0}, R_{i_1}, …>`
  where the indices are the non-void positions in original order.

Positional semantics: the structured-binding order matches the
original argument order with void positions removed.  If the user
needs to know which original indices are non-void, the mapping is
stable and compile-time derivable.

### Implementation

`spawn_tuple` first normalises every element into a
`task<Ri, Traits>`.  Exact-trait task elements are moved directly into
that storage; non-task elements are copied/moved into a trampoline
coroutine frame and awaited as rvalues.  `spawn_tuple_awaitable<Traits,
Tasks...>` is then a non-movable awaitable that holds those normalised
tasks, the fork handles, the `done_count`, and the result pack.  On
`await_suspend`:

1. Set `dc_.parent = parent; dc_.count = N + 1;` (N forks + 1 for
   the parent's own decrement).
2. For each position `I`:
   - If `task_result_t<Tasks...[I]>` is non-void: create a
     `value_fork<Ri, Traits>` targeting the result-pack slot for
     position `I` (the slot index within `result_pack` differs from
     `I` because void positions are filtered out — the mapping is
     an `ogi::index_sequence` of non-void indices).
   - If the normalised task is void-returning: create a
     `void_fork<Traits>`.
3. Each fork has its `dc` pointer wired to the shared `done_count`.
4. Forks are then started only after all frames have been created and
   wired.  For `inline_trait`, forks are still resumed directly in
   original order.  For non-inline traits, `spawn_tuple` chooses the
   last original-position fork as a candidate, posts the other forks
   to their recorded owners, dispatches the candidate through its
   owner, performs the parent's N+1 decrement, and returns the
   dispatched candidate handle only when `dispatch()` reports that the
   owner is already running on this thread.  Otherwise it returns the
   parent's decrement result.  The N+1 counter prevents the parent
   from resuming until every posted fork and the candidate have
   completed.

On `await_resume`:

- Destroy all fork handles.
- If the non-void index set is non-empty, move-return the
  `result_pack<NonVoidTs...>`.
- Otherwise return `void`.

Token bridging follows the same pattern as `when_all`: when
`Traits::cancellation == cancel_kind::stop_token`, the parent's
effective token is captured via `set_parent_token()` (called by
`await_transform`) and forwarded to each fork at fork-creation
time.  Each fork then calls the normalised child task's
`set_parent_token()`, linking the child promise-local source to the
combinator/parent cancellation domain.  Promoted elements therefore see
that token through their trampoline task's ordinary `await_transform`,
including direct `IoAwaitable` `io_env` injection.

### Non-void index mapping

`spawn_tuple_awaitable` carries two index sequences at the type
level:

- `AllIs = index_sequence<0, 1, ..., N-1>` — the position of each
  original element.
- `NonVoidIs = index_sequence<i_0, i_1, ...>` — the subset of
  positions whose normalised task returns a non-void type, in
  original order.

These drive the fork-creation loop and the `result_pack` slot
selection.  `NonVoidIs` also determines the shape of the returned
`result_pack`.

### Why trait-homogeneous

`spawn_tuple` intentionally requires a single `Traits` across all
elements.  Heterogeneous per-element traits were considered and
rejected:

1. **Trait-DAG invariants are per-trait-bundle, not per-dimension.**
   ogi's seven-dimensional DAG (`validate_coro_trait_dag`)
   constrains combinations like "`stop_token` requires
   `context != tls_only`" and "`io_result` requires
   `stop_token`".  A heterogeneous combinator would have to
   either enforce these invariants pointwise (leaving the
   combined parent's own trait undetermined) or compute a
   meet-trait from the element traits.  The curated trait
   bundles (`cpu_trait`, `io_trait`, `hybrid_trait`,
   `compute_trait`, `inline_trait`) are not lattice points:
   there is no canonical meet of `cpu_trait` ∨ `io_trait`.
   Any choice would surprise some callers.

2. **Frame allocation is trait-driven.**  `fork_task<Traits>`
   selects its `operator new` / `operator delete` via
   `Traits::frame_provider`.  A heterogeneous combinator would
   produce fork frames from mixed allocators — possible, but it
   multiplies the static fan-out of generated code without a
   demonstrated use case.

3. **The callsite's parent task already has a trait.**  A parent
   task with `Traits_P` awaiting children means the *awaiting*
   is already scoped to `Traits_P`.  Any per-element trait
   difference would be invisible to the parent's own scheduling/
   error/context model.  If a caller really needs to run a child
   under a different trait, the right tool is
   `schedule_on(other_executor, other_task())` — a vertical
   boundary, not a horizontal one.

4. **The real capability gap vs. `when_all` is mixed void/non-void
   elements, not trait.**  TMC's `spawn_tuple`, the source of the
   pull, partitions elements by awaitable-kind (task vs. non-task
   wrapper) to optimise bulk-posting of coroutine-kind work.  It
   uses a single executor and a single priority for the call.
   Heterogeneous traits never appear in TMC's design either.

The capability gaps `spawn_tuple` closes over `when_all`:

- Mixed void + non-void elements in a single call (otherwise you
  would split into multiple `when_all`s and join manually).
- Per-element non-task awaitables can be passed directly when they
  share the call's `Traits` domain through promotion.

## spawn_tuple_any

```cpp
template <CoroTraits Traits, class... As>
auto spawn_tuple_any(As&&... awaitables);

template <CoroTraits Traits, class... As>
auto spawn_tuple_any(fanout_options options, As&&... awaitables);
```

First-wins sibling of `spawn_tuple`.  It accepts the same non-empty element
set: exact-trait `task<Ti, Traits>` objects plus promoted non-task awaitables.
`task<T, OtherTraits>` is rejected, and promoted non-task awaitables with
reference `await_resume()` results are rejected for the same lifetime reasons as
`spawn_tuple`.

Public heterogeneous result helpers:

```cpp
template <size_t I>
struct spawn_any_void { static constexpr size_t index = I; };

template <size_t I, class T>
struct spawn_any_value { static constexpr size_t index = I; T value; };

template <class... Alts>
struct spawn_any_result {
  size_t index;
  ogi::variant<Alts...> value;
};
```

Result shape:

- If every element returns `void`, `spawn_tuple_any` returns
  `any_result<void>{index}`.
- Otherwise it returns `spawn_any_result<Alt0, Alt1, ...>` with one alternative
  per original element: `spawn_any_void<I>` for void positions and
  `spawn_any_value<I, Ti>` for non-void positions.  The outer `index` and the
  active alternative both identify the original winning position, so duplicate
  value types at different indices remain unambiguous.

Example:

```cpp
auto r = co_await ogi::spawn_tuple_any<cpu_trait>(
    task_returning_int(),       // Alt 0 = spawn_any_value<0, int>
    raw_void_awaiter(),         // Alt 1 = spawn_any_void<1>
    task_returning_string());   // Alt 2 = spawn_any_value<2, string>

switch (r.index) {
case 0:
  use_int(r.value.get<0>().value);
  break;
case 1:
  handle_void_winner();
  break;
case 2:
  use_string(r.value.get<2>().value);
  break;
}
```

Implementation notes:

- Elements are normalised exactly as for `spawn_tuple`; exact-trait tasks keep
  the zero-extra-task path, while non-task awaitables are owned by trampoline
  tasks and awaited as rvalues.
- Forks use the same bulk-start helper as `spawn_tuple`: inline traits resume in
  original order; non-inline traits post non-candidate forks and dispatch the
  last fork as the same-executor candidate.
- Exactly one fork wins with the shared CAS.  Losing forks do not write result
  storage.
- The heterogeneous public variant is stored internally in
  `ogi::optional<variant_t>` and is emplaced only after a fork wins; it is not
  default-constructed while the race is pending.
- With stop-token traits, the awaitable owns a local `stop_source`.  Parent
  cancellation requests that source, and the winner requests it to ask siblings
  to exit at cooperative cancellation points.
- The parent resumes only after all forks have reached final suspend. Under
  hosted-only `exception_capture`, the selected `fanout_error_policy` decides
  whether a loser exception or a successful winner has precedence.

### Non-goals

- `spawn_tuple` is **not** a drop-in replacement for `when_all`.
  Both live in parallel.  `when_all` stays because its narrower
  shape (all-same-kind) lets it compile faster and avoids the
  positional-void bookkeeping.
- `spawn_tuple` and `spawn_tuple_any` do **not** support per-element trait
  override.

## Memory Ordering

| Operation | Ordering | Rationale |
|-----------|----------|-----------|
| `done_count::count` fetch_sub | acq_rel | Synchronise fork results with parent |
| `has_winner_` CAS (`when_any`, `spawn_tuple_any`) | acq_rel | Linearisation: exactly one winner |
| `winner_index_` store | release | Publish winner identity |
| `winner_index_` load (await_resume) | acquire | See winner's store |
