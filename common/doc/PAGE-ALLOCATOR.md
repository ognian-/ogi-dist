# Page Allocator

`ogi::page_allocator<Bits, PageShift>` is a planning-first bitmap allocator
that manages pages within a region using a flat bitmap with stale-tolerant
acceleration hints. Ground truth lives in an L0 bitmap protected by CAS;
three hint levels (L1/L2/L3) accelerate search but are never trusted. Page
allocation stays lock-free. Deallocation is either immediate, serialized into
a bounded deferred-advice quarantine, or explicitly configured to skip kernel
advice.

This allocator follows the project-wide extent-lending contract in
[ALLOCATORS.md](ALLOCATORS.md).  Contiguous page allocation is exact; scatter
allocation may make partial progress; byte/object helpers return at-least,
page-rounded spans.

## Template Parameters

| Parameter | Meaning | Example |
|-----------|---------|---------|
| `Bits` | Address space width (same convention as `span<Bits>`) | 40 (1 TiB) |
| `PageShift` | log₂ of page size in bytes | 21 (2 MiB pages) |

Derived constants:

```
num_pages = 2^(Bits - PageShift)
page_t   = smallest unsigned integer that can address all pages + nil
```

Static assertions enforce `Bits > PageShift`, at least 64 pages, and
`nil_page` fits in `page_t`.

## Public Interface

```cpp
using page_t = /* uint8_t | uint16_t | uint32_t | uint64_t */;
static constexpr page_t nil_page;               // allocation failure sentinel
static constexpr magic::size_t page_size;        // 1 << PageShift
static constexpr magic::size_t metadata_size;    // bytes needed for metadata

enum class page_advice_policy { immediate, deferred, skip };
struct page_advice_run { size_t start; size_t count; };
struct page_advice_options;
struct page_advice_snapshot;

constexpr expected<resource_requirements, resource_errc>
page_advice_requirements(page_advice_policy,
                         size_t quarantine_capacity = 0,
                         size_t flush_threshold_pages = 0) noexcept;

explicit page_allocator(char* metadata, byte* base = nullptr,
                        page_advice_options = {}) noexcept;
page_t  allocate(page_t count) noexcept;
bool    try_allocate_exact(page_t start, page_t count) noexcept;
bool    try_expand_right(page_t start, page_t owned_count,
                         page_t additional_count) noexcept;
void    deallocate(page_t start, page_t count) noexcept;
size_t  flush_deferred_advice() noexcept;
page_advice_policy advice_policy() const noexcept;
page_advice_snapshot advice_snapshot() const noexcept;

template <class Policy = capi::trap_policy>
result_t<int, Policy> incore(page_t start, page_t count, char* vec, ...) const noexcept;

template <class Policy = capi::trap_policy>
result_t<int, Policy> prefault(page_t start, page_t count, ...) noexcept;
```

The caller provides an 8-byte-aligned metadata buffer of at least
`metadata_size` bytes.  The optional `base` pointer is the start of the
mapped region backing the pages.  Both the metadata buffer and mapped region
are caller-owned and must outlive the `page_allocator`; the allocator is not
an RAII owner for either.  When `base` is non-null, the allocator issues
`madvise`/`mincore`/`mlock` calls via `<ogi/mman.hpp>` on the corresponding
virtual address ranges. When null (the default), the allocator manages page
indices only and all mman operations are skipped. Deferred advice requires a
non-null base and a caller-owned `page_advice_run` array. That array must
outlive the allocator and must not overlap the region or bitmap metadata.

`page_advice_requirements()` gives the exact bytes, alignment, object count,
and slot count for that optional array with checked arithmetic. Immediate and
skip policies require zero quarantine capacity and threshold and return an
empty requirement. Deferred policy requires both values to be nonzero. This
makes the reclaim batching budget part of the same up-front resource plan as
the pages and bitmap, rather than allowing a hidden growable run list.

## Memory Layout

All metadata lives in a single contiguous buffer:

```
Offset       Size              What
─────────────────────────────────────────────────────────
0            l0_words × 8      L0 bitmap: ground truth (atomic uint64)
l0_bytes     l1_entries × 1    L1 hints:  max free run per L0 word (uint8, 0–64)
l0+l1        l2_entries × 1    L2 hints:  max across 64 L1 groups (uint8)
l0+l1+l2     l3_entries × 1    L3 hints:  max across 64 L2 groups (uint8)
```

| Constant | Formula |
|----------|---------|
| `l0_words` | `num_pages / 64` |
| `l1_entries` | `l0_words` |
| `l2_entries` | `⌈l1_entries / 64⌉` |
| `l3_entries` | `⌈l2_entries / 64⌉` |

