# Sort

`ogi::sort_in_place` sorts a range defined by random-access iterators and makes
the mutation explicit in its name. `ogi::sort` is the compatibility spelling.
`ogi::lower_bound` performs binary search on a sorted range.  Both
operate on raw pointers and any iterator type that supports arithmetic
(`i + n`, `i - j`, `i[n]`, `i < j`).

## Public Interface

```cpp
// Sort [first, last) in ascending order.
template <typename I>
void sort_in_place(I first, I last) noexcept;

// Sort [first, last) using comp(a, b) as the strict weak ordering.
template <typename I, typename Comp>
void sort_in_place(I first, I last, Comp comp) noexcept;

// The current introsort requires no caller backing workspace.
expected<resource_requirements, resource_errc>
sort_in_place_requirements(size_t count) noexcept;

template <typename I, typename Comp>
expected<void, resource_errc> try_sort_in_place(
    I first, I last, borrowed_region<sort_in_place_workspace_tag>,
    Comp comp) noexcept;

// Return iterator to first element where !(element < value).
template <typename I, typename T>
I lower_bound(I first, I last, const T& value) noexcept;

// Return iterator to first element where !comp(element, value).
template <typename I, typename T, typename Comp>
I lower_bound(I first, I last, const T& value, Comp comp) noexcept;
```

## Algorithm

`sort_in_place` uses **introsort** — a hybrid algorithm combining three
strategies:

1. **Quicksort** as the main driver, with median-of-three pivot
   selection and Hoare-style partitioning.
2. **Heapsort** fallback when recursion depth exceeds `2 * bit_width(n)`,
   guaranteeing O(n log n) worst-case performance.
3. **Insertion sort** for partitions of 16 or fewer elements, avoiding
   recursion overhead on small ranges.

The recursive driver uses tail-call optimization: it recurses on the
smaller partition and loops on the larger, keeping stack depth O(log n).

`lower_bound` uses standard binary search, halving the range on each
step.

`sort_in_place` is **not stable**: equal elements may be reordered. Elements
must be move-constructible and move-assignable.

The workspace query returns zero backing bytes: partitioning and heap fallback
operate entirely in place. The typed workspace parameter keeps the call
composable with runtime resource plans and leaves room for alternative planned
implementations. `try_sort_in_place` rejects a reversed range with
`invalid_region` before mutation. Ordinary recursive call-stack use remains
part of the hosting thread's stack budget; the zero result refers to separate
caller workspace, not to machine stack frames.

## Complexity

| Operation | Time | Space |
|-----------|------|-------|
| `sort_in_place` / `sort` | O(n log n) guaranteed | zero backing workspace; O(log n) call stack |
| `lower_bound` | O(log n) | O(1) |

## Example

```cpp
magic::uint32_t data[] = {50, 10, 40, 20, 30};
auto sorted = ogi::try_sort_in_place(data, data + 5);
if (!sorted) return sorted;
// data is now {10, 20, 30, 40, 50}

auto it = ogi::lower_bound(data, data + 5, 25u);
// *it == 30 (first element >= 25)
```

## Thread Safety

`sort` and `lower_bound` are not thread-safe with respect to the
range being operated on.  Concurrent reads during `lower_bound` are
safe.  Any concurrent mutation during `sort` or `lower_bound` is a
data race.
