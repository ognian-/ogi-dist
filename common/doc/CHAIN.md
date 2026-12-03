# Chain: Rope-of-Pieces Container

`ogi::chain<T, Allocator>` is an ordered sequence container backed by a
rope-of-pieces data structure.  Elements are stored densely in allocator
segments.  A doubly-linked leaf chain provides O(1) iterator-based
operations.  A lazy treap provides O(log m) positional access (m = piece
count).  Allocator extent ownership and trim behavior follow
[ALLOCATORS.md](ALLOCATORS.md).

## Design Overview

```
[ block_header | <pad> ][ elements -->       ...gap...       <-- rope_nodes ]
^                       ^                                                   ^
base                    header_end                              base + total_size
```

Each block is partitioned into three regions using a **dual-watermark**
layout:

- **Elements** grow forward from the header.
- **Rope nodes** (piece descriptors, and occasional free-interval
  records) grow backward from the end.
- The **gap** between them may be returned by `trim()` and recorded so
  later block destruction does not return it twice.

## Template Parameters

| Parameter | Constraint | Example |
|-----------|------------|---------|
| `T` | Element type | `int`, `cell_data<...>` |
| `Allocator` | `ChainAllocator` concept | `chain_allocator<page_allocator<32, 14>>` |

## Data Structures

### `rope_node` (64 bytes)

```cpp
struct rope_node {
    T*            start;         //  8 B — pointer into element storage
    block_header* block;         //  8 B — owning block
    size_t        subtree_size;  //  8 B — total elements in subtree
    rope_node*    left;          //  8 B — treap left child
    rope_node*    right;         //  8 B — treap right child
    rope_node*    leaf_prev;     //  8 B — doubly-linked leaf chain
    rope_node*    leaf_next;     //  8 B — doubly-linked leaf chain
    uint32_t      count;         //  4 B — live elements in this piece
    uint32_t      priority;      //  4 B — treap priority (address hash)
};
```

### `block_header` (ABI/allocator dependent; commonly 48 bytes)

```cpp
struct block_header {
    block_header* prev;          // doubly-linked block list
    block_header* next;
    size_type     total_size;    // admitted byte span covered by this block
    uint32_t      elem_wm;       // bytes used from elem_start()
    uint32_t      node_wm;       // bytes used from block end
    uint32_t      free_start;    // first returned interval start, or 0
    uint32_t      free_end;      // first returned interval end, or 0
    uint32_t      free_next;     // offset of first extra interval record
    uint32_t      live_elem_mark; // transient consolidate() mark
};
```

Additional returned intervals are stored in the node region as:

```cpp
struct free_interval_record {
    uint32_t start;  // block-local byte offset
    uint32_t end;    // one-past block-local byte offset
    uint32_t next;   // next record offset, or 0
};
```

Offsets stored in `free_start`, `free_end`, `free_next`, and
`free_interval_record` are byte offsets from the block base.  `elem_wm` and
`node_wm` are relative watermarks as shown above.

### Representable block invariant

`chain` intentionally keeps block-local metadata compact.  Every admitted
block obeys:

- `total_size <= UINT32_MAX` and also fits `Allocator::size_type`;
- `total_size` is aligned down to the required block alignment, which is
  at least the alignment required by `block_header`, `T`, `rope_node`,
  and `free_interval_record`;
- every stored `uint32_t` offset is in `[0, total_size]`;
- no field uses `total_size + 1` as a sentinel (`end == total_size` is
  valid, and `end == UINT32_MAX` is representable when `total_size` is
  `UINT32_MAX`);
- every `rope_node::count` is a per-piece count no larger than the
  maximum piece size a representable block can hold.

The total container `size()` may exceed a single piece's limit on wide
configurations; the representation then uses multiple blocks and pieces.
Fresh block requests are capped by `max_chain_block_request_bytes()` before
calling the allocator so allocator page-rounding cannot overflow, and
allocator-returned bytes outside the aligned admitted span (including an
oversized suffix) are immediately returned to the allocator rather than
becoming chain capacity.

### Iterator

```cpp
template <bool Const>
class iter {
    node_ptr     node_;       // current piece
    uint32_t     offset_;     // index within piece [0, count)
    size_t       index_;      // best-effort global rank hint
    size_t       generation_; // rank-hint generation
};
```

