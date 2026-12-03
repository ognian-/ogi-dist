# Hash Map

`ogi::hash_map<Key, Value, Alloc>` is an open-addressing hash table backed
directly by `page_allocator`.  It uses linear probing with per-slot
control bytes for fast rejection.  When `Key == Value` (the default), it
operates as a hash set.

## Template Parameters

| Parameter | Constraint | Default |
|-----------|------------|---------|
| `Key` | `Hashable<Key>` | |
| `Value` | | `detail::hash_set_tag` (set mode) |
| `Alloc` | `PageAllocator` | `page_allocator<32, 14>` |

The allocator is `page_allocator`, not `chain_allocator`.  A hash table's
allocation pattern (one large flat array, replaced wholesale on rehash)
does not benefit from chain_allocator's hole-coalescing LLRB machinery.
Direct page allocation avoids the intrusive free-node overhead and the
dual-tree traversals on every allocate/deallocate.

## Map / Set Unification

Set mode is selected by omitting the `Value` parameter (which defaults to
an internal tag type `detail::hash_set_tag`):
- `entry_t` is `Key`.
- `is_set` is `true`.
- Only `insert(const Key&)` is available.
- Iterator dereference returns `const Key&` to prevent mutation of set
  elements.

When `Value` is explicitly provided (even if `Value` equals `Key`):
- `entry_t` is `pair<const Key, Value>`.
- `is_set` is `false`.
- `insert(Key, Value)` and `try_emplace(Key, Args...)` are available.
- Iterator dereference returns `pair<const Key, Value>&` — the key is
  immutable to prevent hash corruption, while the value is mutable.

This means `hash_map<int, int>` works as a map (key and value may share
the same type).

Key extraction uses a partial specialization (`detail::hash_map_key`),
the same pattern as `flat_map`.

## Hash Trait

```cpp
template <class T> struct hash;   // specialize per type

template <class T>
concept Hashable = EqualityComparable<T> && requires(const T& t) {
  { hash<T>{}(t) } -> SameAs<magic::uint64_t>;
};
```

The return type is always `uint64_t`.  The hash map extracts the bucket
index and fingerprint from different bit ranges of this value.

Built-in specializations:

| Type | Strategy |
|------|----------|
| `uint64_t` | Splitmix64 finalizer (3 xor-shifts, 2 multiplies) |
| `uint32_t` | Widen to `uint64_t`, then splitmix64 |
| `uint16_t` | Widen to `uint64_t`, then splitmix64 |
| `T*` | Cast to `uintptr_t`, then splitmix64 |

