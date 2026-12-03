#pragma once

#include <ogi/flat_map.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/semiring.hpp>
#include <ogi/small_vector.hpp>
#include <ogi/sort.hpp>

namespace ogi {

template <Semiring T, ChainAllocator CA>
class sparse_matrix;

namespace detail {

inline constexpr uint32_t sparse_max_dimension = ~uint32_t{0} - 1;
inline constexpr uint32_t sparse_max_nnz = ~uint32_t{0};

inline void validate_sparse_dimensions(uint32_t nrows,
                                       uint32_t ncols) noexcept {
  if (nrows > sparse_max_dimension || ncols > sparse_max_dimension) trap();
}

inline uint32_t checked_sparse_nnz(size_t n) noexcept {
  if (n > static_cast<size_t>(sparse_max_nnz)) trap();
  return static_cast<uint32_t>(n);
}

inline size_t checked_sparse_scratch_mul(size_t a, size_t b) noexcept {
  constexpr auto size_max = ~size_t{0};
  if (b != 0 && a > size_max / b) trap();
  return a * b;
}

inline size_t checked_sparse_scratch_add(size_t a, size_t b) noexcept {
  constexpr auto size_max = ~size_t{0};
  if (a > size_max - b) trap();
  return a + b;
}

inline uint32_t checked_sparse_scratch_size(size_t bytes) noexcept {
  if (bytes > static_cast<size_t>(~uint32_t{0})) trap();
  return static_cast<uint32_t>(bytes);
}

template <class T, class Scratch>
T* scratch_alloc_array(Scratch& scratch,
                       typename Scratch::size_type n) noexcept {
  auto* p = scratch.template alloc_array<T>(n);
  if (p) OGI_UNPOISON(p, static_cast<size_t>(n) * sizeof(T));
  return p;
}

template <class T, class Scratch>
T* scratch_alloc_array_zero(Scratch& scratch,
                            typename Scratch::size_type n) noexcept {
  auto* p = scratch_alloc_array<T>(scratch, n);
  if (p) {
    for (typename Scratch::size_type i = 0; i < n; ++i)
      ::new (static_cast<void*>(p + i)) T{};
  }
  return p;
}

template <class T>
void scratch_poison_array(T* p, size_t n) noexcept {
  if (p) OGI_POISON(p, n * sizeof(T));
}

}  // namespace detail

// Opts out of raw-CSR validation.  This tag is deliberately verbose: callers
// must already have proved every invariant checked by the normal constructor.
struct trusted_unchecked_csr_t {
  explicit constexpr trusted_unchecked_csr_t() noexcept = default;
};

inline constexpr trusted_unchecked_csr_t trusted_unchecked_csr{};

// ── triplet ─────────────────────────────────────────────────────────

template <class T>
struct triplet {
  uint32_t row;
  uint32_t col;
  T val;
};

template <class T>
struct sparse_triplet_workspace_tag {};

template <class T>
struct sparse_transpose_workspace_tag {};

template <class T>
struct sparse_multiply_workspace_tag {};

template <class T>
struct sparse_add_workspace_tag {};

namespace detail {

inline constexpr expected<void, resource_errc> try_validate_sparse_dimensions(
    uint32_t nrows, uint32_t ncols) noexcept {
  if (nrows > sparse_max_dimension || ncols > sparse_max_dimension)
    return unexpected{resource_errc::policy_mismatch};
  return {};
}

template <class Element>
constexpr expected<resource_requirements, resource_errc>
sparse_array_requirements(size_t count) noexcept {
  size_t bytes{};
  if (!resource_detail::checked_multiply(count, sizeof(Element), bytes))
    return unexpected{resource_errc::arithmetic_overflow};
  return resource_requirements{
      .backing_bytes = bytes,
      .committed_bytes = bytes,
      .object_count = count,
      .slot_count = count,
      .alignment = alignof(Element),
  };
}

template <class Tag>
constexpr expected<void, resource_errc> validate_sparse_workspace(
    borrowed_region<Tag> workspace,
    const resource_requirements& required) noexcept {
  auto valid = required.validate();
  if (!valid) return unexpected{valid.error()};
  if (workspace.size() < required.backing_bytes)
    return unexpected{resource_errc::insufficient_bytes};
  if (required.backing_bytes == 0) return {};
  if (workspace.alignment() < required.alignment ||
      (reinterpret_cast<uintptr_t>(workspace.data()) &
       (required.alignment - 1)) != 0)
    return unexpected{resource_errc::invalid_alignment};
  return {};
}

inline expected<void, resource_errc> validate_sparse_disjoint_bytes(
    const void* first_pointer, size_t first_bytes, const void* second_pointer,
    size_t second_bytes) noexcept {
  if (first_bytes == 0 || second_bytes == 0) return {};
  if (first_pointer == nullptr || second_pointer == nullptr)
    return unexpected{resource_errc::invalid_region};
  auto first_begin = reinterpret_cast<uintptr_t>(first_pointer);
  auto second_begin = reinterpret_cast<uintptr_t>(second_pointer);
  if (first_bytes > UINTPTR_MAX - first_begin ||
      second_bytes > UINTPTR_MAX - second_begin)
    return unexpected{resource_errc::arithmetic_overflow};
  auto first_end = first_begin + first_bytes;
  auto second_end = second_begin + second_bytes;
  if (first_begin < second_end && second_begin < first_end)
    return unexpected{resource_errc::region_overlap};
  return {};
}

template <class Tag, Semiring T, ChainAllocator CA>
expected<void, resource_errc> validate_sparse_matrix_workspace_disjoint(
    borrowed_region<Tag> workspace,
    const sparse_matrix<T, CA>& matrix) noexcept;

template <class Tag>
class sparse_workspace_cursor {
  borrowed_region<Tag> workspace_;
  size_t offset_{};

 public:
  explicit constexpr sparse_workspace_cursor(
      borrowed_region<Tag> workspace) noexcept
      : workspace_{workspace} {}

