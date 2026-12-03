#pragma once

#include <ogi/expected.hpp>
#include <ogi/interval.hpp>

namespace ogi {

enum class external_id_index_errc : uint8_t {
  invalid_geometry,extent_overflow,exhausted,visitor_rejected,invalid_callback
};
enum class external_id_index_action : uint8_t { next,match,reject };
struct external_id_index_position {size_t slot{};uint64_t id{};};
struct external_id_index_visitor {
  void* context{};
  external_id_index_action (*visit)(void*,uint64_t id) noexcept{};
};
struct external_id_index_hash {
  const void* context{};
  uint64_t (*hash)(const void*,uint64_t id) noexcept{};
};

// Borrowed, live uint64 slots: zero is vacant, nonzero names an external row.
// Count must be a nonzero power of two. The callback sees every inspected ID,
// INCLUDING a vacant zero, and is borrowed synchronously. It may observe work
// or reject, but cannot mutate/reenter slots or rows. Match requires nonzero.
// An absent visitor searches only for vacancy. At most count slots are read.
// A value contains either the accepted row ID or a vacant slot with ID zero;
// errors publish no position. No allocation, ownership or row validity is
// supplied. Caller keeps storage/rows current and accessible for the call.
[[nodiscard]] expected<external_id_index_position,external_id_index_errc>
probe_external_ids(span<const uint64_t> slots,uint64_t hash,
                   external_id_index_visitor visitor={}) noexcept;

// Reinsert IDs 1..row_count in ascending order into separate ALREADY ZEROED
// live slots, with at least one spare slot. The hash callback borrows current
// external rows only for this call and cannot mutate/reenter slots or rows.
// Geometry, capacity and required callback checks precede writes. No slots are
// cleared and no rows are copied. A precondition-breaking destination may keep
// a partial rebuild on exhaustion; callers publish only a successful private
// destination and retain the old index/ownership until then.
[[nodiscard]] expected<void,external_id_index_errc> rebuild_external_ids(
    span<uint64_t> destination,uint64_t row_count,external_id_index_hash) noexcept;

} // namespace ogi
