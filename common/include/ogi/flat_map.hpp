#pragma once

#include <ogi/small_vector.hpp>
#include <ogi/comparison.hpp>
#include <ogi/pair.hpp>
#include <ogi/ranges.hpp>
#include <ogi/resource.hpp>
#include <ogi/sort.hpp>
#include <ogi/utility.hpp>

namespace ogi {

struct sorted_unique_t {};
struct sorted_t {};
struct unsorted_t {};

inline constexpr sorted_unique_t sorted_unique{};
inline constexpr sorted_t sorted{};
inline constexpr unsorted_t unsorted{};

namespace detail {

struct flat_set_tag {};

// Key extraction: for set mode the entry IS the key; for map mode use .first.
template <class Key, class Entry>
struct flat_map_key {
  static const Key& get(const Entry& e) noexcept { return e.first; }
};

template <class Key>
struct flat_map_key<Key, Key> {
  static const Key& get(const Key& e) noexcept { return e; }
};

}  // namespace detail

// ── flat_map ──────────────────────────────────────────────────────────
//
// Sorted associative container backed by small_vector (contiguous).
// When Value is omitted (default), operates as a flat_set.
//
// The Allocator parameter must satisfy ChainAllocator (e.g.,
// chain_allocator<page_allocator<Bits, PageShift>>).

template <class Key, class Value = detail::flat_set_tag,
          ChainAllocator Alloc = chain_allocator<page_allocator<32, 14>>>
  requires TotallyOrdered<Key>
class flat_map {
 public:
  using key_type = Key;
  using value_type =
      conditional_t<is_same_v<Value, detail::flat_set_tag>, Key, Value>;
  using allocator_t = Alloc;

  static constexpr bool is_set = is_same_v<Value, detail::flat_set_tag>;
  using entry_t = conditional_t<is_set, Key, pair<const Key, Value>>;
  struct unsorted_workspace_tag {};

 private:
  using vec_t = small_vector<entry_t, 0, Alloc>;
  using key_of = detail::flat_map_key<Key, entry_t>;
  using vec_size_type = typename vec_t::size_type;
  using mutable_entry_t = conditional_t<is_set, Key, pair<Key, Value>>;

  struct build_record {
    mutable_entry_t entry;
    size_t ordinal;

    build_record(mutable_entry_t&& e, size_t ord)
        : entry{ogi::move(e)}, ordinal{ord} {}
  };

  using record_vec_t = small_vector<build_record, 0, Alloc>;
  using index_vec_t = small_vector<size_t, 0, Alloc>;

  struct range_count_result {
    bool known;
    vec_size_type count;
  };

  struct copy_source_tag {};
  struct move_source_tag {};

  struct unsorted_workspace_arrays {
    build_record* records;
    size_t* indices;
  };

  vec_t data_;

  static constexpr size_t size_t_max_() noexcept { return ~size_t{0}; }

  static constexpr size_t min_size_(size_t a, size_t b) noexcept {
    return a < b ? a : b;
  }

  static constexpr size_t vec_size_type_max_() noexcept {
    using V = remove_cvref_t<vec_size_type>;
    if constexpr (!is_integral_v<V> || is_same_v<V, bool>) {
      return 0;
    } else if constexpr (is_signed_v<V>) {
      using Unsigned = make_unsigned_t<V>;
      auto max = static_cast<Unsigned>(~Unsigned{0}) >> 1;
      if constexpr (sizeof(Unsigned) > sizeof(size_t))
        return size_t_max_();
      else
        return static_cast<size_t>(max);
    } else if constexpr (sizeof(V) > sizeof(size_t)) {
      return size_t_max_();
    } else {
      return static_cast<size_t>(static_cast<V>(~V{0}));
    }
  }

  static constexpr size_t allocator_request_byte_limit_() noexcept {
    size_t limit = vec_size_type_max_();
    if constexpr (requires { Alloc::max_allocation_request_bytes; }) {
      limit = min_size_(
          limit, static_cast<size_t>(Alloc::max_allocation_request_bytes));
    }
    return limit;
  }