- **Dereference:** `node_->start[offset_]`.  O(1).
- **Increment:** `++offset_` or follow `leaf_next`, and advance the rank hint.
  O(1). Incrementing `end()` (including the empty-chain sentinel) traps in all
  build modes instead of wrapping to `begin()`.
- **Decrement:** `--offset_` or follow `leaf_prev`, and retreat the rank hint.  O(1).
- **`stable_ptr()`:** `&node_->start[offset_]`.  O(1).

The node/offset pair remains the authoritative iterator position.  The rank
hint is used only to avoid a leaf-chain scan during valid-treap incremental
updates; if a mutation receives an iterator with a stale rank generation, it
uses the leaf-chain position, marks the treap structurally invalid, and lets the
next positional access rebuild lazily.  The opt-in auto-repack policy is the
exception: when it may fire after a stale-iterator mutation, the chain first
scans the leaf chain to recover the true rank so the post-repack return iterator
points at the correct element.

## Dual-Mode Architecture

The container has two structural layers:

**Leaf chain (primary, always valid).**  A doubly-linked list of all
live pieces in logical order, terminated by a sentinel.  Iterator-position
mutations operate on this leaf chain first.  At the leaf-chain layer,
single-element edits are O(1) amortized; maintaining an already-valid treap can
add O(log m).  Bulk/range operations also pay for constructing/copying their
input and for any bounded chunk allocations, while still using local leaf
splices and at most one destination split.

**Treap (lazy index, maintained opportunistically).**  Provides O(log m)
positional access by index.  Built from the leaf chain and cached.  When the
tree is already valid and the iterator carries a current rank hint, cheap
single-element iterator mutations update it incrementally; bulk/range
operations, stale-iterator mutations, and mutations entered with an already
invalid tree still defer to the next positional rebuild.

### Three tree states

| State | Condition | Restore cost |
|-------|-----------|-------------|
| Valid | `tree_valid_ && delta == 0` | 0 |
| Weights-stale | `tree_valid_ && delta > 0` | O(log m) flush |
| Structurally invalid | `!tree_valid_` | O(m) rebuild |

Pure tail-piece growth (`push_back`, `append_range`, or
`insert_range(end, ...)` when it only extends the existing logical tail
piece) increments a `pending_tail_delta_` counter, deferring the
O(log m) tree update until a positional access is requested.  If a later
single-element iterator operation needs structural treap edits while that
counter is non-zero, it first flushes the right-spine delta and then applies
its split/join update.

When entered with `tree_valid_ == true`, single-element `push_back` and
`push_front` preserve tree validity; `emplace(iter)` and `erase(iter)` do the
same when the iterator rank hint is current.  They splice new head/tail nodes
with `treap_join`, extend boundary pieces by updating the affected spine, and
use `treap_split` / `treap_join` for single-element insert and erase cases.
When entered with `tree_valid_ == false` or with a stale iterator rank hint,
they keep the lazy behavior: no rebuild occurs until the next positional
access.  Bulk/range
operations keep their previous behavior: pure tail growth may only leave a
pending tail delta, while non-tail or new-piece range edits invalidate before
the scalar loop; `clear`, `linearize`, and `consolidate` keep their explicit
maintenance behavior.

`emplace_at` preserves tree validity: `treap_split` produces valid
subtrees via `treap_join` and bubble-up rotations with `sink_down`,
so the tree remains structurally valid after an index-based insert.

## Public API

### Lifetime

```cpp
chain();                          // default: empty, unusable until move-assigned
explicit chain(Allocator& alloc); // construct with allocator
~chain();                         // destroys elements, frees all blocks
chain(chain&&);                   // move construction
chain& operator=(chain&&);        // move assignment
```

### Capacity

```cpp
bool      empty()    const noexcept;  // O(1)
size_t    size()     const noexcept;  // O(1)
size_t    capacity() const noexcept;  // O(1), tail-append capacity
static expected<resource_requirements, resource_errc>
          requirements_for_append_capacity(size_t count) noexcept;
static expected<resource_requirements, resource_errc>
          requirements_for_insert_range(size_t count,
                                        bool may_split_piece = true) noexcept;
expected<void, resource_errc> try_reserve(size_t total_count) noexcept;
expected<void, resource_errc> try_reserve_insert_range(
    size_t count, bool may_split_piece = true) noexcept;
void      reserve_or_trap(size_t total_count) noexcept;
void      reserve(size_t total_count);
```

