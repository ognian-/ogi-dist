#pragma once

#include <ogi/memory.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── small_vector<T, N, Alloc> ──────────────────────────────────────
//
// Contiguous dynamic array with inline storage for `N` elements and
// allocator fallback for overflow.
//
// Layout:
//   - For 0..N elements, data lives in an `alignas(T) byte` buffer
//     embedded in the small_vector itself.  No allocator calls and
//     no heap traffic.
//   - On the (N+1)-th push, a heap segment is acquired via
//     `Alloc::allocate(bytes)`, every constructed element is
//     move-into the new storage, and the inline buffer is no longer
//     in use.  Subsequent growth doubles capacity.
//   - When the segment returned by the allocator is larger than the
//     requested byte count (chain_allocator may return whole holes),
//     the excess elements are usable: `capacity_ = seg.count /
//     sizeof(T)`.
//
// Move-only.  Matches the project pattern set by `chain` and
// `flat_map` — copying allocator-backed containers is intentionally
// not provided.
//
// Ordinary mutating constructors reject arguments/ranges that alias live
// storage before any change.  Intentional self-copy uses the named *_copy_at
// index operations.  Bulk append/assign have exact, fallible *_no_grow forms
// for sealed-capacity operation.
//
// `N == 0` is a valid configuration: a pure heap-backed dynamic
// array with no inline storage.  The first push triggers an
// allocation.
//
// `Alloc` must satisfy `ChainAllocator`.  The default constructor
// produces an instance with no bound allocator that cannot grow;
// use it as a placeholder before move-assigning a real instance,
// matching `chain`'s pattern.

template <class T, size_t N, ChainAllocator Alloc>
class small_vector {
 public:
  using value_type = T;
  using allocator_t = Alloc;
  using size_type = typename Alloc::size_type;
  using segment_t = typename Alloc::segment;
  using iterator = T*;
  using const_iterator = T const*;
  using reference = T&;
  using const_reference = T const&;

 private:
  // Inline storage: an aligned byte array sized for N elements.
  // For N == 0 we still allocate one byte (zero-size arrays are
  // not standard C++); the cost is at most one byte plus alignment
  // padding, and `is_heap_()` distinguishes the two cases via the
  // pointer value rather than the buffer address.
  alignas(T) byte inline_buf_[N == 0 ? 1 : sizeof(T) * N];

  T* data_;
  size_type size_;
  size_type capacity_;
  size_type segment_bytes_;
  Alloc* alloc_;

  bool address_in_live_storage_(const void* p) const noexcept {
    if (p == nullptr || size_ == 0) return false;
    auto address = reinterpret_cast<uintptr_t>(p);
    auto first = reinterpret_cast<uintptr_t>(data_);
    auto last = reinterpret_cast<uintptr_t>(data_ + size_);
    return address >= first && address < last;
  }

  bool range_aliases_live_storage_(T const* source,
                                   size_type count) const noexcept {
    if (count == 0 || size_ == 0) return false;
    detail::assert_that(source != nullptr);

    auto bytes = static_cast<uintptr_t>(checked_element_bytes_(count));
    auto source_first = reinterpret_cast<uintptr_t>(source);
    if (bytes > UINTPTR_MAX - source_first) detail::assert_that(false);
    auto source_last = source_first + bytes;
    auto live_first = reinterpret_cast<uintptr_t>(data_);
    auto live_last = reinterpret_cast<uintptr_t>(data_ + size_);
    return source_first < live_last && live_first < source_last;
  }

  template <class... Args>
  bool any_argument_aliases_storage_(Args&&... args) const noexcept {
    return (false || ... ||
            address_in_live_storage_(__builtin_addressof(args)));
  }

  bool valid_insert_position_(const_iterator pos) const noexcept {
    if (size_ == 0) return pos == data_;
    auto address = reinterpret_cast<uintptr_t>(pos);
    auto first = reinterpret_cast<uintptr_t>(data_);
    auto last = reinterpret_cast<uintptr_t>(data_ + size_);
    return address >= first && address <= last &&
           (address - first) % sizeof(T) == 0;
  }

