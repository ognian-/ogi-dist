#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

struct address_range { uintptr_t begin{},end{}; };

// Value-only address geometry, without dereferencing or retaining data.
// Empty counts ignore pointer/width/alignment and publish canonical zeroes.
// Nonempty alignment is any positive byte divisor, not a power-of-two policy.
// Every failure clears out. Success proves only representable endpoints;
// callers still supply actual live objects and their own alias/lifetime rules.
[[nodiscard]] inline bool checked_storage_range(
    const void* data,uint64_t count,uint64_t element_bytes,uint64_t alignment,
    address_range& out) noexcept {
  out={};
  if(!count)return true;
  const auto begin=reinterpret_cast<uintptr_t>(data);
  constexpr uintptr_t maximum=~uintptr_t{0};
  if(!data||!element_bytes||!alignment||begin%alignment||count>maximum/element_bytes)
    return false;
  const uintptr_t bytes=uintptr_t(count)*uintptr_t(element_bytes);
  if(begin>maximum-bytes)return false;
  out={begin,uintptr_t(begin+bytes)};return true;
}

// Half-open positive intervals only; touching, empty and reversed ranges do
// not overlap. This predicate does not validate storage or object lifetimes.
[[nodiscard]] inline constexpr bool address_ranges_overlap(
    address_range a,address_range b) noexcept {
  return a.begin<a.end&&b.begin<b.end&&a.begin<b.end&&b.begin<a.end;
}

} // namespace ogi
