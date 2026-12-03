# Allocator Contracts

Ogi allocators use **extent lending with caller-mediated trim/scatter**.  An
allocator may return an extent larger than the requested minimum.  The caller
owns the actual returned interval and must either use the surplus as capacity,
return non-overlapping subranges explicitly, or keep it reserved until the
owning object is destroyed or reallocates.

Allocators do not automatically split an oversized allocation into a live prefix
and a free suffix.  Trimming is caller-mediated: if a container wants to give
back unused tail space, it calls the allocator's deallocation API for that exact
subrange.

## Allocation modes

| Allocator/API | Contract |
|---------------|----------|
| `page_allocator::allocate(page_t count)` | Exact contiguous page run.  Returns `nil_page` on failure. |
| `page_allocator::try_allocate_exact(start, count)` | Claims one specified free page run; returns false without searching elsewhere. |
| `page_allocator::try_expand_right(start, owned, additional)` | Claims only the adjacent suffix of a caller-owned run; preserves the prefix on failure. |
| `page_allocator::allocate(size_t& count, page_run* out, size_t max_runs)` | Scatter page allocation.  On return, `count` is pages actually allocated; the return value is runs written. |
| `page_allocator::alloc_bytes` / `alloc_typed` | At-least byte/object span rounded up to whole pages. |
| `chain_allocator::try_allocate(min_bytes, route)` / hard `allocate` wrapper | Typed at-least byte allocation. `slab_only` rejects when the bounded small-object route cannot serve the request; default `prefer_slab_then_extent` may fall back to an unrestricted coalesced large hole or fresh page span. The result exposes the logical route. Hard overloads trap only after the same route reports exhaustion. |
| `chain_allocator::try_allocate_scatter(bytes, out, max, route)` / count-returning compatibility overload | Typed scatter byte allocation. On return, `bytes` is the unfulfilled remainder. Small `slab_only` requests preserve it on a slab miss; `prefer_slab_then_extent` may continue through large holes/pages. Partial progress is retained and reported as typed exhaustion. |
| `bump_allocator` | Monotone allocation from a supplied region; storage is reclaimed only by reset/destruction of the region owner. Typed-array byte multiplication and remaining-capacity arithmetic are checked, returning null without advancing the cursor on failure. |
| `frame_domain` | Finite caller-backed coroutine-frame classes, atomic reservations, typed exhaustion, and explicit oversize policy. |
| `recycling_pool` / `frame_page_alloc` | Non-owning compatibility views over an explicit `frame_domain_ref`; no singleton or backing acquisition. |

## Ownership and trimming

A successful allocation transfers ownership of the allocator-reported extent,
not merely the originally requested minimum.  The caller may subdivide that
extent internally, but any returned ranges must be:

1. inside a live extent owned by the caller;
2. non-overlapping with still-live subranges; and
3. passed back with the allocator's actual pointer/page and length units.

This is why containers such as `small_vector` may absorb an authorized
surplus as capacity.  With `chain_allocator`, small surplus is now bounded by
the selected slab size class rather than by the backing page size: a small
request receives a class-sized slot, while larger requests still receive a
whole free hole or a fresh page-rounded span.

A caller with bounded private metadata may instead immediately return the
part it cannot represent.  For example, `chain<T>` keeps block-local offsets
and piece counts compact; when an at-least allocator such as
`chain_allocator` lends a class-sized slot, page-rounded span, or large free
hole beyond the chain's aligned block cap, `chain<T>` admits only the
representable prefix and returns the oversized suffix with `deallocate()`.
That suffix is allocator-owned again and is not recorded as chain capacity.
Later, `chain<T>::trim()` can similarly return exact watermark gaps, but the
allocator will not infer any trim from the initial request size.

Fallible single/scatter APIs are the soft-failure path. They report typed
status and actual slab/extent source; scatter additionally reports partial
progress through its output array and updated remainder. Callers must inspect
the result rather than assuming all requested storage was obtained. In a
slab-enabled `chain_allocator`, a `slab_only` request either receives one
class-sized slot or reports no progress. The default
`prefer_slab_then_extent` route is allowed to consume a larger reusable extent
after that same slab attempt misses.

## `chain_allocator` small-object compatibility

`chain_allocator` has two internal allocation modes selected through an
explicit per-request policy:

- **Slab mode** for requests up to the largest configured size class.  Slots
  are carved lazily from backing pages and returned with `segment.count` equal
  to the class size.  With the opt-in sub-min bin enabled, a tiny request may
  reuse a binned sub-`min_hole_size` large-page hole after bounded free-tree
  reuse and before taking an existing/new slab slot.