  T* inline_ptr_() noexcept { return reinterpret_cast<T*>(inline_buf_); }
  T const* inline_ptr_() const noexcept {
    return reinterpret_cast<T const*>(inline_buf_);
  }

  // True iff the active storage is a heap segment.  For N > 0 the
  // active storage is heap iff data_ does not point at the inline
  // buffer.  For N == 0 there is no inline buffer to compare with,
  // so heap is "any non-null data pointer."
  bool is_heap_() const noexcept {
    if constexpr (N == 0) {
      return data_ != nullptr;
    } else {
      return data_ != inline_ptr_();
    }
  }

  static constexpr size_type max_size_type_ = ~size_type{0};

  static size_type checked_size_t_to_size_type_(size_t v) noexcept {
    if constexpr (sizeof(size_type) < sizeof(size_t)) {
      if (v > static_cast<size_t>(max_size_type_)) detail::assert_that(false);
    }
    return static_cast<size_type>(v);
  }

  static bool try_size_t_to_size_type_(size_t v, size_type& out) noexcept {
    if constexpr (sizeof(size_type) < sizeof(size_t)) {
      if (v > static_cast<size_t>(max_size_type_)) return false;
    }
    out = static_cast<size_type>(v);
    return true;
  }

  static size_type checked_add_(size_type a, size_type b) noexcept {
    if (a > max_size_type_ - b) detail::assert_that(false);
    return static_cast<size_type>(a + b);
  }

  static bool try_add_(size_type a, size_type b, size_type& out) noexcept {
    if (a > max_size_type_ - b) return false;
    out = static_cast<size_type>(a + b);
    return true;
  }

  static size_type checked_mul_(size_type a, size_type b) noexcept {
    if (b != 0 && a > max_size_type_ / b) detail::assert_that(false);
    return static_cast<size_type>(a * b);
  }

  static bool try_mul_(size_type a, size_type b, size_type& out) noexcept {
    if (b != 0 && a > max_size_type_ / b) return false;
    out = static_cast<size_type>(a * b);
    return true;
  }

  static size_type checked_element_bytes_(size_type count) noexcept {
    constexpr size_t elem_size = sizeof(T);
    if constexpr (sizeof(size_type) < sizeof(size_t)) {
      auto count_w = static_cast<size_t>(count);
      auto max_w = static_cast<size_t>(max_size_type_);
      if (count_w != 0 && elem_size > max_w / count_w)
        detail::assert_that(false);
      return static_cast<size_type>(count_w * elem_size);
    } else {
      auto elem = static_cast<size_type>(elem_size);
      if (count != 0 && elem > max_size_type_ / count)
        detail::assert_that(false);
      return static_cast<size_type>(count * elem);
    }
  }

  static bool try_element_bytes_(size_type count, size_type& out) noexcept {
    constexpr size_t elem_size = sizeof(T);
    if constexpr (sizeof(size_type) < sizeof(size_t)) {
      auto count_w = static_cast<size_t>(count);
      auto max_w = static_cast<size_t>(max_size_type_);
      if (count_w != 0 && elem_size > max_w / count_w) return false;
      out = static_cast<size_type>(count_w * elem_size);
      return true;
    } else {
      return try_mul_(count, static_cast<size_type>(elem_size), out);
    }
  }

  static size_type grow_capacity_(size_type current,
                                  size_type required) noexcept {
    size_type next =
        current
            ? checked_mul_(current, size_type{2})
            : (N ? checked_mul_(checked_size_t_to_size_type_(N), size_type{2})
                 : size_type{1});
    while (next < required) next = checked_mul_(next, size_type{2});
    return next;
  }

