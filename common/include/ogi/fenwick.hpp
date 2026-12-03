#pragma once

#include <ogi/memory.hpp>
#include <ogi/resource.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/unique_ptr.hpp>
#include <ogi/utility.hpp>

namespace ogi {

template <class T, ChainAllocator CA>
class fenwick {
  static_assert(is_trivially_copyable_v<T>,
                "fenwick storage requires a trivially copyable value type");
  static_assert(is_trivially_destructible_v<T>,
                "fenwick storage requires a trivially destructible value type");

 public:
  using size_type = uint32_t;

 private:
  using alloc_size_type = typename CA::size_type;

  // Stateful deleter: holds the chain allocator and the segment size so
  // the unique_ptr can return the exact byte count to deallocate().  The
  // count is captured at construction and travels with the unique_ptr,
  // so move-default propagates the (alloc, count) pair correctly.
  struct seg_deleter {
    CA* alloc{};
    alloc_size_type count{};
    void operator()(byte* p) const noexcept {
      if (alloc && p) {
        OGI_POISON(p, count);
        alloc->deallocate(p, count);
      }
    }
  };

  CA* alloc_{};
  unique_ptr<byte[], seg_deleter> seg_;  // owns the raw segment
  size_type n_{};                        // active size
  size_type cap_{};                      // allocated capacity
  T total_{};                            // cached sum of all elements

  static size_type lowbit(size_type i) noexcept { return i & -i; }

  static uint64_t next_update_cursor_(uint64_t i) noexcept {
    return i + (i & -i);
  }

  static constexpr size_type max_capacity_ = ~size_type{0};
  static constexpr size_type max_size_ = max_capacity_ - 1;
  static constexpr alloc_size_type max_alloc_size_ = ~alloc_size_type{0};

  static alloc_size_type checked_add_alignment_padding_(
      alloc_size_type bytes) noexcept {
    constexpr size_t padding = alignof(T) - 1;
    if constexpr (sizeof(alloc_size_type) < sizeof(size_t)) {
      if (padding > static_cast<size_t>(max_alloc_size_)) trap();
    }
    auto padding_a = static_cast<alloc_size_type>(padding);
    if (bytes > max_alloc_size_ - padding_a) trap();
    return static_cast<alloc_size_type>(bytes + padding_a);
  }

  static size_type checked_add_one_(size_type n) noexcept {
    if (n > max_size_) trap();
    return static_cast<size_type>(n + 1);
  }

  static bool try_add_one_(size_type n, size_type& out) noexcept {
    if (n > max_size_) return false;
    out = static_cast<size_type>(n + 1);
    return true;
  }

  static size_type checked_push_growth_capacity_(size_type cap) noexcept {
    if (cap <= 1) return size_type{8 + 1};
    auto payload = static_cast<size_type>(cap - 1);
    if (payload > static_cast<size_type>(max_size_ / 2)) return max_capacity_;
    return static_cast<size_type>(payload * 2 + 1);
  }

  static alloc_size_type checked_allocation_bytes_(size_type cap) noexcept {
    constexpr size_t elem_size = sizeof(T);
    if constexpr (sizeof(alloc_size_type) < sizeof(size_t)) {
      auto cap_w = static_cast<size_t>(cap);
      auto max_w = static_cast<size_t>(max_alloc_size_);
      if (cap_w != 0 && elem_size > max_w / cap_w) trap();
      return checked_add_alignment_padding_(
          static_cast<alloc_size_type>(cap_w * elem_size));
    } else {
      auto cap_a = static_cast<alloc_size_type>(cap);
      auto elem = static_cast<alloc_size_type>(elem_size);
      if (cap_a != 0 && elem > max_alloc_size_ / cap_a) trap();
      return checked_add_alignment_padding_(
          static_cast<alloc_size_type>(cap_a * elem));
    }
  }

  static bool try_allocation_bytes_(size_type cap,
                                    alloc_size_type& out) noexcept {
    constexpr size_t elem_size = sizeof(T);
    constexpr size_t padding = alignof(T) - 1;
    size_t bytes{};
    if (!resource_detail::checked_multiply(static_cast<size_t>(cap), elem_size,
                                           bytes) ||
        !resource_detail::checked_add(bytes, padding, bytes))
      return false;
    if constexpr (sizeof(alloc_size_type) < sizeof(size_t)) {
      if (bytes > static_cast<size_t>(max_alloc_size_)) return false;
    }
    out = static_cast<alloc_size_type>(bytes);
    return true;
  }

  static T* aligned_data_(byte* p) noexcept {
    if (p == nullptr) return nullptr;
    auto address = reinterpret_cast<uintptr_t>(p);
    auto aligned = (address + alignof(T) - 1) & ~(alignof(T) - 1);
    return reinterpret_cast<T*>(aligned);
  }