  template <class Element>
  static constexpr size_t max_reservable_element_count_for_() noexcept {
    return allocator_request_byte_limit_() / sizeof(Element);
  }

  static constexpr size_t max_reservable_element_count_() noexcept {
    return max_reservable_element_count_for_<entry_t>();
  }

  template <class D>
  static constexpr bool sized_difference_to_size_t_(D diff,
                                                    size_t& out) noexcept {
    using U = remove_cvref_t<D>;
    if constexpr (!is_integral_v<U> || is_same_v<U, bool>) {
      return false;
    } else if constexpr (is_signed_v<U>) {
      if (diff < U{0}) return false;
      using Unsigned = make_unsigned_t<U>;
      auto u = static_cast<Unsigned>(diff);
      if constexpr (sizeof(Unsigned) > sizeof(size_t)) {
        if (u > static_cast<Unsigned>(size_t_max_())) return false;
      }
      out = static_cast<size_t>(u);
      return true;
    } else if constexpr (is_unsigned_v<U>) {
      if constexpr (sizeof(U) > sizeof(size_t)) {
        if (diff > static_cast<U>(size_t_max_())) return false;
      }
      out = static_cast<size_t>(diff);
      return true;
    } else {
      return false;
    }
  }

  static constexpr bool size_t_to_vec_size_type_(size_t n,
                                                 vec_size_type& out) noexcept {
    if (n > vec_size_type_max_()) return false;
    out = static_cast<vec_size_type>(n);
    return static_cast<size_t>(out) == n;
  }

  static constexpr bool grow_request_element_count_(size_t current,
                                                    size_t required,
                                                    size_t& out) noexcept {
    if (required <= current) {
      out = current;
      return true;
    }

    auto checked_double = [](size_t v, size_t& doubled) noexcept {
      if (v > size_t_max_() / 2) return false;
      doubled = v * 2;
      return true;
    };

    size_t next = 0;
    if (current != 0) {
      if (!checked_double(current, next)) return false;
    } else {
      auto inline_cap = static_cast<size_t>(vec_t::inline_capacity());
      if (inline_cap != 0) {
        if (!checked_double(inline_cap, next)) return false;
      } else {
        next = 1;
      }
    }

    while (next < required) {
      if (!checked_double(next, next)) return false;
    }
    out = next;
    return true;
  }

  template <class Vec>
  bool reserve_count_safe_for_(Vec const& v,
                               vec_size_type count) const noexcept {
    auto required = static_cast<size_t>(count);
    auto current = static_cast<size_t>(v.capacity());
    size_t request = 0;
    if (!grow_request_element_count_(current, required, request)) return false;
    return request <= vec_size_type_max_() &&
           request <=
               max_reservable_element_count_for_<typename Vec::value_type>();
  }

  bool reserve_count_safe_(vec_size_type count) const noexcept {
    return reserve_count_safe_for_(data_, count);
  }

  template <class Vec, class R>
  range_count_result range_count_if_sized_for_(Vec const& v, R& r) const {
    if constexpr (SizedRange<R>) {
      size_t count = 0;
      if (sized_difference_to_size_t_(r.end() - r.begin(), count)) {
        vec_size_type vec_count = 0;
        if (size_t_to_vec_size_type_(count, vec_count) &&
            reserve_count_safe_for_(v, vec_count))
          return {true, vec_count};
      }
    }
    return {false, 0};
  }

  template <class R>
  range_count_result range_count_if_sized_(R& r) const {
    return range_count_if_sized_for_(data_, r);
  }

  template <class R>
  static constexpr bool consuming_range_ =
      !is_lvalue_reference_v<R> && !is_const_v<remove_reference_t<R>>;

  template <class R, class E>
  static constexpr bool move_source_ =
      consuming_range_<R> && !is_const_v<remove_reference_t<E>>;

  template <class P>
  static constexpr bool is_entry_pointer_ =
      is_pointer_v<remove_cvref_t<P>> &&
      is_same_v<remove_cv_t<remove_pointer_t<remove_cvref_t<P>>>, entry_t>;