`capacity()` is not vector-style global storage capacity.  It is the
number of elements that can be reached by tail appends without another
allocator call, assuming no intervening non-tail structural mutation:

```text
capacity = size
         + current physical tail-piece append capacity
         + capacity of pristine reserved append blocks
```

`try_reserve(total_count)` and `reserve(total_count)` use vector-like
total-size semantics for that
specific tail capacity.  If `total_count <= capacity()`, it is a no-op.
Otherwise it obtains enough pristine append blocks so that tail growth can
continue until `size() == total_count` without further allocator calls.
It does not construct `T` objects, does not move existing elements or rope
nodes, and does not change the lazy treap state (`tree_valid_` or
`pending_tail_delta_`).  Existing stable pointers and iterators are not
invalidated by reserve itself. The fallible form builds a private pending block
list and publishes it only after all requests succeed; exhaustion releases the
pending list and preserves the complete chain state. The two requirement
queries use checked arithmetic and describe exactly the block requests made by
the corresponding reserve route. Middle insertion uses the separate
`try_reserve_insert_range` route because it may need an additional split node.

The no-new-allocator-call promise applies to tail operations only:
`push_back` / `emplace_back`, `append_range`, and `insert_range(end(), ...)`.
Middle/front insertions, erase/trim/consolidation/linearization patterns, or
`release_storage()` can consume or invalidate the practical reserve; call
`reserve()` again after non-tail structural changes when a producer needs a
fresh tail guarantee.

### Element access

```cpp
T&       front() noexcept;        // O(1)
T&       back()  noexcept;        // O(1)
T&       at(size_t pos) noexcept; // O(log m), triggers ensure_tree()
```

### Iterators

```cpp
iterator       begin()  noexcept;  // O(1)
iterator       end()    noexcept;  // O(1)
const_iterator cbegin() const;
const_iterator cend()   const;
```

### Modifiers (iterator-based)

```cpp
template <class... Args>
iterator emplace(const_iterator pos, Args&&... args);
iterator emplace_back(Args&&... args);
iterator emplace_front(Args&&... args);
iterator push_back(const T& v);
iterator push_back(T&& v);
iterator push_front(const T& v);
iterator push_front(T&& v);
template <class... Args>
expected<iterator, resource_errc> try_emplace_back_no_grow(Args&&...);
template <class... Args>
expected<iterator, resource_errc> try_emplace_front_no_grow(Args&&...);
template <class... Args>
expected<iterator, resource_errc> try_emplace_no_grow(
    const_iterator pos, Args&&...);
void     append_range(T const* src, size_t count);
template <size_t B>
void     append_range(span<const T, B> src);
expected<void, resource_errc> try_append_range_no_grow(
    T const* src, size_t count) noexcept;
expected<void, resource_errc> try_append_range_no_grow_noalias(
    T const* src, size_t count) noexcept;
iterator erase(const_iterator pos) noexcept;
void     insert_range(const_iterator pos, T const* src, size_t count);
template <size_t B>
void     insert_range(const_iterator pos, span<const T, B> src);
template <Range R>
void     insert_range(const_iterator pos, R&& r);
expected<void, resource_errc> try_insert_range_no_grow(
    const_iterator pos, T const* src, size_t count) noexcept;
expected<void, resource_errc> try_insert_range_no_grow_noalias(
    const_iterator pos, T const* src, size_t count) noexcept;
iterator erase_range(range<const_iterator> r) noexcept;
void     pop_back() noexcept;
void     pop_front() noexcept;
void     clear() noexcept;
void     release_storage() noexcept;
```

`move_range(pos, r)` is a thin compatibility alias for
`insert_range(pos, r)` and follows the same overload-selection and
source-category rules.

#### Range insertion and append semantics

The pointer/count and `span<const T>` overloads are counted contiguous
operations.  They copy from `src`; when `T` is trivially copyable, the
copy into each dense chunk is one byte `memcpy`.  Counted insertion
checks `size() + count` before mutating the structure, grows the
physical predecessor at a piece boundary when possible, otherwise
builds one or more dense chunks, and splices them with at most one
destination split for a mid-piece insertion.  `insert_range(end, ...)`
uses the same append machinery as `append_range(...)`.