- **Large/free-hole mode** for larger requests and promoted pages.  Free holes
  are tracked in intrusive LLRB trees and fresh backing storage is rounded to
  whole pages.

The extent-lending contract is unchanged. A slab slot is still an at-least extent;
the caller owns the full slot and may deallocate the whole slot or legal
subranges.  If a caller trims a slab slot by returning a prefix, suffix, or
middle range instead of the exact whole slot, `chain_allocator` promotes that
backing page to the large/free-hole representation and completes the trim
there.  Existing live slot owners keep their pointers.

### `min_hole_size` and tiny large-path holes

On the large/free-hole path, `chain_allocator::min_hole_size` is
`sizeof(free_node)`.  `free_node` is six `size_type` fields, so the concrete
floor is 24 bytes with a 32-bit `size_type` (the default
`page_allocator<32, 14>` case) and 48 bytes with a 64-bit `size_type`.  Freed
subranges below that floor cannot host the intrusive free-tree node.  Unless
they coalesce with an adjacent represented hole or their whole backing page is
reclaimed, they remain dead inside a live large page.

This is an intentional policy trade-off: the allocator avoids making the
O(log H) free-hole trees track every tiny byte range, at the cost of not
reusing the smallest large-path holes immediately.  Observe the effect with
`debug_memory_stats_snapshot().sub_min_hole_waste_estimate`, which estimates
large-page free bytes that are not represented by the free-hole trees.  Slab
slot bookkeeping is unaffected; default small-object allocation is still handled
by slab size classes, and the sub-min failure mode is specific to the
large/free-hole path.

`chain_allocator_sub_min_bin_policy` is an opt-in partial mitigation.  It
stores a smaller in-band `sub_min_bin_record` in record-aligned holes whose
size is at least `sub_min_bin_record_bytes` but still below `min_hole_size`,
links them into page-local size classes, and can later reuse those holes for
tiny requests.  Holes below the record floor and record-unaligned sub-min holes
remain unrecyclable until whole-page reclaim; the diagnostic fields
`reclaimed_sub_min_bytes` and `unrecyclable_sub_min_hole_bytes` make that
boundary visible.  The default `chain_allocator_no_sub_min_bin_policy` keeps
the old behavior.

## Measuring memory overhead

Use three different byte notions when comparing container overhead:

1. **Payload live bytes** — a workload-local denominator such as
   `container.size() * sizeof(value_type)`.  It is useful for ratios, but it is
   not always the full logical user-data size for every container.
2. **Allocator-client live actual bytes** — bytes currently owned by live
   allocator clients.  For `chain_allocator`, this is
   `debug_memory_stats_snapshot().current_live_actual_bytes`: slab slot sizes
   and live large-extent bytes after explicit trims.  It does not count
   represented free holes as client-owned payload.
3. **Retained backing-page footprint** — backing pages the allocator still
   holds.  For `chain_allocator`, this is
   `debug_memory_stats_snapshot().backing_live_page_bytes`, equal to retained
   slab plus large pages times the backing page size.  This can exceed live
   actual bytes substantially when a few small objects keep slab pages alive or
   when large pages contain represented/unrepresented free space.

`chain<T>::debug_storage_stats_snapshot()` complements allocator stats with
container-local structure: largest actual accepted block, committed/reserved
block bytes, live pieces/rope nodes, known reachable metadata slots, raw
`node_wm_bytes`, and returned interval bytes.  The allocator snapshot adds
free-hole bytes, largest free hole, sub-`min_hole_size` waste estimate,
sub-min-bin reuse/unrecyclable counters, and page reclamation count.
`chain<T>::debug_treap_stats_snapshot()` reports
on-demand position-tree rebuild and tail-flush counters when
`OGI_CONTAINER_OBSERVABILITY` is enabled.

The manual target `ogi_common_bench_alloc_observability` prints row-oriented
examples with both `live_actual / payload_live` and
`allocator_footprint_bytes / payload_live` ratios.  Treat those ratios as
measurement aids, not algorithmic guarantees.

## Container pointer and iterator stability

This table is the canonical public summary for Ogi containers.  Pointer
stability is a `chain`-specific guarantee and is inherited only by containers
that deliberately store user bytes in a `chain`; contiguous and hash-table
containers keep their normal reallocation/rehash invalidation modes.