  static T const* aligned_data_(byte const* p) noexcept {
    return aligned_data_(const_cast<byte*>(p));
  }

  static size_type capacity_from_segment_(byte* base, T* data,
                                          alloc_size_type bytes,
                                          size_type requested) noexcept {
    auto offset =
        static_cast<alloc_size_type>(reinterpret_cast<byte*>(data) - base);
    if (bytes < offset) trap();
    bytes = static_cast<alloc_size_type>(bytes - offset);
    if constexpr (sizeof(alloc_size_type) < sizeof(size_t)) {
      auto elems_w = static_cast<size_t>(bytes) / sizeof(T);
      if (elems_w <= static_cast<size_t>(max_capacity_)) {
        auto actual = static_cast<size_type>(elems_w);
        if (actual < requested) trap();
        return actual;
      }
      return requested;
    } else {
      auto elems_a = bytes / static_cast<alloc_size_type>(sizeof(T));
      if (elems_a <= static_cast<alloc_size_type>(max_capacity_)) {
        auto actual = static_cast<size_type>(elems_a);
        if (actual < requested) trap();
        return actual;
      }
      return requested;
    }
  }

  // 1-indexed view; usable payload slots are T[1..cap_-1].  Derived from seg_
  // on each call so move-default does not need to maintain a separate
  // cached pointer.
  T* data_() noexcept { return aligned_data_(seg_.get()); }
  T const* data_() const noexcept { return aligned_data_(seg_.get()); }

  void grow(size_type new_cap) noexcept {
    if (alloc_ == nullptr || new_cap == 0) trap();
    auto request_bytes = checked_allocation_bytes_(new_cap);
    auto new_seg = detail::try_chain_allocate(*alloc_, request_bytes);
    if (new_seg.data == nullptr || new_seg.count < request_bytes) trap();
    OGI_UNPOISON(new_seg.data, new_seg.count);
    T* new_data = aligned_data_(new_seg.data);

    if (T const* old = data_()) {
      for (size_type i = 1; i <= n_; ++i) {
        ::new (static_cast<void*>(new_data + i)) T{old[i]};
      }
    }

    // Replace seg_: this frees the old segment with the OLD deleter
    // (which holds the OLD count), then installs the new pointer with
    // the new deleter.  See unique_ptr::operator=(unique_ptr&&).
    seg_ = unique_ptr<byte[], seg_deleter>{new_seg.data,
                                           seg_deleter{alloc_, new_seg.count}};
    cap_ =
        capacity_from_segment_(new_seg.data, new_data, new_seg.count, new_cap);
  }

