#pragma once

#include <ogi/resource.hpp>
#include <ogi/storage_geometry.hpp>
#include <ogi/utility.hpp>

namespace ogi {

namespace detail {

// ── default comparator ─────────────────────────────────────────────

struct less {
  template <typename A, typename B>
  constexpr bool operator()(const A& a, const B& b) const noexcept {
    return a < b;
  }
};

// ── insertion sort ─────────────────────────────────────────────────

template <typename I, typename Comp>
void insertion_sort(I first, I last, Comp& comp) noexcept {
  if (first == last) return;
  for (auto i = first + 1; i < last; ++i) {
    if (!comp(*i, *(i - 1))) continue;
    auto key = move(*i);
    auto j = i;
    do {
      *j = move(*(j - 1));
      --j;
    } while (j > first && comp(key, *(j - 1)));
    *j = move(key);
  }
}

// ── heap sort ──────────────────────────────────────────────────────

template <typename I, typename Comp>
void sift_down(I first, ptrdiff_t len, ptrdiff_t pos, Comp& comp) noexcept {
  auto val = move(first[pos]);
  while (pos < len / 2) {
    auto child = 2 * pos + 1;
    if (child + 1 < len && comp(first[child], first[child + 1])) ++child;
    if (!comp(val, first[child])) break;
    first[pos] = move(first[child]);
    pos = child;
  }
  first[pos] = move(val);
}

template <typename I, typename Comp>
void heap_sort(I first, I last, Comp& comp) noexcept {
  auto n = last - first;
  if (n < 2) return;

  // Build max-heap.
  for (auto i = n / 2 - 1; i >= 0; --i) sift_down(first, n, i, comp);

  // Extract-max loop.
  for (auto i = n - 1; i > 0; --i) {
    swap(first[0], first[i]);
    sift_down(first, i, static_cast<ptrdiff_t>(0), comp);
  }
}

// ── median of three ────────────────────────────────────────────────

template <typename I, typename Comp>
I median_of_three(I first, I last, Comp& comp) noexcept {
  auto mid = first + (last - first) / 2;
  auto back = last - 1;
  if (comp(*mid, *first)) swap(*mid, *first);
  if (comp(*back, *first)) swap(*back, *first);
  if (comp(*mid, *back)) swap(*mid, *back);
  // Pivot is now at back.
  return back;
}

// ── introsort ──────────────────────────────────────────────────────

template <typename I, typename Comp>
void introsort_impl(I first, I last, Comp& comp, int depth) noexcept {
  while (last - first > 16) {
    if (depth == 0) {
      heap_sort(first, last, comp);
      return;
    }
    --depth;

    // Median-of-three pivot; pivot value placed at last-1.
    auto pivot = median_of_three(first, last, comp);
    auto pivot_val = move(*pivot);

    // Hoare-style partition.
    auto lo = first;
    auto hi = pivot - 1;
    for (;;) {
      while (comp(*lo, pivot_val)) ++lo;
      while (lo < hi && comp(pivot_val, *hi)) --hi;
      if (lo >= hi) break;
      swap(*lo, *hi);
      ++lo;
      --hi;
    }
    // Place pivot.
    *pivot = move(*lo);
    *lo = move(pivot_val);

    // Recurse on smaller half, loop on larger (tail-call optimization).
    if (lo - first < last - (lo + 1)) {
      introsort_impl(first, lo, comp, depth);
      first = lo + 1;
    } else {
      introsort_impl(lo + 1, last, comp, depth);
      last = lo;
    }
  }
  insertion_sort(first, last, comp);
}

}  // namespace detail

struct bounded_ordered_insert_result {
  size_t count{},index{};
  bool inserted{},evicted{};
};

// Insert one candidate into a sorted best-capacity prefix, evicting only its
// last element when full. Existing equivalent elements precede the candidate;
// a candidate after the full prefix is discarded with index==capacity. The
// result is returned by value; there is no borrowed count/output descriptor.
//
// The caller supplies capacity live writable non-CV trivially-copyable objects
// and a count<=capacity prefix sorted by this same consistent, pure noexcept
// comparator. Candidate and comparator/key storage stay live; comparisons must
// not mutate/reenter participating storage. Candidate bytes must be disjoint
// from the FULL destination array, including unused/evicted slots. There is no
// input sorting, allocation, growth, lifetime, cancellation or publication.
//
// Count, destination null/alignment/extent, candidate geometry, then overlap
// are checked before comparisons or writes. Refusal preserves every array byte.
// Zero capacity with zero count inspects no pointers and invokes no comparator.
// All comparisons precede nonfallible shifts/copy; input candidate bytes are never
// written. Range checks prove representability, not arbitrary pointer validity.
template<class T,class Compare>
[[nodiscard]] expected<bounded_ordered_insert_result,resource_errc>
try_insert_bounded_sorted(T* slots,size_t capacity,size_t count,
                          const T& candidate,const Compare& less) noexcept {
  static_assert(is_same_v<T,remove_cv_t<T>>&&!is_array_v<T>);
  static_assert(is_trivially_copyable_v<T>);
  static_assert(noexcept(less(candidate,slots[0])));
  if(count>capacity)return unexpected{resource_errc::invalid_region};
  if(!capacity)return bounded_ordered_insert_result{};
  if(!slots)return unexpected{resource_errc::invalid_region};
  if(reinterpret_cast<uintptr_t>(slots)%alignof(T))
    return unexpected{resource_errc::invalid_alignment};
  address_range destination{},source{};
  if(capacity>~size_t{0}/sizeof(T)||
       !checked_storage_range(slots,capacity,sizeof(T),alignof(T),destination)||
       !checked_storage_range(&candidate,1,sizeof(T),alignof(T),source))
    return unexpected{resource_errc::arithmetic_overflow};
  if(address_ranges_overlap(destination,source))
    return unexpected{resource_errc::region_overlap};
  size_t index{};
  while(index<count&&!less(candidate,slots[index]))++index;
  if(index==capacity)return bounded_ordered_insert_result{count,index,false,false};
  const auto next=count<capacity?count+1:count;
  const auto shifted=next-index-1;
  if(shifted)__builtin_memmove(slots+index+1,slots+index,shifted*sizeof(T));
  __builtin_memcpy(slots+index,&candidate,sizeof(T));
  return bounded_ordered_insert_result{next,index,true,count==capacity};
}

// Unstable heap ordering of a borrowed writable random-access range with a
// signed representable distance. Comparisons must use consistent value keys;
// the range, comparator and any borrowed keys outlive this synchronous call.
// The algorithm acquires no backing storage. Equal endpoints, including null,
// return before subtraction or element access; a singleton is also untouched.
template <typename I, typename Comp>
void heap_sort_in_place(I first, I last, Comp comp) noexcept {
  if (first == last) return;
  detail::heap_sort(first, last, comp);
}

// ── sort ───────────────────────────────────────────────────────────

// Introsort is deliberately in-place: it acquires no backing storage and
// reorders the complete input range.  The named API and zero-byte requirement
// query make that side effect and its planning cost explicit.  `sort` remains
// as a compatibility spelling.
struct sort_in_place_workspace_tag {};

[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
sort_in_place_requirements(size_t) noexcept {
  return resource_requirements{};
}

template <typename I, typename Comp>
void sort_in_place(I first, I last, Comp comp) noexcept {
  auto n = last - first;
  if (n < 2) return;
  int depth = 2 * bit_width(static_cast<unsigned long long>(n));
  detail::introsort_impl(first, last, comp, depth);
}

template <typename I>
void sort_in_place(I first, I last) noexcept {
  sort_in_place(first, last, detail::less{});
}

template <typename I, typename Comp>
[[nodiscard]] expected<void, resource_errc> try_sort_in_place(
    I first, I last, borrowed_region<sort_in_place_workspace_tag>,
    Comp comp) noexcept {
  auto n = last - first;
  if (n < 0) return unexpected{resource_errc::invalid_region};
  sort_in_place(first, last, ogi::move(comp));
  return {};
}

template <typename I>
[[nodiscard]] expected<void, resource_errc> try_sort_in_place(
    I first, I last,
    borrowed_region<sort_in_place_workspace_tag> workspace = {}) noexcept {
  return try_sort_in_place(first, last, workspace, detail::less{});
}

template <typename I, typename Comp>
void sort(I first, I last, Comp comp) noexcept {
  sort_in_place(first, last, ogi::move(comp));
}

template <typename I>
void sort(I first, I last) noexcept {
  sort_in_place(first, last);
}

// ── shell sort ─────────────────────────────────────────────────────
//
// Ciura gap sequence.  Good on partially-sorted inputs and on small
// to medium arrays (up to a few thousand elements).  Iterative with
// no recursion or depth parameter, in-place, not stable.  Prefer
// `sort` when you need introsort's O(n log n) worst-case bound;
// prefer `shell_sort` when iterative control flow and simplicity
// matter more than the asymptotic guarantee.

template <typename I, typename Comp>
void shell_sort(I first, I last, Comp comp) noexcept {
  static constexpr ptrdiff_t gaps[] = {701, 301, 132, 57, 23, 10, 4, 1};
  auto n = last - first;
  if (n < 2) return;
  for (auto gap : gaps) {
    if (gap >= n) continue;
    for (auto i = first + gap; i < last; ++i) {
      auto key = move(*i);
      auto j = i;
      while (j - first >= gap && comp(key, *(j - gap))) {
        *j = move(*(j - gap));
        j -= gap;
      }
      *j = move(key);
    }
  }
}

template <typename I>
void shell_sort(I first, I last) noexcept {
  shell_sort(first, last, detail::less{});
}

// ── lower_bound ────────────────────────────────────────────────────

template <typename I, typename T, typename Comp>
I lower_bound(I first, I last, const T& value, Comp comp) noexcept {
  while (first < last) {
    auto mid = first + (last - first) / 2;
    if (comp(*mid, value))
      first = mid + 1;
    else
      last = mid;
  }
  return first;
}

template <typename I, typename T>
I lower_bound(I first, I last, const T& value) noexcept {
  return lower_bound(first, last, value, detail::less{});
}

}  // namespace ogi
