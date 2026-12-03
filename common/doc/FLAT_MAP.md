# Flat Map

`ogi::flat_map<Key, Value, Alloc>` is a sorted associative container backed
by contiguous `small_vector<entry_t, 0, Alloc>` storage.  It maintains elements
in key order with binary-search lookup and vector insertion.  When `Value` is
omitted (the default), it operates as a flat set.  The convenience alias
`ogi::flat_set<Key, Alloc>` is provided for set mode.

Allocator behavior follows the extent-lending contract in
[ALLOCATORS.md](ALLOCATORS.md).  When the allocator returns more bytes than the
requested minimum, `flat_map` absorbs the surplus as vector capacity.  With the
default slab-enabled `chain_allocator`, that surplus is bounded by the selected
small-object size class for small maps rather than by the backing page size.

## Template Parameters

| Parameter | Constraint | Default |
|-----------|------------|---------|
| `Key` | `TotallyOrdered<Key>` | |
| `Value` | | `detail::flat_set_tag` (set mode) |
| `Alloc` | `ChainAllocator` | `chain_allocator<page_allocator<32, 14>>` |

The default allocator is `chain_allocator`, but `flat_map` stores its entries
contiguously through `small_vector<entry_t, 0, Alloc>` rather than as a
rope-backed chain.

## Map / Set Unification

Set mode is selected by omitting the `Value` parameter (which defaults to
an internal tag type `detail::flat_set_tag`):
- `entry_t` is `Key`.
- `is_set` is `true`.
- Only `insert(const Key&)` is available.
- Iterator dereference returns `const Key&` to prevent mutation of set
  elements.

When `Value` is explicitly provided (even if `Value` equals `Key`):
- `entry_t` is `pair<const Key, Value>`.
- `is_set` is `false`.
- `insert(Key, Value)` and `try_emplace(Key, Args...)` are available.
- Iterator dereference returns `pair<const Key, Value>&` -- the key is
  immutable to prevent ordering corruption, while the value is mutable.

This means `flat_map<int, int>` works as a map (key and value may share
the same type).

Key extraction uses a partial specialization (`detail::flat_map_key`),
the same pattern as `hash_map`.

## Storage

All elements live in `small_vector<entry_t, 0, Alloc>` contiguous storage.
`small_vector` manages allocation, deallocation, and capacity growth.  Because
Ogi allocators lend extents, an oversized `chain_allocator` return becomes
ordinary vector capacity until the vector is destroyed or reallocates.
`small_vector` remembers the allocator's exact returned byte count separately
from element capacity, so any class-sized surplus is returned with the same
byte count even when it is not an exact multiple of `sizeof(entry_t)`.

Elements are kept in sorted key order.  Insertion finds the correct position
via `lower_bound`, shifts the contiguous vector suffix, and constructs the new
entry in place.

## Bulk Build

For whole-map construction or replacement, `flat_map` exposes explicit sorted
and unsorted builders:

```cpp
struct sorted_unique_t {};
struct sorted_t {};
struct unsorted_t {};
inline constexpr sorted_unique_t sorted_unique{};
inline constexpr sorted_t        sorted{};
inline constexpr unsorted_t      unsorted{};

template <Range R>
static flat_map from_sorted_unique(Alloc& alloc, R&& r);
template <Range R>
static flat_map from_sorted(Alloc& alloc, R&& r);
template <Range R>
static flat_map from_unsorted(Alloc& alloc, R&& r);

template <Range R>
void assign_sorted_unique(R&& r);
template <Range R>
void assign_sorted(R&& r);
template <Range R>
void assign_unsorted(R&& r);
```

`from_*` constructs a new container backed by `alloc`.  `assign_*` clears and
rebuilds the current container, invalidating all iterators and references.
Self-build from a range that aliases the same `flat_map` is not supported; the
implementation traps for directly detectable self-ranges.

Duplicate handling matches repeated `insert`'s no-overwrite policy:

- `from_sorted_unique` / `assign_sorted_unique`: input must be strictly sorted
  by key with no duplicates.
- `from_sorted` / `assign_sorted`: input must be nondecreasing by key; adjacent
  duplicate keys are discarded, keeping the first occurrence.
- `from_unsorted` / `assign_unsorted`: input may be arbitrary; output is sorted
  by key and duplicates keep the first occurrence in original input order.

Sorted builders append final entries once after validating source order.  The
unsorted builder stages mutable records, sorts an index vector by key and
original ordinal, deduplicates, and then appends final immutable entries.  This
avoids sorting `pair<const Key, Value>` in place and does not require final map
entries to be assignable.

