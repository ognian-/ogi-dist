#pragma once

#include <ogi/interval.hpp>

namespace ogi {

// ── buffer descriptors ───────────────────────────────────────────
//
// I/O vocabulary types — aliases for span<byte> / span<const byte>.

using mutable_buffer = span<byte>;
using const_buffer = span<byte const>;

}  // namespace ogi
