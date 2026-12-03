#pragma once

#include <ogi/resource.hpp>
#include <ogi/storage_geometry.hpp>
#include <ogi/string_view.hpp>

namespace ogi {

namespace c_string_build_detail {
// Shared preflight for borrowed and staged construction. The returned extent
// includes the generated trailing NUL; it does not inspect the byte contents.
[[nodiscard]] inline expected<size_t, resource_errc> extent(
    const string_view* fragments, size_t fragment_count,
    address_range& descriptors) noexcept {
  if (!fragments && fragment_count)
    return unexpected{resource_errc::invalid_region};
  if (fragment_count > static_cast<size_t>(-1) / sizeof(string_view) ||
      !checked_storage_range(fragments, fragment_count * sizeof(string_view),
                             1, 1, descriptors))
    return unexpected{resource_errc::arithmetic_overflow};
  size_t required{1};
  for (size_t i = 0; i < fragment_count; ++i) {
    const auto& fragment = fragments[i];
    if (!fragment.data() && fragment.size())
      return unexpected{resource_errc::invalid_region};
    address_range source{};
    if (fragment.size() > static_cast<size_t>(-1) - required ||
        !checked_storage_range(fragment.data(), fragment.size(), 1, 1, source))
      return unexpected{resource_errc::arithmetic_overflow};
    required += fragment.size();
  }
  return required;
}
} // namespace c_string_build_detail

// Builds sized bytes followed by one NUL in caller-owned contiguous storage.
// Capacity includes that NUL; success returns the payload length. Empty and
// embedded-NUL fragments are preserved without encoding or path policy.
//
// All metadata, arithmetic, capacity and overlap checks precede every write.
// Failure leaves all destination bytes unchanged. Only the actual write extent
// must be disjoint from the fragments and their descriptors; sources may overlap
// one another or occupy unused trailing capacity. No self-append is promised.
// Borrowed descriptor/source ranges must be live and immutable for the call.
// Address checks reject representational overflow, not arbitrary invalid memory.
[[nodiscard]] inline expected<size_t, resource_errc> try_build_c_string(
    char* destination, size_t destination_bytes,
    const string_view* fragments, size_t fragment_count) noexcept {
  if (!destination || (!fragments && fragment_count))
    return unexpected{resource_errc::invalid_region};
  if (!destination_bytes) return unexpected{resource_errc::insufficient_bytes};
  if (fragment_count > static_cast<size_t>(-1) / sizeof(string_view))
    return unexpected{resource_errc::arithmetic_overflow};

  address_range destination_range{}, descriptor_range{};
  if (!checked_storage_range(destination, destination_bytes, 1, 1, destination_range))
    return unexpected{resource_errc::arithmetic_overflow};
  const auto measured=c_string_build_detail::extent(fragments, fragment_count, descriptor_range);
  if (!measured) return unexpected{measured.error()};
  const auto required=*measured;
  if (required > destination_bytes)
    return unexpected{resource_errc::insufficient_bytes};

  const address_range writes{destination_range.begin, destination_range.begin + required};
  if (fragment_count && address_ranges_overlap(writes, descriptor_range))
    return unexpected{resource_errc::region_overlap};
  for (size_t i = 0; i < fragment_count; ++i) {
    const auto& fragment = fragments[i];
    if (!fragment.size()) continue;
    const auto first = reinterpret_cast<uintptr_t>(fragment.data());
    if (address_ranges_overlap(writes, {first, first + fragment.size()}))
      return unexpected{resource_errc::region_overlap};
  }

  size_t at{};
  for (size_t i = 0; i < fragment_count; ++i) {
    const auto& fragment = fragments[i];
    if (fragment.size())
      __builtin_memcpy(destination + at, fragment.data(), fragment.size());
    at += fragment.size();
  }
  destination[at] = '\0';
  return at;
}

} // namespace ogi
