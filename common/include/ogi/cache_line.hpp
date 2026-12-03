#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// Hardware cache line size for false-sharing prevention.
// All concurrent data structures that pad fields to separate cache
// lines should use this constant rather than hardcoding 64.
//
// 64 bytes is correct for x86-64 and most AArch64 cores.  Apple
// M-series uses 128-byte lines; if we ever target those, changing
// this single constant updates every site.
//
// C++17 defines hardware_destructive_interference_size for this
// purpose but gcc-trunk does not yet expose it as constexpr in
// freestanding mode.
inline constexpr size_t cache_line_size = 64;

}  // namespace ogi
