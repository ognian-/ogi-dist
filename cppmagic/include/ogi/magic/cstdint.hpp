#ifndef OGI_MAGIC_CSTDINT_HPP
#define OGI_MAGIC_CSTDINT_HPP

namespace ogi::magic {

using int8_t = __INT8_TYPE__;
using int16_t = __INT16_TYPE__;
using int32_t = __INT32_TYPE__;
using int64_t = __INT64_TYPE__;

using uint8_t = __UINT8_TYPE__;
using uint16_t = __UINT16_TYPE__;
using uint32_t = __UINT32_TYPE__;
using uint64_t = __UINT64_TYPE__;

using intptr_t = __INTPTR_TYPE__;
using uintptr_t = __UINTPTR_TYPE__;
using intmax_t = __INTMAX_TYPE__;
using uintmax_t = __UINTMAX_TYPE__;

// C <stdint.h> may already define these object-like macro names. Keep those
// macros unchanged; the legacy namespace constant is declared only when its
// name is available. Fixed-width type aliases above are always provided.
#ifndef INT8_MIN
inline constexpr int8_t INT8_MIN = -__INT8_MAX__ - 1;
#endif
#ifndef INT8_MAX
inline constexpr int8_t INT8_MAX = __INT8_MAX__;
#endif
#ifndef UINT8_MAX
inline constexpr uint8_t UINT8_MAX = __UINT8_MAX__;
#endif
#ifndef INT16_MIN
inline constexpr int16_t INT16_MIN = -__INT16_MAX__ - 1;
#endif
#ifndef INT16_MAX
inline constexpr int16_t INT16_MAX = __INT16_MAX__;
#endif
#ifndef UINT16_MAX
inline constexpr uint16_t UINT16_MAX = __UINT16_MAX__;
#endif
#ifndef INT32_MIN
inline constexpr int32_t INT32_MIN = -__INT32_MAX__ - 1;
#endif
#ifndef INT32_MAX
inline constexpr int32_t INT32_MAX = __INT32_MAX__;
#endif
#ifndef UINT32_MAX
inline constexpr uint32_t UINT32_MAX = __UINT32_MAX__;
#endif
#ifndef INT64_MIN
inline constexpr int64_t INT64_MIN = -__INT64_MAX__ - 1;
#endif
#ifndef INT64_MAX
inline constexpr int64_t INT64_MAX = __INT64_MAX__;
#endif
#ifndef UINT64_MAX
inline constexpr uint64_t UINT64_MAX = __UINT64_MAX__;
#endif

#ifndef INTPTR_MIN
inline constexpr intptr_t INTPTR_MIN = -__INTPTR_MAX__ - 1;
#endif
#ifndef INTPTR_MAX
inline constexpr intptr_t INTPTR_MAX = __INTPTR_MAX__;
#endif
#ifndef UINTPTR_MAX
inline constexpr uintptr_t UINTPTR_MAX = __UINTPTR_MAX__;
#endif
#ifndef INTMAX_MIN
inline constexpr intmax_t INTMAX_MIN = -__INTMAX_MAX__ - 1;
#endif
#ifndef INTMAX_MAX
inline constexpr intmax_t INTMAX_MAX = __INTMAX_MAX__;
#endif
#ifndef UINTMAX_MAX
inline constexpr uintmax_t UINTMAX_MAX = __UINTMAX_MAX__;
#endif

}  // namespace ogi::magic

#endif  // OGI_MAGIC_CSTDINT_HPP
