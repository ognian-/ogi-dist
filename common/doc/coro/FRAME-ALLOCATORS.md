# Planned coroutine frame domains

Coroutine storage is selected by a trait provider type, not by a closed
allocator enum. The planning-first provider is `planned_frame_provider`. It
can allocate only from the current `frame_domain` or `frame_reservation`; it
never calls global `new`, maps memory, or grows a pool.

The historically named `hosted_*` providers are explicit libc/POSIX-backed
migration adapters. They do not select the separate `ogi::hosted` C++ runtime
policy:

| Provider | Behavior |
|---|---|
| `planned_frame_provider` | Caller-backed size classes and typed rejection |
| `hosted_frame_provider` | Ordinary nothrow libc allocation |
| `hosted_cache_aligned_frame_provider` | 64-byte-aligned POSIX allocation |
| `hosted_page_aligned_frame_provider` | Page-aligned POSIX allocation |

The unprefixed predefined trait bundles retain those explicitly named
providers for source compatibility during the migration. New planned code can
use the corresponding `planned_cpu_trait`, `planned_io_trait`,
`planned_hybrid_trait`, `planned_compute_trait`, or `planned_inline_trait`.
A custom strict runtime trait selects:

```cpp
using frame_provider = ogi::planned_frame_provider;
```

`FrameProvider<P>` validates the static provider interface at compile time.

## Planning a domain

```cpp
constexpr ogi::frame_class_options classes[] = {
    {512, 64, 64},
    {4096, 16, 4096},
};

constexpr ogi::frame_domain_options options{
    classes,
    2,
    ogi::frame_oversize_policy::planned_page_class,
    1,
    {},
    4,
    0,
};

auto required = ogi::frame_domain::requirements(options);
auto region = ogi::borrowed_region<ogi::frame_domain_storage_tag>::try_make(
    bytes, required->backing_bytes, required->alignment, provenance);
auto domain = ogi::frame_domain::try_prepare(*region, options);
```

Classes must be strictly increasing by usable frame size. Every class has a
finite block count and a power-of-two alignment at least as strong as
`max_align_t`. A planned page class is the final, largest class and must have
page alignment and a page-multiple usable size. Requirements include
domain/class metadata, every block,
the finite `reservation_capacity` reservation records, allocation footers, and
internal alignment padding. Exact-size preparation
succeeds; undersized, misaligned, unordered, overflowing, or unsupported
plans fail before writing the region.

The domain copies all class facts into caller backing. The options array is
needed only while planning/preparing and may then go out of scope. A
`frame_domain_descriptor` reports class/slot/reservation counts, maximum frame
size and alignment, oversize policy, page-class index, and provenance.
`slot_count` and the mandatory counter capacity include the declared fallback
frame capacity, while `backing_bytes` and `committed_bytes` cover only storage
inside the frame-domain root; the fallback domain publishes its own backing
requirements separately.

## Oversized-frame policy

The plan makes oversized behavior explicit:

| Policy | Result |
|---|---|
| `reject` | A frame larger than every class returns `unsupported_resource` |
| `planned_page_class` | A designated page-aligned class handles larger frames up to its published usable size |
| `caller_supplied_fallback` | A sealed-safe `allocation_domain_ref` handles frames beyond the classes, up to `fallback_frame_capacity` live frames |

There is no implicit mapping fallback. A caller-supplied fallback is validated
for provenance and sealed-safe policy, and its plan must provide a non-zero
finite `fallback_frame_capacity`. Each returned block is also checked for size,
alignment, and address overflow before its frame footer is written; an invalid
block is returned transactionally and reported as a failure. Fallback use
increments the domain's mandatory fallback counter; exhausting the live-frame
bound returns `capacity_exhausted` before calling the upstream domain. The
frame domain serializes calls into the fallback, so a sealed-safe provider need
not add its own synchronization for this route.

## Admission and lazy factories

`frame_domain_ref::try_reserve(count, maximum_frame_bytes)` atomically removes
the complete requested block budget from one fitting class and one of the
domain's finite reservation records. The returned `frame_reservation` is
move-only, while promises retain a stable domain-owned reference to its record.
Unused blocks return automatically when the token is destroyed; allocations
consumed from the token return to the domain when their frames are destroyed.
`count` is deliberately a one-operation allocation budget, not a rotating
live-capacity window: destroying an admitted frame does not mint another token
credit. Include every frame creation the bounded operation can perform.