## Planned capacity and canonicalization

```cpp
static expected<resource_requirements, resource_errc>
requirements_for_capacity(size_t count) noexcept;
static expected<resource_requirements, resource_errc>
unsorted_workspace_requirements(size_t count) noexcept;

expected<void, resource_errc> try_reserve(size_t count) noexcept;

expected<void, resource_errc> try_assign_sorted_unique_no_grow(
    entry_t const* source, size_t count) noexcept;
expected<void, resource_errc> try_assign_sorted_no_grow(
    entry_t const* source, size_t count) noexcept;
expected<void, resource_errc> try_assign_unsorted_no_grow(
    entry_t const* source, size_t count,
    borrowed_region<unsorted_workspace_tag> workspace) noexcept;
expected<void, resource_errc> try_assign_unsorted_move_no_grow(
    entry_t* source, size_t count,
    borrowed_region<unsorted_workspace_tag> workspace) noexcept;
```

The sorted pointer/count calls validate capacity and the complete ordering
before clearing the old map. The unsorted calls additionally require the exact
typed workspace returned by the query. It contains `count` mutable build
records and `count` indices; sorting mutates only those indices, not caller
input. The copy spelling preserves input. The explicit move spelling may
consume input only after all capacity, region, alignment, overlap, and
workspace checks succeed.

Workspace must be physically disjoint from both source and the complete output
capacity extent. A short or overlapping workspace, bad ordering, invalid
pointer/count, arithmetic overflow, or insufficient capacity is returned
before old elements change. Successful unsorted construction keeps the first
source occurrence of each key.

## Lookup

`lower_bound` performs binary search over the contiguous sorted vector.
`find` calls `lower_bound` and checks for an exact match.  `contains` delegates
to `find`.

Lookups are O(log n).  Insert and erase remain O(n) because the contiguous
suffix must move.  This is appropriate for small collections where the constant
factors of a tree or hash table dominate; for large collections, use
`hash_map` instead.

## Public Interface

```cpp
// -- construction ----------------------------------------------------------
explicit flat_map(Alloc& alloc) noexcept;
flat_map(flat_map&&) noexcept = default;
flat_map& operator=(flat_map&&) noexcept = default;
~flat_map() noexcept;   // via small_vector destructor

// -- capacity --------------------------------------------------------------
bool          empty()    const noexcept;
magic::size_t size()     const noexcept;
magic::size_t capacity() const noexcept;
static expected<resource_requirements, resource_errc>
              requirements_for_capacity(magic::size_t count) noexcept;
static expected<resource_requirements, resource_errc>
              unsorted_workspace_requirements(magic::size_t count) noexcept;
expected<void, resource_errc> try_reserve(magic::size_t count) noexcept;
void          reserve(magic::size_t count) noexcept;

// -- element access --------------------------------------------------------
entry_t&       front() noexcept;   // const Key& in set mode
const entry_t& front() const noexcept;
entry_t&       back()  noexcept;   // const Key& in set mode
const entry_t& back()  const noexcept;

// -- lookup ----------------------------------------------------------------
iterator       lower_bound(const Key& key) noexcept;
const_iterator lower_bound(const Key& key) const noexcept;
iterator       find(const Key& key) noexcept;
const_iterator find(const Key& key) const noexcept;
bool           contains(const Key& key) const noexcept;

// -- bulk build / assignment ------------------------------------------------
template <Range R> static flat_map from_sorted_unique(Alloc& alloc, R&& r);
template <Range R> static flat_map from_sorted(Alloc& alloc, R&& r);
template <Range R> static flat_map from_unsorted(Alloc& alloc, R&& r);
template <Range R> void assign_sorted_unique(R&& r);
template <Range R> void assign_sorted(R&& r);
template <Range R> void assign_unsorted(R&& r);

// -- set modifiers (Value omitted) -----------------------------------------
iterator insert(const Key& key)                         requires is_set;
expected<pair<iterator, bool>, resource_errc>
    try_insert_no_grow(const Key& key)                  requires is_set;

// -- map modifiers (Value provided) ----------------------------------------
iterator insert(const Key& key, const Value& value)     requires (!is_set);
iterator insert(const entry_t& entry)                   requires (!is_set);
expected<pair<iterator, bool>, resource_errc>
    try_insert_no_grow(const Key&, const Value&)         requires (!is_set);
template <class... Args>
pair<iterator, bool> try_emplace(const Key& key, Args&&... args)
                                                        requires (!is_set);
template <class... Args>
expected<pair<iterator, bool>, resource_errc>
try_emplace_no_grow(const Key& key, Args&&... args)     requires (!is_set);

// -- erasure ---------------------------------------------------------------
iterator erase(const_iterator pos) noexcept;
bool     erase(const Key& key) noexcept;
void     clear() noexcept;

// -- iteration (sorted by key) ---------------------------------------------
iterator       begin()  noexcept;
iterator       end()    noexcept;
const_iterator begin()  const noexcept;
const_iterator end()    const noexcept;
const_iterator cbegin() const noexcept;
const_iterator cend()   const noexcept;

// -- comparison ------------------------------------------------------------
friend bool operator==(const flat_map&, const flat_map&) noexcept
    requires EqualityComparable<entry_t>;
friend bool operator<(const flat_map&, const flat_map&) noexcept
    requires TotallyOrdered<entry_t>;
```

