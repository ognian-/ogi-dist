#pragma once

#include <ogi/resource.hpp>
#include <ogi/storage_geometry.hpp>

namespace ogi {

struct byte_fragment {
  const void* data{};
  size_t size{};
};

namespace byte_build_detail {
// Check the complete borrowed descriptor/source geometry without inspecting
// payload bytes. Empty source fragments ignore their pointer values.
[[nodiscard]] inline expected<size_t,resource_errc> extent(
    const byte_fragment* fragments,size_t count,address_range& descriptors) noexcept {
  if(count&&!fragments)return unexpected{resource_errc::invalid_region};
  if(count&&reinterpret_cast<uintptr_t>(fragments)%alignof(byte_fragment))
    return unexpected{resource_errc::invalid_alignment};
  if(!checked_storage_range(fragments,count,sizeof(byte_fragment),alignof(byte_fragment),descriptors))
    return unexpected{resource_errc::arithmetic_overflow};
  size_t bytes{};
  for(size_t i=0;i<count;++i) {
    const auto& source=fragments[i];
    if(source.size&&!source.data)return unexpected{resource_errc::invalid_region};
    address_range range{};
    if(source.size>~size_t{0}-bytes||
       !checked_storage_range(source.data,source.size,1,1,range))
      return unexpected{resource_errc::arithmetic_overflow};
    bytes+=source.size;
  }
  return bytes;
}
} // namespace byte_build_detail

// Exact concatenated binary extent, with no terminator, encoding or padding.
// No allocation, payload read, mutation, capacity, budget or ownership policy.
// The caller supplies live immutable descriptors and source storage; address
// geometry checks establish representability, not arbitrary memory validity.
[[nodiscard]] inline expected<size_t,resource_errc> measure_byte_fragments(
    const byte_fragment* fragments,size_t count) noexcept {
  address_range descriptors{};
  return byte_build_detail::extent(fragments,count,descriptors);
}

struct byte_splice_plan {
  byte_fragment fragments[3]{}; // Prefix, insertion, suffix; empty is canonical.
  size_t size{};
};

// Plan replacing [offset,offset+erased) with inserted bytes, without reading or
// copying payload or allocating. Geometry/bounds and the exact result extent
// pass before derived payload pointer formation. Source/insert may overlap;
// their live storage remains consumer-owned and must outlive later plan use.
// Empty descriptors ignore their pointers and produce empty null fragments.
//
// Inputs are copied by value, so they may name output's descriptor fields.
// Output metadata must be disjoint from both payload ranges. Every refusal
// preserves output and payload bytes. Bounds/null errors are invalid_region;
// extent overflow is arithmetic_overflow and output/payload overlap is
// region_overlap. The plan supplies no destination capacity/alias authority:
// try_build_bytes still validates all descriptors, capacity and write overlap.
// Refusal order: source then insert null/endpoint checks, edit bounds, result
// length, then output metadata geometry/overlap. Source+insert sizes are not
// added: deletion may make the result fit even when their unedited sum cannot.
[[nodiscard]] inline expected<void,resource_errc> try_plan_byte_splice(
    byte_fragment source,size_t offset,size_t erased,byte_fragment inserted,
    byte_splice_plan& output) noexcept {
  const byte_fragment inputs[]{source,inserted};
  address_range ranges[2]{};
  for(size_t i=0;i<2;++i) {
    if(inputs[i].size&&!inputs[i].data)
      return unexpected{resource_errc::invalid_region};
    if(!checked_storage_range(inputs[i].data,inputs[i].size,1,1,ranges[i]))
      return unexpected{resource_errc::arithmetic_overflow};
  }
  if(offset>source.size||erased>source.size-offset)
    return unexpected{resource_errc::invalid_region};
  const auto retained=source.size-erased;
  if(inserted.size>~size_t{0}-retained)
    return unexpected{resource_errc::arithmetic_overflow};
  address_range destination{};
  if(!checked_storage_range(&output,1,sizeof output,alignof(byte_splice_plan),destination))
    return unexpected{resource_errc::arithmetic_overflow};
  if(address_ranges_overlap(destination,ranges[0])||
     address_ranges_overlap(destination,ranges[1]))
    return unexpected{resource_errc::region_overlap};

  byte_splice_plan candidate{};
  candidate.size=retained+inserted.size;
  if(offset)candidate.fragments[0]={source.data,offset};
  if(inserted.size)candidate.fragments[1]=inserted;
  const auto suffix=source.size-offset-erased;
  if(suffix)candidate.fragments[2]={
    static_cast<const unsigned char*>(source.data)+offset+erased,suffix};
  output=candidate;return {};
}

// Concatenate into caller-owned contiguous storage. Every descriptor, source,
// sum, capacity and overlap check precedes every write; refusal leaves every
// destination byte unchanged. Inputs stay live and immutable for the call.
// Source ranges may overlap each other. Only the actual write extent must be
// disjoint from all sources and descriptors; unused trailing capacity may
// contain either. Copies preserve all bytes, including embedded NULs.
//
// Descriptor/source preflight precedes capacity, then destination geometry and
// overlap checks. A zero total succeeds without inspecting the destination,
// even with a null pointer and zero capacity. No callbacks, allocation, copying
// beyond the exact payload, implicit terminator or ownership transfer occurs.
[[nodiscard]] inline expected<size_t,resource_errc> try_build_bytes(
    void* destination,size_t capacity,const byte_fragment* fragments,size_t count) noexcept {
  address_range descriptors{};
  const auto required=byte_build_detail::extent(fragments,count,descriptors);
  if(!required)return unexpected{required.error()};
  if(*required>capacity)return unexpected{resource_errc::insufficient_bytes};
  if(!*required)return size_t{0};
  if(!destination)return unexpected{resource_errc::invalid_region};
  address_range writes{};
  if(!checked_storage_range(destination,*required,1,1,writes))
    return unexpected{resource_errc::arithmetic_overflow};
  if(address_ranges_overlap(writes,descriptors))
    return unexpected{resource_errc::region_overlap};
  for(size_t i=0;i<count;++i) {
    const auto& source=fragments[i];
    if(!source.size)continue;
    const auto begin=reinterpret_cast<uintptr_t>(source.data);
    if(address_ranges_overlap(writes,{begin,begin+source.size}))
      return unexpected{resource_errc::region_overlap};
  }
  auto* output=static_cast<unsigned char*>(destination);
  size_t at{};
  for(size_t i=0;i<count;++i) {
    const auto& source=fragments[i];
    if(source.size)__builtin_memcpy(output+at,source.data,source.size);
    at+=source.size;
  }
  return *required;
}

} // namespace ogi
