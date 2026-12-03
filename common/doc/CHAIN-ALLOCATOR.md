# Chain Allocator

`ogi::chain_allocator<A, SlabPolicy, SubMinBinPolicy>` sits on top of any
`PageAllocator` and provides byte-granularity, at-least extent allocation.  It
follows the project-wide extent-lending contract described in
[ALLOCATORS.md](ALLOCATORS.md): `allocate(min)` returns a caller-owned
`[data, data + count)` interval with `count >= min`, and callers may later
return any non-overlapping live subrange with `deallocate()`.

The allocator has two internal paths:

- a **slab path** for small requests, returning reusable class-sized slots; and
- a **large/free-hole path** for larger requests and promoted pages, using
  intrusive free-hole trees and page reclamation.

No hidden per-allocation headers are placed next to user pointers.

Each request also carries an explicit routing policy. `slab_only` keeps a
small request inside the bounded size-class system and reports exhaustion when
that route is unavailable. `prefer_slab_then_extent` first tries the identical
slab route, then permits an eligible request to consume a large/free-hole
extent or fresh page span. The latter is the default and prevents available
large holes from becoming an accidental small-allocation dead end.

## Template parameters

| Parameter | Constraint | Default / example |
|-----------|------------|-------------------|
| `A` | `PageAllocator` concept | `page_allocator<32, 14>` |
| `SlabPolicy` | compile-time slab policy | `chain_allocator_default_slab_policy` |
| `SubMinBinPolicy` | compile-time sub-`min_hole_size` bin policy | `chain_allocator_no_sub_min_bin_policy` |

Policy types supplied by the library:

```cpp
chain_allocator_slab_policy              // slabs enabled when the page geometry fits
chain_allocator_no_slab_policy           // legacy no-slab behavior for tests/benchmarks
chain_allocator_no_sub_min_bin_policy    // default: do not recycle sub-min holes
chain_allocator_sub_min_bin_policy       // opt-in partial sub-min-hole recycling
```

`chain_allocator<A>` uses the default slab policy and leaves the sub-min bin
disabled.  Defining `OGI_CHAIN_ALLOCATOR_DISABLE_DEFAULT_SLABS` selects the
no-slab default while keeping the explicit slab policy available.

Derived types:

```cpp
using page_t    = typename A::page_t;
using size_type = /* uint matching A::bits */;
using segment   = writable_memory<A::bits>;   // {byte* data, size_type count}
```

Routing vocabulary is shared by all `chain_allocator` specializations:

```cpp
enum class chain_allocation_policy {
  slab_only,
  prefer_slab_then_extent,
};
enum class chain_allocation_status { success, exhausted };
enum class chain_allocation_source { none, slab, extent };
```

`chain_allocator::default_routing_policy` is
`prefer_slab_then_extent`. Typed single and scatter attempts report both a
status and the logical route that supplied storage; a rejected request has
source `none` and transfers no segment. Source `slab` means the bounded
small-object route, which can reuse a compatible bounded free-tree or sub-min
hole before using a physical slab page. Source `extent` means the unrestricted
large/free-hole route.

## Constants and size classes

| Name | Meaning |
|------|---------|
| `min_hole_size` | `sizeof(free_node)`; the smallest hole that can be tree-tracked |
| `sub_min_bin_record_bytes` | in-band record size used by the opt-in sub-min bin |
| `allocation_granularity` | backing page size (`A::page_size`) |
| `max_allocation_request_bytes` | largest page-rounded large request representable by `size_type` |
| `metadata_size` | bytes required for counters, page-state records, and debug records when enabled |
| `metadata_alignment` | required alignment for the metadata buffer |

`min_hole_size` is `sizeof(free_node)`, where `free_node` is six
`size_type` fields.  That is 24 bytes when `size_type` is 32-bit (for example
`page_allocator<32, 14>`) and 48 bytes when `size_type` is 64-bit.  A
large-path free interval smaller than this cannot host the intrusive tree node
used by the free-hole trees.

Slab slots are multiples of `SlabPolicy::slot_alignment_bytes` (16 bytes in the
default policies).  The minimum effective slot is at least `min_hole_size` and
large enough to store the slab free-list link.  The maximum effective slot is
capped at:

```text
floor_to_multiple(min(SlabPolicy::max_slot_bytes, 64 KiB, A::page_size / 4),
                  slot_alignment)
```

