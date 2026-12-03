# Sparse Matrix: CSR Linear Algebra

**Header:** `<ogi/sparse_matrix.hpp>`

`sparse_matrix<T, CA>` is a move-only Compressed Sparse Row (CSR) matrix over a
`Semiring` value type `T` and an allocator type `CA` satisfying the
`ChainAllocator` concept.  Its three CSR arrays are stored in `small_vector`
instances, so the storage exposed by the accessors is contiguous whenever it is
observed.  There is no deferred compaction step.

---

## Template Parameters

| Parameter | Constraint | Meaning |
|-----------|------------|---------|
| `T` | `Semiring` | Value type for nonzero entries. |
| `CA` | `ChainAllocator` | Allocator used by the three `small_vector` CSR arrays. |

---

## Data Structures

### `triplet<T>`

```cpp
template <class T>
struct triplet {
  uint32_t row;
  uint32_t col;
  T        val;
};
```

Coordinate-format input entry used by `from_triplets`.

### `sparse_matrix<T, CA>`

The current implementation stores exactly these CSR arrays:

```cpp
template <Semiring T, ChainAllocator CA>
class sparse_matrix {
  CA*                          alloc_;
  uint32_t                     nrows_;
  uint32_t                     ncols_;
  small_vector<uint32_t, 0, CA> row_ptr_; // size nrows + 1
  small_vector<uint32_t, 0, CA> col_idx_; // size nnz
  small_vector<T, 0, CA>        values_;  // size nnz
};
```

**Canonical CSR invariants:** `row_ptr_.size() == nrows_ + 1`;
`row_ptr_[0] == 0`; row pointers are non-decreasing and never exceed `nnz()`;
`row_ptr_[nrows_] == nnz()`; `col_idx_.size() == values_.size()`; every column
is less than `ncols_`; and columns are strictly increasing within each row.
Matrices constructed from triplets merge duplicate `(row, col)` entries by
semiring addition.

Both dimensions are limited to `UINT32_MAX - 1`, so a `dimension + 1`
row-pointer count is representable.  `nnz` is limited to `UINT32_MAX`.
`max_dimension()` and `max_nnz()` expose those limits.

**Move-only semantics:** move construction and move assignment are defaulted.
Copy construction and copy assignment are deleted.

---

## Public API

### Construction

```cpp
sparse_matrix() noexcept;

sparse_matrix(CA& alloc, uint32_t nrows,
              uint32_t ncols) noexcept;

sparse_matrix(CA& alloc, uint32_t nrows,
              uint32_t ncols,
              small_vector<uint32_t, 0, CA>&& rp,
              small_vector<uint32_t, 0, CA>&& ci,
              small_vector<T, 0, CA>&& v) noexcept;

sparse_matrix(trusted_unchecked_csr_t, CA& alloc,
              uint32_t nrows, uint32_t ncols,
              small_vector<uint32_t, 0, CA>&& rp,
              small_vector<uint32_t, 0, CA>&& ci,
              small_vector<T, 0, CA>&& v) noexcept;
```

The `(alloc, nrows, ncols)` constructor creates a zero matrix with
`nrows + 1` row pointers, all set to zero.  The raw-CSR constructor takes
ownership of the three supplied arrays.  The normal raw-CSR constructor scans
and validates every canonical invariant before moving any source vector;
invalid input traps with the caller's vectors untouched.

Passing the explicit `trusted_unchecked_csr` tag skips the O(nnz) validation.
It is only for CSR already proved by the caller; violating any invariant on
this path makes subsequent use undefined.  Library algorithms use this tag
only for canonical arrays they have just produced.

### Accessors

| Method | Return | Description |
|--------|--------|-------------|
| `nrows()` | `uint32_t` | Row count. |
| `ncols()` | `uint32_t` | Column count. |
| `nnz()` | `size_t` | Number of stored nonzero entries. |
| `row_ptr()` | `const small_vector<uint32_t, 0, CA>&` | CSR row pointers. |
| `col_idx()` | `const small_vector<uint32_t, 0, CA>&` | Column indices. |
| `values()` | `const small_vector<T, 0, CA>&` | Nonzero values. |

### Modifiers

```cpp
void linearize() noexcept;
```

`linearize()` is a no-op.  The CSR arrays are already `small_vector` instances
with contiguous storage.

### Pointer & iterator stability

