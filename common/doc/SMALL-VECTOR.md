# Small Vector

`ogi::small_vector<T, N, Alloc>` is a move-only contiguous array with `N`
elements of inline capacity and an explicitly bound `ChainAllocator` for
growth. It favors planned mutation over compatibility with `std::vector`:
self-referencing arguments are rejected by the ordinary API, intentional
self-copy is named, and fallible no-grow operations never acquire storage.

## Storage and lifetime

```cpp
template <class T, size_t N, ChainAllocator Alloc>
class small_vector;
```

Up to `N` elements occupy aligned storage inside the vector. The first operation
that needs more than `N` elements acquires an at-least byte extent from
`Alloc`; all live elements are move-constructed into it and the former
objects are destroyed. Later growth doubles the requested element capacity
until it covers the admitted operation. If the allocator lends more complete
elements than requested, that surplus becomes visible `capacity()`.

The allocator's exact returned byte count is retained and returned on later
growth or destruction. `N == 0` is supported. A default-constructed vector has
no bound allocator and can be used only while an operation fits inline; bind an
allocator with the explicit constructor or move-assign a bound vector before
growth.

Copy construction and copy assignment of the container are deleted. Moving a
heap-backed vector transfers its extent; moving an inline vector
move-constructs its live elements. Element construction and movement happen in
`noexcept` container operations, so element operations used by a call must not
throw.

## Aliasing policy

The ordinary mutating construction surfaces have one rule: an argument whose
address lies in the vector's live element range is a contract error and traps
before allocation, movement, shifting, destruction, or size change. This
applies to:

- lvalue and rvalue `push_back`;
- `emplace_back` and `try_emplace_back_no_grow` arguments;
- lvalue and rvalue `insert` and positional `emplace` arguments;
- `resize(n, value)` when it would append values; and
- any source range overlapping live storage in append/assign operations.

The policy is identical with spare capacity and across growth. It avoids a
hidden temporary and makes a port from `std::vector` surface its aliasing
assumption explicitly.

Intentional self-copy uses an index operation:

```cpp
T&       push_back_copy_at(size_type source_index) noexcept;
iterator insert_copy_at(const_iterator position,
                        size_type source_index) noexcept;
void     resize_copy_at(size_type new_size,
                        size_type source_index) noexcept;
```

These functions validate the source index and copy the source to stack scratch
before any relocation or suffix shift. They therefore preserve the original
value whether the source lies before, inside, or after the shifted range. They
require a copy-constructible `T`. No caller-asserted `noalias` tag is exposed:
the existing constant-time address/range checks have no measured cost that
justifies a second unsafe surface.

## Bulk and planned-capacity operations

The growing bulk surfaces are:

```cpp
void append_range(T const* source, size_t count) noexcept;
void assign_range(T const* source, size_t count) noexcept;

template <size_t Bits>
void append_range(span<const T, Bits> source) noexcept;
template <size_t Bits>
void assign_range(span<const T, Bits> source) noexcept;
```

`append_range` admits the full `size() + count` before constructing the range.
`assign_range` validates a non-overlapping source and ensures capacity before
destroying the old sequence. Both trap on an unrepresentable count, arithmetic
overflow, null nonempty source, or overlap with live storage.

Capacity planning and fallible growth use the shared resource vocabulary:

```cpp
static expected<resource_requirements, resource_errc>
requirements_for_capacity(size_t count) noexcept;

expected<void, resource_errc> try_reserve(size_type count) noexcept;
void reserve_or_trap(size_type count) noexcept;
void reserve(size_type count) noexcept;
```

For `count <= N`, the requirement has zero backing bytes but records the
logical object/slot count. Beyond inline capacity it records the checked
minimum `count * sizeof(T)` allocator request and `alignof(T)`. An at-least
allocator can expose more capacity than requested; that allocator-domain
surplus is not an additional hidden request by the vector. `try_reserve` first
acquires the replacement extent and only then moves elements, so exhaustion
leaves data, size, capacity, and allocator ownership unchanged. In-tree
allocators use their fallible admission entry point.

Mutation variants are explicitly no-grow and return `resource_errc`:

```cpp
expected<void, resource_errc> try_push_back_no_grow(T const&) noexcept;
expected<void, resource_errc> try_push_back_no_grow(T&&) noexcept;

template <class... Args>
expected<T*, resource_errc> try_emplace_back_no_grow(Args&&...) noexcept;

expected<void, resource_errc> try_append_range_no_grow(
    T const* source, size_t count) noexcept;
expected<void, resource_errc> try_assign_range_no_grow(
    T const* source, size_t count) noexcept;

expected<void, resource_errc> try_resize_no_grow(size_type count) noexcept;
expected<void, resource_errc> try_resize_no_grow(
    size_type count, T const& value) noexcept;

template <class... Args>
expected<iterator, resource_errc> try_emplace_no_grow(
    const_iterator position, Args&&...) noexcept;
expected<iterator, resource_errc> try_insert_no_grow(
    const_iterator position, T const&) noexcept;
expected<iterator, resource_errc> try_insert_no_grow(
    const_iterator position, T&&) noexcept;
```

Span overloads exist for both bulk no-grow calls. These operations never call
the allocator. They compare the exact complete-operation requirement against
current capacity first. Unrepresentable arithmetic returns
`arithmetic_overflow`; a null nonempty source or invalid position returns
`invalid_region`; self-alias returns `region_overlap`; and insufficient
capacity returns `capacity_exhausted`. Every error is reported before element
construction, movement, destruction, or size change.

This gives a planned caller a simple pattern:

```cpp
auto admitted = v.try_reserve(planned_capacity); // preparation phase
if (!admitted) return admitted;
// seal
if (auto appended = v.try_append_range_no_grow(batch, batch_count);
    !appended) {
  // explicit admission failure; no allocation or partial append occurred
}
```

## Invalidation and concurrency

Growth invalidates every pointer, reference, and iterator. Append or growth
within current capacity preserves references to the existing prefix.
Insertion and erasure shift the suffix and invalidate affected references even
without growth. `clear()` and destruction invalidate all live elements.

`small_vector` is not internally synchronized. Concurrent mutation, or access
concurrent with mutation, requires caller-provided serialization.