The generic `Range` overload keeps the historical move-from-range
semantics (`T(ogi::move(*it))`).  If the range satisfies the local
`SizedRange` vocabulary and `end() - begin()` is safely convertible to
`size_t`, it uses the same counted dense-run/single-split path, but it
constructs element-by-element rather than using the contiguous `memcpy`
fast path.  Unsized ranges remain on the scalar `emplace` fallback and
check growth incrementally before each insertion.  Mutable spans select
this generic path, preserving move semantics; pass `span<const T>` (or
`T const*` plus a count) when copy semantics and the byte-copy fast path
are desired.

For `append_range(src, count)`, `insert_range(pos, src, count)`, and
the corresponding `span<const T>` overloads, `src != nullptr || count ==
0` is a precondition.  A zero count is a true no-op.  Non-empty
contiguous sources must not overlap any live element storage in the same
chain; the implementation detects byte-interval overlap and traps before
mutation.  Use an external snapshot for self-insertion/self-append.  The
same non-overlap policy applies to direct `append_range(...)` and to
`insert_range(end, ...)`.

The checked pointer/count paths first ask the allocator for a conservative
O(1) answer to whether the source can overlap its backing extent. Ordinary
stack/static/external ranges therefore avoid scanning the piece list. If the
source lies inside the same backing extent, the checked path scans live pieces
and returns `region_overlap` before mutation when needed.

Explicit `*_noalias` spellings let the caller prove that an ambiguous
same-extent source is disjoint. Optimized builds then omit the O(pieces) scan;
Debug builds retain it as a proof verifier and return `region_overlap` on a
false claim. `debug_alias_piece_scan_count()` and its reset operation expose
the verification/measurement work when container observability is enabled.
All no-grow calls return `capacity_exhausted`, `arithmetic_overflow`,
`invalid_region`, or `region_overlap` as values and leave the sequence and
reserve untouched on rejection.

### Modifiers (index-based, O(log m))

```cpp
template <class... Args>
iterator emplace_at(size_t pos, Args&&... args);
template <class... Args>
expected<iterator, resource_errc> try_emplace_at_no_grow(
    size_t pos, Args&&... args) noexcept;
iterator erase_at(size_t pos) noexcept;
```

These call `ensure_tree()` first, which may trigger an O(m) rebuild
if the tree was previously invalidated by a bulk/range operation or by a
mutation that entered with an already-invalid tree.  `emplace_at` itself
preserves tree validity (see "Three tree states" above).

### Tiered Optimization

Users control the memory/performance trade-off:

```cpp
void trim()        noexcept;  // O(blocks), no pointer invalidation
void consolidate() noexcept;  // O(nodes), no pointer invalidation
void linearize()   noexcept;  // O(n), INVALIDATES stable_ptr()

struct chain_repack_policy {
    bool   enabled = false;
    size_t piece_count_threshold = 0;
    size_t node_byte_ratio_threshold_percent = 0;
    size_t min_ops_between_repacks = 0;
};

void set_repack_policy(chain_repack_policy p) noexcept;
void repack_now() noexcept;
```

| Tier | What it does | Pointer stability |
|------|-------------|-------------------|
| `trim()` | Frees watermark gaps by exact caller-mediated deallocation; closes node watermark to prevent future node allocation in freed space | Preserved |
| `consolidate()` / `repack_now()` | Soft-coalesces contiguous pieces, moves nodes to one or more bounded node-only blocks, rebuilds balanced treap | Element pointers preserved; iterators invalidated |
| `linearize()` | Copies all elements densely into fresh bounded block(s) | **All pointers invalidated** |

When the dense representation fits within one representable block and one
representable piece, `linearize()` produces the traditional one-block /
one-piece layout.  Huge chains are split into multiple dense pieces and
blocks in logical order.

The repack policy is an opt-in, budgeted call to the same maintenance path as
`consolidate()`.  The default-constructed policy is disabled.  When enabled,
mutations count toward `min_ops_between_repacks`; once that floor is reached,
the chain snapshots its storage and calls `consolidate()` if either non-zero
threshold fires: `live_piece_count >= piece_count_threshold`, or
`live_rope_node_bytes * 100 / max(1, payload_live_bytes) >=
node_byte_ratio_threshold_percent`.  The ratio threshold is a percent and uses
checked arithmetic with integer division rounded down.  A zero threshold disables
that individual trigger.  When an automatic repack fires it preserves element
pointers but invalidates iterators, just like `consolidate()`, and resets the
budget window.  `repack_now()` unconditionally calls `consolidate()` (a no-op
when empty) and also resets the policy budget.