The public stability contract follows the canonical
[cross-container stability table](ALLOCATORS.md#container-pointer-and-iterator-stability).
`row_ptr()`, `col_idx()`, and `values()` expose const `small_vector` arrays, so
pointers, references, and iterators into those arrays follow `small_vector`
invalidation rules.  `linearize()` does not invalidate anything because it is a
no-op; moving or destroying the matrix invalidates references to its array
subobjects.

### Comparison

```cpp
friend bool operator==(const sparse_matrix& a,
                       const sparse_matrix& b) noexcept;
```

Compares dimensions, row pointers, column indices, and values.

---

## Free Functions

### Planned workspace API

```cpp
template <Semiring T>
expected<resource_requirements, resource_errc>
from_triplets_workspace_requirements(size_t triplet_count) noexcept;

template <Semiring T, ChainAllocator CA>
expected<resource_requirements, resource_errc>
transpose_workspace_requirements(const sparse_matrix<T, CA>&) noexcept;
template <Semiring T, ChainAllocator CA>
expected<resource_requirements, resource_errc>
spmm_workspace_requirements(const sparse_matrix<T, CA>& lhs,
                            const sparse_matrix<T, CA>& rhs) noexcept;
template <Semiring T, ChainAllocator CA>
expected<resource_requirements, resource_errc>
add_workspace_requirements(const sparse_matrix<T, CA>& lhs,
                           const sparse_matrix<T, CA>& rhs) noexcept;
```

Each query has a distinct typed `borrowed_region` tag. Triplet construction
needs `triplet_count` temporary triplets. Transpose needs column counts plus
temporary output columns and values. Planned SpMM needs `rhs.ncols()` marks,
touched-column indices, and accumulators. Addition is a sorted two-way merge
and has a zero-byte workspace requirement.

```cpp
try_from_triplets_planned(alloc, rows, columns, trips, count, workspace);
try_transpose_planned(matrix, alloc, workspace);
try_spmm_planned(lhs, rhs, alloc, workspace);
try_add_planned(lhs, rhs, alloc); // zero-byte workspace by default
```

These calls return `expected<sparse_matrix<T, CA>, resource_errc>`. They
validate dimensions, pointer/count pairs, shape, checked arithmetic, exact
workspace size/alignment, and physical disjointness from input before
requesting any result storage. A one-byte-short or overlapping workspace thus
leaves the allocator and inputs untouched. Output CSR arrays are reserved
before their first write; a later allocator rejection destroys the unpublished
partial result and returns its ownership. Planned SpMM and addition make a
counting pass, reserve the exact output nnz, then emit with no-grow writes.

Supplied workspace removes all private scratch mapping/allocation. Result
arrays still come from the explicit `CA`; callers must provision that allocator
domain as part of their runtime plan. The requirements records can be placed
directly in `runtime_resource_component` entries alongside container capacity
records.

The unprefixed `from_triplets`, `transpose`, `spmm`, and `add` names remain
compatibility adapters. Their implementations are also explicitly available
as `*_owned`; those older owning paths may create private mapped scratch and
are not valid inside a sealed planned interval.

### `from_triplets`

```cpp
template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> from_triplets(CA& alloc, uint32_t nrows,
                                   uint32_t ncols,
                                   const triplet<T>* trips,
                                   uint32_t ntrips) noexcept;
```

Constructs CSR storage from coordinate-format triplets.  The triplets are sorted
by `(row, col)`, duplicate coordinates are merged with semiring addition
(`a + b`), and the resulting arrays are returned in CSR form.  A nonzero count
requires a non-null pointer, and every row and column is bounds-checked before
scratch or result allocation.

### `transpose`

```cpp
template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> transpose(const sparse_matrix<T, CA>& A,
                               CA& alloc) noexcept;
```

Returns `A^T`.  The implementation counts column frequencies, builds the
transposed row-pointer prefix sum, and scatters the original rows into the
result.

### `spmv` (Sparse Matrix-Vector multiply)

```cpp
template <Semiring T, ChainAllocator CA>
void spmv(const sparse_matrix<T, CA>& A,
          const T* x, T* y) noexcept;
```

Computes `y = A * x` using semiring operations.  Each `y[i]` is initialized to
`T::zero()` and accumulated from row `i`.  Nonzero vector dimensions require
the corresponding `x`/`y` pointer to be non-null.

### `spmm` (Sparse Matrix-Matrix multiply)

```cpp
template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> spmm(const sparse_matrix<T, CA>& A,
                          const sparse_matrix<T, CA>& B,
                          CA& alloc) noexcept;
```

Computes `C = A * B`.  `B` is pre-extracted into temporary raw arrays for direct
row access, and each output row uses a `flat_map` accumulator to merge entries by
semiring addition.  Entries equal to `T::zero()` are dropped from the result.
The hard precondition is `A.ncols() == B.nrows()`.  Before allocating result
storage, an exact candidate-work upper bound is accumulated with checked
arithmetic and must fit the 32-bit CSR offset domain.

### `add` (element-wise addition)

```cpp
template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> add(const sparse_matrix<T, CA>& A,
                         const sparse_matrix<T, CA>& B,
                         CA& alloc) noexcept;
```

Computes `C = A + B` by merge-joining sorted column indices within each row.
Entries whose sum is `T::zero()` are omitted.  Both dimensions must match; the
sum of input nnz counts is admitted against the output offset domain before
result allocation.

The owning compatibility paths check temporary byte-count arithmetic before
mapping scratch. Their private scratch representation is `mapped_region<32>`,
so they trap before acquisition when a request exceeds that byte domain. Use
the planned API above whenever private mapping is forbidden.

---

## Complexity Summary

| Operation | Time | Space | Notes |
|-----------|------|-------|-------|
| `from_triplets` | O(ntrips log ntrips) | O(ntrips) | Sort-dominated; duplicates merged. |
| `transpose` | O(nnz + ncols) | O(nnz + ncols) | Column-frequency scatter. |
| `spmv` | O(nnz) | O(1) extra | Writes directly to the output array. |
| planned `spmm` | O(candidate products + sum of touched-column sorts + ncols_B) | O(ncols_B + nnz_C) | Caller workspace; two passes for exact output. |
| owning `spmm` | O(nnz_A * average referenced row width of B) | O(nnz_B + nnz_C) | Compatibility `flat_map` accumulator. |
| `add` | O(nnz_A + nnz_B) | O(nnz_C) | Sorted merge per row. |
| `linearize` | O(1) | O(1) | No-op; storage is already contiguous. |

---

## Test Expectations

- Transpose identity: `A^T^T == A`.
- Transpose of product: `(AB)^T == B^T A^T`.
- SpMV on small matrices against manual computation.
- Checked raw-CSR rejection and checked/trusted equivalence on valid input.
- Triplet bounds, dimension mismatch, scratch arithmetic, and nnz narrowing
  rejection in both Debug and Release.
- `from_triplets` duplicate merging via semiring addition.

---

## Typical Uses

- Boundary/operator-style matrix assembly.
- Laplacian-style expressions such as `B_k^T B_k + B_{k+1} B_{k+1}^T`.
- Sparse linear-algebra kernels over custom semiring element types.