**Copy is deleted.**  The container is move-only.

**insert** returns an iterator to the existing element if the key already
exists, or to the newly inserted element.  It does not overwrite existing
values.

**try_emplace** returns `{iterator, bool}` where `bool` indicates whether
insertion occurred.  The value is constructed in-place only if the key does
not already exist.

**capacity** returns the underlying `small_vector` element capacity.  It has
ordinary flat-container invalidation implications: operations that grow beyond
capacity reallocate and invalidate all iterators and references.

**clear** destroys all elements but does not deallocate the underlying
`small_vector` storage.

## Iterator

Iterators are `small_vector` iterators over contiguous storage.

In set mode, `iterator` is an alias for `const_iterator`.  Both return
`const Key&` on dereference, preventing mutation that would break sorted
order.

In map mode, `iterator` returns `pair<const Key, Value>&` (key immutable,
value mutable).  `const_iterator` returns `const pair<const Key, Value>&`.

**Invalidation:** Iterators to erased elements and all following elements are
invalidated.  `insert` and `try_emplace` may invalidate all iterators if vector
growth reallocates, and invalidate the insertion position and following
elements even without reallocation.  `clear` invalidates all iterators.

### Pointer & iterator stability

`flat_map` and `flat_set` follow the stability rules of their underlying
`small_vector<entry_t, 0, Alloc>` storage: lookup-only operations are stable,
non-growing inserts/erases preserve only the unaffected prefix, growth
invalidates all pointers/references/iterators, and whole-map assignment or
`clear()` invalidates all live entries.  See the canonical
[cross-container stability table](ALLOCATORS.md#container-pointer-and-iterator-stability).

Iteration order is sorted by key.

## Comparison

`operator==` compares element-by-element after checking sizes.  Available
when `entry_t` satisfies `EqualityComparable`.

`operator<` performs lexicographic comparison.  Available when `entry_t`
satisfies `TotallyOrdered`.

## Complexity

| Operation | Complexity |
|-----------|------------|
| `find` / `contains` | O(log n) |
| `lower_bound` | O(log n) |
| `insert` (set or map) | O(n) (binary search + vector suffix movement) |
| repeated bulk `insert` | O(n²) in the worst case for descending/unsorted loads |
| `from_sorted_unique` / `assign_sorted_unique` | O(n) |
| `from_sorted` / `assign_sorted` | O(n) |
| `from_unsorted` / `assign_unsorted` | O(n log n) plus O(n) scratch storage |
| `try_emplace` | O(n) |
| `erase` by key | O(n) (find + vector suffix movement) |
| `erase` by iterator | O(n) |
| `clear` | O(n) |
| `capacity` | O(1) |
| `front` / `back` | O(1) |
| iteration (full) | O(n) |
| `==` / `<` | O(n) |

The linear complexity is acceptable for small collections such as compact
adjacency or neighbor lists.  For large collections, prefer `hash_map`.

## Aliases

```cpp
// Set shorthand -- equivalent to flat_map<Key, detail::flat_set_tag, Alloc>
template <class Key, ChainAllocator Alloc = ...>
using flat_set = flat_map<Key, detail::flat_set_tag, Alloc>;

// Backward-compatible alias for old API
template <class Key, class Value, PageAllocator A, size_t = 1>
using flat_map_v1 = flat_map<Key, Value, chain_allocator<A>>;
```

## Thread Safety

`flat_map` is not thread-safe.  Concurrent reads (find, contains,
iteration) are safe, but any mutation (insert, try_emplace, erase, clear)
concurrent with any other operation is a data race.  External
synchronization is required for concurrent access patterns.