`trim()` and block admission both follow the allocator contract in
[ALLOCATORS.md](ALLOCATORS.md): the chain returns exact subranges with
`deallocate()`.  Accepted chain blocks never exceed the aligned cap that
private 32-bit offsets can describe, and fresh allocation requests are
capped by `max_chain_block_request_bytes()` before an at-least allocator can
expand the request.

When the allocator is a slab-enabled `chain_allocator`, a first small block may
come from a class-sized slab slot instead of a whole backing page.  This only
reduces the size of the lent extent; `chain` still owns the exact admitted
interval, returns any unrepresentable suffix immediately, and may later trim
block gaps.  If such a trim cuts through a slab slot, the allocator promotes the
backing page internally while `chain` pointer stability and bounded-block
invariants remain unchanged.

Reserve lifecycle is explicit:

- `clear()` destroys elements.  When committed blocks have no returned
  sub-block intervals, append-capable blocks are reset and moved to the
  pristine reserve list for reuse by later tail appends; blocks that cannot
  hold both a future element and its rope node are deallocated.  If committed
  blocks contain returned intervals, those committed blocks are freed instead;
  already-pristine reserve blocks are preserved.
- `trim()` works only on committed blocks and preserves reserved append
  blocks.
- `consolidate()` relocates rope nodes without consuming reserved append
  blocks.
- `linearize()` is the explicit dense rebuild/compaction operation and releases
  reserved append blocks; afterward capacity is derived only from the new dense
  tail representation.
- `release_storage()` frees both committed and reserved blocks and resets tail
  capacity to zero.

## Diagnostic snapshots

These APIs are debug/measurement helpers over the current representation, not a
stable telemetry ABI.  Snapshot calls do not allocate, construct, destroy, or
call user code, and they follow the normal external-synchronization rule: do
not race a snapshot with unsynchronized mutation.

### Storage snapshot

```cpp
chain<T, Allocator>::debug_storage_stats debug_storage_stats_snapshot() const noexcept;

struct debug_storage_stats {
    size_t size;
    size_t payload_live_bytes;
    size_t capacity;
    size_t tail_append_capacity;
    size_t reserved_append_capacity;

    size_t committed_block_count;
    size_t reserved_block_count;
    size_t committed_block_bytes;
    size_t reserved_block_bytes;
    size_t largest_committed_block_bytes;
    size_t largest_reserved_block_bytes;
    size_t largest_accepted_block_bytes;

    size_t live_piece_count;
    size_t live_rope_node_count;
    size_t live_rope_node_bytes;
    size_t free_interval_record_slot_count;
    size_t free_interval_record_slot_bytes;
    size_t known_metadata_slot_count;
    size_t known_metadata_slot_bytes;
    size_t node_wm_bytes;
    size_t returned_interval_count;
    size_t returned_interval_bytes;
    size_t repack_count;

    bool committed_blocks_representable;
    bool reserved_blocks_representable;
    bool free_interval_metadata_valid;
};
```

Field meanings:

- `payload_live_bytes` is `size() * sizeof(T)` using checked arithmetic.  It is
  a storage-overhead denominator, not a claim about all logical user data.
- `capacity`, `tail_append_capacity`, and `reserved_append_capacity` use the
  tail-append capacity semantics documented above.
- `committed_block_*` scans the live committed block list; `reserved_block_*`
  scans pristine append-reserve blocks.  Reserved blocks contribute to reserved
  byte and largest-block fields, but not to live metadata or returned-interval
  counts.
- `largest_accepted_block_bytes` is the largest actual admitted
  `block_header::total_size` across committed and reserved blocks.  This is
  different from `debug_largest_block_bytes()`, which is the static maximum
  representable/admissible block size.  `debug_largest_actual_accepted_block_bytes()`
  returns the same actual-size value as the snapshot field.
- `live_piece_count` and `live_rope_node_count` count live positive-count leaf
  nodes in logical order.  They are both exposed so reports can use either
  "pieces" or "rope_nodes" without implying a different object set.
  `live_rope_node_bytes` is `live_rope_node_count * sizeof(rope_node)`.