Slabs are disabled at compile time if that geometry cannot hold at least
`SlabPolicy::min_slots_per_page` minimum slots.

The built-in class table has a bounded growth ratio and supports
non-power-of-two sizes:

```text
32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536,
2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576, 32768,
49152, 65536
```

Classes below the effective minimum or above the effective maximum are omitted.
For example:

| Backing allocator | Default classes |
|-------------------|-----------------|
| `page_allocator<32, 14>` (16 KiB pages) | 32 B through 4096 B |
| `page_allocator<40, 21>` (2 MiB pages) | 48 B through 65536 B |

A slab allocation returns `segment.count == class_size`.

## Metadata layout and footprint

The constructor takes caller-supplied metadata:

```cpp
explicit chain_allocator(A& alloc, char* metadata) noexcept;
```

`metadata` must be non-null and aligned to `metadata_alignment`; tests should
prefer `ogi::test::metadata_buffer<chain_allocator<...>>` or equivalent aligned
storage rather than an unaligned stack `char[]`.

The metadata buffer contains, in order and with alignment padding:

1. `counter_t counters_[num_pages]` — live bytes per backing page;
2. `page_info page_infos_[num_pages]` — page kind and slab state; and
3. in `OGI_CHAIN_ALLOCATOR_DEBUG` builds, `debug_state` plus
   `debug_interval[debug_interval_capacity]`.

Class partial-page heads and cumulative counters such as the promoted-page and
routing counts live in the allocator object, not in the external metadata
buffer.

Representative metadata sizes with the current layout:

| Allocator | Non-debug `chain_allocator` metadata | Debug metadata with default interval capacity |
|-----------|--------------------------------------|-----------------------------------------------|
| `page_allocator<32, 14>` | about 6.5 MiB, 4-byte aligned | about 38.5 MiB, 4-byte aligned |
| `page_allocator<40, 21>` | about 22.0 MiB, 8-byte aligned | about 150 MiB, 8-byte aligned |

The no-slab policy keeps the same page-state metadata layout so tests and
benchmarks can compare behavior without changing storage plumbing.

## Page states

Each backing page is in one of three states:

| State | Meaning |
|-------|---------|
| `empty_page` | no live bytes and no free-tree nodes |
| `large_page` | large allocation page or a slab page that has been promoted |
| `slab_page` | page assigned to one slab size class |

For a `slab_page`, `page_info` stores the class index, links for the class
partial-page list, a returned-slot free-list head, a lazy `next_uninit` bump
cursor, and `usable_end`.  `usable_end` is
`floor_to_multiple(A::page_size, slot_size)`; any tail after it is never handed
out as a slab slot.

The per-page counter remains the live-byte count for both modes.  Slab
allocation increments it by the slot size, whole-slot free decrements it by the
slot size, and an empty slab page is returned directly to the backing
`page_allocator`.

## Allocation

### Single allocation

```cpp
segment allocate(size_type min_bytes) noexcept;
segment allocate(size_type min_bytes, chain_allocation_policy) noexcept;

allocation_attempt try_allocate(
    size_type min_bytes,
    chain_allocation_policy = default_routing_policy) noexcept;
```

When slabs are enabled and `min_bytes <= debug_slab_max_slot_bytes()`:

1. pick the smallest class whose slot size is at least
   `max(min_bytes, min_hole_size)`;
2. first reuse a bounded small free-tree hole only if the best-fit hole is no
   larger than the next class (and never larger than the slab maximum);
3. with `chain_allocator_sub_min_bin_policy`, try a matching binned
   sub-`min_hole_size` hole for tiny requests;
4. otherwise allocate from an existing partial slab page; and
5. if needed, attempt one backing page, mark it as a slab page, and lazily
   carve one slot.

If all five sources miss, `slab_only` returns typed exhaustion. Under
`prefer_slab_then_extent`, the request continues through the large/free-hole
path. This second route is permitted to return a much larger at-least extent;
the result's `source == extent` and the routing snapshot make that choice
observable.

Never-initialized slots are not pre-written.  A fresh slab page starts with an
empty returned-slot list and a `next_uninit` cursor so sparse huge-page
configurations do not touch an entire backing page for one tiny allocation.

Requests above the slab maximum, and all requests when slabs are disabled, use
the large path:

1. search the size-keyed free-hole tree for the best fit;
2. if found, return the entire hole;
3. for a sub-`min_hole_size` request with `chain_allocator_sub_min_bin_policy`,
   try the page-local sub-min bin; and