  template <class Element>
  expected<Element*, resource_errc> try_take(size_t count) noexcept {
    size_t aligned{};
    size_t bytes{};
    size_t end{};
    if (!resource_detail::checked_align_up(offset_, alignof(Element),
                                           aligned) ||
        !resource_detail::checked_multiply(count, sizeof(Element), bytes) ||
        !resource_detail::checked_add(aligned, bytes, end))
      return unexpected{resource_errc::arithmetic_overflow};
    if (end > workspace_.size())
      return unexpected{resource_errc::insufficient_bytes};
    offset_ = end;
    if (count == 0) return static_cast<Element*>(nullptr);
    auto* result = reinterpret_cast<Element*>(workspace_.data() + aligned);
    if ((reinterpret_cast<uintptr_t>(result) & (alignof(Element) - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};
    return result;
  }
};

template <class... Parts>
constexpr expected<resource_requirements, resource_errc>
compose_sparse_workspace(Parts... parts) noexcept {
  resource_requirements result{};
  resource_errc error = resource_errc::none;
  bool good = true;
  auto compose_one = [&](const resource_requirements& part) constexpr {
    if (!good) return;
    auto composed = result.try_compose(part);
    if (!composed) {
      good = false;
      error = composed.error();
      return;
    }
    result = *composed;
  };
  (compose_one(parts), ...);
  if (!good) return unexpected{error};
  return result;
}

template <class Vec>
expected<void, resource_errc> try_sparse_reserve(Vec& vector,
                                                 size_t count) noexcept {
  using size_type = typename Vec::size_type;
  if constexpr (sizeof(size_type) < sizeof(size_t)) {
    if (count > static_cast<size_t>(~size_type{0}))
      return unexpected{resource_errc::arithmetic_overflow};
  }
  return vector.try_reserve(static_cast<size_type>(count));
}

template <class Vec, class Value>
void sparse_push_no_grow_or_trap(Vec& vector, Value&& value) noexcept {
  auto admitted = vector.try_emplace_back_no_grow(ogi::forward<Value>(value));
  detail::assert_that(admitted.has_value());
}

}  // namespace detail

// ── sparse_matrix (CSR) ─────────────────────────────────────────────

template <Semiring T, ChainAllocator CA>
class sparse_matrix {
 public:
  using value_type = T;
  using allocator_t = CA;

 private:
  CA* alloc_{};
  uint32_t nrows_{};
  uint32_t ncols_{};
  small_vector<uint32_t, 0, CA> row_ptr_;
  small_vector<uint32_t, 0, CA> col_idx_;
  small_vector<T, 0, CA> values_;

  static CA* validate_raw_before_move_(
      CA& alloc, uint32_t nrows, uint32_t ncols,
      const small_vector<uint32_t, 0, CA>& rp,
      const small_vector<uint32_t, 0, CA>& ci,
      const small_vector<T, 0, CA>& v) noexcept {
    detail::validate_sparse_dimensions(nrows, ncols);
    auto expected_rows = static_cast<size_t>(nrows) + 1;
    if (static_cast<size_t>(rp.size()) != expected_rows) trap();
    if (static_cast<size_t>(ci.size()) != static_cast<size_t>(v.size())) trap();
    auto nz = detail::checked_sparse_nnz(static_cast<size_t>(ci.size()));
    if (rp[0] != 0 || rp[nrows] != nz) trap();

    uint32_t previous = 0;
    for (uint32_t row = 0; row < nrows; ++row) {
      auto current = rp[row + 1];
      if (current < previous || current > nz) trap();
      for (uint32_t j = previous; j < current; ++j) {
        if (ci[j] >= ncols) trap();
        if (j != previous && ci[j - 1] >= ci[j]) trap();
      }
      previous = current;
    }
    return &alloc;
  }

 public:
  static constexpr uint32_t max_dimension() noexcept {
    return detail::sparse_max_dimension;
  }
  static constexpr uint32_t max_nnz() noexcept {
    return detail::sparse_max_nnz;
  }

  sparse_matrix() noexcept = default;

  sparse_matrix(CA& alloc, uint32_t nrows, uint32_t ncols) noexcept
      : alloc_{&alloc},
        nrows_{nrows},
        ncols_{ncols},
        row_ptr_{alloc},
        col_idx_{alloc},
        values_{alloc} {
    detail::validate_sparse_dimensions(nrows, ncols);
    for (uint64_t i = 0; i <= static_cast<uint64_t>(nrows); ++i)
      row_ptr_.push_back(0);
  }

  // Checked construction validates the complete canonical CSR before any
  // source vector is moved.
  sparse_matrix(CA& alloc, uint32_t nrows, uint32_t ncols,
                small_vector<uint32_t, 0, CA>&& rp,
                small_vector<uint32_t, 0, CA>&& ci,
                small_vector<T, 0, CA>&& v) noexcept
      : alloc_{validate_raw_before_move_(alloc, nrows, ncols, rp, ci, v)},
        nrows_{nrows},
        ncols_{ncols},
        row_ptr_{ogi::move(rp)},
        col_idx_{ogi::move(ci)},
        values_{ogi::move(v)} {}

  // Trusted construction skips all CSR validation.  Invalid input makes every
  // subsequent operation undefined; reserve this for caller-proven CSR.
  sparse_matrix(trusted_unchecked_csr_t, CA& alloc, uint32_t nrows,
                uint32_t ncols, small_vector<uint32_t, 0, CA>&& rp,
                small_vector<uint32_t, 0, CA>&& ci,
                small_vector<T, 0, CA>&& v) noexcept
      : alloc_{&alloc},
        nrows_{nrows},
        ncols_{ncols},
        row_ptr_{ogi::move(rp)},
        col_idx_{ogi::move(ci)},
        values_{ogi::move(v)} {}

  sparse_matrix(sparse_matrix&&) noexcept = default;
  sparse_matrix& operator=(sparse_matrix&&) noexcept = default;
  sparse_matrix(const sparse_matrix&) = delete;
  sparse_matrix& operator=(const sparse_matrix&) = delete;

  uint32_t nrows() const noexcept { return nrows_; }
  uint32_t ncols() const noexcept { return ncols_; }
  size_t nnz() const noexcept { return values_.size(); }

  const small_vector<uint32_t, 0, CA>& row_ptr() const noexcept {
    return row_ptr_;
  }
  const small_vector<uint32_t, 0, CA>& col_idx() const noexcept {
    return col_idx_;
  }
  const small_vector<T, 0, CA>& values() const noexcept { return values_; }

  // No-op: small_vector storage is always contiguous.
  void linearize() noexcept {}