- `free_interval_record_slot_count` counts only extra returned-interval records
  reachable through `free_next`.  The first interval stored directly in
  `block_header` is not a node-region slot.  Slot bytes use
  `sizeof(rope_node)` because the records are allocated from rope-node-sized
  tail slots.
- `known_metadata_slot_count` / `_bytes` add live rope nodes and reachable extra
  free-interval records.  This is a known-reachable count: dead split nodes and
  old pre-consolidation nodes can remain in block storage without being
  reachable from the leaf chain.
- `node_wm_bytes` is the raw sum of committed blocks' `node_wm` values.  Do not
  divide it by `sizeof(rope_node)`: `trim()` can close arbitrary tail gaps, so
  the watermark can include returned or poisoned padding that is not a metadata
  slot.
- `returned_interval_count` / `_bytes` include the header-stored first interval
  and all valid extra interval records.
- `repack_count` is an observability counter for repacks requested through the
  auto-repack policy or `repack_now()`.  It is zero when container
  observability is compiled out; direct calls to `consolidate()` are explicit
  maintenance and do not increment it.
- The representability booleans report whether the committed/reserved block
  lists still satisfy the compact block invariants and whether returned-interval
  metadata was valid while walking it.  If `free_interval_metadata_valid` is
  false, the free-interval walk stops before following invalid metadata.

### Treap observability

```cpp
chain<T, Allocator>::debug_treap_stats debug_treap_stats_snapshot() const noexcept;
void debug_reset_treap_stats() noexcept;

struct debug_treap_stats {
    size_t rebuild_count;
    size_t tail_flush_count;
    size_t last_rebuild_piece_count;
    size_t max_rebuild_piece_count;
    size_t total_rebuild_piece_count;
    size_t last_rebuild_scratch_bytes;
    size_t total_rebuild_scratch_bytes;
};
```

`rebuild_count` increments only for on-demand `ensure_tree()` rebuilds caused
by a structurally invalid treap, including rebuilds reached through `at()`,
`iter_at()`, `emplace_at()`, and `erase_at()`.  `tail_flush_count` increments
when `ensure_tree()` only flushes a valid tree's pending tail delta.  The piece
counters record how many live pieces each on-demand rebuild processed; scratch
byte counters record the requested scratch pointer-array bytes for rebuilds too
large for the inline buffer.

Valid-tree single-element iterator mutations with current rank hints maintain
the treap directly and therefore do not increment `rebuild_count`; if they
first flush a pending tail delta, only `tail_flush_count` changes.  The same
mutation through a stale iterator falls back to structural invalidation rather
than scanning the leaf chain.  `consolidate()` and `linearize()` may construct
valid treaps directly, but they are explicit maintenance operations and do not
increment the on-demand rebuild counter.  `debug_reset_treap_stats()` clears
only historical counters; it does not change size, contents, tree validity, or
pending tail state.  Move
construction/assignment move the counters with the container storage and reset
the moved-from object.  `clear()` and `release_storage()` do not reset
historical counters.

The stored counters are compiled in when `OGI_CONTAINER_OBSERVABILITY` is true.
By default it is enabled for non-`NDEBUG` builds and for allocator-debug builds,
and disabled for ordinary optimized builds.  The snapshot API still exists when
observability is compiled out, but historical counter fields are zero.

## Pointer Stability Contract

A `T*` from `stable_ptr()` remains valid until:

1. The element is erased, **or**
2. The user calls `linearize()`, **or**
3. The chain is destroyed.

`reserve()`, `capacity()`, `trim()`, `consolidate()`, `repack_now()`, and an
automatic repack do **not** invalidate element pointers.  Single-element and
range insertion also preserve pointers to
existing elements: mid-piece insertion splits metadata around the old storage, and
boundary insertion may extend a neighboring piece without moving its old
elements.  Iterators' authoritative position is a node plus an offset (with an
auxiliary rank hint), so an iterator into a piece that is split or extended at
its front/boundary can still have the usual stale-offset caveat even though the
underlying element pointers are unchanged.