  bool pointer_inside_live_storage_(entry_t const* p) const noexcept {
    if (data_.empty() || p == nullptr) return false;
    auto bytes = static_cast<size_t>(data_.size()) * sizeof(entry_t);
    auto lo = reinterpret_cast<uintptr_t>(data_.data());
    auto hi = lo + bytes;
    auto addr = reinterpret_cast<uintptr_t>(p);
    return lo <= addr && addr < hi;
  }

  bool pointer_range_overlaps_live_storage_(
      entry_t const* first, entry_t const* last) const noexcept {
    if (data_.empty() || first == last) return false;
    if (first == nullptr || last == nullptr)
      return pointer_inside_live_storage_(first) ||
             pointer_inside_live_storage_(last);

    auto bytes = static_cast<size_t>(data_.size()) * sizeof(entry_t);
    auto data_lo = reinterpret_cast<uintptr_t>(data_.data());
    auto data_hi = data_lo + bytes;
    auto range_lo = reinterpret_cast<uintptr_t>(first);
    auto range_hi = reinterpret_cast<uintptr_t>(last);

    if (range_hi < range_lo) {
      return pointer_inside_live_storage_(first) ||
             pointer_inside_live_storage_(last);
    }
    return range_lo < data_hi && data_lo < range_hi;
  }

  template <class R>
  void assert_not_self_build_(R& r) const noexcept {
    if constexpr (is_same_v<remove_cvref_t<R>, flat_map>) {
      detail::assert_that(&r != this);
    } else if constexpr (Range<R>) {
      auto first = r.begin();
      auto last = r.end();
      if constexpr (is_entry_pointer_<decltype(first)> &&
                    is_entry_pointer_<decltype(last)>) {
        detail::assert_that(!pointer_range_overlaps_live_storage_(first, last));
      } else if constexpr (is_entry_pointer_<decltype(first)>) {
        detail::assert_that(!pointer_inside_live_storage_(first));
      }
    }
  }

  template <class E>
  static const Key& source_key(E& e) noexcept {
    if constexpr (is_set)
      return e;
    else
      return e.first;
  }

  template <class E>
  static mutable_entry_t make_mutable_entry(E& e, copy_source_tag) {
    if constexpr (is_set)
      return mutable_entry_t{e};
    else
      return mutable_entry_t{e.first, e.second};
  }

  template <class E>
  static mutable_entry_t make_mutable_entry(E& e, move_source_tag) {
    if constexpr (is_set)
      return mutable_entry_t{ogi::move(e)};
    else
      return mutable_entry_t{ogi::move(e.first), ogi::move(e.second)};
  }

  template <class R, class E>
  static mutable_entry_t make_mutable_entry_for_(E& e) {
    if constexpr (move_source_<R, E>)
      return make_mutable_entry(e, move_source_tag{});
    else
      return make_mutable_entry(e, copy_source_tag{});
  }

  static entry_t freeze_entry(mutable_entry_t&& e) {
    if constexpr (is_set)
      return entry_t{ogi::move(e)};
    else
      return entry_t{ogi::move(e.first), ogi::move(e.second)};
  }

  template <class R, class E>
  void append_final_entry(E& e) {
    if constexpr (move_source_<R, E>) {
      if constexpr (is_set)
        data_.emplace_back(ogi::move(e));
      else
        data_.emplace_back(ogi::move(e.first), ogi::move(e.second));
    } else {
      if constexpr (is_set)
        data_.emplace_back(e);
      else
        data_.emplace_back(e.first, e.second);
    }
  }