Example (Bits=40, PageShift=21 — 1 TiB region, 2 MiB pages):

| Level | Entries | Bytes |
|-------|---------|-------|
| L0 | 8,192 uint64 | 64 KiB |
| L1 | 8,192 uint8 | 8 KiB |
| L2 | 128 uint8 | 128 B |
| L3 | 2 uint8 | 2 B |
| **Total** | | **≈ 72 KiB** (3.4% of a 2 MiB page) |

## Design Principles

**Ground truth is L0 only.**  Every allocation is confirmed by a CAS on
an L0 word.  L1/L2/L3 are stale-tolerant hints updated lazily with relaxed
stores after L0 mutations.  A complete hint-assisted miss is followed by a
bounded scan that reads every L0 word without consulting the hierarchy.

**Stale hints are safe.**  A hint that says "free" when pages are taken is
caught by the L0 CAS.  A hint that says "full" when pages are free may skip
work during the fast pass, but the mandatory L0 fallback finds that capacity
before the allocator reports exhaustion.  Concurrent relaxed hint writers may
finish out of order; correctness therefore never depends on their maxima.

## Allocation

`allocate(page_t count)` allocates exactly `count` contiguous pages and returns
the starting page, or `nil_page` on failure.  Higher-level helpers such as
`alloc_bytes` and `alloc_typed` request whole pages internally but expose an
at-least span: the returned span may contain more bytes/objects than the caller
requested because it is rounded to page granularity.

### Case 1: count ≤ 64 (single L0 word)

1. Compute a per-thread starting word via stack-address hashing
   to reduce CAS contention.
2. Scan L3 → L2 → L1 top-down to find an L0 word whose hint
   indicates a free run ≥ count.  Groups with insufficient hints
   are skipped entirely.
3. In the candidate word, find a contiguous run of zeros using
   O(log n) bit erosion (AND with shifted copies).
4. CAS the word `(old → old | mask)`.
   - Success: update hints, return `word_index * 64 + bit_position`.
   - Failure: re-read word (updated by CAS), retry from step 3.
5. If the hinted pass finds no word, repeat the wrapped scan directly over L0,
   with no L1/L2/L3 skips.
6. Return `nil_page` only after the L0-only pass also misses.

### Case 2: count > 64 (multi-word)

1. Scan L0 words for a candidate range with enough contiguous
   free pages, accumulating tail-free bits from the first word,
   fully-free middle words, and head-free bits from the last word.
2. Two-phase CAS sweep:
   - CAS first word (partial): `old → old | high_mask`
   - CAS each middle word: `0 → 0xFFFF…FFFF`
   - CAS last word (partial): `old → old | low_mask`
3. If any CAS fails, rollback all prior CASes via `fetch_and(~mask)`
   and retry from a new candidate.
4. Update hints for all touched words.

The rollback makes multi-word allocation lock-free but not wait-free.
Contention on multi-word spans is rare because the region is large
relative to typical allocation sizes.

## Scatter Allocation

```cpp
struct page_run {
    page_t start;
    page_t count;
};

size_t allocate(size_t& count, page_run* out, size_t max_runs) noexcept;
```

Allocates up to `count` pages into a compressed scatter list of contiguous
runs.  Each run in `out` is a `{start, count}` pair.  Adjacent runs that
span L0 word boundaries are merged automatically.

On return, `count` holds the number of pages actually allocated (original
value minus unfulfilled remainder), and the return value is the number of
runs written to `out`.

**Algorithm:**

1. Start from the per-thread `zone_start()` hint (same as single allocation).
2. Scan L3 → L2 → L1 top-down, skipping groups whose hints indicate zero
   free pages.
3. For each candidate L0 word, find the first contiguous free run via
   `countr_zero`, claim it with a single CAS, and record it in `out`.
   If the new run is address-contiguous with the previous entry, extend
   that entry instead of adding a new one.
4. Stop when `remaining == 0` or when `max_runs` entries are full and the
   next run cannot be merged.
5. Wrap around to word 0 if the end of the bitmap is reached without
   satisfying the request.
6. If pages remain and the output-run limit did not stop admission, repeat the
   wrapped scan directly over L0.  Thus stale zero hints cannot cause false
   partial exhaustion.

**Properties:**

- **Lock-free:** one CAS per claimed run within an L0 word.
- **Partial success:** may allocate fewer pages than requested if the
  allocator is nearly full.  The caller checks the updated `count` on return;
  it contains pages actually allocated, not the unfulfilled remainder.
- **Run merging:** runs that happen to be contiguous across word boundaries
  are coalesced into a single `page_run` entry, minimizing fragmentation
  in the output.