4. otherwise allocate fresh page-rounded storage from the backing
   `page_allocator`.

`try_allocate` returns `{nullptr, 0}`, `exhausted`, and source `none` if every
route allowed by the selected policy fails. The hard `allocate` overloads call
that same implementation and trap only after its typed exhaustion result.
Requests above the slab-class maximum are not slab-compatible, so
`slab_only` rejects them rather than silently changing route.

### Scatter allocation

```cpp
size_t allocate(size_type& bytes, segment* out, size_t max_segs) noexcept;
size_t allocate(size_type& bytes, segment* out, size_t max_segs,
                chain_allocation_policy) noexcept;

scatter_allocation_attempt try_allocate_scatter(
    size_type& bytes, segment* out, size_t max_segs,
    chain_allocation_policy = default_routing_policy) noexcept;
```

Scatter allocation is the soft-failure API. `bytes` is the unfulfilled
remainder on return and the compatibility overload returns the number of
segments written. The typed form additionally reports `success` only when the
remainder reaches zero and reports the supplying route. A partial large-route
transfer is retained in `out` and reports `exhausted` with a nonzero segment
count.

For an originally-small request in a slab-enabled configuration, scatter makes
one non-trapping slab attempt: bounded free-tree reuse, an enabled sub-min-bin
reuse, an existing partial slab page, or one backing-page allocation.
`slab_only` writes no segment and leaves both `bytes` and `out` unchanged if
that attempt fails. `prefer_slab_then_extent` instead continues into the same
large/free-hole loop used for larger scatter work.

Large scatter remains large-span oriented.  It uses free holes and fresh
page-rounded spans and does not explode one large request into many slab slots.
With the opt-in sub-min bin enabled, a final tiny remainder may reuse a binned
sub-min hole before the fresh page-rounded path.

## Deallocation

```cpp
void deallocate(byte* data, size_type len) noexcept;
```

`data..data+len` must be a live caller-owned subrange.  Debug builds validate
that it does not double-free, overlap an already returned range, or cross a
slab slot illegally.

### Whole-slot slab free

The fast slab deallocation path applies when:

```text
page kind is slab_page
pointer is exactly at a slot boundary
len == class slot size
```

The allocator records the debug deallocation, writes the returned-slot link,
poisons the freed payload under ASan, relinks the page if it was previously
full, and returns the backing page directly to `page_allocator` when the last
live slot is freed.

### Promote-on-partial-free

Any legal slab-slot trim that is not an exact whole-slot free promotes the
entire backing page to the large/free-hole representation:

1. unlink the page from its class partial-page list;
2. insert already-returned slab slots as ordinary free-tree holes;
3. insert the never-initialized `[next_uninit, usable_end)` tail when large
   enough;
4. insert the page tail after `usable_end` when large enough;
5. mark the page as `large_page`; and
6. complete the requested subrange free through the large path without double
   recording debug state.

Existing live slot owners keep their pointers.  Later deallocations from that
page use the large/free-hole path.  There is no demotion back to slab mode.

### Large/free-hole free

Large deallocation decrements page counters, coalesces with address-adjacent
holes, inserts any hole at least `min_hole_size`, and reclaims any page whose
counter reaches zero.  By default, sub-`min_hole_size` fragments are recovered
when their containing page becomes fully free; the opt-in sub-min bin can reuse
the representable subset earlier.

Each fully reclaimed contiguous page extent is returned to the backing
`page_allocator` as one run. Its configured advice policy is authoritative:
immediate advice preserves legacy behavior, deferred advice can coalesce
adjacent extents in its planned quarantine before one maintenance flush, and
skip advice republishes without a kernel reclaim syscall. The chain allocator
does not own a second advice queue or allocate batching metadata.

### `min_hole_size` and sub-min holes

The large/free-hole path stores `free_node` intrusively in every represented
hole, so `min_hole_size = sizeof(free_node)` is the representation floor: 24 B
with a 32-bit `size_type`, 48 B with a 64-bit `size_type`.  A freed subrange
smaller than that cannot be inserted into the free-hole trees.  If it is not
adjacent to a represented hole and its page still contains live bytes, it stays
as dead space inside that live large page until the whole page is reclaimed.