  friend bool operator==(const sparse_matrix& a,
                         const sparse_matrix& b) noexcept {
    if (a.nrows_ != b.nrows_ || a.ncols_ != b.ncols_) return false;
    if (a.nnz() != b.nnz()) return false;
    auto ar = a.row_ptr_.cbegin(), br = b.row_ptr_.cbegin();
    for (; ar != a.row_ptr_.cend(); ++ar, ++br)
      if (*ar != *br) return false;
    auto ac = a.col_idx_.cbegin(), bc = b.col_idx_.cbegin();
    for (; ac != a.col_idx_.cend(); ++ac, ++bc)
      if (*ac != *bc) return false;
    auto av = a.values_.cbegin(), bv = b.values_.cbegin();
    for (; av != a.values_.cend(); ++av, ++bv)
      if (!(*av == *bv)) return false;
    return true;
  }
};

namespace detail {

template <class Tag, Semiring T, ChainAllocator CA>
expected<void, resource_errc> validate_sparse_matrix_workspace_disjoint(
    borrowed_region<Tag> workspace,
    const sparse_matrix<T, CA>& matrix) noexcept {
  size_t row_bytes{};
  size_t column_bytes{};
  size_t value_bytes{};
  if (!resource_detail::checked_multiply(matrix.row_ptr().size(),
                                         sizeof(uint32_t), row_bytes) ||
      !resource_detail::checked_multiply(matrix.col_idx().size(),
                                         sizeof(uint32_t), column_bytes) ||
      !resource_detail::checked_multiply(matrix.values().size(), sizeof(T),
                                         value_bytes))
    return unexpected{resource_errc::arithmetic_overflow};
  auto rows = validate_sparse_disjoint_bytes(
      workspace.data(), workspace.size(), matrix.row_ptr().data(), row_bytes);
  if (!rows) return rows;
  auto columns =
      validate_sparse_disjoint_bytes(workspace.data(), workspace.size(),
                                     matrix.col_idx().data(), column_bytes);
  if (!columns) return columns;
  return validate_sparse_disjoint_bytes(workspace.data(), workspace.size(),
                                        matrix.values().data(), value_bytes);
}

}  // namespace detail

// ── from_triplets ───────────────────────────────────────────────────

// Planned sparse operations expose every temporary byte through these exact
// typed workspace records.  Result CSR storage remains explicitly supplied by
// `CA`; the algorithms acquire no private scratch backing.
template <Semiring T>
[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
from_triplets_workspace_requirements(size_t triplet_count) noexcept {
  return detail::sparse_array_requirements<triplet<T>>(triplet_count);
}

template <Semiring T, ChainAllocator CA>
[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
transpose_workspace_requirements(const sparse_matrix<T, CA>& matrix) noexcept {
  if (matrix.nnz() == 0) return resource_requirements{};
  auto counts = detail::sparse_array_requirements<uint32_t>(matrix.ncols());
  auto columns = detail::sparse_array_requirements<uint32_t>(matrix.nnz());
  auto values = detail::sparse_array_requirements<T>(matrix.nnz());
  if (!counts) return unexpected{counts.error()};
  if (!columns) return unexpected{columns.error()};
  if (!values) return unexpected{values.error()};
  return detail::compose_sparse_workspace(*counts, *columns, *values);
}

template <Semiring T, ChainAllocator CA>
[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
spmm_workspace_requirements(const sparse_matrix<T, CA>& lhs,
                            const sparse_matrix<T, CA>& rhs) noexcept {
  if (lhs.ncols() != rhs.nrows())
    return unexpected{resource_errc::policy_mismatch};
  if (lhs.nnz() == 0 || rhs.nnz() == 0) return resource_requirements{};
  auto marks = detail::sparse_array_requirements<uint32_t>(rhs.ncols());
  auto touched = detail::sparse_array_requirements<uint32_t>(rhs.ncols());
  auto values = detail::sparse_array_requirements<T>(rhs.ncols());
  if (!marks) return unexpected{marks.error()};
  if (!touched) return unexpected{touched.error()};
  if (!values) return unexpected{values.error()};
  return detail::compose_sparse_workspace(*marks, *touched, *values);
}

template <Semiring T, ChainAllocator CA>
[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
add_workspace_requirements(const sparse_matrix<T, CA>& lhs,
                           const sparse_matrix<T, CA>& rhs) noexcept {
  if (lhs.nrows() != rhs.nrows() || lhs.ncols() != rhs.ncols())
    return unexpected{resource_errc::policy_mismatch};
  return resource_requirements{};
}

template <Semiring T, ChainAllocator CA>
[[nodiscard]] expected<sparse_matrix<T, CA>, resource_errc>
try_from_triplets_planned(
    CA& alloc, uint32_t nrows, uint32_t ncols, const triplet<T>* trips,
    uint32_t ntrips,
    borrowed_region<sparse_triplet_workspace_tag<T>> workspace) noexcept {
  auto dimensions = detail::try_validate_sparse_dimensions(nrows, ncols);
  if (!dimensions) return unexpected{dimensions.error()};
  if (ntrips != 0 && trips == nullptr)
    return unexpected{resource_errc::invalid_region};
  for (uint32_t i = 0; i < ntrips; ++i) {
    if (trips[i].row >= nrows || trips[i].col >= ncols)
      return unexpected{resource_errc::policy_mismatch};
  }

  auto required = from_triplets_workspace_requirements<T>(ntrips);
  if (!required) return unexpected{required.error()};
  auto workspace_valid =
      detail::validate_sparse_workspace(workspace, *required);
  if (!workspace_valid) return unexpected{workspace_valid.error()};
  size_t input_bytes{};
  if (!resource_detail::checked_multiply(static_cast<size_t>(ntrips),
                                         sizeof(triplet<T>), input_bytes))
    return unexpected{resource_errc::arithmetic_overflow};
  auto input_disjoint = detail::validate_sparse_disjoint_bytes(
      workspace.data(), workspace.size(), trips, input_bytes);
  if (!input_disjoint) return unexpected{input_disjoint.error()};

  small_vector<uint32_t, 0, CA> row_ptr{alloc};
  small_vector<uint32_t, 0, CA> col_idx{alloc};
  small_vector<T, 0, CA> values{alloc};
  auto rows_reserved = detail::try_sparse_reserve(
      row_ptr, static_cast<size_t>(nrows) + size_t{1});
  if (!rows_reserved) return unexpected{rows_reserved.error()};
  auto columns_reserved = detail::try_sparse_reserve(col_idx, ntrips);
  if (!columns_reserved) return unexpected{columns_reserved.error()};
  auto values_reserved = detail::try_sparse_reserve(values, ntrips);
  if (!values_reserved) return unexpected{values_reserved.error()};

  detail::sparse_workspace_cursor<sparse_triplet_workspace_tag<T>> cursor{
      workspace};
  auto temporary = cursor.template try_take<triplet<T>>(ntrips);
  if (!temporary) return unexpected{temporary.error()};
  for (uint32_t i = 0; i < ntrips; ++i) {
    ::new (static_cast<void*>(*temporary + i))
        triplet<T>{trips[i].row, trips[i].col, trips[i].val};
  }
  if (ntrips > 1) {
    ogi::sort_in_place(
        *temporary, *temporary + ntrips,
        [](const triplet<T>& lhs, const triplet<T>& rhs) noexcept {
          return lhs.row < rhs.row || (lhs.row == rhs.row && lhs.col < rhs.col);
        });
  }

  uint32_t current_row = 0;
  detail::sparse_push_no_grow_or_trap(row_ptr, uint32_t{0});
  for (uint32_t i = 0; i < ntrips; ++i) {
    while (current_row < (*temporary)[i].row) {
      ++current_row;
      detail::sparse_push_no_grow_or_trap(
          row_ptr, static_cast<uint32_t>(col_idx.size()));
    }
    if (i != 0 && (*temporary)[i].row == (*temporary)[i - 1].row &&
        (*temporary)[i].col == (*temporary)[i - 1].col) {
      values.back() = values.back() + (*temporary)[i].val;
    } else {
      detail::sparse_push_no_grow_or_trap(col_idx, (*temporary)[i].col);
      detail::sparse_push_no_grow_or_trap(values, (*temporary)[i].val);
    }
  }
  while (current_row < nrows) {
    ++current_row;
    detail::sparse_push_no_grow_or_trap(row_ptr,
                                        static_cast<uint32_t>(col_idx.size()));
  }

  for (uint32_t i = 0; i < ntrips; ++i) (*temporary)[i].~triplet<T>();
  return sparse_matrix<T, CA>{trusted_unchecked_csr,
                              alloc,
                              nrows,
                              ncols,
                              ogi::move(row_ptr),
                              ogi::move(col_idx),
                              ogi::move(values)};
}

template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> from_triplets_owned(CA& alloc, uint32_t nrows,
                                         uint32_t ncols,
                                         const triplet<T>* trips,
                                         uint32_t ntrips) noexcept {
  detail::validate_sparse_dimensions(nrows, ncols);
  if (ntrips != 0 && trips == nullptr) trap();
  uint32_t scratch_bytes = 0;
  if (ntrips != 0) {
    scratch_bytes =
        detail::checked_sparse_scratch_size(detail::checked_sparse_scratch_mul(
            static_cast<size_t>(ntrips), sizeof(triplet<T>)));
  }
  for (uint32_t i = 0; i < ntrips; ++i) {
    if (trips[i].row >= nrows || trips[i].col >= ncols) trap();
  }

  small_vector<uint32_t, 0, CA> rp(alloc);
  small_vector<uint32_t, 0, CA> ci(alloc);
  small_vector<T, 0, CA> v(alloc);

  if (ntrips == 0) {
    for (uint64_t i = 0; i <= static_cast<uint64_t>(nrows); ++i)
      rp.push_back(0);
    return sparse_matrix<T, CA>(trusted_unchecked_csr, alloc, nrows, ncols,
                                ogi::move(rp), ogi::move(ci), ogi::move(v));
  }

  // Sort triplets by (row, col) in a raw temporary array.
  mapped_region<32> scratch_rgn{scratch_bytes};
  bump_allocator<32> scratch{scratch_rgn.as_span()};
  auto* tmp = detail::scratch_alloc_array<triplet<T>>(scratch, ntrips);
  if (tmp == nullptr) trap();
  for (uint32_t i = 0; i < ntrips; ++i)
    new (&tmp[i]) triplet<T>{trips[i].row, trips[i].col, trips[i].val};

  ogi::sort(tmp, tmp + ntrips,
            [](const triplet<T>& a, const triplet<T>& b) noexcept {
              return a.row < b.row || (a.row == b.row && a.col < b.col);
            });

  // Build CSR from sorted triplets, merging duplicates via semiring +.
  uint32_t cur_row = 0;
  rp.push_back(0);

  for (uint32_t i = 0; i < ntrips; ++i) {
    while (cur_row < tmp[i].row) {
      ++cur_row;
      rp.push_back(detail::checked_sparse_nnz(static_cast<size_t>(ci.size())));
    }
    if (i > 0 && tmp[i].row == tmp[i - 1].row && tmp[i].col == tmp[i - 1].col) {
      v.back() = v.back() + tmp[i].val;
    } else {
      ci.push_back(tmp[i].col);
      v.push_back(tmp[i].val);
    }
  }

  while (cur_row < nrows) {
    ++cur_row;
    rp.push_back(detail::checked_sparse_nnz(static_cast<size_t>(ci.size())));
  }

  for (uint32_t i = 0; i < ntrips; ++i) tmp[i].~triplet<T>();
  detail::scratch_poison_array(tmp, static_cast<size_t>(ntrips));

  return sparse_matrix<T, CA>(trusted_unchecked_csr, alloc, nrows, ncols,
                              ogi::move(rp), ogi::move(ci), ogi::move(v));
}

template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> from_triplets(CA& alloc, uint32_t nrows, uint32_t ncols,
                                   const triplet<T>* trips,
                                   uint32_t ntrips) noexcept {
  return from_triplets_owned<T, CA>(alloc, nrows, ncols, trips, ntrips);
}

// ── transpose ───────────────────────────────────────────────────────

template <Semiring T, ChainAllocator CA>
[[nodiscard]] expected<sparse_matrix<T, CA>, resource_errc>
try_transpose_planned(
    const sparse_matrix<T, CA>& matrix, CA& alloc,
    borrowed_region<sparse_transpose_workspace_tag<T>> workspace) noexcept {
  auto required = transpose_workspace_requirements(matrix);
  if (!required) return unexpected{required.error()};
  auto workspace_valid =
      detail::validate_sparse_workspace(workspace, *required);
  if (!workspace_valid) return unexpected{workspace_valid.error()};
  auto input_disjoint =
      detail::validate_sparse_matrix_workspace_disjoint(workspace, matrix);
  if (!input_disjoint) return unexpected{input_disjoint.error()};

  auto rows = matrix.nrows();
  auto columns = matrix.ncols();
  auto nonzeros = matrix.nnz();
  small_vector<uint32_t, 0, CA> row_ptr{alloc};
  small_vector<uint32_t, 0, CA> col_idx{alloc};
  small_vector<T, 0, CA> values{alloc};
  auto rows_reserved = detail::try_sparse_reserve(
      row_ptr, static_cast<size_t>(columns) + size_t{1});
  if (!rows_reserved) return unexpected{rows_reserved.error()};
  auto columns_reserved = detail::try_sparse_reserve(col_idx, nonzeros);
  if (!columns_reserved) return unexpected{columns_reserved.error()};
  auto values_reserved = detail::try_sparse_reserve(values, nonzeros);
  if (!values_reserved) return unexpected{values_reserved.error()};

  if (nonzeros == 0) {
    for (uint64_t i = 0; i <= static_cast<uint64_t>(columns); ++i)
      detail::sparse_push_no_grow_or_trap(row_ptr, uint32_t{0});
    return sparse_matrix<T, CA>{trusted_unchecked_csr,
                                alloc,
                                columns,
                                rows,
                                ogi::move(row_ptr),
                                ogi::move(col_idx),
                                ogi::move(values)};
  }

  detail::sparse_workspace_cursor<sparse_transpose_workspace_tag<T>> cursor{
      workspace};
  auto counts = cursor.template try_take<uint32_t>(columns);
  auto temporary_columns = cursor.template try_take<uint32_t>(nonzeros);
  auto temporary_values = cursor.template try_take<T>(nonzeros);
  if (!counts) return unexpected{counts.error()};
  if (!temporary_columns) return unexpected{temporary_columns.error()};
  if (!temporary_values) return unexpected{temporary_values.error()};
  for (uint32_t i = 0; i < columns; ++i)
    ::new (static_cast<void*>(*counts + i)) uint32_t{0};
  for (size_t i = 0; i < nonzeros; ++i)
    ++(*counts)[matrix.col_idx()[static_cast<uint32_t>(i)]];

  detail::sparse_push_no_grow_or_trap(row_ptr, uint32_t{0});
  uint32_t prefix = 0;
  for (uint32_t i = 0; i < columns; ++i) {
    prefix += (*counts)[i];
    detail::sparse_push_no_grow_or_trap(row_ptr, prefix);
    (*counts)[i] = prefix - (*counts)[i];
  }

  for (uint32_t row = 0; row < rows; ++row) {
    auto begin = matrix.row_ptr()[row];
    auto end = matrix.row_ptr()[row + 1];
    for (uint32_t index = begin; index < end; ++index) {
      auto column = matrix.col_idx()[index];
      auto destination = (*counts)[column]++;
      ::new (static_cast<void*>(*temporary_columns + destination))
          uint32_t{row};
      ::new (static_cast<void*>(*temporary_values + destination))
          T{matrix.values()[index]};
    }
  }
  for (size_t i = 0; i < nonzeros; ++i) {
    detail::sparse_push_no_grow_or_trap(col_idx, (*temporary_columns)[i]);
    detail::sparse_push_no_grow_or_trap(values,
                                        ogi::move((*temporary_values)[i]));
    (*temporary_values)[i].~T();
  }
  return sparse_matrix<T, CA>{trusted_unchecked_csr,
                              alloc,
                              columns,
                              rows,
                              ogi::move(row_ptr),
                              ogi::move(col_idx),
                              ogi::move(values)};
}

template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> transpose_owned(const sparse_matrix<T, CA>& A,
                                     CA& alloc) noexcept {
  uint32_t nr = A.nrows();
  uint32_t nc = A.ncols();
  size_t nz = A.nnz();
  auto nz32 = detail::checked_sparse_nnz(nz);

  small_vector<uint32_t, 0, CA> rp(alloc);
  small_vector<uint32_t, 0, CA> ci(alloc);
  small_vector<T, 0, CA> v(alloc);

  if (nz == 0) {
    for (uint64_t i = 0; i <= static_cast<uint64_t>(nc); ++i) rp.push_back(0);
    return sparse_matrix<T, CA>(trusted_unchecked_csr, alloc, nc, nr,
                                ogi::move(rp), ogi::move(ci), ogi::move(v));
  }

  // Scratch arena for temporary arrays.
  auto scratch_bytes = detail::checked_sparse_scratch_add(
      detail::checked_sparse_scratch_add(
          detail::checked_sparse_scratch_mul(static_cast<size_t>(nc),
                                             sizeof(uint32_t)),
          detail::checked_sparse_scratch_mul(nz, sizeof(uint32_t))),
      detail::checked_sparse_scratch_add(
          detail::checked_sparse_scratch_mul(nz, sizeof(T)), alignof(T)));
  mapped_region<32> scratch_rgn{
      detail::checked_sparse_scratch_size(scratch_bytes)};
  bump_allocator<32> scratch{scratch_rgn.as_span()};

  // Count column frequencies.
  auto* cnt = detail::scratch_alloc_array_zero<uint32_t>(scratch, nc);
  if (cnt == nullptr) trap();

  for (auto it = A.col_idx().cbegin(); it != A.col_idx().cend(); ++it)
    ++cnt[*it];

  // Prefix sum -> transposed row_ptr; cnt becomes scatter cursor.
  rp.push_back(0);
  uint32_t acc = 0;
  for (uint32_t i = 0; i < nc; ++i) {
    acc += cnt[i];
    rp.push_back(acc);
    cnt[i] = acc - cnt[i];
  }

  // Allocate temporary col_idx and values arrays.
  auto* tmp_ci = detail::scratch_alloc_array<uint32_t>(scratch, nz32);
  auto* tmp_v = detail::scratch_alloc_array<T>(scratch, nz32);
  if (tmp_ci == nullptr || tmp_v == nullptr) trap();

  // Scatter: walk A row-by-row.
  auto rp_it = A.row_ptr().cbegin();
  auto a_ci = A.col_idx().cbegin();
  auto a_vi = A.values().cbegin();

  uint32_t prev = *rp_it;
  ++rp_it;
  for (uint32_t i = 0; i < nr; ++i) {
    uint32_t cur = *rp_it;
    ++rp_it;
    for (uint32_t j = prev; j < cur; ++j) {
      uint32_t c = *a_ci;
      ++a_ci;
      uint32_t pos = cnt[c]++;
      tmp_ci[pos] = i;
      new (&tmp_v[pos]) T{*a_vi};
      ++a_vi;
    }
    prev = cur;
  }

  // Push temporary arrays into result chains.
  for (uint32_t i = 0; i < nz32; ++i) ci.push_back(tmp_ci[i]);
  for (uint32_t i = 0; i < nz32; ++i) {
    v.push_back(ogi::move(tmp_v[i]));
    tmp_v[i].~T();
  }
  detail::scratch_poison_array(tmp_v, nz);
  detail::scratch_poison_array(tmp_ci, nz);
  detail::scratch_poison_array(cnt, static_cast<size_t>(nc));

  return sparse_matrix<T, CA>(trusted_unchecked_csr, alloc, nc, nr,
                              ogi::move(rp), ogi::move(ci), ogi::move(v));
}

template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> transpose(const sparse_matrix<T, CA>& matrix,
                               CA& alloc) noexcept {
  return transpose_owned(matrix, alloc);
}

// ── spmv ────────────────────────────────────────────────────────────

template <Semiring T, ChainAllocator CA>
void spmv(const sparse_matrix<T, CA>& A, const T* x, T* y) noexcept {
  if (A.ncols() != 0 && x == nullptr) trap();
  if (A.nrows() != 0 && y == nullptr) trap();
  auto rp = A.row_ptr().cbegin();
  auto ci = A.col_idx().cbegin();
  auto vi = A.values().cbegin();

  uint32_t prev = *rp;
  ++rp;
  for (uint32_t i = 0; i < A.nrows(); ++i) {
    uint32_t cur = *rp;
    ++rp;
    T sum = T::zero();
    for (uint32_t j = prev; j < cur; ++j) {
      sum = sum + (*vi * x[*ci]);
      ++ci;
      ++vi;
    }
    y[i] = sum;
    prev = cur;
  }
}

// ── spmm ────────────────────────────────────────────────────────────

template <Semiring T, ChainAllocator CA>
[[nodiscard]] expected<sparse_matrix<T, CA>, resource_errc> try_spmm_planned(
    const sparse_matrix<T, CA>& lhs, const sparse_matrix<T, CA>& rhs, CA& alloc,
    borrowed_region<sparse_multiply_workspace_tag<T>> workspace) noexcept {
  auto required = spmm_workspace_requirements(lhs, rhs);
  if (!required) return unexpected{required.error()};
  auto workspace_valid =
      detail::validate_sparse_workspace(workspace, *required);
  if (!workspace_valid) return unexpected{workspace_valid.error()};
  auto lhs_disjoint =
      detail::validate_sparse_matrix_workspace_disjoint(workspace, lhs);
  if (!lhs_disjoint) return unexpected{lhs_disjoint.error()};
  auto rhs_disjoint =
      detail::validate_sparse_matrix_workspace_disjoint(workspace, rhs);
  if (!rhs_disjoint) return unexpected{rhs_disjoint.error()};

  auto result_rows = lhs.nrows();
  auto result_columns = rhs.ncols();
  size_t exact_nonzeros = 0;
  uint32_t* marks = nullptr;
  uint32_t* touched = nullptr;
  T* accumulated = nullptr;

  if (lhs.nnz() != 0 && rhs.nnz() != 0) {
    detail::sparse_workspace_cursor<sparse_multiply_workspace_tag<T>> cursor{
        workspace};
    auto marks_result = cursor.template try_take<uint32_t>(result_columns);
    auto touched_result = cursor.template try_take<uint32_t>(result_columns);
    auto accumulated_result = cursor.template try_take<T>(result_columns);
    if (!marks_result) return unexpected{marks_result.error()};
    if (!touched_result) return unexpected{touched_result.error()};
    if (!accumulated_result) return unexpected{accumulated_result.error()};
    marks = *marks_result;
    touched = *touched_result;
    accumulated = *accumulated_result;
    for (uint32_t i = 0; i < result_columns; ++i)
      ::new (static_cast<void*>(marks + i)) uint32_t{UINT32_MAX};
  }

  small_vector<uint32_t, 0, CA> row_ptr{alloc};
  small_vector<uint32_t, 0, CA> col_idx{alloc};
  small_vector<T, 0, CA> values{alloc};

  auto process_row = [&](uint32_t row,
                         bool emit) -> expected<void, resource_errc> {
    size_t touched_count = 0;
    auto lhs_begin = lhs.row_ptr()[row];
    auto lhs_end = lhs.row_ptr()[row + 1];
    for (uint32_t lhs_index = lhs_begin; lhs_index < lhs_end; ++lhs_index) {
      auto rhs_row = lhs.col_idx()[lhs_index];
      auto rhs_begin = rhs.row_ptr()[rhs_row];
      auto rhs_end = rhs.row_ptr()[rhs_row + 1];
      for (uint32_t rhs_index = rhs_begin; rhs_index < rhs_end; ++rhs_index) {
        auto column = rhs.col_idx()[rhs_index];
        if (marks[column] != row) {
          marks[column] = row;
          ::new (static_cast<void*>(touched + touched_count)) uint32_t{column};
          ++touched_count;
          ::new (static_cast<void*>(accumulated + column)) T{T::zero()};
        }
        auto product = lhs.values()[lhs_index] * rhs.values()[rhs_index];
        accumulated[column] = accumulated[column] + product;
      }
    }

    if (touched_count > 1) ogi::sort_in_place(touched, touched + touched_count);
    bool overflow = false;
    for (size_t i = 0; i < touched_count; ++i) {
      auto column = touched[i];
      if (!(accumulated[column] == T::zero())) {
        if (emit) {
          detail::sparse_push_no_grow_or_trap(col_idx, column);
          detail::sparse_push_no_grow_or_trap(values, accumulated[column]);
        } else if (exact_nonzeros ==
                   static_cast<size_t>(detail::sparse_max_nnz)) {
          overflow = true;
        } else {
          ++exact_nonzeros;
        }
      }
    }
    for (size_t i = 0; i < touched_count; ++i) accumulated[touched[i]].~T();
    if (overflow) return unexpected{resource_errc::arithmetic_overflow};
    return {};
  };

  if (lhs.nnz() != 0 && rhs.nnz() != 0) {
    for (uint32_t row = 0; row < result_rows; ++row) {
      auto counted = process_row(row, false);
      if (!counted) return unexpected{counted.error()};
    }
    for (uint32_t i = 0; i < result_columns; ++i) marks[i] = UINT32_MAX;
  }

  auto rows_reserved = detail::try_sparse_reserve(
      row_ptr, static_cast<size_t>(result_rows) + size_t{1});
  if (!rows_reserved) return unexpected{rows_reserved.error()};
  auto columns_reserved = detail::try_sparse_reserve(col_idx, exact_nonzeros);
  if (!columns_reserved) return unexpected{columns_reserved.error()};
  auto values_reserved = detail::try_sparse_reserve(values, exact_nonzeros);
  if (!values_reserved) return unexpected{values_reserved.error()};

  detail::sparse_push_no_grow_or_trap(row_ptr, uint32_t{0});
  for (uint32_t row = 0; row < result_rows; ++row) {
    if (lhs.nnz() != 0 && rhs.nnz() != 0) {
      auto emitted = process_row(row, true);
      detail::assert_that(emitted.has_value());
    }
    detail::sparse_push_no_grow_or_trap(row_ptr,
                                        static_cast<uint32_t>(col_idx.size()));
  }

  return sparse_matrix<T, CA>{trusted_unchecked_csr, alloc,
                              result_rows,           result_columns,
                              ogi::move(row_ptr),    ogi::move(col_idx),
                              ogi::move(values)};
}

template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> spmm_owned(const sparse_matrix<T, CA>& A,
                                const sparse_matrix<T, CA>& B,
                                CA& alloc) noexcept {
  if (A.ncols() != B.nrows()) trap();
  uint32_t m = A.nrows();
  uint32_t n = B.ncols();
  size_t b_nz = B.nnz();
  auto b_nz32 = detail::checked_sparse_nnz(b_nz);

  // Admission bound: every A entry can visit one complete B row.  Reject an
  // unrepresentable candidate stream before allocating any result storage.
  size_t candidate_nnz = 0;
  constexpr size_t max_nnz = static_cast<size_t>(detail::sparse_max_nnz);
  for (auto it = A.col_idx().cbegin(); it != A.col_idx().cend(); ++it) {
    auto row = *it;
    auto count = static_cast<size_t>(B.row_ptr()[row + 1] - B.row_ptr()[row]);
    if (candidate_nnz > max_nnz - count) trap();
    candidate_nnz += count;
  }

  small_vector<uint32_t, 0, CA> rp(alloc);
  small_vector<uint32_t, 0, CA> ci(alloc);
  small_vector<T, 0, CA> v(alloc);
  rp.push_back(0);

  if (b_nz == 0 || A.nnz() == 0) {
    for (uint32_t i = 0; i < m; ++i) rp.push_back(0);
    return sparse_matrix<T, CA>(trusted_unchecked_csr, alloc, m, n,
                                ogi::move(rp), ogi::move(ci), ogi::move(v));
  }

  // Scratch arena for pre-extracted B arrays.
  auto b_row_count = static_cast<size_t>(B.nrows()) + 1;
  auto scratch_bytes = detail::checked_sparse_scratch_add(
      detail::checked_sparse_scratch_add(
          detail::checked_sparse_scratch_mul(b_row_count, sizeof(uint32_t)),
          detail::checked_sparse_scratch_mul(b_nz, sizeof(uint32_t))),
      detail::checked_sparse_scratch_add(
          detail::checked_sparse_scratch_mul(b_nz, sizeof(T)), alignof(T)));
  mapped_region<32> scratch_rgn{
      detail::checked_sparse_scratch_size(scratch_bytes)};
  bump_allocator<32> scratch{scratch_rgn.as_span()};

  // Pre-extract B into raw arrays for O(1) row access.
  auto* b_rp = detail::scratch_alloc_array<uint32_t>(
      scratch, static_cast<uint32_t>(B.nrows() + 1));
  if (b_rp == nullptr) trap();
  {
    uint32_t idx = 0;
    for (auto it = B.row_ptr().cbegin(); it != B.row_ptr().cend(); ++it)
      b_rp[idx++] = *it;
  }

  auto* b_ci = detail::scratch_alloc_array<uint32_t>(scratch, b_nz32);
  if (b_ci == nullptr) trap();
  {
    size_t idx = 0;
    for (auto it = B.col_idx().cbegin(); it != B.col_idx().cend(); ++it)
      b_ci[idx++] = *it;
  }

  auto* b_val = detail::scratch_alloc_array<T>(scratch, b_nz32);
  if (b_val == nullptr) trap();
  {
    size_t idx = 0;
    for (auto it = B.values().cbegin(); it != B.values().cend(); ++it)
      new (&b_val[idx++]) T{*it};
  }

  // Row-wise multiplication with flat_map accumulator.
  flat_map<uint32_t, T, CA> acc(alloc);

  auto a_rp = A.row_ptr().cbegin();
  auto a_ci = A.col_idx().cbegin();
  auto a_vi = A.values().cbegin();

  uint32_t a_prev = *a_rp;
  ++a_rp;
  for (uint32_t i = 0; i < m; ++i) {
    uint32_t a_cur = *a_rp;
    ++a_rp;
    acc.clear();

    for (uint32_t p = a_prev; p < a_cur; ++p) {
      uint32_t j = *a_ci;
      ++a_ci;
      T a_val = *a_vi;
      ++a_vi;

      for (uint32_t q = b_rp[j]; q < b_rp[j + 1]; ++q) {
        uint32_t k = b_ci[q];
        T prod = a_val * b_val[q];
        auto [it, inserted] = acc.try_emplace(k, T::zero());
        (*it).second = (*it).second + prod;
      }
    }

    for (auto it = acc.cbegin(); it != acc.cend(); ++it) {
      if (!((*it).second == T::zero())) {
        if (static_cast<size_t>(ci.size()) >=
            static_cast<size_t>(detail::sparse_max_nnz))
          trap();
        ci.push_back((*it).first);
        v.push_back((*it).second);
      }
    }
    rp.push_back(detail::checked_sparse_nnz(static_cast<size_t>(ci.size())));
    a_prev = a_cur;
  }

  for (size_t i = 0; i < b_nz; ++i) b_val[i].~T();
  detail::scratch_poison_array(b_val, b_nz);
  detail::scratch_poison_array(b_ci, b_nz);
  detail::scratch_poison_array(b_rp, static_cast<size_t>(B.nrows()) + 1);

  return sparse_matrix<T, CA>(trusted_unchecked_csr, alloc, m, n, ogi::move(rp),
                              ogi::move(ci), ogi::move(v));
}

template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> spmm(const sparse_matrix<T, CA>& lhs,
                          const sparse_matrix<T, CA>& rhs, CA& alloc) noexcept {
  return spmm_owned(lhs, rhs, alloc);
}

// ── add ─────────────────────────────────────────────────────────────

template <Semiring T, ChainAllocator CA>
[[nodiscard]] expected<sparse_matrix<T, CA>, resource_errc> try_add_planned(
    const sparse_matrix<T, CA>& lhs, const sparse_matrix<T, CA>& rhs, CA& alloc,
    borrowed_region<sparse_add_workspace_tag<T>> workspace = {}) noexcept {
  auto required = add_workspace_requirements(lhs, rhs);
  if (!required) return unexpected{required.error()};
  auto workspace_valid =
      detail::validate_sparse_workspace(workspace, *required);
  if (!workspace_valid) return unexpected{workspace_valid.error()};

  size_t exact_nonzeros = 0;
  small_vector<uint32_t, 0, CA> row_ptr{alloc};
  small_vector<uint32_t, 0, CA> col_idx{alloc};
  small_vector<T, 0, CA> values{alloc};

  auto append = [&](uint32_t column, const T& value,
                    bool emit) -> expected<void, resource_errc> {
    if (emit) {
      detail::sparse_push_no_grow_or_trap(col_idx, column);
      detail::sparse_push_no_grow_or_trap(values, value);
    } else {
      if (exact_nonzeros == static_cast<size_t>(detail::sparse_max_nnz))
        return unexpected{resource_errc::arithmetic_overflow};
      ++exact_nonzeros;
    }
    return {};
  };

  auto process = [&](bool emit) -> expected<void, resource_errc> {
    for (uint32_t row = 0; row < lhs.nrows(); ++row) {
      uint32_t lhs_index = lhs.row_ptr()[row];
      uint32_t lhs_end = lhs.row_ptr()[row + 1];
      uint32_t rhs_index = rhs.row_ptr()[row];
      uint32_t rhs_end = rhs.row_ptr()[row + 1];
      while (lhs_index < lhs_end && rhs_index < rhs_end) {
        auto lhs_column = lhs.col_idx()[lhs_index];
        auto rhs_column = rhs.col_idx()[rhs_index];
        if (lhs_column < rhs_column) {
          auto admitted = append(lhs_column, lhs.values()[lhs_index], emit);
          if (!admitted) return admitted;
          ++lhs_index;
        } else if (rhs_column < lhs_column) {
          auto admitted = append(rhs_column, rhs.values()[rhs_index], emit);
          if (!admitted) return admitted;
          ++rhs_index;
        } else {
          auto sum = lhs.values()[lhs_index] + rhs.values()[rhs_index];
          if (!(sum == T::zero())) {
            auto admitted = append(lhs_column, sum, emit);
            if (!admitted) return admitted;
          }
          ++lhs_index;
          ++rhs_index;
        }
      }
      while (lhs_index < lhs_end) {
        auto admitted =
            append(lhs.col_idx()[lhs_index], lhs.values()[lhs_index], emit);
        if (!admitted) return admitted;
        ++lhs_index;
      }
      while (rhs_index < rhs_end) {
        auto admitted =
            append(rhs.col_idx()[rhs_index], rhs.values()[rhs_index], emit);
        if (!admitted) return admitted;
        ++rhs_index;
      }
      if (emit)
        detail::sparse_push_no_grow_or_trap(
            row_ptr, static_cast<uint32_t>(col_idx.size()));
    }
    return {};
  };

  auto counted = process(false);
  if (!counted) return unexpected{counted.error()};
  auto rows_reserved = detail::try_sparse_reserve(
      row_ptr, static_cast<size_t>(lhs.nrows()) + size_t{1});
  if (!rows_reserved) return unexpected{rows_reserved.error()};
  auto columns_reserved = detail::try_sparse_reserve(col_idx, exact_nonzeros);
  if (!columns_reserved) return unexpected{columns_reserved.error()};
  auto values_reserved = detail::try_sparse_reserve(values, exact_nonzeros);
  if (!values_reserved) return unexpected{values_reserved.error()};
  detail::sparse_push_no_grow_or_trap(row_ptr, uint32_t{0});
  auto emitted = process(true);
  detail::assert_that(emitted.has_value());

  return sparse_matrix<T, CA>{trusted_unchecked_csr, alloc,
                              lhs.nrows(),           lhs.ncols(),
                              ogi::move(row_ptr),    ogi::move(col_idx),
                              ogi::move(values)};
}

template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> add_owned(const sparse_matrix<T, CA>& A,
                               const sparse_matrix<T, CA>& B,
                               CA& alloc) noexcept {
  if (A.nrows() != B.nrows() || A.ncols() != B.ncols()) trap();
  constexpr size_t max_nnz = static_cast<size_t>(detail::sparse_max_nnz);
  if (A.nnz() > max_nnz - B.nnz()) trap();
  uint32_t nr = A.nrows();
  uint32_t nc = A.ncols();

  small_vector<uint32_t, 0, CA> rp(alloc);
  small_vector<uint32_t, 0, CA> ci(alloc);
  small_vector<T, 0, CA> v(alloc);
  rp.push_back(0);

  auto a_rp = A.row_ptr().cbegin();
  auto b_rp = B.row_ptr().cbegin();
  auto a_ci = A.col_idx().cbegin();
  auto b_ci = B.col_idx().cbegin();
  auto a_vi = A.values().cbegin();
  auto b_vi = B.values().cbegin();

  uint32_t a_prev = *a_rp;
  ++a_rp;
  uint32_t b_prev = *b_rp;
  ++b_rp;

  for (uint32_t i = 0; i < nr; ++i) {
    uint32_t a_cur = *a_rp;
    ++a_rp;
    uint32_t b_cur = *b_rp;
    ++b_rp;
    uint32_t a_rem = a_cur - a_prev;
    uint32_t b_rem = b_cur - b_prev;

    while (a_rem > 0 && b_rem > 0) {
      uint32_t ac = *a_ci;
      uint32_t bc = *b_ci;
      if (ac < bc) {
        ci.push_back(ac);
        v.push_back(*a_vi);
        ++a_ci;
        ++a_vi;
        --a_rem;
      } else if (bc < ac) {
        ci.push_back(bc);
        v.push_back(*b_vi);
        ++b_ci;
        ++b_vi;
        --b_rem;
      } else {
        T sum = *a_vi + *b_vi;
        if (!(sum == T::zero())) {
          ci.push_back(ac);
          v.push_back(sum);
        }
        ++a_ci;
        ++a_vi;
        --a_rem;
        ++b_ci;
        ++b_vi;
        --b_rem;
      }
    }
    while (a_rem > 0) {
      ci.push_back(*a_ci);
      v.push_back(*a_vi);
      ++a_ci;
      ++a_vi;
      --a_rem;
    }
    while (b_rem > 0) {
      ci.push_back(*b_ci);
      v.push_back(*b_vi);
      ++b_ci;
      ++b_vi;
      --b_rem;
    }

    rp.push_back(detail::checked_sparse_nnz(static_cast<size_t>(ci.size())));
    a_prev = a_cur;
    b_prev = b_cur;
  }

  return sparse_matrix<T, CA>(trusted_unchecked_csr, alloc, nr, nc,
                              ogi::move(rp), ogi::move(ci), ogi::move(v));
}

template <Semiring T, ChainAllocator CA>
sparse_matrix<T, CA> add(const sparse_matrix<T, CA>& lhs,
                         const sparse_matrix<T, CA>& rhs, CA& alloc) noexcept {
  return add_owned(lhs, rhs, alloc);
}

}  // namespace ogi