  expected<void, resource_errc> try_grow_(size_type new_cap) noexcept {
    if (new_cap <= cap_) return {};
    if (alloc_ == nullptr || new_cap == 0)
      return unexpected{resource_errc::invalid_region};
    alloc_size_type request_bytes{};
    if (!try_allocation_bytes_(new_cap, request_bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    auto new_seg = detail::try_chain_allocate(*alloc_, request_bytes);
    if (new_seg.data == nullptr)
      return unexpected{resource_errc::capacity_exhausted};
    detail::assert_that(new_seg.count >= request_bytes);
    OGI_UNPOISON(new_seg.data, new_seg.count);
    T* new_data = aligned_data_(new_seg.data);

    if (T const* old = data_()) {
      for (size_type i = 1; i <= n_; ++i)
        ::new (static_cast<void*>(new_data + i)) T{old[i]};
    }

    seg_ = unique_ptr<byte[], seg_deleter>{new_seg.data,
                                           seg_deleter{alloc_, new_seg.count}};
    cap_ =
        capacity_from_segment_(new_seg.data, new_data, new_seg.count, new_cap);
    return {};
  }

  expected<void, resource_errc> validate_build_source_(
      const T* values, size_type n) const noexcept {
    if (n != 0 && values == nullptr)
      return unexpected{resource_errc::invalid_region};
    if (n == 0 || n_ == 0 || data_() == nullptr) return {};
    size_t source_bytes{};
    size_t live_bytes{};
    if (!resource_detail::checked_multiply(static_cast<size_t>(n), sizeof(T),
                                           source_bytes) ||
        !resource_detail::checked_multiply(static_cast<size_t>(n_), sizeof(T),
                                           live_bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    auto source_first = reinterpret_cast<uintptr_t>(values);
    auto live_first = reinterpret_cast<uintptr_t>(data_() + 1);
    size_t source_last{};
    size_t live_last{};
    if (!resource_detail::checked_add(static_cast<size_t>(source_first),
                                      source_bytes, source_last) ||
        !resource_detail::checked_add(static_cast<size_t>(live_first),
                                      live_bytes, live_last))
      return unexpected{resource_errc::arithmetic_overflow};
    if (static_cast<size_t>(source_first) < live_last &&
        static_cast<size_t>(live_first) < source_last)
      return unexpected{resource_errc::region_overlap};
    return {};
  }

 public:
  fenwick() noexcept = default;
  explicit fenwick(CA& alloc) noexcept : alloc_{&alloc} {}

  void bind(CA& alloc) noexcept { alloc_ = &alloc; }

  ~fenwick() noexcept = default;

  fenwick(const fenwick&) = delete;
  fenwick& operator=(const fenwick&) = delete;

  // Moving transfers both the allocation and its stateful deleter.  The
  // source becomes a deterministic empty, unbound tree and may be rebound.
  fenwick(fenwick&& o) noexcept
      : alloc_{o.alloc_},
        seg_{ogi::move(o.seg_)},
        n_{o.n_},
        cap_{o.cap_},
        total_{o.total_} {
    o.alloc_ = nullptr;
    o.n_ = 0;
    o.cap_ = 0;
    o.total_ = T{};
  }

  fenwick& operator=(fenwick&& o) noexcept {
    if (this == &o) return *this;
    alloc_ = o.alloc_;
    seg_ = ogi::move(o.seg_);
    n_ = o.n_;
    cap_ = o.cap_;
    total_ = o.total_;
    o.alloc_ = nullptr;
    o.n_ = 0;
    o.cap_ = 0;
    o.total_ = T{};
    return *this;
  }

  static constexpr size_type max_size() noexcept { return max_size_; }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements_for_capacity(size_t count) noexcept {
    if (count == 0) return resource_requirements{};
    if (count > static_cast<size_t>(max_size_))
      return unexpected{resource_errc::arithmetic_overflow};
    size_t slots{};
    size_t bytes{};
    if (!resource_detail::checked_add(count, size_t{1}, slots) ||
        !resource_detail::checked_multiply(slots, sizeof(T), bytes) ||
        !resource_detail::checked_add(bytes, alignof(T) - size_t{1}, bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    if constexpr (sizeof(alloc_size_type) < sizeof(size_t)) {
      if (bytes > static_cast<size_t>(max_alloc_size_))
        return unexpected{resource_errc::arithmetic_overflow};
    }
    return resource_requirements{
        .backing_bytes = bytes,
        .committed_bytes = bytes,
        .object_count = count,
        .slot_count = count,
        .alignment = alignof(T),
    };
  }

  [[nodiscard]] expected<void, resource_errc> try_reserve(
      size_type count) noexcept {
    if (count == 0) return {};
    size_type needed{};
    if (!try_add_one_(count, needed))
      return unexpected{resource_errc::arithmetic_overflow};
    return try_grow_(needed);
  }

  void reserve_or_trap(size_type count) noexcept {
    auto admitted = try_reserve(count);
    detail::assert_that(admitted.has_value());
  }

  void reserve(size_type count) noexcept { reserve_or_trap(count); }

  size_type capacity() const noexcept {
    return cap_ == 0 ? 0 : static_cast<size_type>(cap_ - 1);
  }

  void reset(size_type n) noexcept {
    auto needed = checked_add_one_(n);
    if (needed > cap_) {
      grow(needed);
    }
    if (n > 0) {
      T* d = data_();
      for (size_type i = 1; i <= n; ++i) ::new (static_cast<void*>(d + i)) T{};
    }
    n_ = n;
    total_ = T{};
  }

  [[nodiscard]] expected<void, resource_errc> try_reset_no_grow(
      size_type n) noexcept {
    if (n == 0) {
      n_ = 0;
      total_ = T{};
      return {};
    }
    size_type needed{};
    if (!try_add_one_(n, needed))
      return unexpected{resource_errc::arithmetic_overflow};
    if (needed > cap_) return unexpected{resource_errc::capacity_exhausted};
    if (n > 0) {
      T* d = data_();
      for (size_type i = 1; i <= n; ++i) ::new (static_cast<void*>(d + i)) T{};
    }
    n_ = n;
    total_ = T{};
    return {};
  }

  void build(const T* vals, size_type n) noexcept {
    if (n != 0 && vals == nullptr) trap();
    auto needed = checked_add_one_(n);
    if (needed > cap_) {
      grow(needed);
    }
    if (n == 0) {
      n_ = 0;
      total_ = T{};
      return;
    }

    T* d = data_();
    T new_total{};
    for (size_type i = 0; i < n; ++i) {
      ::new (static_cast<void*>(d + i + 1)) T{vals[i]};
      new_total += vals[i];
    }

    for (uint64_t i = 1; i <= n; ++i) {
      uint64_t j = next_update_cursor_(i);
      if (j <= static_cast<uint64_t>(n)) {
        d[j] += d[i];
      }
    }
    n_ = n;
    total_ = new_total;
  }

  [[nodiscard]] expected<void, resource_errc> try_build_no_grow(
      const T* values, size_type n) noexcept {
    auto valid = validate_build_source_(values, n);
    if (!valid) return valid;
    if (n == 0) {
      n_ = 0;
      total_ = T{};
      return {};
    }
    size_type needed{};
    if (!try_add_one_(n, needed))
      return unexpected{resource_errc::arithmetic_overflow};
    if (needed > cap_) return unexpected{resource_errc::capacity_exhausted};
    T* d = data_();
    T new_total{};
    for (size_type i = 0; i < n; ++i) {
      ::new (static_cast<void*>(d + i + 1)) T{values[i]};
      new_total += values[i];
    }
    for (uint64_t i = 1; i <= n; ++i) {
      uint64_t j = next_update_cursor_(i);
      if (j <= static_cast<uint64_t>(n)) d[j] += d[i];
    }
    n_ = n;
    total_ = new_total;
    return {};
  }

  void push_zero() noexcept {
    if (n_ == max_size_) trap();
    auto next_n = checked_add_one_(n_);
    if (next_n >= cap_) {
      grow(checked_push_growth_capacity_(cap_));
    }
    // data_[n_] = sum over (n_ - lowbit(n_), n_].
    // Since the new element at position n_ has value 0, this is equal to
    // sum over (n_ - lowbit(n_), n_ - 1], which is prefix(n_ - 1) - prefix(n_ -
    // lowbit(n_)).
    auto node = prefix(next_n - 1) - prefix(next_n - lowbit(next_n));
    ::new (static_cast<void*>(data_() + next_n)) T{node};
    n_ = next_n;
  }

  [[nodiscard]] expected<void, resource_errc> try_push_zero_no_grow() noexcept {
    size_type next_n{};
    if (!try_add_one_(n_, next_n))
      return unexpected{resource_errc::arithmetic_overflow};
    if (next_n >= cap_) return unexpected{resource_errc::capacity_exhausted};
    auto node = prefix(next_n - 1) - prefix(next_n - lowbit(next_n));
    ::new (static_cast<void*>(data_() + next_n)) T{node};
    n_ = next_n;
    return {};
  }

  void update(size_type i, T delta) noexcept {
    if (i >= n_) trap();
    total_ += delta;
    T* d = data_();
    uint64_t cursor = static_cast<uint64_t>(i) + 1;
    while (cursor <= static_cast<uint64_t>(n_)) {
      d[cursor] += delta;
      cursor = next_update_cursor_(cursor);
    }
  }

  T prefix(size_type i) const noexcept {
    if (i > n_) trap();
    T sum{};
    T const* d = data_();
    while (i > 0) {
      sum += d[i];
      i -= lowbit(i);
    }
    return sum;
  }

  T total() const noexcept { return total_; }

  void materialize_prefix_sums(T* out, size_type n) const noexcept {
    if (n != n_) trap();  // Footgun: materialize must match active size
    if (out == nullptr) trap();
    if (n == 0) {
      out[0] = T{};
      return;
    }
    // out is expected to have size n+1.
    T const* d = data_();
    for (size_type i = 1; i <= n; ++i) out[i] = d[i];

    // Inverse build to get degrees back into out[1..n]
    for (uint64_t i = n; i != 0; --i) {
      uint64_t j = next_update_cursor_(i);
      if (j <= static_cast<uint64_t>(n)) {
        out[j] -= out[i];
      }
    }

    // Compute cumulative sums
    out[0] = T{};
    for (size_type i = 1; i <= n; ++i) {
      out[i] += out[i - 1];
    }
  }

  void clear() noexcept {
    n_ = 0;
    total_ = T{};
  }

  void release_storage() noexcept {
    clear();
    seg_.reset();
    cap_ = 0;
  }

  bool empty() const noexcept { return n_ == 0; }
  size_type size() const noexcept { return n_; }

#ifdef OGI_TEST_FENWICK_BOUNDARIES
  // Exercise the exact propagation arithmetic without allocating a tree with
  // billions of elements.  Returns the number of 1-based cursors visited.
  static size_t debug_update_path(size_type i, size_type n, uint64_t* out,
                                  size_t out_capacity) noexcept {
    if (i >= n || (out == nullptr && out_capacity != 0)) trap();
    size_t count = 0;
    uint64_t cursor = static_cast<uint64_t>(i) + 1;
    while (cursor <= static_cast<uint64_t>(n)) {
      if (count == out_capacity) trap();
      out[count++] = cursor;
      cursor = next_update_cursor_(cursor);
    }
    return count;
  }
#endif
};

}  // namespace ogi