  static expected<void, resource_errc> validate_source_pointer_(
      entry_t const* source, size_t count, entry_t const* live,
      size_t live_count) noexcept {
    if (count != 0 && source == nullptr)
      return unexpected{resource_errc::invalid_region};
    if (count == 0 || live_count == 0) return {};
    size_t source_bytes{};
    size_t live_bytes{};
    if (!resource_detail::checked_multiply(count, sizeof(entry_t),
                                           source_bytes) ||
        !resource_detail::checked_multiply(live_count, sizeof(entry_t),
                                           live_bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    auto source_first = reinterpret_cast<uintptr_t>(source);
    auto live_first = reinterpret_cast<uintptr_t>(live);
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

  static expected<void, resource_errc> validate_disjoint_byte_ranges_(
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

  static expected<unsorted_workspace_arrays, resource_errc>
  try_bind_unsorted_workspace_(
      borrowed_region<unsorted_workspace_tag> workspace,
      size_t count) noexcept {
    auto required = unsorted_workspace_requirements(count);
    if (!required) return unexpected{required.error()};
    if (workspace.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (count == 0) return unsorted_workspace_arrays{nullptr, nullptr};
    if (workspace.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(workspace.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};

    size_t record_bytes{};
    size_t index_offset{};
    if (!resource_detail::checked_multiply(count, sizeof(build_record),
                                           record_bytes) ||
        !resource_detail::checked_align_up(record_bytes, alignof(size_t),
                                           index_offset))
      return unexpected{resource_errc::arithmetic_overflow};
    auto* records = reinterpret_cast<build_record*>(workspace.data());
    auto* indices = reinterpret_cast<size_t*>(workspace.data() + index_offset);
    return unsorted_workspace_arrays{records, indices};
  }

  template <class SourceEntry, class SourceTag>
  expected<void, resource_errc> try_assign_unsorted_pointer_no_grow_(
      SourceEntry* source, size_t count,
      borrowed_region<unsorted_workspace_tag> workspace,
      SourceTag source_tag) noexcept {
    auto source_valid =
        validate_source_pointer_(source, count, data_.data(), data_.size());
    if (!source_valid) return source_valid;
    vec_size_type narrow_count{};
    if (!size_t_to_vec_size_type_(count, narrow_count))
      return unexpected{resource_errc::arithmetic_overflow};
    (void)narrow_count;
    if (count > static_cast<size_t>(data_.capacity()))
      return unexpected{resource_errc::capacity_exhausted};
    auto arrays = try_bind_unsorted_workspace_(workspace, count);
    if (!arrays) return unexpected{arrays.error()};
    size_t source_bytes{};
    size_t output_bytes{};
    if (!resource_detail::checked_multiply(count, sizeof(entry_t),
                                           source_bytes) ||
        !resource_detail::checked_multiply(
            static_cast<size_t>(data_.capacity()), sizeof(entry_t),
            output_bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    auto source_disjoint = validate_disjoint_byte_ranges_(
        source, source_bytes, workspace.data(), workspace.size());
    if (!source_disjoint) return source_disjoint;
    auto output_disjoint = validate_disjoint_byte_ranges_(
        data_.data(), output_bytes, workspace.data(), workspace.size());
    if (!output_disjoint) return output_disjoint;

    for (size_t i = 0; i < count; ++i) {
      ::new (static_cast<void*>(arrays->records + i))
          build_record{make_mutable_entry(source[i], source_tag), i};
      arrays->indices[i] = i;
    }

    if (count > 1) {
      ogi::sort_in_place(arrays->indices, arrays->indices + count,
                         [&](size_t a, size_t b) noexcept {
                           const Key& ka = source_key(arrays->records[a].entry);
                           const Key& kb = source_key(arrays->records[b].entry);
                           if (ka < kb) return true;
                           if (kb < ka) return false;
                           return arrays->records[a].ordinal <
                                  arrays->records[b].ordinal;
                         });
    }

    data_.clear();
    for (size_t i = 0; i < count; ++i) {
      auto& rec = arrays->records[arrays->indices[i]];
      const Key& key = source_key(rec.entry);
      if (!data_.empty() && key == key_of::get(data_.back())) continue;
      auto admitted =
          data_.try_emplace_back_no_grow(freeze_entry(ogi::move(rec.entry)));
      detail::assert_that(admitted.has_value());
    }
    for (size_t i = 0; i < count; ++i) arrays->records[i].~build_record();
    return {};
  }

 public:
  using const_iterator = typename vec_t::const_iterator;
  using iterator =
      conditional_t<is_set, const_iterator, typename vec_t::iterator>;

  // ── lifetime ────────────────────────────────────────────────────────

  explicit flat_map(Alloc& alloc) noexcept : data_{alloc} {}

  flat_map(flat_map&&) noexcept = default;
  flat_map& operator=(flat_map&&) noexcept = default;
  flat_map(const flat_map&) = delete;
  flat_map& operator=(const flat_map&) = delete;

  // ── capacity ────────────────────────────────────────────────────────

  bool empty() const noexcept { return data_.empty(); }
  size_t size() const noexcept { return data_.size(); }
  size_t capacity() const noexcept { return data_.capacity(); }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements_for_capacity(size_t count) noexcept {
    return vec_t::requirements_for_capacity(count);
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  unsorted_workspace_requirements(size_t count) noexcept {
    size_t record_bytes{};
    size_t index_bytes{};
    size_t index_offset{};
    size_t bytes{};
    size_t workspace_objects{};
    if (!resource_detail::checked_multiply(count, sizeof(build_record),
                                           record_bytes) ||
        !resource_detail::checked_multiply(count, sizeof(size_t),
                                           index_bytes) ||
        !resource_detail::checked_align_up(record_bytes, alignof(size_t),
                                           index_offset) ||
        !resource_detail::checked_add(index_offset, index_bytes, bytes) ||
        !resource_detail::checked_add(count, count, workspace_objects))
      return unexpected{resource_errc::arithmetic_overflow};
    constexpr size_t alignment = alignof(build_record) > alignof(size_t)
                                     ? alignof(build_record)
                                     : alignof(size_t);
    return resource_requirements{
        .backing_bytes = bytes,
        .committed_bytes = bytes,
        .object_count = workspace_objects,
        .slot_count = workspace_objects,
        .alignment = alignment,
    };
  }

  [[nodiscard]] expected<void, resource_errc> try_reserve(
      size_t new_capacity) noexcept {
    vec_size_type narrow{};
    if (!size_t_to_vec_size_type_(new_capacity, narrow))
      return unexpected{resource_errc::arithmetic_overflow};
    return data_.try_reserve(narrow);
  }

  void reserve_or_trap(size_t new_capacity) noexcept {
    auto admitted = try_reserve(new_capacity);
    detail::assert_that(admitted.has_value());
  }

  void reserve(size_t new_capacity) noexcept { reserve_or_trap(new_capacity); }

  // ── element access ──────────────────────────────────────────────────

  conditional_t<is_set, const entry_t&, entry_t&> front() noexcept {
    return data_.front();
  }
  const entry_t& front() const noexcept { return data_.front(); }
  conditional_t<is_set, const entry_t&, entry_t&> back() noexcept {
    return data_.back();
  }
  const entry_t& back() const noexcept { return data_.back(); }

  // ── iterators ───────────────────────────────────────────────────────

  iterator begin() noexcept {
    if constexpr (is_set)
      return data_.cbegin();
    else
      return data_.begin();
  }
  iterator end() noexcept {
    if constexpr (is_set)
      return data_.cend();
    else
      return data_.end();
  }
  const_iterator begin() const noexcept { return data_.begin(); }
  const_iterator end() const noexcept { return data_.end(); }
  const_iterator cbegin() const noexcept { return data_.cbegin(); }
  const_iterator cend() const noexcept { return data_.cend(); }

  // ── comparison ──────────────────────────────────────────────────────

  friend bool operator==(const flat_map& a, const flat_map& b) noexcept
    requires EqualityComparable<entry_t>
  {
    if (a.size() != b.size()) return false;
    auto ai = a.cbegin();
    auto bi = b.cbegin();
    for (; ai != a.cend(); ++ai, ++bi) {
      if (!(*ai == *bi)) return false;
    }
    return true;
  }

  friend bool operator<(const flat_map& a, const flat_map& b) noexcept
    requires TotallyOrdered<entry_t>
  {
    auto ai = a.cbegin();
    auto bi = b.cbegin();
    for (; ai != a.cend() && bi != b.cend(); ++ai, ++bi) {
      if (*ai < *bi) return true;
      if (*bi < *ai) return false;
    }
    return ai == a.cend() && bi != b.cend();
  }

  // ── lookup ──────────────────────────────────────────────────────────

  iterator lower_bound(const Key& key) noexcept {
    size_t lo = 0, hi = data_.size();
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (key_of::get(data_[mid]) < key)
        lo = mid + 1;
      else
        hi = mid;
    }
    if (lo == data_.size()) return end();
    return data_.begin() + lo;
  }

  const_iterator lower_bound(const Key& key) const noexcept {
    size_t lo = 0, hi = data_.size();
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (key_of::get(data_[mid]) < key)
        lo = mid + 1;
      else
        hi = mid;
    }
    if (lo == data_.size()) return end();
    return data_.begin() + lo;
  }

  iterator find(const Key& key) noexcept {
    auto it = lower_bound(key);
    if (it != end() && key_of::get(*it) == key) return it;
    return end();
  }

  const_iterator find(const Key& key) const noexcept {
    auto it = lower_bound(key);
    if (it != end() && key_of::get(*it) == key) return it;
    return end();
  }

  bool contains(const Key& key) const noexcept { return find(key) != end(); }

  // ── bulk build ──────────────────────────────────────────────────────

  // The planned pointer/count builders validate the complete source,
  // capacity, and (for canonicalization) caller workspace before clearing the
  // old map.  Thus every reported failure preserves allocator ownership,
  // elements, size, and capacity.
  [[nodiscard]] expected<void, resource_errc> try_assign_sorted_unique_no_grow(
      entry_t const* source, size_t count) noexcept {
    auto valid =
        validate_source_pointer_(source, count, data_.data(), data_.size());
    if (!valid) return valid;
    vec_size_type narrow{};
    if (!size_t_to_vec_size_type_(count, narrow))
      return unexpected{resource_errc::arithmetic_overflow};
    (void)narrow;
    if (count > static_cast<size_t>(data_.capacity()))
      return unexpected{resource_errc::capacity_exhausted};
    for (size_t i = 1; i < count; ++i) {
      if (!(key_of::get(source[i - 1]) < key_of::get(source[i])))
        return unexpected{resource_errc::policy_mismatch};
    }
    data_.clear();
    for (size_t i = 0; i < count; ++i) {
      auto admitted = data_.try_emplace_back_no_grow(source[i]);
      detail::assert_that(admitted.has_value());
    }
    return {};
  }

  [[nodiscard]] expected<void, resource_errc> try_assign_sorted_no_grow(
      entry_t const* source, size_t count) noexcept {
    auto valid =
        validate_source_pointer_(source, count, data_.data(), data_.size());
    if (!valid) return valid;
    vec_size_type narrow{};
    if (!size_t_to_vec_size_type_(count, narrow))
      return unexpected{resource_errc::arithmetic_overflow};
    (void)narrow;
    if (count > static_cast<size_t>(data_.capacity()))
      return unexpected{resource_errc::capacity_exhausted};
    for (size_t i = 1; i < count; ++i) {
      if (key_of::get(source[i]) < key_of::get(source[i - 1]))
        return unexpected{resource_errc::policy_mismatch};
    }
    data_.clear();
    for (size_t i = 0; i < count; ++i) {
      if (!data_.empty() && key_of::get(source[i]) == key_of::get(data_.back()))
        continue;
      auto admitted = data_.try_emplace_back_no_grow(source[i]);
      detail::assert_that(admitted.has_value());
    }
    return {};
  }

  [[nodiscard]] expected<void, resource_errc> try_assign_unsorted_no_grow(
      entry_t const* source, size_t count,
      borrowed_region<unsorted_workspace_tag> workspace) noexcept {
    return try_assign_unsorted_pointer_no_grow_(source, count, workspace,
                                                copy_source_tag{});
  }

  // The move spelling exposes successful consumption of `source`. Admission
  // failures occur before the first source element is moved.
  [[nodiscard]] expected<void, resource_errc> try_assign_unsorted_move_no_grow(
      entry_t* source, size_t count,
      borrowed_region<unsorted_workspace_tag> workspace) noexcept {
    return try_assign_unsorted_pointer_no_grow_(source, count, workspace,
                                                move_source_tag{});
  }

  template <Range R>
  static flat_map from_sorted_unique(Alloc& alloc, R&& r) {
    flat_map out{alloc};
    out.assign_sorted_unique(ogi::forward<R>(r));
    return out;
  }

  template <Range R>
  static flat_map from_sorted(Alloc& alloc, R&& r) {
    flat_map out{alloc};
    out.assign_sorted(ogi::forward<R>(r));
    return out;
  }

  template <Range R>
  static flat_map from_unsorted(Alloc& alloc, R&& r) {
    flat_map out{alloc};
    out.assign_unsorted(ogi::forward<R>(r));
    return out;
  }

  template <Range R>
  void assign_sorted_unique(R&& r) {
    auto& rr = r;
    assert_not_self_build_(rr);
    data_.clear();
    auto counted = range_count_if_sized_(rr);
    if (counted.known) data_.reserve(counted.count);

    auto last = rr.end();
    for (auto it = rr.begin(); !(it == last); ++it) {
      decltype(auto) elem = *it;
      const Key& key = source_key(elem);
      if (!data_.empty()) {
        const Key& prev = key_of::get(data_.back());
        detail::assert_that(prev < key);
      }
      append_final_entry<R>(elem);
    }
  }

  template <Range R>
  void assign_sorted(R&& r) {
    auto& rr = r;
    assert_not_self_build_(rr);
    data_.clear();
    auto counted = range_count_if_sized_(rr);
    if (counted.known) data_.reserve(counted.count);

    auto last = rr.end();
    for (auto it = rr.begin(); !(it == last); ++it) {
      decltype(auto) elem = *it;
      const Key& key = source_key(elem);
      if (!data_.empty()) {
        const Key& prev = key_of::get(data_.back());
        detail::assert_that(!(key < prev));
        if (key == prev) continue;
      }
      append_final_entry<R>(elem);
    }
  }

  template <Range R>
  void assign_unsorted(R&& r) {
    auto& rr = r;
    assert_not_self_build_(rr);
    data_.clear();

    record_vec_t records{data_.allocator()};
    auto counted = range_count_if_sized_for_(records, rr);
    if (counted.known) records.reserve(counted.count);

    size_t ordinal = 0;
    auto last = rr.end();
    for (auto it = rr.begin(); !(it == last); ++it) {
      decltype(auto) elem = *it;
      records.emplace_back(make_mutable_entry_for_<R>(elem), ordinal);
      detail::assert_that(ordinal != size_t_max_());
      ++ordinal;
    }

    index_vec_t indices{data_.allocator()};
    auto staged = static_cast<size_t>(records.size());
    vec_size_type staged_count = 0;
    if (size_t_to_vec_size_type_(staged, staged_count) &&
        reserve_count_safe_for_(indices, staged_count))
      indices.reserve(staged_count);

    for (size_t i = 0; i < staged; ++i) indices.emplace_back(i);

    if (staged > 1) {
      ogi::sort(indices.begin(), indices.end(),
                [&](size_t a, size_t b) noexcept {
                  const Key& ka = source_key(records[a].entry);
                  const Key& kb = source_key(records[b].entry);
                  if (ka < kb) return true;
                  if (kb < ka) return false;
                  return records[a].ordinal < records[b].ordinal;
                });
    }

    if (size_t_to_vec_size_type_(staged, staged_count) &&
        reserve_count_safe_(staged_count))
      data_.reserve(staged_count);

    for (auto idx : indices) {
      build_record& rec = records[idx];
      const Key& key = source_key(rec.entry);
      if (!data_.empty() && key == key_of::get(data_.back())) continue;
      data_.emplace_back(freeze_entry(ogi::move(rec.entry)));
    }
  }

  // ── modifiers ───────────────────────────────────────────────────────

  iterator insert(const Key& key)
    requires is_set
  {
    auto pos = lower_bound(key);
    if (pos != end() && key_of::get(*pos) == key) return pos;
    return data_.emplace(pos, key);
  }

  [[nodiscard]] expected<pair<iterator, bool>, resource_errc>
  try_insert_no_grow(const Key& key)
    requires is_set
  {
    auto pos = lower_bound(key);
    if (pos != end() && key_of::get(*pos) == key)
      return pair<iterator, bool>{pos, false};
    if (data_.size() == data_.capacity())
      return unexpected{resource_errc::capacity_exhausted};
    auto admitted = data_.try_emplace_no_grow(pos, key);
    if (!admitted) return unexpected{admitted.error()};
    return pair<iterator, bool>{*admitted, true};
  }

  iterator insert(const Key& key, const Value& value)
    requires(!is_set)
  {
    auto pos = lower_bound(key);
    if (pos != end() && key_of::get(*pos) == key) return pos;
    return data_.emplace(pos, entry_t{key, value});
  }

  [[nodiscard]] expected<pair<iterator, bool>, resource_errc>
  try_insert_no_grow(const Key& key, const Value& value)
    requires(!is_set)
  {
    auto pos = lower_bound(key);
    if (pos != end() && key_of::get(*pos) == key)
      return pair<iterator, bool>{pos, false};
    if (data_.size() == data_.capacity())
      return unexpected{resource_errc::capacity_exhausted};
    auto admitted = data_.try_emplace_no_grow(pos, entry_t{key, value});
    if (!admitted) return unexpected{admitted.error()};
    return pair<iterator, bool>{*admitted, true};
  }

  iterator insert(const pair<const Key, Value>& entry)
    requires(!is_set)
  {
    const Key& key = entry.first;
    auto pos = lower_bound(key);
    if (pos != end() && key_of::get(*pos) == key) return pos;
    return data_.emplace(pos, entry);
  }

  [[nodiscard]] expected<pair<iterator, bool>, resource_errc>
  try_insert_no_grow(const pair<const Key, Value>& entry)
    requires(!is_set)
  {
    auto pos = lower_bound(entry.first);
    if (pos != end() && key_of::get(*pos) == entry.first)
      return pair<iterator, bool>{pos, false};
    if (data_.size() == data_.capacity())
      return unexpected{resource_errc::capacity_exhausted};
    auto admitted = data_.try_emplace_no_grow(pos, entry);
    if (!admitted) return unexpected{admitted.error()};
    return pair<iterator, bool>{*admitted, true};
  }

  template <class... Args>
  pair<iterator, bool> try_emplace(const Key& key, Args&&... args)
    requires(!is_set)
  {
    auto pos = lower_bound(key);
    if (pos != end() && key_of::get(*pos) == key)
      return pair<iterator, bool>{pos, false};
    auto it =
        data_.emplace(pos, entry_t{key, Value{ogi::forward<Args>(args)...}});
    return pair<iterator, bool>{it, true};
  }

  template <class... Args>
  [[nodiscard]] expected<pair<iterator, bool>, resource_errc>
  try_emplace_no_grow(const Key& key, Args&&... args)
    requires(!is_set)
  {
    auto pos = lower_bound(key);
    if (pos != end() && key_of::get(*pos) == key)
      return pair<iterator, bool>{pos, false};
    if (data_.size() == data_.capacity())
      return unexpected{resource_errc::capacity_exhausted};
    auto admitted = data_.try_emplace_no_grow(
        pos, entry_t{key, Value{ogi::forward<Args>(args)...}});
    if (!admitted) return unexpected{admitted.error()};
    return pair<iterator, bool>{*admitted, true};
  }

  iterator erase(const_iterator pos) noexcept { return data_.erase(pos); }

  bool erase(const Key& key) noexcept {
    auto it = find(key);
    if (it == end()) return false;
    data_.erase(it);
    return true;
  }

  void clear() noexcept { data_.clear(); }
};

// ── set alias ────────────────────────────────────────────────────────

template <class Key,
          ChainAllocator Alloc = chain_allocator<page_allocator<32, 14>>>
  requires TotallyOrdered<Key>
using flat_set = flat_map<Key, detail::flat_set_tag, Alloc>;

// ── backward-compatible alias ─────────────────────────────────────────
//
// Old code uses flat_map<Key, Value, PageAllocator, PagesPerBlock>.
// This alias maps to the new form using chain_allocator.  The
// PagesPerBlock parameter is absorbed (the new chain handles variable
// block sizes natively).

template <class Key, class Value, PageAllocator A, size_t /*PagesPerBlock*/ = 1>
using flat_map_v1 = flat_map<Key, Value, chain_allocator<A>>;

}  // namespace ogi