```cpp
auto count = ogi::task_fanout_frame_count(child_count);
auto prepared = ogi::try_with_frame_reservation(
    domain, *count, maximum_frame_bytes,
    [&](ogi::frame_reservation&& reservation) {
      // Invoked only after the whole budget is reserved. Return an object that
      // owns the moved reservation and the lazy tasks created from it.
    });
```

`task_fanout_frame_count(N)` accounts for one root, N child-task frames, and N
`fork_task` frames. Fixed-arity combinator handles live in their awaitable
frame. Planned `try_parallel_for` instead uses an explicitly queried
caller-backed handle workspace plus `parallel_for_frame_count(N)` fork frames;
its management storage never consumes a provider block.

`try_invoke_frame_factory(reservation, factory)` accepts either the owning token
or its non-owning stable reference and installs it only while invoking the lazy
factory. A resumed coroutine can pass `current_frame_reservation()` without
carrying a pointer to the movable token. Allocation failure is returned as
`resource_errc`; no coroutine body executes merely because its frame was
created. This is why planned fanout accepts factories/reservations rather than
already-created tasks: once a coroutine function has been invoked, its frame
allocation has already happened.

The owning token must outlive every promise admitted through it. Promises
capture the stable reservation reference and restore it at initial and ordinary
resume points, so nested creation consumes the same budget after a token move
or thread hop. Propagate an empty task/factory `expected` as the operation's
resource result. A caller that intentionally admits nested work without a group
reservation may install `scoped_frame_domain`; it gets bounded per-frame
admission but not an atomic whole-group guarantee.

Reservations draw only from declared frame classes. The caller-supplied
fallback route provides bounded individual admission but cannot be reserved
atomically through `allocation_domain_ref`; a group that needs oversized frames
must declare a fitting class (normally the planned page class).

## Frame ownership and cross-thread return

Every planned allocation writes a footer immediately after the compiler's
requested frame bytes. It identifies the domain/class (or caller fallback), so
sized promise deletion can return the block from any thread without consulting
TLS. Free blocks are poisoned for ASan except for their intrusive next pointer;
allocation unpoisons the complete class block. TSan uses this same footer and
cross-thread path—there is no sanitizer-specific global-allocation bypass.

`resource_snapshot` reports current admitted blocks, total capacity,
high-water, rejections, failures, and fallbacks. Snapshot reads allocate
nothing; each counter field has the concurrency semantics documented in
`resource_counters.hpp`. `frame_domain_ref::class_snapshot(i)` additionally
reports the class's exact usable size, stride, alignment, and slot counters; an
empty reference or invalid index is a typed error. The aggregate runtime scans
the fixed class table, verifies it against the declared options, and retains a
final pre-destruction observation. See
[Runtime observability](RUNTIME-OBSERVABILITY.md).

`io_env.frame_domain` is the typed I/O propagation seam. `scoped_io_env`
installs both the environment and its frame domain. Planned task promises
capture the domain at construction and restore it at initial and ordinary
await-resume points, allowing nested coroutine creation after a thread hop.

## Combinators and detached roots

`task`, `fork_task`, `when_all`, `when_any`, `spawn_tuple`,
`spawn_tuple_any`, raw-awaitable promotion tasks, and planned parallel fork
frames use `Traits::frame_provider`. `try_parallel_for` handles live in its
caller region. Completed frames still follow their executor destroy-owner path;
provider deletion merely returns the block to the recorded domain.

`try_spawn_detached(executor, reservation, factory)` is the fallible planned
root entry point. It invokes the factory only with a reserved frame, returns
allocation/queue rejection as a value, and posts nothing on failure. The
`try_spawn_detached(executor, io_env, reservation, factory)` overload also
installs the typed I/O environment before construction. The legacy
`spawn_detached` overloads remain trapping compatibility wrappers.

The strand's persistent drain coroutine has its own one-slot class inside the
strand aggregate root. `strand_options::drain_frame_bytes` and
`drain_frame_alignment` therefore contribute to exact strand requirements;
constructing a borrowed strand no longer invokes the global coroutine
allocator.

## Retired singleton adapters

`recycling_pool` and `frame_page_alloc` are now compatibility views over an
explicit `frame_domain_ref`. They have no `instance()` function, hidden TLS
buckets, 4 GiB reservation, lazy mapping, or intentionally leaked state. New
code should use `frame_domain_ref` directly.