## Exact placement and right extension

`try_allocate_exact(start, count)` attempts to claim the precise interval
`[start, start + count)`. `try_expand_right(start, owned_count,
additional_count)` leaves the caller's already-owned prefix untouched and
claims only the adjacent suffix. Both return `false` for zero, out-of-range,
or unavailable intervals rather than searching elsewhere.

An interval within one L0 word is one CAS. A cross-word interval claims exact
masks from left to right and rolls back only masks published by that attempt
if a later CAS loses to another allocator. The rollback cannot clear another
allocator's claim: tentative bits are unavailable to every other successful
claim until this operation either succeeds or removes them. Hints are repaired
after success or rollback and retain their stale-tolerant role.

The right-extension API does not encode owner identity. The caller must own
the complete prefix for the duration of the attempt, just as it must own a
range passed to `deallocate`. On failure the prefix remains claimed and every
suffix bit successfully claimed by this attempt is restored. With a non-null
base, newly claimed bytes are unpoisoned only after the full claim succeeds.

These controls provide mechanism, not placement policy. A caller that wants a
growth corridor must plan and reserve coordinates itself. The separate CDRA
experiment evaluates whether explicit tree topology and a growth-aware policy
add value beyond this bitmap mechanism.

## Deallocation

Every policy first poisons the old owner's bytes while every L0 bit is still
claimed. The default `immediate` policy then calls `MADV_FREE` for the complete
run and only afterward release-publishes its L0 bits. This preserves the
historical behavior and has no advice lock.

The `deferred` policy inserts the run into its fixed caller-backed quarantine.
Address-adjacent runs coalesce. Quarantined pages remain claimed and are
therefore unavailable to allocation. Reaching `flush_threshold_pages` advises
all recorded runs and then publishes each run. If a non-coalescing insertion
arrives when all run records are occupied, the allocator performs the same
ordered flush before admitting the new run and records a pressure flush.
`flush_deferred_advice()` explicitly flushes any residual batch and returns the
number of pages published. The allocator does not hide a final flush in its
destructor; the caller chooses the maintenance/shutdown point.

The `skip` policy performs no advice and release-publishes immediately after
poisoning. It is appropriate when reclaim latency is more important than
returning physical pages to the kernel. `advice_snapshot()` reports the policy,
configured/run/page capacity use and high-water marks, ordinary and pressure
flushes, advice calls/pages, and skipped pages.

For every publishing path, L0 uses release `fetch_and`/stores and hints are
repaired afterward. Clearing disjoint bits is commutative, so the immediate and
skip bitmap-publication portions need no CAS loop. Deferred insertion and flush
are serialized by the allocator's advice lock, which is held across advice and
publication; allocation never takes that lock.

The caller must exclusively own the complete range. A duplicate or overlapping
deallocation after publication is a contract violation: another caller may
already own those pages, and advising them again would target that new owner.

The `MADV_FREE` advisory tells the kernel the old contents are no longer
needed. It completes before any allocation bit becomes free, including a
deferred pressure flush. A successful allocator CAS uses acquire semantics and
reads the release-published L0 state; after that ownership transfer, the old
deallocator performs no operation on the page bytes. The advice call uses
`ignore_policy`—failure does not prevent the subsequent release because
retaining old physical contents is safe.

## incore

```cpp
pa.incore(start, count, vec);
```

Thin wrapper over `mincore(2)`.  Queries the kernel for residency status
of the pages in the range `[start, start+count)`.  The `vec` buffer
receives one byte per **system page** in the range; each byte has
`MINCORE_INCORE` set if the page is resident.  The caller must provide
a buffer of at least `(count * page_size) / getpagesize()` bytes.

Requires `base` to be non-null (asserts).

## prefault

```cpp
pa.prefault(start, count);
```

Forces the pages in `[start, start+count)` into physical memory by
calling `mlock(2)` followed by `munlock(2)`.  The `mlock` causes the
kernel to fault in every page; the immediate `munlock` releases the
wired constraint so the pages can be reclaimed under pressure later,
but they remain resident in the working set.

The `Policy` template controls error handling for the `mlock` call.
The `munlock` uses `ignore_policy`.

Requires `base` to be non-null (asserts).

## Hint Update

After any L0 mutation:

1. Recompute L1 for the touched word: load the L0 word and compute
   the maximum contiguous zero-bit run (iterative bit erosion).
2. Recompute L2 for the containing group: scan 64 L1 entries, take
   the maximum.  (One cache line of uint8 reads.)
3. Recompute L3 for the containing group: scan up to 64 L2 entries.

