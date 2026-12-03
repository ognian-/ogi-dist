# u8text: UTF-8 Text Container

`ogi::u8text<A>` is a UTF-8 text container backed by `chain<uint8_t>`.
It stores text as a sequence of UTF-8 code units and provides
bidirectional iteration over Unicode code points.  The container follows
the View Pattern: a tag type (`u8text<A>`) carries the allocator
parameter, while `storage` and `interface` specializations provide the
data layout and public API.

## Template Parameters

| Parameter | Constraint | Example |
|-----------|------------|---------|
| `A` | `PageAllocator` | `page_allocator<32, 14>` |

## Design Overview

```
u8text<A>          tag — carries allocator type
    |
storage<u8text<A>> data — chain_allocator + chain<uint8_t>
    |
interface<u8text<A>> API — capacity, element access, iterators, modifiers
    |
view<u8text<A>, Loc> handle — locator + inherited interface
```

Text is stored as a flat sequence of UTF-8 code units (`uint8_t`) in a
`chain`.  The chain's rope-of-pieces structure provides O(1) amortized
`push_back` and dense storage with near-zero per-element overhead.

The iterator layer decodes UTF-8 on dereference, presenting the text as
a sequence of `code_point` (`uint32_t`) values.  All mutations that
accept code points encode them internally; the caller never needs to know
the UTF-8 wire format.

## Storage

```cpp
template <Specialization<^^u8text> T>
struct storage<T> {
  A*               alloc_;       // non-owning
  A::page_t        meta_page_;   // metadata pages for chain_allocator
  chain_allocator  chain_alloc_; // byte-granular allocator
  chain<uint8_t>   data_;        // UTF-8 code units
};
```

Construction requires a `PageAllocator` reference and a base address
(from a `mapped_region`).  The storage allocates metadata pages from the
page allocator and initialises a `chain_allocator` on top of them.

**Lifetime:** The storage does not own the allocator.  The destructor
clears the chain and deallocates the metadata pages.  Both copy and move are
deleted: the chain and chain allocator contain pointers into the enclosing
storage, so a memberwise move would leave dangling internal ownership links.
Move a locator/view handle when a relocatable handle is needed; keep the
underlying storage at a stable address.

## Public Interface

### Construction

Construction happens through `view<u8text<A>, Loc>`:

```cpp
// Typical setup
using alloc_t  = page_allocator<32, 14>;
using txt_t    = u8text<alloc_t>;
using storage_t = storage<txt_t>;
using view_t   = view<txt_t, locate_ref<storage_t>>;

mapped_region<32> region{size_t{1} << 32};
alloc_t alloc{metadata, region.as_span().data};
storage_t st{alloc, region.as_span().data};
view_t v{locate_ref<storage_t>{st}};
```

### Capacity

```cpp
bool          empty()  const noexcept;  // O(1)
magic::size_t size()   const noexcept;  // O(1) — byte count
magic::size_t capacity() const noexcept; // O(1) — planned byte capacity
magic::size_t length() const noexcept;  // O(n) — code point count
static expected<resource_requirements, resource_errc>
              requirements_for_capacity(magic::size_t bytes) noexcept;
expected<void, resource_errc> try_reserve(magic::size_t bytes) noexcept;
void          reserve(magic::size_t bytes) noexcept;
```

`size()` returns the number of stored UTF-8 bytes.  `length()` returns
the number of Unicode code points by scanning for lead bytes.  For
ASCII-only text, `size() == length()`.

### Element Access

```cpp
code_point front() const noexcept;  // first code point
code_point back()  const noexcept;  // last code point
```

Precondition: the container is not empty.

### Iterators

```cpp
iterator       begin()  noexcept;  // O(1)
iterator       end()    noexcept;  // O(1)
const_iterator begin()  const noexcept;
const_iterator end()    const noexcept;
```

Iterators are bidirectional over code points.  See the Iterator section
below.

### Modifiers

```cpp
// byte-level (FormatOutput compatible)
void push_back(code_unit v);

// code-point-level
void append(code_point cp);
void append(const char* s);
void append(const char* s, magic::size_t n);

expected<void, resource_errc> try_push_back_no_grow(code_unit) noexcept;
expected<void, resource_errc> try_append_no_grow(code_point) noexcept;
expected<void, resource_errc> try_append_no_grow(const char*) noexcept;
expected<void, resource_errc> try_append_no_grow(
    const char*, magic::size_t n) noexcept;

// removal
void     pop_back()  noexcept;
void     pop_front() noexcept;
iterator erase(iterator pos) noexcept;
iterator erase(iterator first, iterator last) noexcept;

// bulk
void clear() noexcept;
```

**push_back** appends a single UTF-8 byte.  The caller is responsible
for producing valid sequences.  This is the low-level entry point used by
`ogi::format()` and other `FormatOutput` consumers.

**append(code_point)** encodes a Unicode code point into 1--4 bytes and
appends them.  Traps on invalid code points (> U+10FFFF or surrogates
U+D800..U+DFFF).

**append(const char\*)** appends a null-terminated string.  The pointer must
be non-null and the string must contain valid UTF-8.  The implementation first
measures the byte length and then delegates to the known-length overload once.

