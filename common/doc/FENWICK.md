# Fenwick Tree

`ogi::fenwick<T, CA>` is a Binary Indexed Tree backed by a `ChainAllocator`
(typically `chain_allocator`).  It provides O(log n) point updates and
prefix-sum queries over a sequence of values.

## Template Parameters

| Parameter | Constraint | Example |
|-----------|------------|---------|
| `T` | Trivially copyable/destructible additive type | `uint32_t` |
| `CA` | `ChainAllocator` concept | `chain_allocator<page_allocator<32, 14>>` |

## Data Members

| Field | Type | Purpose |
|-------|------|---------|
| `alloc_` | `CA*` | Non-owning allocator pointer |
| `seg_` | `unique_ptr<byte[], seg_deleter>` | Owns the raw segment; deleter holds the segment byte count |
| `n_` | `uint32_t` | Active size |
| `cap_` | `uint32_t` | Allocated slot count, including the unused zero slot; may absorb allocator-returned class capacity |
| `total_` | `T` | Cached sum of all elements |

The tree uses a 1-indexed view of the segment; live elements occupy
`T[1..n_]`, while slot zero is unused.  Every live `T` lifetime is begun with
placement construction before access.  The type is constrained to be
trivially copyable and trivially destructible, so replacing or releasing the
raw segment does not require a destructor pass.

The view of the segment is exposed internally
via a private `data_()` accessor that reinterprets `seg_.get()` — no
separate cached `T*` member is held.

Allocation requests use checked `capacity * sizeof(T) + alignof(T) - 1`
arithmetic and align the typed view within the owned byte segment.  The
stateful deleter stores the allocator's exact returned byte count and returns
that count on destruction or regrowth.  When the returned byte count provides
additional whole `T` slots and the result fits `uint32_t`, `cap_` is expanded
to that actual capacity; with slab-enabled `chain_allocator`, the surplus is
bounded by the selected size class.

## Construction

```cpp
fenwick();                         // default: unusable until bind()
explicit fenwick(CA& alloc);       // construct with allocator
void bind(CA& alloc) noexcept;     // late binding
```

Move-only (copy deleted).  Moving transfers the owned segment and its stateful
deleter.  The source is deterministically empty and unbound: `empty()`,
`size()`, `total()`, and `prefix(0)` are valid; call `bind()` before growing or
building it again.

`size_type` is `uint32_t`.  `max_size()` is `UINT32_MAX - 1`, because the raw
slot count must also represent the unused slot zero.  Requests beyond that
domain trap before changing the tree.

## Planned capacity

```cpp
static expected<resource_requirements, resource_errc>
requirements_for_capacity(size_t count) noexcept;

expected<void, resource_errc> try_reserve(uint32_t count) noexcept;
uint32_t capacity() const noexcept;

expected<void, resource_errc> try_reset_no_grow(uint32_t count) noexcept;
expected<void, resource_errc> try_build_no_grow(
    const T* values, uint32_t count) noexcept;
expected<void, resource_errc> try_push_zero_no_grow() noexcept;
```

The requirement includes the unused zero slot, checked alignment padding, and
the logical payload slot count. `try_reserve` allocates replacement storage
before publishing it, so exhaustion leaves size, values, total, capacity, and
allocator ownership unchanged. Zero capacity is a valid no-op even for an
unbound default object.

The no-grow operations never call the allocator. They return
`capacity_exhausted`, `arithmetic_overflow`, `invalid_region`, or
`region_overlap` before modifying the tree. In particular, a failed build does
not partially overwrite the existing Fenwick representation. `reserve` and the
original growing modifiers remain trapping compatibility entry points.

## Operations

```cpp
void build(const T* vals, uint32_t n) noexcept;
```

Bulk initialization from `vals[0..n)`.  O(n).  Uses the standard
bottom-up fenwick build: copy values into `data_[1..n]`, then for each
`i` add `data_[i]` to `data_[i + lowbit(i)]`.

```cpp
void push_zero() noexcept;
```

Extend the tree by one element with value 0.  O(log n).  Computes the
new node's fenwick value from existing prefix sums.  Grows the backing
allocation if needed (2x growth policy with overflow checks before byte-size
multiplication).

```cpp
void update(uint32_t i, T delta) noexcept;
```

Add `delta` to position `i` (0-indexed).  O(log n).  The precondition is
`i < size()`; violation traps before `total_` or storage changes.  Propagation
uses a 64-bit cursor, so the `2^31 -> 2^32` ascent exits rather than wrapping to
slot zero.

```cpp
T prefix(uint32_t i) const noexcept;
```

Prefix sum over `[0, i)` (1-indexed: sums `data_[i]` downward).  The accepted
domain is `0 <= i <= size()`; out-of-domain input traps before reading storage.
O(log n).

```cpp
T total() const noexcept;
```

Cached total sum.  O(1).

```cpp
void materialize_prefix_sums(T* out, uint32_t n) const noexcept;
```

Writes cumulative prefix sums into non-null `out[0..n]` (n+1 entries).  O(n).
Inverse-builds the tree to recover per-element values, then
accumulates.  `out[0] = 0`, `out[i] = sum of first i elements`.

```cpp
void reset(uint32_t n) noexcept;   // resize to n zeros
void clear() noexcept;             // reset size to 0
bool empty() const noexcept;
uint32_t size() const noexcept;
static constexpr uint32_t max_size() noexcept;
```

## Pointer & iterator stability

`fenwick` exposes no public element pointers, element references, or iterators;
all public access is by update/query or by copying values into caller-provided
arrays.  The internal backing segment may be replaced by `build`, `reset`, or
`push_zero` growth, so raw internal pointers are not stable.  See the canonical
[cross-container stability table](ALLOCATORS.md#container-pointer-and-iterator-stability).

## Complexity Summary

| Operation | Time |
|-----------|------|
| `build` | O(n) |
| `push_zero` | O(log n) |
| `update` | O(log n) |
| `prefix` | O(log n) |
| `total` | O(1) |
| `materialize_prefix_sums` | O(n) |

## Usage

Use `fenwick_tree` for O(log n) incremental offset management while a compact
layout is being mutated.  Once the layout is finalized, prefix sums can be
materialized into a flat offset array and the tree can be discarded.