This is intentional.  Tracking every tiny byte range in the LLRB free-hole
trees would increase tree pressure and lookup/update cost for holes that are
usually too small to be useful on the large path.  The trade-off is visible via
`debug_memory_stats_snapshot().sub_min_hole_waste_estimate`, which estimates
large-page free bytes that are not represented by the free-hole trees.  Slab
slots are unaffected: small-object allocation normally uses size-class slabs,
and slab free-list links live in whole slots.  The sub-min failure mode is
specific to direct large/free-hole-path trims and other allocator-level
subrange frees.

The optional `chain_allocator_sub_min_bin_policy` partially mitigates this
without changing the default.  When enabled, a record-aligned hole with
`sub_min_bin_record_bytes <= size < min_hole_size` can store a smaller in-band
`sub_min_bin_record` and be linked into a page-local, size-classed small-bin
list.  Later small allocations that miss bounded represented free-hole reuse
can reuse a best-fit record from that bin before taking an existing/new slab
page or fresh large page.  Holes smaller than `sub_min_bin_record_bytes` and
holes whose start offset is not aligned for the record remain unrecyclable
until whole-page reclaim, so the policy is a mitigation rather than a complete
replacement for the `min_hole_size` floor.  ASan unpoisons only the in-band
record bytes while the rest of the freed hole remains poisoned.

## Debug, ASan, and test visibility

`OGI_CHAIN_ALLOCATOR_DEBUG` records live intervals with requested-byte and
slack estimates.  Slab allocations are recorded as live intervals of the slot
size with requested size equal to the caller's `min_bytes`.  Partial frees split
or shrink those intervals and subtract only the slack attributable to the freed
range.

Debug interval capacity defaults to:

```text
max(num_pages * OGI_CHAIN_ALLOCATOR_DEBUG_INTERVALS_PER_PAGE,
    OGI_CHAIN_ALLOCATOR_DEBUG_MIN_INTERVALS)
```

with defaults of 8 intervals per page and 4096 minimum intervals.  Override
knobs:

```text
OGI_CHAIN_ALLOCATOR_DEBUG_INTERVALS_PER_PAGE
OGI_CHAIN_ALLOCATOR_DEBUG_MIN_INTERVALS
OGI_CHAIN_ALLOCATOR_DEBUG_INTERVAL_CAPACITY
```

Capacity exhaustion is a debug trap with a diagnostic.

Public/test accessors include the scalar compatibility helpers and the
aggregate memory snapshot:

```cpp
struct debug_memory_stats {
    size_t current_live_requested_bytes;
    size_t current_live_actual_bytes;
    size_t current_live_slack_estimate;
    size_t total_requested_bytes;
    size_t total_actual_bytes;
    size_t total_trimmed_bytes;

    size_t active_slab_pages;
    size_t promoted_slab_pages;
    size_t large_page_count;
    size_t backing_live_page_count;
    size_t backing_live_page_bytes;
    size_t free_hole_count;
    size_t free_hole_bytes;
    size_t largest_free_hole_bytes;
    size_t sub_min_hole_waste_estimate;
    size_t reclaimed_sub_min_bytes;
    size_t unrecyclable_sub_min_hole_bytes;
    size_t reclaimed_page_count;
};

debug_memory_stats_snapshot()

debug_slab_enabled()
debug_slab_slot_alignment()
debug_slab_min_slot_bytes()
debug_slab_class_count()
debug_slab_class_size(i)
debug_slab_class_index_for(bytes)
debug_slab_max_slot_bytes()
debug_sub_min_bin_enabled()
debug_sub_min_bin_record_bytes()
debug_active_slab_pages()
debug_promoted_slab_pages()
debug_large_page_count()
debug_free_hole_count()
debug_reclaimed_page_count()
debug_current_live_actual_bytes()
debug_current_live_requested_bytes()
debug_total_requested_bytes()
debug_total_actual_bytes()
debug_total_trimmed_bytes()
debug_current_live_slack_estimate()
debug_interval_capacity_limit()
debug_validate_state()
```

Route selection is observable without walking allocator metadata:

```cpp
struct routing_statistics {
    size_t slab_only_requests;
    size_t prefer_slab_then_extent_requests;
    size_t slab_route_successes;
    size_t extent_route_successes;
    size_t slab_to_extent_fallback_successes;
    size_t slab_only_exhaustions;
    size_t prefer_slab_then_extent_exhaustions;
};

routing_statistics routing_statistics_snapshot() const noexcept;
```