**append(const char\*, n)** appends exactly `n` bytes.  The byte range must
contain valid UTF-8.  `append(nullptr, 0)` is accepted as a no-op; for
`n != 0`, `s != nullptr` is a precondition.  Known-length byte append forwards
the contiguous payload to the underlying `chain<uint8_t>::append_range`, so it
uses the chain bulk append path rather than one mutation per byte.

`requirements_for_capacity` and `try_reserve` forward to the underlying
chain's checked tail-capacity plan. After preparation, the `*_no_grow` calls
perform no allocator request. They admit the complete encoded code point or
byte range before appending anything and return `capacity_exhausted`,
`invalid_region`, `region_overlap`, `policy_mismatch`, or
`arithmetic_overflow` with the text unchanged. The counted byte overload is
the bounded planned surface; the null-terminated overload must first scan for
its terminator and therefore has no independent input-length bound.

**pop_back / pop_front** remove the last / first code point.
Precondition: the container is not empty.

**erase(pos)** removes the code point at `pos` and returns an iterator
to the next code point.

**erase(first, last)** removes all code points in `[first, last)` and
returns an iterator to the element after the erased range.

**clear** destroys all content.

### Comparison

```cpp
friend bool operator==(const auto& a, const auto& b) noexcept;
```

Compares two text views for equality.  Returns `false` immediately if
byte sizes differ (O(1) fast path), then compares the underlying UTF-8
byte sequences (O(n)).  This is correct because valid UTF-8 has a unique
encoding per string.  `operator!=` is synthesized.

## Iterator

`interface<T>::iter<Const>` is a bidirectional iterator over Unicode code
points.

| Operation | Complexity | Notes |
|-----------|------------|-------|
| `*it` | O(1) | Decodes 1--4 bytes to `code_point` (uint32_t) |
| `++it` | O(1) | Advances by UTF-8 sequence length |
| `--it` | O(1) | Scans backward for lead byte |
| `it == jt` | O(1) | Compares underlying byte positions |

The iterator stores a byte-level chain iterator internally.  Increment
uses `seq_len()` to skip the correct number of code units.  Decrement
scans backward past continuation bytes (`10xxxxxx`).

**Const conversion:** A mutable iterator implicitly converts to a const
iterator.

**Invalidation:**
- `push_back`, `append`: existing iterators remain valid.
- `erase`, `pop_back`, `pop_front`: iterators to erased elements are
  invalidated.
- `clear`: all iterators are invalidated.

## Pointer & iterator stability

`u8text` exposes code points by value rather than by pointer.  Its UTF-8 byte
storage is `chain<uint8_t>`, so appends preserve existing byte positions, while
erase/pop invalidates erased code points and `clear()` invalidates all content;
underlying chain iterator caveats still apply.  See the canonical
[cross-container stability table](ALLOCATORS.md#container-pointer-and-iterator-stability)
and the chain [Pointer Stability Contract](CHAIN.md#pointer-stability-contract).

## UTF-8 Encoding

| Code point range | Byte 1 | Byte 2 | Byte 3 | Byte 4 | Length |
|-----------------|--------|--------|--------|--------|--------|
| U+0000..U+007F | `0xxxxxxx` | | | | 1 |
| U+0080..U+07FF | `110xxxxx` | `10xxxxxx` | | | 2 |
| U+0800..U+FFFF | `1110xxxx` | `10xxxxxx` | `10xxxxxx` | | 3 |
| U+10000..U+10FFFF | `11110xxx` | `10xxxxxx` | `10xxxxxx` | `10xxxxxx` | 4 |

The `append(code_point)` method encodes using the shortest valid
representation.  The iterator's `operator*` decodes by extracting
data bits from the lead byte and combining continuation bytes via
`(cp << 6) | (byte & 0x3F)`.

## FormatOutput Integration

`u8text` satisfies the `FormatOutput` concept via `push_back(uint8_t)`:

```cpp
template <class Out>
concept FormatOutput =
    requires(Out& out, magic::uint8_t v) { out.push_back(v); };
```

This allows `ogi::format(view, fmt, args...)` to write formatted text
directly into a `u8text` view.

## Complexity

| Operation | Time |
|-----------|------|
| `empty` | O(1) |
| `size` | O(1) |
| `length` | O(n) where n = byte count |
| `front` / `back` | O(1) |
| `begin` / `end` | O(1) |
| `push_back` | O(1) amortized |
| `append(code_point)` | O(1) amortized |
| `append(const char*)` | O(k) to measure plus bulk byte append |
| `append(const char*, k)` | O(k + chunks); contiguous bytes forward to `chain::append_range` |
| `pop_back` / `pop_front` | O(1) amortized |
| `erase(pos)` | O(1) amortized |
| `erase(first, last)` | O(k) where k = bytes erased |
| `clear` | O(n) |
| `operator==` | O(n), O(1) if byte sizes differ |

## Thread Safety

`u8text` is not thread-safe.  Concurrent reads (`empty`, `size`,
`length`, `front`, `back`, iteration) are safe, but any mutation
concurrent with any other operation is a data race.  External
synchronization is required for concurrent access patterns.