  static bool try_grow_capacity_(size_type current, size_type required,
                                 size_type& out) noexcept {
    size_type next{};
    if (current != 0) {
      if (!try_mul_(current, size_type{2}, next)) return false;
    } else if constexpr (N != 0) {
      size_type inline_count{};
      if (!try_size_t_to_size_type_(N, inline_count) ||
          !try_mul_(inline_count, size_type{2}, next))
        return false;
    } else {
      next = 1;
    }
    while (next < required)
      if (!try_mul_(next, size_type{2}, next)) return false;
    out = next;
    return true;
  }

  struct storage_allocation {
    T* data;
    size_type capacity;
    size_type segment_bytes;
  };

  // Allocate a heap segment with capacity for at least `count`
  // elements; reports the actual segment size separately from the
  // element capacity because at-least allocators may return a byte
  // count that is not an exact multiple of sizeof(T).
  static storage_allocation alloc_storage_(Alloc& alloc,
                                           size_type count) noexcept {
    auto request_bytes = checked_element_bytes_(count);
    auto seg = detail::try_chain_allocate(alloc, request_bytes);
    auto actual_capacity = static_cast<size_type>(seg.count / sizeof(T));
    detail::assert_that(seg.data != nullptr && actual_capacity >= count);
    return {reinterpret_cast<T*>(seg.data), actual_capacity, seg.count};
  }

