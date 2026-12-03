#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// Return true with a negative/zero/positive order, or false to stop. Error,
// work and cancellation state belong to the borrowed caller context.
using compare_u64_fallible = bool (*)(void*, uint64_t, uint64_t, int&) noexcept;

enum class u64_sort_swap_kind : uint8_t { sift,extraction };
// Synchronously borrowed mutation control. An absent before hook permits the
// swap. Rejection occurs before either array write or the swap's value read;
// no after hook follows that denial. An after hook observes both completed
// writes and cannot fail. Hooks must not mutate/reenter the range or its keys.
struct fallible_sort_u64_control {
  void* context{};
  bool (*before_swap)(void*,u64_sort_swap_kind) noexcept{};
  void (*after_swap)(void*,u64_sort_swap_kind) noexcept{};
};

// Allocation-free, unstable in-place ordering of borrowed IDs. For count>=2,
// values denotes count live writable objects and compare is callable. Context
// and comparison keys outlive this synchronous call; the comparator must not
// mutate the input or change/invalidate its keys or their ordering.
//
// count<2 performs no reads or callback calls. A failed comparison returns
// immediately, without further mutation or callbacks. Earlier swaps remain:
// the range is still a permutation, with no sortedness or rollback guarantee.
namespace fallible_sort_u64_detail {
inline bool run(uint64_t* values,size_t count,compare_u64_fallible compare,
                void* context,fallible_sort_u64_control control) noexcept {
  if(count<2)return true;
  const auto swap = [&](size_t left,size_t right,u64_sort_swap_kind kind) noexcept {
    if(control.before_swap&&!control.before_swap(control.context,kind))return false;
    const auto tmp=values[left];values[left]=values[right];values[right]=tmp;
    if(control.after_swap)control.after_swap(control.context,kind);
    return true;
  };
  const auto sift = [&](size_t start, size_t end) noexcept {
    auto root = start;
    while (root < end / 2) {
      size_t child = root * 2 + 1;
      int order{};
      if (child + 1 < end) {
        if (!compare(context, values[child], values[child + 1], order)) return false;
        if (order < 0) ++child;
      }
      if (!compare(context, values[root], values[child], order)) return false;
      if (order >= 0) break;
      if(!swap(root,child,u64_sort_swap_kind::sift))return false;
      root = child;
    }
    return true;
  };
  for (size_t i = count / 2; i-- > 0;)
    if (!sift(i, count)) return false;
  for (size_t end = count; end > 1; --end) {
    if(!swap(0,end-1,u64_sort_swap_kind::extraction))return false;
    if (!sift(0, end - 1)) return false;
  }
  return true;
}
} // namespace fallible_sort_u64_detail

// Existing comparator-only API remains header-only, with no linked dependency.
inline bool fallible_sort_u64(uint64_t* values,size_t count,
                              compare_u64_fallible compare,void* context) noexcept {
  return fallible_sort_u64_detail::run(values,count,compare,context,{});
}

// Linked opt-in entry (ogi::memory), sharing the same engine and preconditions.
// Both contexts and keys outlive the call; none is retained. A denied swap has
// the same partial-permutation failure contract as a rejected comparison.
[[nodiscard]] bool controlled_fallible_sort_u64(uint64_t* values,size_t count,
    compare_u64_fallible compare,void* context,fallible_sort_u64_control) noexcept;

}  // namespace ogi