These always-present counters saturate rather than wrap. They count public
allocation calls, not individual segments; an incomplete scatter request can
therefore increment both an extent-route success (some ownership transferred)
and the selected policy's exhaustion counter. Like allocator mutation itself,
the snapshot is not internally synchronized and requires external
serialization against writers.

Both snapshots are point-in-time records. They allocate no memory, call no
user code, and follow the allocator's normal external-synchronization rule.

Memory-stat field meanings:

- `current_live_actual_bytes` is the byte count currently owned by live
  allocator clients.  For slab allocations this is the class slot size; for the
  large path it is the live, not-yet-returned portion of large extents.  This
  field is available even without debug interval accounting.
- `current_live_requested_bytes` and `current_live_slack_estimate` require
  `OGI_CHAIN_ALLOCATOR_DEBUG`; non-debug builds return zero.  Slack is the
  debug interval estimate of actual live bytes minus caller-requested live
  bytes.
- `total_requested_bytes`, `total_actual_bytes`, and `total_trimmed_bytes` are
  cumulative debug interval totals and are zero when `OGI_CHAIN_ALLOCATOR_DEBUG`
  is disabled.  Snapshot calls never reset these totals.
- `active_slab_pages` is the number of backing pages currently retained as slab
  pages.  `large_page_count` is the number currently retained on the
  large/free-hole path.  `promoted_slab_pages` is cumulative: slab pages legally
  promoted after partial-slot returns.
- `backing_live_page_count` is `active_slab_pages + large_page_count`.
  `backing_live_page_bytes` is that count multiplied by `A::page_size`; it is a
  retained backing-page footprint, not an OS RSS measurement.  It can be much
  larger than `current_live_actual_bytes` when one live slab slot keeps a page
  active.
- `free_hole_count`, `free_hole_bytes`, and `largest_free_hole_bytes` describe
  represented holes in the large/free-hole trees.
- `sub_min_hole_waste_estimate` is computed for live large pages as
  `sum(page_size - live_counter) - free_hole_bytes`.  It estimates bytes free
  inside retained large pages that are too small or otherwise not represented
  by the free-hole trees.  It excludes slab slot slack and pages already
  reclaimed to the backing `page_allocator`.
- `reclaimed_sub_min_bytes` is cumulative bytes served from the opt-in sub-min
  bin.  It remains zero when `chain_allocator_no_sub_min_bin_policy` is used.
- `unrecyclable_sub_min_hole_bytes` estimates the portion of
  `sub_min_hole_waste_estimate` that is not currently in the opt-in bin.  With
  the bin disabled, all sub-min waste is unrecyclable; with the bin enabled,
  holes below `sub_min_bin_record_bytes` and record-unaligned sub-min holes
  still accumulate here.
- `reclaimed_page_count` is cumulative pages returned from `chain_allocator` to
  the backing `page_allocator`, including fully empty slab pages and reclaimed
  large pages.

ASan integration unpoisons allocated slots before returning them, poisons freed
slot payloads after writing the free-list link, keeps never-initialized slots
poisoned, and delegates whole-page poisoning to `page_allocator` when a page is
returned.

## Thread safety and lifetime

`chain_allocator` is not internally synchronized.  Use one mutating owner per
allocator instance or external serialization.  The mapped region and
`page_allocator` metadata must outlive the `page_allocator`; the
`page_allocator` and chain metadata must outlive the `chain_allocator`; and the
`chain_allocator` must outlive every object that owns storage from it.

## Complexity

| Operation | Time |
|-----------|------|
| Slab allocate/free on a partial page | O(1) |
| Bounded small free-hole reuse | O(log H) where H = free holes |
| Opt-in sub-min-bin allocate/free | O(P + B) scan in the current page-local size-classed implementation, where P = backing pages and B = bin records |
| Large allocate/deallocate | O(log H) |
| Promotion | O(F log H) for returned/free tail holes on that page |
| Page reclamation | O(log H) per affected page |
| Scatter allocate | O(k log H), with one O(1)/O(log H) slab attempt for a small request |

## Concept

The `ChainAllocator` concept captures the public interface, independent of the
slab policy:

```cpp
template <class A>
concept ChainAllocator = requires(A& a, typename A::size_type n,
                                  byte* p, typename A::size_type len) {
    typename A::size_type;
    typename A::segment;
    { a.allocate(n) } -> SameAs<typename A::segment>;
    { a.deallocate(p, len) };
};
```

`chain_allocator<page_allocator<Bits, PageShift>>` and explicit slab/sub-min
policy variants satisfy this concept.