The cross-container [stability table](ALLOCATORS.md#container-pointer-and-iterator-stability)
summarizes this chain-specific guarantee alongside the less-stable contiguous
and hash-table containers; do not generalize it to the whole container family.

## Intrusive Node Allocation

Rope nodes are allocated from the **back region** of element blocks,
co-located with the elements they describe.  Preference order:

1. Same block as the piece being split (cache locality).
2. `tail_block_` if it has node capacity.
3. New block from the allocator.

Dead nodes (from erased pieces) are not individually reclaimed.  Their
space is freed during `consolidate()` or `linearize()`.  During
`consolidate()`, live node records may be relocated into one or more
bounded node-only blocks while continuing to point at their original
element storage, so element pointers remain stable.

## `push_front` Fast Path

The slow path for `push_front` allocates a new block with up to 16
pre-reserved element slots.  `front_slack_` tracks how many reserved
slots remain.  Subsequent `push_front` calls use the fast path:
decrement `front_slack_`, place the element at `head->start - 1`, and
extend the head piece backward.  Only when `front_slack_` reaches 0
does a new block allocation occur.

This eliminates the per-call overhead of creating a new single-element
piece for sequential `push_front` workloads.

## Treap Balancing

- **Priority:** deterministic hash of the node's address.  No PRNG state.
- **Split:** handles intra-piece splits by allocating a new node for the
  right half.  The new node keeps its random priority; `treap_join`
  merges it with the old right subtree, and bubble-up rotations with
  `sink_down` restore heap order during recursive unwinding.
- **Join:** standard treap join by priority.
- **Incremental iterator edits:** valid-tree single-element head/tail splices,
  boundary extensions, inserts, and erases use rank hints plus spine fixups or
  split/join rather than marking the tree structurally invalid.  If the tree is
  already invalid or the iterator rank hint is stale, the edit keeps the lazy
  rebuild fallback.  With opt-in auto-repack enabled and budget-ready, a stale
  iterator mutation may scan the leaf chain only to recover the correct
  post-repack return index.
- **Rebuild:** O(m) linear construction via right-spine stack algorithm.

## Complexity Summary

| Operation | Time | Notes |
|-----------|------|-------|
| `capacity` | O(1) | Tail-append capacity, not random-insert capacity |
| `reserve(n)` | O(blocks allocated) | Does not construct elements or move existing storage |
| `push_back` | O(1) amortized | Fast path extends tail piece; valid treap stays valid; new-piece splice adds O(log m) when the treap is valid |
| `push_front` | O(1) amortized storage, O(log m) with a valid treap | Fast path extends head piece backward; valid treap stays valid |
| `emplace(iter)` | O(log m) with a valid treap/current hint; O(1) leaf-only if invalid/stale | May split a piece; current-hint single-element insertion preserves a valid treap |
| `append_range(k)` | O(k + chunks) | Constructs/copies k elements; contiguous trivial input uses `memcpy` per chunk |
| checked contiguous alias admission | O(1) external; O(pieces) ambiguous | Allocator extent prefilter proves ordinary external ranges disjoint |
| optimized `*_noalias` admission | O(1) | Debug proof verification deliberately remains O(pieces) |
| counted `insert_range(k)` | O(k + chunks) | O(chunks) block/node allocation; one destination split at most |
| unsized `insert_range(k)` | O(k) | Scalar `emplace` fallback; non-tail/new-piece range edits invalidate before the loop does treap work |
| `erase(iter)` | O(log m) with a valid treap/current hint; O(1) leaf-only if invalid/stale | Four cases by position; current-hint erase preserves a valid treap |
| `at(k)` | O(log m) | After ensure_tree(); may rebuild only if structurally invalid |
| `emplace_at(k)` | O(log m) | After ensure_tree(); split preserves heap |
| `trim()` | O(blocks) | |
| `consolidate()` / `repack_now()` | O(nodes) | Preserves element pointers; invalidates iterators |
| `linearize()` | O(n) | |

For range operations, `k` is the number of inserted/appended elements and
`chunks` is the number of bounded dense pieces needed to represent them.  With
an enabled repack policy, a mutating operation that reaches the configured
budget and threshold also pays the `consolidate()` cost and invalidates
iterators; the default disabled policy adds no repack behavior.

## Per-Element Overhead

| Container | Overhead per element |
|-----------|---------------------|
| Old `chain_v1` (slot-based) | ~25 bytes (2 ptrs + bool + padding) |
| New `chain` (rope-of-pieces) | ~0 bytes (elements stored densely) |

The rope metadata (64 bytes per piece) is shared across all elements
in that piece.  For the common case of sequential `push_back`, a single
piece covers thousands of elements.