All hint stores use `memory_order::relaxed`.  Two updaters may publish maxima
out of order.  Such an update is allowed to introduce either kind of stale
hint because the hierarchy is never authoritative: false positives end at an
L0 CAS and false negatives end at the unhinted L0 fallback.

## Bit Helpers

| Helper | Purpose | Complexity |
|--------|---------|------------|
| `find_run(word, n)` | First position of n contiguous zeros in a uint64 | O(log n) |
| `max_run(word)` | Maximum contiguous zeros in a uint64 (L1 value) | O(max_run) ≤ 64 |
| `make_mask(start, n)` | Bitmask of n bits at position start | O(1) |
| `tail_free(word)` | Contiguous zeros at MSB end (countl_zero) | O(1) |
| `head_free(word)` | Contiguous zeros at LSB end (countr_zero) | O(1) |

## Memory Ordering

| Operation | Ordering | Rationale |
|-----------|----------|-----------|
| L0 load (scan) | acquire | See deallocations from other threads |
| L0 CAS (allocate) | acq_rel / acquire | Linearization point |
| L0 fetch_and/store (deallocate or rollback) | release | Publishes reuse only after all old-owner page operations; rollback consistently republishes tentative words |
| L1/L2/L3 load (hint scan) | relaxed | Acceleration only; an unhinted L0 pass follows a miss |
| L1/L2/L3 store (hint update) | relaxed | Out-of-order maxima are allowed because they are non-authoritative |

## Safety

| Scenario | What happens | Consequence |
|----------|-------------|-------------|
| Hint says "free" but L0 is taken | CAS fails, retry next candidate | Correct, just slower |
| Hint says "full" but L0 has free | Fast pass skips this region; L0 fallback scans it | Capacity cannot remain hidden |
| Concurrent alloc + dealloc on same word | One CAS wins, loser retries | Linearizable |
| Multi-word CAS failure | Release rollback of only exclusively claimed words, followed by best-effort hint repair | Safe, returns to prior state |
| Concurrent reuse of an advised page | Advice completes while bits remain allocated; release/acquire then transfers ownership | No old-owner advice can target new-owner data |
| Deferred run array reaches capacity | Existing runs are advised and published before the incoming run is stored | Bounded storage; no record overwrite or early reuse |
| Deferred pages remain below threshold | Bits stay claimed until explicit, threshold, or pressure flush | Bounded observable quarantine, not false free capacity |
| Advice policy is `skip` | Poison, count skipped pages, then release-publish without `madvise` | Immediate reuse with an explicit no-reclaim policy |
| base is null | madvise/incore/prefault skipped or assert | Allocator works as index-only manager |

**Lock-free allocation:** at least one thread always succeeds its allocation
CAS. **Immediate/skip bitmap publication:** each release fetch-and/store
finishes; immediate backed deallocation also includes the advice syscall.
**Deferred deallocation:** bounded and serialized, so it is intentionally not
claimed lock-free or wait-free.

## Complexity

| Operation | Expected |
|-----------|----------|
| allocate (count ≤ 64) | Fast path O(log₆₄ N + k); worst-case miss includes O(N/64) authoritative L0 fallback |
| allocate (count > 64) | O(count/64 + retries) |
| scatter allocate | Fast path O(count/64 + retries); a hinted miss may add O(N/64) L0 fallback |
| deallocate (`immediate`) | O(count/64) + one madvise syscall if base set |
| deallocate (`deferred`) | O(quarantine runs + count/64 when a flush publishes); adjacent runs coalesce; at most the configured records are scanned/advised |
| deallocate (`skip`) | O(count/64), no advice syscall |
| flush_deferred_advice | O(quarantine runs + quarantined pages/64), with one advice call per coalesced run |
| incore | mincore syscall |
| prefault | mlock + munlock syscalls |

The hint levels give O(log₆₄ N) = O(3) levels to drill through before
touching L0 words.

## Constants

| Constant | Bits=16,PS=6 | Bits=20,PS=6 | Bits=40,PS=21 |
|----------|-------------|-------------|---------------|
| page_size | 64 B | 64 B | 2 MiB |
| num_pages | 1,024 | 16,384 | 524,288 |
| l0_words | 16 | 256 | 8,192 |
| l0_bytes | 128 | 2,048 | 65,536 |
| l1_entries | 16 | 256 | 8,192 |
| l2_entries | 1 | 4 | 128 |
| l3_entries | 1 | 1 | 2 |
| metadata_size | 146 | 2,309 | 73,858 |
| page_t | uint16_t | uint16_t | uint32_t |

Note: `incore` and `prefault` require `page_size` ≥ the system page size
(typically 4096) and page-aligned addresses to function correctly.