  static expected<storage_allocation, resource_errc> try_alloc_storage_(
      Alloc& alloc, size_type count) noexcept {
    size_type request_bytes{};
    if (!try_element_bytes_(count, request_bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    auto seg = detail::try_chain_allocate(alloc, request_bytes);
    if (seg.data == nullptr)
      return unexpected{resource_errc::capacity_exhausted};
    auto actual_capacity = static_cast<size_type>(seg.count / sizeof(T));
    detail::assert_that(actual_capacity >= count);
    return storage_allocation{reinterpret_cast<T*>(seg.data), actual_capacity,
                              seg.count};
  }

  void destroy_elements_() noexcept {
    if constexpr (!is_trivially_destructible_v<T>) {
      for (size_type i = 0; i < size_; ++i) data_[i].~T();
    }
  }

  void free_heap_() noexcept {
    if (is_heap_()) {
      detail::assert_that(alloc_ != nullptr && segment_bytes_ > 0);
      alloc_->deallocate(reinterpret_cast<byte*>(data_), segment_bytes_);
    }
  }

  // Grow to a capacity that can hold at least `min_cap` elements.
  // Move-constructs existing elements into the new storage,
  // destroys the originals, and frees old heap storage if any.
  void grow_to_(size_type min_cap) noexcept {
    size_type new_cap_request = grow_capacity_(capacity_, min_cap);
    auto storage = alloc_storage_(*alloc_, new_cap_request);
    detail::assert_that(storage.capacity >= min_cap);
    for (size_type i = 0; i < size_; ++i) {
      ::new (static_cast<void*>(storage.data + i))
          T(static_cast<T&&>(data_[i]));
      data_[i].~T();
    }
    free_heap_();
    data_ = storage.data;
    capacity_ = storage.capacity;
    segment_bytes_ = storage.segment_bytes;
  }

  expected<void, resource_errc> try_relocate_to_(size_type new_cap) noexcept {
    if (new_cap <= capacity_) return {};
    if (alloc_ == nullptr) return unexpected{resource_errc::invalid_region};
    auto storage = try_alloc_storage_(*alloc_, new_cap);
    if (!storage) return unexpected{storage.error()};
    for (size_type i = 0; i < size_; ++i) {
      ::new (static_cast<void*>(storage->data + i))
          T(static_cast<T&&>(data_[i]));
      data_[i].~T();
    }
    free_heap_();
    data_ = storage->data;
    capacity_ = storage->capacity;
    segment_bytes_ = storage->segment_bytes;
    return {};
  }

  expected<void, resource_errc> try_grow_to_(size_type min_cap) noexcept {
    size_type requested{};
    if (!try_grow_capacity_(capacity_, min_cap, requested))
      return unexpected{resource_errc::arithmetic_overflow};
    return try_relocate_to_(requested);
  }

  static void copy_construct_range_(T* destination, T const* source,
                                    size_type count) noexcept {
    // Placement construction is used even for trivially-copyable T so the
    // bulk API does not silently require T to be an implicit-lifetime type.
    for (size_type i = 0; i < count; ++i)
      ::new (static_cast<void*>(destination + i)) T(source[i]);
  }

  void validate_bulk_source_(T const* source, size_type count) const noexcept {
    if (count != 0 && source == nullptr) detail::assert_that(false);
    if (range_aliases_live_storage_(source, count)) trap();
  }

  expected<void, resource_errc> try_validate_bulk_source_(
      T const* source, size_type count) const noexcept {
    if (count != 0 && source == nullptr)
      return unexpected{resource_errc::invalid_region};
    if (count == 0 || size_ == 0) return {};
    size_type byte_count{};
    if (!try_element_bytes_(count, byte_count))
      return unexpected{resource_errc::arithmetic_overflow};
    auto source_first = reinterpret_cast<uintptr_t>(source);
    if (static_cast<size_t>(byte_count) > UINTPTR_MAX - source_first)
      return unexpected{resource_errc::arithmetic_overflow};
    auto source_last = source_first + static_cast<size_t>(byte_count);
    auto live_first = reinterpret_cast<uintptr_t>(data_);
    auto live_last = reinterpret_cast<uintptr_t>(data_ + size_);
    if (source_first < live_last && live_first < source_last)
      return unexpected{resource_errc::region_overlap};
    return {};
  }

  // Move-construct elements from `o` into `*this`'s inline buffer
  // and destroy the originals.  Assumes `o` is in inline mode and
  // `*this` has just been initialized to inline mode.
  void take_inline_(small_vector& o) noexcept {
    for (size_type i = 0; i < o.size_; ++i) {
      ::new (static_cast<void*>(data_ + i)) T(static_cast<T&&>(o.data_[i]));
    }
    size_ = o.size_;
    for (size_type i = 0; i < o.size_; ++i) o.data_[i].~T();
    o.size_ = 0;
  }

  // Steal `o`'s heap pointer and reset `o` to empty inline mode.
  void take_heap_(small_vector& o) noexcept {
    data_ = o.data_;
    size_ = o.size_;
    capacity_ = o.capacity_;
    segment_bytes_ = o.segment_bytes_;
    if constexpr (N == 0) {
      o.data_ = nullptr;
    } else {
      o.data_ = o.inline_ptr_();
    }
    o.size_ = 0;
    o.capacity_ = N;
    o.segment_bytes_ = 0;
  }

 public:
  // ── lifetime ─────────────────────────────────────────────────────

  // Default constructor: empty, no bound allocator.  Cannot grow
  // until move-assigned from a real instance.  Useful as a member
  // placeholder when the allocator is not yet available.
  small_vector() noexcept
      : data_{N ? inline_ptr_() : nullptr},
        size_{0},
        capacity_{N},
        segment_bytes_{0},
        alloc_{nullptr} {}

  // Construct empty with allocator bound for future growth.
  explicit small_vector(Alloc& alloc) noexcept
      : data_{N ? inline_ptr_() : nullptr},
        size_{0},
        capacity_{N},
        segment_bytes_{0},
        alloc_{&alloc} {}

  small_vector(small_vector const&) = delete;
  small_vector& operator=(small_vector const&) = delete;

  small_vector(small_vector&& o) noexcept
      : data_{N ? inline_ptr_() : nullptr},
        size_{0},
        capacity_{N},
        segment_bytes_{0},
        alloc_{o.alloc_} {
    if (o.is_heap_()) {
      take_heap_(o);
    } else {
      take_inline_(o);
    }
  }

  small_vector& operator=(small_vector&& o) noexcept {
    if (this == &o) return *this;
    destroy_elements_();
    free_heap_();
    if constexpr (N == 0) {
      data_ = nullptr;
    } else {
      data_ = inline_ptr_();
    }
    size_ = 0;
    capacity_ = N;
    segment_bytes_ = 0;
    alloc_ = o.alloc_;
    if (o.is_heap_()) {
      take_heap_(o);
    } else {
      take_inline_(o);
    }
    return *this;
  }

  ~small_vector() noexcept {
    destroy_elements_();
    if (alloc_) free_heap_();
  }

  // ── capacity ────────────────────────────────────────────────────

  size_type size() const noexcept { return size_; }
  size_type capacity() const noexcept { return capacity_; }
  bool empty() const noexcept { return size_ == 0; }
  static constexpr size_type inline_capacity() noexcept { return N; }

  // True iff the live storage is the embedded inline buffer.  For
  // `N == 0` there is no inline buffer, so this is always false —
  // distinct from `!is_heap_()`, which would be true for the empty
  // default-constructed state with no heap allocation.
  bool is_inline() const noexcept {
    if constexpr (N == 0) {
      return false;
    } else {
      return data_ == inline_ptr_();
    }
  }

  Alloc& allocator() noexcept { return *alloc_; }
  Alloc const& allocator() const noexcept { return *alloc_; }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements_for_capacity(size_t count) noexcept {
    if (count <= N) {
      return resource_requirements{
          .object_count = count,
          .slot_count = count,
          .alignment = alignof(T),
      };
    }
    size_type narrow{};
    if (!try_size_t_to_size_type_(count, narrow))
      return unexpected{resource_errc::arithmetic_overflow};
    size_type bytes{};
    if (!try_element_bytes_(narrow, bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    return resource_requirements{
        .backing_bytes = static_cast<size_t>(bytes),
        .committed_bytes = static_cast<size_t>(bytes),
        .object_count = count,
        .slot_count = count,
        .alignment = alignof(T),
    };
  }

  // Explicit reserve requests exactly `new_cap` elements from the allocator;
  // implicit growth may still use the documented doubling policy.
  [[nodiscard]] expected<void, resource_errc> try_reserve(
      size_type new_cap) noexcept {
    return try_relocate_to_(new_cap);
  }

  void reserve_or_trap(size_type new_cap) noexcept {
    auto result = try_reserve(new_cap);
    detail::assert_that(result.has_value());
  }

  void reserve(size_type new_cap) noexcept { reserve_or_trap(new_cap); }

  // ── element access ──────────────────────────────────────────────

  T* data() noexcept { return data_; }
  T const* data() const noexcept { return data_; }

  T& operator[](size_type i) noexcept {
#ifndef NDEBUG
    if (i >= size_) trap();
#endif
    return data_[i];
  }
  T const& operator[](size_type i) const noexcept {
#ifndef NDEBUG
    if (i >= size_) trap();
#endif
    return data_[i];
  }

  T& front() noexcept { return data_[0]; }
  T const& front() const noexcept { return data_[0]; }
  T& back() noexcept { return data_[size_ - 1]; }
  T const& back() const noexcept { return data_[size_ - 1]; }

  T* begin() noexcept { return data_; }
  T const* begin() const noexcept { return data_; }
  T* end() noexcept { return data_ + size_; }
  T const* end() const noexcept { return data_ + size_; }

  T const* cbegin() const noexcept { return data_; }
  T const* cend() const noexcept { return data_ + size_; }

  // ── modifiers ───────────────────────────────────────────────────

  void push_back(T const& v) noexcept {
    if (address_in_live_storage_(__builtin_addressof(v))) trap();
    auto required = checked_add_(size_, size_type{1});
    if (required > capacity_) grow_to_(required);
    ::new (static_cast<void*>(data_ + size_)) T(v);
    size_ = required;
  }

  void push_back(T&& v) noexcept {
    if (address_in_live_storage_(__builtin_addressof(v))) trap();
    auto required = checked_add_(size_, size_type{1});
    if (required > capacity_) grow_to_(required);
    ::new (static_cast<void*>(data_ + size_)) T(static_cast<T&&>(v));
    size_ = required;
  }

  [[nodiscard]] expected<void, resource_errc> try_push_back_no_grow(
      T const& v) noexcept {
    if (address_in_live_storage_(__builtin_addressof(v)))
      return unexpected{resource_errc::region_overlap};
    if (size_ == capacity_)
      return unexpected{resource_errc::capacity_exhausted};
    ::new (static_cast<void*>(data_ + size_)) T(v);
    ++size_;
    return {};
  }

  [[nodiscard]] expected<void, resource_errc> try_push_back_no_grow(
      T&& v) noexcept {
    if (address_in_live_storage_(__builtin_addressof(v)))
      return unexpected{resource_errc::region_overlap};
    if (size_ == capacity_)
      return unexpected{resource_errc::capacity_exhausted};
    ::new (static_cast<void*>(data_ + size_)) T(static_cast<T&&>(v));
    ++size_;
    return {};
  }

  template <class... Args>
  T& emplace_back(Args&&... args) noexcept {
    if (any_argument_aliases_storage_(args...)) trap();
    auto required = checked_add_(size_, size_type{1});
    if (required > capacity_) grow_to_(required);
    T* p = ::new (static_cast<void*>(data_ + size_))
        T(static_cast<Args&&>(args)...);
    size_ = required;
    return *p;
  }

  template <class... Args>
  [[nodiscard]] expected<T*, resource_errc> try_emplace_back_no_grow(
      Args&&... args) noexcept {
    if (any_argument_aliases_storage_(args...))
      return unexpected{resource_errc::region_overlap};
    if (size_ == capacity_)
      return unexpected{resource_errc::capacity_exhausted};
    auto* result = ::new (static_cast<void*>(data_ + size_))
        T(static_cast<Args&&>(args)...);
    ++size_;
    return result;
  }

  // Explicit self-copy operation.  The source is copied to caller-visible
  // stack scratch before growth can invalidate it; the ordinary overloads
  // deliberately reject a reference into live storage.
  T& push_back_copy_at(size_type source_index) noexcept {
    detail::assert_that(source_index < size_);
    T scratch{data_[source_index]};
    push_back(scratch);
    return back();
  }

  // Append a non-overlapping range.  The hard form may grow; the fallible form
  // is exactly no-grow and rejects the entire range before constructing any
  // element when current capacity is insufficient.
  void append_range(T const* source, size_t count) noexcept {
    auto narrow_count = checked_size_t_to_size_type_(count);
    validate_bulk_source_(source, narrow_count);
    auto required = checked_add_(size_, narrow_count);
    if (required > capacity_) grow_to_(required);
    copy_construct_range_(data_ + size_, source, narrow_count);
    size_ = required;
  }

  template <size_t Bits>
  void append_range(span<const T, Bits> source) noexcept {
    append_range(source.data, static_cast<size_t>(source.count));
  }

  [[nodiscard]] expected<void, resource_errc> try_append_range_no_grow(
      T const* source, size_t count) noexcept {
    size_type narrow_count = 0;
    if (!try_size_t_to_size_type_(count, narrow_count))
      return unexpected{resource_errc::arithmetic_overflow};
    auto valid = try_validate_bulk_source_(source, narrow_count);
    if (!valid) return valid;
    size_type required = 0;
    if (!try_add_(size_, narrow_count, required))
      return unexpected{resource_errc::arithmetic_overflow};
    if (required > capacity_)
      return unexpected{resource_errc::capacity_exhausted};
    copy_construct_range_(data_ + size_, source, narrow_count);
    size_ = required;
    return {};
  }

  template <size_t Bits>
  [[nodiscard]] expected<void, resource_errc> try_append_range_no_grow(
      span<const T, Bits> source) noexcept {
    return try_append_range_no_grow(source.data,
                                    static_cast<size_t>(source.count));
  }

  // Replace the live sequence from a non-overlapping source range.
  void assign_range(T const* source, size_t count) noexcept {
    auto narrow_count = checked_size_t_to_size_type_(count);
    validate_bulk_source_(source, narrow_count);
    if (narrow_count > capacity_) grow_to_(narrow_count);
    clear();
    copy_construct_range_(data_, source, narrow_count);
    size_ = narrow_count;
  }

  template <size_t Bits>
  void assign_range(span<const T, Bits> source) noexcept {
    assign_range(source.data, static_cast<size_t>(source.count));
  }

  [[nodiscard]] expected<void, resource_errc> try_assign_range_no_grow(
      T const* source, size_t count) noexcept {
    size_type narrow_count = 0;
    if (!try_size_t_to_size_type_(count, narrow_count))
      return unexpected{resource_errc::arithmetic_overflow};
    auto valid = try_validate_bulk_source_(source, narrow_count);
    if (!valid) return valid;
    if (narrow_count > capacity_)
      return unexpected{resource_errc::capacity_exhausted};
    clear();
    copy_construct_range_(data_, source, narrow_count);
    size_ = narrow_count;
    return {};
  }

  template <size_t Bits>
  [[nodiscard]] expected<void, resource_errc> try_assign_range_no_grow(
      span<const T, Bits> source) noexcept {
    return try_assign_range_no_grow(source.data,
                                    static_cast<size_t>(source.count));
  }

  void pop_back() noexcept {
#ifndef NDEBUG
    if (size_ == 0) trap();
#endif
    --size_;
    data_[size_].~T();
  }

  void clear() noexcept {
    destroy_elements_();
    size_ = 0;
  }

  void resize(size_type n) noexcept {
    if (n > capacity_) grow_to_(n);
    if (n > size_) {
      for (size_type i = size_; i < n; ++i)
        ::new (static_cast<void*>(data_ + i)) T{};
    } else if constexpr (!is_trivially_destructible_v<T>) {
      for (size_type i = n; i < size_; ++i) data_[i].~T();
    }
    size_ = n;
  }

  void resize(size_type n, T const& v) noexcept {
    if (n > size_ && address_in_live_storage_(__builtin_addressof(v))) trap();
    if (n > capacity_) grow_to_(n);
    if (n > size_) {
      for (size_type i = size_; i < n; ++i)
        ::new (static_cast<void*>(data_ + i)) T(v);
    } else if constexpr (!is_trivially_destructible_v<T>) {
      for (size_type i = n; i < size_; ++i) data_[i].~T();
    }
    size_ = n;
  }

  [[nodiscard]] expected<void, resource_errc> try_resize_no_grow(
      size_type n) noexcept {
    if (n > capacity_) return unexpected{resource_errc::capacity_exhausted};
    if (n > size_) {
      for (size_type i = size_; i < n; ++i)
        ::new (static_cast<void*>(data_ + i)) T{};
    } else if constexpr (!is_trivially_destructible_v<T>) {
      for (size_type i = n; i < size_; ++i) data_[i].~T();
    }
    size_ = n;
    return {};
  }

  [[nodiscard]] expected<void, resource_errc> try_resize_no_grow(
      size_type n, T const& value) noexcept {
    if (n > size_ && address_in_live_storage_(__builtin_addressof(value)))
      return unexpected{resource_errc::region_overlap};
    if (n > capacity_) return unexpected{resource_errc::capacity_exhausted};
    if (n > size_) {
      for (size_type i = size_; i < n; ++i)
        ::new (static_cast<void*>(data_ + i)) T(value);
    } else if constexpr (!is_trivially_destructible_v<T>) {
      for (size_type i = n; i < size_; ++i) data_[i].~T();
    }
    size_ = n;
    return {};
  }

  void resize_copy_at(size_type n, size_type source_index) noexcept {
    detail::assert_that(source_index < size_);
    if (n <= size_) {
      resize(n);
      return;
    }
    T scratch{data_[source_index]};
    resize(n, scratch);
  }

  // Insert a new element at `pos` by shifting [pos, end) right.
  // Uses destroy+move-construct pattern so it works for types that
  // are not move-assignable (e.g., pair<const Key, Value>).
  // Returns iterator to the inserted element.
  template <class... Args>
  iterator emplace(const_iterator pos, Args&&... args) noexcept {
    if (!valid_insert_position_(pos)) trap();
    if (any_argument_aliases_storage_(args...)) trap();
    // When N==0 and the vector is empty, data_ is nullptr; avoid
    // nullptr arithmetic by short-circuiting the index calculation.
    size_type idx = size_ == 0 ? 0 : static_cast<size_type>(pos - cbegin());
    auto required = checked_add_(size_, size_type{1});
    if (required > capacity_) grow_to_(required);
    // Shift right: move elements [idx, end) one position right
    for (size_type i = size_; i > idx; --i) {
      ::new (static_cast<void*>(data_ + i)) T(static_cast<T&&>(data_[i - 1]));
      data_[i - 1].~T();
    }
    ::new (static_cast<void*>(data_ + idx)) T(static_cast<Args&&>(args)...);
    size_ = required;
    return data_ + idx;
  }

  template <class... Args>
  [[nodiscard]] expected<iterator, resource_errc> try_emplace_no_grow(
      const_iterator pos, Args&&... args) noexcept {
    if (!valid_insert_position_(pos))
      return unexpected{resource_errc::invalid_region};
    if (any_argument_aliases_storage_(args...))
      return unexpected{resource_errc::region_overlap};
    if (size_ == capacity_)
      return unexpected{resource_errc::capacity_exhausted};
    size_type idx = size_ == 0 ? 0 : static_cast<size_type>(pos - cbegin());
    for (size_type i = size_; i > idx; --i) {
      ::new (static_cast<void*>(data_ + i)) T(static_cast<T&&>(data_[i - 1]));
      data_[i - 1].~T();
    }
    ::new (static_cast<void*>(data_ + idx)) T(static_cast<Args&&>(args)...);
    ++size_;
    return data_ + idx;
  }

  iterator insert(const_iterator pos, T const& value) noexcept {
    return emplace(pos, value);
  }

  iterator insert(const_iterator pos, T&& value) noexcept {
    return emplace(pos, static_cast<T&&>(value));
  }

  [[nodiscard]] expected<iterator, resource_errc> try_insert_no_grow(
      const_iterator pos, T const& value) noexcept {
    return try_emplace_no_grow(pos, value);
  }

  [[nodiscard]] expected<iterator, resource_errc> try_insert_no_grow(
      const_iterator pos, T&& value) noexcept {
    return try_emplace_no_grow(pos, static_cast<T&&>(value));
  }

  iterator insert_copy_at(const_iterator pos, size_type source_index) noexcept {
    if (!valid_insert_position_(pos)) trap();
    detail::assert_that(source_index < size_);
    auto idx =
        size_ == 0 ? size_type{0} : static_cast<size_type>(pos - cbegin());
    T scratch{data_[source_index]};
    return emplace(data_ + idx, scratch);
  }

  // Erase the element at `pos` by shifting (pos, end) left.
  // Returns iterator to the element after the erased one (or end).
  iterator erase(const_iterator pos) noexcept {
    if (size_ == 0 || !valid_insert_position_(pos) || pos == cend()) trap();
    size_type idx = static_cast<size_type>(pos - cbegin());
    data_[idx].~T();
    for (size_type i = idx; i + 1 < size_; ++i) {
      ::new (static_cast<void*>(data_ + i)) T(static_cast<T&&>(data_[i + 1]));
      data_[i + 1].~T();
    }
    --size_;
    return data_ + idx;
  }
};

}  // namespace ogi
