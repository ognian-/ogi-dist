#pragma once

#include <ogi/owned_byte_storage.hpp>
#include <ogi/string_view.hpp>

namespace ogi {

// Replace raw owned backing with exact concatenated bytes plus one NUL.
// Success returns the payload length; capacity is exactly that length + 1,
// including for no fragments/empty text. Embedded NUL bytes are preserved.
//
// Preflight all descriptor/source ranges and lengths before acquisition. A
// complete fresh candidate is built with try_build_c_string before the old
// backing retires, so sources/descriptors may borrow that old backing. Any
// failure preserves its pointer, capacity, release binding and bytes. There is
// no in-place reuse: old and new backing coexist through the completed copy.
// Descriptor/source ranges remain live and immutable throughout the call;
// address geometry checks alone do not establish accessible storage.
//
// The destination's durable release binding also owns the candidate. The call
// context is synchronous and never retained; its fresh allocation must match
// that binding. observe_growth is called once after construction with actual
// copied payload bytes (including explicit fragment NULs, excluding the final
// generated NUL), before old retirement, even when that count is zero. No
// callback may mutate/reenter participating owners or borrowed input ranges.
[[nodiscard]] expected<size_t,resource_errc> try_assign_c_string(
    owned_byte_storage& destination,const string_view* fragments,
    size_t fragment_count,byte_storage_call) noexcept;

} // namespace ogi