| Container | Element-pointer stability | Iterator/reference stability |
|-----------|---------------------------|------------------------------|
| [`chain<T>`](CHAIN.md#pointer-stability-contract) | `stable_ptr()` remains valid until that element is erased, `linearize()` is called, or the chain is destroyed.  Insert/erase of other elements, `reserve()`, `trim()`, `consolidate()`, `repack_now()`, and automatic repack preserve existing element pointers. | Iterators to erased elements are invalidated.  `consolidate()`, `repack_now()` / automatic repack, and `linearize()` invalidate iterators; same-piece edits can leave saved iterator offsets stale even when element pointers remain valid. |
| [`small_vector<T, N, Alloc>`](SMALL-VECTOR.md#invalidation-and-concurrency) | Contiguous storage. Append/resize within capacity preserves the existing prefix; growth invalidates all pointers and references; insert/erase shifts the suffix even without growth; `clear()` destroys all live elements. Ordinary self-aliased mutation traps before change; intentional copies use named index operations. | Iterators are raw pointers into the contiguous storage and follow the same rules as element pointers/references. |
| [`flat_map`](FLAT_MAP.md#pointer--iterator-stability) / `flat_set` | Backed by `small_vector<entry_t, 0, Alloc>`.  Lookup-only operations are stable; insert/`try_emplace` shifts the insertion position and following entries and growth may invalidate all; erase invalidates the erased and following entries; `clear()` and whole-map assignment invalidate all. | Iterators are `small_vector` iterators over sorted contiguous storage and follow the same invalidation rules. |
| [`hash_map`](HASH_MAP.md#pointer--iterator-stability) / `hash_set` | Existing slots survive lookup and insert/`try_emplace` that does not rehash.  Rehash, reserve growth, `clear()`, and destruction invalidate all; erase invalidates the erased slot. | Same slot rules for iterators/references; iteration order is unordered and unrelated to insertion order. |
| [`fenwick`](FENWICK.md#pointer--iterator-stability) | No public element-pointer or element-reference API.  Internal segment regrowth can move storage. | No public iterators. |
| [`sparse_matrix`](SPARSE-MATRIX.md#pointer--iterator-stability) | The current source stores `row_ptr`, `col_idx`, and `values` in `small_vector` arrays; pointers/references into those arrays follow `small_vector` rules.  `linearize()` is a no-op. | Iterators/references obtained from the exposed const CSR arrays follow `small_vector` rules; moving or destroying the matrix invalidates references to its array subobjects. |
| [`u8text`](U8_TEXT.md#pointer--iterator-stability) | No public code-point pointer API.  The UTF-8 byte storage is `chain<uint8_t>`, so appends preserve existing byte addresses; erasing/clearing/destroying invalidates the erased bytes or all content. | Code-point iterators wrap chain byte iterators: append preserves existing iterators, erase/pop invalidates erased code points, and `clear()` invalidates all; the chain iterator caveats still apply. |

## Thread safety

| Component | Thread-safety contract |
|-----------|------------------------|
| `page_allocator` | Lock-free allocation. Immediate/skip bitmap publication has no CAS loop; deferred advice is serialized in its fixed caller-backed quarantine and is not claimed lock-free/wait-free. |
| `chain_allocator` | Not internally synchronized.  Use one mutating owner or external serialization. |
| `chain<T>` | No concurrent mutation.  External synchronization is required for mutation concurrent with any access. |
| `small_vector` | No concurrent mutation. |
| `flat_map` | No concurrent mutation; reads require no concurrent writer. |
| `frame_domain` | Thread-safe per-class free lists; footer-based cross-thread deallocation and atomic whole-class reservation are supported. |
| `recycling_pool` / `frame_page_alloc` | Same thread-safety as the explicit `frame_domain_ref` they view. |
| `bump_allocator` | Not thread-safe unless externally serialized. |

## Lifetime coupling

Allocator storage is explicit and non-owning unless a type says otherwise.
The mapped region, bitmap metadata, and any deferred-advice run array must
outlive the `page_allocator` that indexes them. A `page_allocator` must outlive
any `chain_allocator` layered on it and the chain metadata buffer must outlive
that `chain_allocator`. A
`chain_allocator` must outlive every container or service using its returned
storage. A `frame_domain`'s borrowed root must outlive every frame and
reservation record attributed to it; each owning `frame_reservation` token must
outlive promises carrying its stable reservation reference.

See also:

- [PAGE-ALLOCATOR.md](PAGE-ALLOCATOR.md)
- [CHAIN-ALLOCATOR.md](CHAIN-ALLOCATOR.md)
- [CHAIN.md](CHAIN.md)
- [SMALL-VECTOR.md](SMALL-VECTOR.md)
- [FLAT_MAP.md](FLAT_MAP.md)
- [coro/FRAME-ALLOCATORS.md](coro/FRAME-ALLOCATORS.md)
