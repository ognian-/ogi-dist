#pragma once

#include <ogi/resource.hpp>

namespace ogi {

// Selects an element capacity without allocating or inspecting any storage.
// Already sufficient capacity is returned before checking limit or initial;
// this permits retaining storage after a caller lowers its growth limit.
// Otherwise required > limit returns capacity_exhausted. Growth from zero
// needs a positive initial value, or returns policy_mismatch; initial is
// ignored for nonzero current capacity. Empty storage starts at min(initial,
// limit), then capacity doubles until sufficient, saturating at limit before
// multiplication could overflow. No byte, budget, work or copy plan is implied.
[[nodiscard]] constexpr expected<size_t, resource_errc> try_geometric_capacity(
    size_t current, size_t required, size_t limit, size_t initial) noexcept {
  if (required <= current) return current;
  if (required > limit)
    return unexpected{resource_errc::capacity_exhausted};
  if (!current && !initial)
    return unexpected{resource_errc::policy_mismatch};

  auto capacity = current ? current : (initial < limit ? initial : limit);
  while (capacity < required) {
    if (capacity > limit / 2) {
      capacity = limit;
      break;
    }
    capacity *= 2;
  }
  return capacity;
}

} // namespace ogi
