#pragma once

#include <ogi/interval.hpp>
#include <ogi/resource.hpp>
#include <ogi/storage_geometry.hpp>

namespace ogi {

// Fallible slicing of an already-live contiguous object borrow. T is a
// complete object type; CV and the span's index width are preserved. The
// caller keeps the actual array and returned borrow alive/current. Address
// checks prove representability, not accessibility, lifetime or ownership.
// No payload is read or written, and no storage/callback/budget is acquired.
//
// Validate the FULL nonempty source first: null is invalid_region, alignment
// is invalid_alignment, and count/byte/address overflow is arithmetic_overflow.
// An empty source ignores its pointer. Then offset<=source.count and
// count<=source.count-offset are required (invalid_region). Only after all
// checks may a derived pointer form. Every valid empty result, including an
// end slice, is canonical null/zero. Input/output descriptors are values;
// failure changes no existing descriptor or payload and retains no metadata.
template<class T,size_t Bits>
[[nodiscard]] expected<span<T,Bits>,resource_errc> try_slice(
    span<T,Bits> source,size_t offset,size_t count) noexcept {
  static_assert(is_object_v<T>);
  if(source.count) {
    if(!source.data)return unexpected{resource_errc::invalid_region};
    if(reinterpret_cast<uintptr_t>(source.data)%alignof(T))
      return unexpected{resource_errc::invalid_alignment};
    address_range extent{};
    // This removes CV only from the address passed to a geometry check;
    // no object access occurs and the returned pointer retains original CV.
    const void* address=const_cast<const remove_cv_t<T>*>(source.data);
    if(!checked_storage_range(address,source.count,sizeof(T),alignof(T),extent))
      return unexpected{resource_errc::arithmetic_overflow};
  }
  if(offset>source.count||count>source.count-offset)
    return unexpected{resource_errc::invalid_region};
  if(!count)return span<T,Bits>{nullptr,0};
  return span<T,Bits>{source.data+offset,static_cast<typename span<T,Bits>::index_t>(count)};
}

} // namespace ogi