The splitmix64 finalizer is a bijection on 64-bit integers with excellent
avalanche properties.  It is the mixing function from Sebastiano Vigna's
splitmix64 PRNG (Stafford's variant 13 of the Murmur3 finalizer):

```
k ^= k >> 30;  k *= 0xbf58476d1ce4e5b9;
k ^= k >> 27;  k *= 0x94d049bb133111eb;
k ^= k >> 31;
```

To add a new key type, specialize `ogi::hash<T>` with a static
`operator()` returning `uint64_t`.

## Memory Layout

All slots live in a single contiguous page allocation:

```
Offset   Size                          Region
────────────────────────────────────────────────────────────
0        capacity                      ctrl bytes (uint8)
ctrl_padded  capacity * sizeof(entry)  entry array
```

`ctrl_padded` rounds `capacity` up to `alignof(entry_t)`.

Page computation:

```
bytes  = ctrl_padded + capacity * sizeof(entry_t)
pages  = ceil(bytes / page_size)
addr   = base + (page_start << page_shift)
```

On rehash, a new allocation is made, live entries are migrated, and the
old pages are deallocated.

## Control Bytes

Each slot has one `uint8_t` control byte:

| Value | Meaning |
|-------|---------|
| `0x80` | Empty — never occupied |
| `0xFE` | Deleted — tombstone |
| `0x00..0x7F` | Occupied — stores 7-bit hash fingerprint |

The fingerprint is bits 57..63 of the hash:

```cpp
fingerprint = (hash >> 57) & 0x7F
index       = hash & (capacity - 1)
```

Using opposite ends of the hash value ensures fingerprint and index are
independent.  During a probe, the fingerprint allows rejecting
non-matching entries without accessing the entry array — a significant
cache win when `sizeof(entry_t)` is large relative to one byte.

## Probing

Linear probing with power-of-2 masking:

```
pos_i = (index + i) & (capacity - 1)    for i = 0, 1, 2, ...
```

**find** scans until `ctrl_empty` (not found) or a fingerprint + key
match (found).  Tombstones are skipped.

**insert** uses a single-pass `probe()` that scans for the key while
tracking the first tombstone encountered.  The probe terminates at
`ctrl_empty`, returning either the matched slot (key exists) or the
best insertion slot (first tombstone, or the terminating empty slot if
no tombstone was seen).  This avoids a redundant second scan.

**erase** sets the control byte to `ctrl_deleted` and destructs the
entry.

## Growth Policy

| Parameter | Value |
|-----------|-------|
| Initial capacity | 16 |
| Growth factor | 2x |
| Max load | 75% of capacity (including tombstones) |

Rehash triggers when:

```
(size + tombstones) * 4 >= capacity * 3
```

Counting tombstones in the load calculation ensures that delete-heavy work
triggers maintenance. Tombstones are first rebuilt in place at the same
capacity. Only a still-full live load requires a larger table.

`requirements_for_entries(n)` reports the checked power-of-two slot count and
page-rounded backing bytes/alignment. `try_reserve(n)` pre-allocates enough
capacity for `n` entries at or below 75% load. If the table already has
sufficient capacity, it is a no-op. A growing reserve first allocates the
replacement table; failure preserves every old entry, pointer, size,
tombstone, and capacity. `reserve` is the trapping compatibility wrapper.

```
needed = ceil(n * 4 / 3)
capacity = next power of 2 >= needed
if capacity > current_capacity: rehash
```

## Rehash

1. Save pointers to the old ctrl/entry arrays and old page range.
2. Allocate a new table with all slots marked `ctrl_empty`.
3. For each occupied slot in the old table (ctrl < 0x80):
   - Compute hash in the new table.
   - Linear-probe to the first empty slot (no tombstones exist in a
     fresh table, so this is a simple scan).
   - Placement-new the entry via move, destruct the old entry.
4. Deallocate the old pages.

Rehash is O(n) in the number of live entries.  The fresh table has no
tombstones, so probe chains are optimal immediately after rehash.

`rebuild_tombstones_same_capacity()` closes deleted holes by shifting entries
whose probe interval crosses each hole. It performs no allocation and leaves
capacity unchanged, but moved entries invalidate all element pointers and
iterators. Insertion invokes this path automatically when tombstones, rather
than live load, reach the threshold.

## Fixed-capacity operation

```cpp
static expected<hash_map, resource_errc>
try_fixed(Alloc& alloc, size_t maximum_entries) noexcept;

void seal_capacity() noexcept;
void allow_growth() noexcept;
bool growth_allowed() const noexcept;
```

`try_fixed` transactionally reserves the declared entry bound and seals
growth. `try_insert_no_grow` and `try_emplace_no_grow` never allocate or grow.
At the admitted live-load limit a new key returns `capacity_exhausted`; a
duplicate still returns the existing iterator and `false`. Erase plus the
same-capacity rebuild makes slots reusable without leaving fixed mode.

## Public Interface

```cpp
// ── construction ──────────────────────────────────────────────────
explicit hash_map(Alloc& alloc) noexcept;
hash_map(hash_map&&) noexcept;
hash_map& operator=(hash_map&&) noexcept;
~hash_map() noexcept;

// ── capacity ──────────────────────────────────────────────────────
bool        empty()    const noexcept;
magic::size_t size()     const noexcept;
magic::size_t capacity() const noexcept;
magic::size_t tombstone_count() const noexcept;
bool        growth_allowed() const noexcept;
static expected<resource_requirements, resource_errc>
            requirements_for_entries(magic::size_t n) noexcept;
expected<void, resource_errc> try_reserve(magic::size_t n) noexcept;
void        reserve(magic::size_t n) noexcept;
void        seal_capacity() noexcept;
void        allow_growth() noexcept;
void        rebuild_tombstones_same_capacity() noexcept;

// ── lookup ────────────────────────────────────────────────────────
iterator       find(const Key& key) noexcept;
const_iterator find(const Key& key) const noexcept;
bool           contains(const Key& key) const noexcept;

// ── set modifiers (Key == Value) ──────────────────────────────────
pair<iterator, bool> insert(const Key& key)             requires is_set;
expected<pair<iterator, bool>, resource_errc>
    try_insert(const Key& key)                          requires is_set;
expected<pair<iterator, bool>, resource_errc>
    try_insert_no_grow(const Key& key)                  requires is_set;

// ── map modifiers (Key != Value) ──────────────────────────────────
pair<iterator, bool> insert(const Key& key, const Value& value)
                                                        requires (!is_set);
expected<pair<iterator, bool>, resource_errc>
try_insert(const Key& key, const Value& value)           requires (!is_set);
expected<pair<iterator, bool>, resource_errc>
try_insert_no_grow(const Key& key, const Value& value)   requires (!is_set);
template <class... Args>
expected<pair<iterator, bool>, resource_errc>
try_emplace(const Key& key, Args&&... args)
                                                        requires (!is_set);
template <class... Args>
expected<pair<iterator, bool>, resource_errc>
try_emplace_no_grow(const Key& key, Args&&... args)
                                                        requires (!is_set);

// ── erasure ───────────────────────────────────────────────────────
bool erase(const Key& key) noexcept;
void clear() noexcept;

// ── iteration (unordered) ─────────────────────────────────────────
iterator       begin()  noexcept;
iterator       end()    noexcept;
const_iterator begin()  const noexcept;
const_iterator end()    const noexcept;
const_iterator cbegin() const noexcept;
const_iterator cend()   const noexcept;
```

**Copy is deleted.**  The table is move-only.

Hard `insert`/`emplace_or_trap` return `{iterator, false}` if the key already
exists, or `{iterator, true}` after insertion. Fallible calls wrap that pair in
`expected`: checked arithmetic failure is `arithmetic_overflow`, while a
rejected allocation or fixed-capacity insertion is `capacity_exhausted`.

**clear** resets all control bytes to `ctrl_empty` and destructs live
entries, but does not deallocate the underlying pages.  The capacity
remains unchanged.

## Iterator

Forward iterator that walks the ctrl and entry arrays in parallel,
skipping empty and tombstone slots:

```cpp
class iterator {
    uint8_t* ctrl_;
    entry_t* entry_;
    size_t   remaining_;   // slots remaining to end of table

    void skip() noexcept;  // advance past ctrl >= 0x80
};
```

`end()` has `remaining_ == 0`.  Iteration order is not related to
insertion order or key order.

**Key immutability:** In set mode, both `iterator` and `const_iterator`
return const references to prevent mutation of elements (which would
invalidate the element's hash position).  In map mode, `iterator` returns
`pair<const Key, Value>&` — the key is const to prevent hash corruption,
while the value remains mutable through the iterator.

**Invalidation:** All iterators are invalidated by any insertion that triggers
a rehash and by `rebuild_tombstones_same_capacity()`. `erase` invalidates only
the iterator to the erased element. `clear` invalidates all iterators.
`find` and `contains` do not invalidate iterators.

### Pointer & iterator stability

Element pointers, references, and iterators identify slots in the current table.
Lookup and insert/`try_emplace` without rehash preserve existing slots; rehash,
reserve growth, `clear()`, destruction, and erasing the pointed-to element
invalidate them.  See the canonical
[cross-container stability table](ALLOCATORS.md#container-pointer-and-iterator-stability);
this stability does not imply `chain`-style stable pointers across rehash.

## Data Members

| Field | Type | Bytes (64-bit) | Purpose |
|-------|------|----------------|---------|
| `alloc_` | `Alloc*` | 8 | Page allocator (non-owning) |
| `ctrl_` | `uint8_t*` | 8 | Control byte array |
| `entries_` | `entry_t*` | 8 | Entry array |
| `size_` | `size_t` | 8 | Live entries |
| `capacity_` | `size_t` | 8 | Total slots (always a power of 2) |
| `tombstones_` | `size_t` | 8 | Deleted slot count |
| `alloc_bytes_` | `size_t` | 8 | Exact returned page byte count |
| `growth_allowed_` | `bool` | 1 (+ padding) | Fixed/growable policy |

Use `sizeof(hash_map<...>)` for the target ABI rather than relying on a fixed
byte total.

## Destruction and Trivial Types

When `entry_t` is trivially destructible (e.g., `pair<uint64_t, uint32_t>`
or any scalar set), the destructor loop in `clear`, `erase`, `rehash`, and
`~hash_map` is compiled out entirely.  Only the `memset` of control bytes
and the `page_allocator::deallocate` call remain.

## Complexity

| Operation | Expected | Worst case |
|-----------|----------|------------|
| `find` / `contains` | O(1) | O(n) (degenerate hash) |
| `insert` (no rehash) | O(1) | O(n) |
| `insert` (with rehash) | O(n) amortized O(1) | O(n) |
| `erase` | O(1) | O(n) |
| `clear` | O(n) or O(1) if trivially destructible | O(n) |
| `reserve` | O(n) (rehash) | O(n) |
| same-capacity tombstone rebuild | O(capacity) typical | O(capacity × tombstones) |
| iteration (full) | O(capacity) | O(capacity) |

With a 75% max load factor and a well-distributed hash, expected probe
length is ~1.5 for successful lookups and ~4 for unsuccessful lookups
(Knuth, The Art of Computer Programming, Vol. 3, Sec. 6.4).

## Space Overhead

Per slot: 1 byte ctrl + `sizeof(entry_t)`.
The actual allocation and requirement record round the combined table to whole
`Alloc::page_size` pages, which matters most for very small tables.

For `hash_map<uint64_t, uint32_t>` (`entry_t` = `pair<const uint64_t, uint32_t>`
= 12 bytes, padded to 16 with alignment):

| Entries | Capacity | Ctrl | Entries | Total | Overhead |
|---------|----------|------|---------|-------|----------|
| 1K | 2,048 | 2 KiB | 32 KiB | 34 KiB | ~34 B/entry |
| 100K | 131,072 | 128 KiB | 2 MiB | ~2.1 MiB | ~22 B/entry |
| 1M | 2,097,152 | 2 MiB | 32 MiB | ~34 MiB | ~34 B/entry |

The 25% slack (max 75% load) is the dominant overhead source, not the
control bytes.

## Design Rationale: Why Not chain_allocator

`chain_allocator` manages a heap of variable-sized allocations within
pages, using intrusive free nodes stored inside freed regions.  Each free
node carries two LLRB tree links (size-ordered and address-ordered).
This is ideal for containers like `chain` that make many small,
independent allocations of varying sizes.

A hash table's allocation pattern is fundamentally different: one large
flat array, replaced atomically on rehash.  chain_allocator's overhead
for this pattern:

- **Free node size floor:** freed regions smaller than `sizeof(free_node)`
  (~48 bytes) cannot be tracked — lost until the page is fully empty.
- **Dual LLRB traversal** on every allocate and deallocate.
- **Per-page counters** (32 bytes/page) for tracking partial page usage.
- **No benefit:** the hash table never has multiple live allocations to
  coalesce or best-fit among.

`page_allocator::allocate` / `deallocate` is a bitmap CAS — the right
granularity for a table that lives and dies as a single contiguous region.

## Thread Safety

`hash_map` is not thread-safe.  Concurrent reads (find, contains,
iteration) are safe, but any mutation (insert, try_emplace, erase,
clear, reserve) concurrent with any other operation is a data race.
External synchronization is required for concurrent access patterns.
