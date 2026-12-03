#pragma once

#include <ogi/magic/cstddef.hpp>

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define OGI_ASAN 1
#  endif
#endif

#if defined(__SANITIZE_ADDRESS__)
#  define OGI_ASAN 1
#endif

#if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define OGI_TSAN 1
#  endif
#endif

#if defined(__SANITIZE_THREAD__)
#  define OGI_TSAN 1
#endif

#if defined(OGI_ASAN)
// Preserve the caller's integer-limit macro state. Integer headers deliberately
// omit same-named namespace constants when those macros already exist.
#  pragma push_macro("INT8_MIN")
#  pragma push_macro("INT8_MAX")
#  pragma push_macro("UINT8_MAX")
#  pragma push_macro("INT16_MIN")
#  pragma push_macro("INT16_MAX")
#  pragma push_macro("UINT16_MAX")
#  pragma push_macro("INT32_MIN")
#  pragma push_macro("INT32_MAX")
#  pragma push_macro("UINT32_MAX")
#  pragma push_macro("INT64_MIN")
#  pragma push_macro("INT64_MAX")
#  pragma push_macro("UINT64_MAX")
#  pragma push_macro("INTPTR_MIN")
#  pragma push_macro("INTPTR_MAX")
#  pragma push_macro("UINTPTR_MAX")
#  pragma push_macro("INTMAX_MIN")
#  pragma push_macro("INTMAX_MAX")
#  pragma push_macro("UINTMAX_MAX")
#  include <sanitizer/asan_interface.h>
#  pragma pop_macro("UINTMAX_MAX")
#  pragma pop_macro("INTMAX_MAX")
#  pragma pop_macro("INTMAX_MIN")
#  pragma pop_macro("UINTPTR_MAX")
#  pragma pop_macro("INTPTR_MAX")
#  pragma pop_macro("INTPTR_MIN")
#  pragma pop_macro("UINT64_MAX")
#  pragma pop_macro("INT64_MAX")
#  pragma pop_macro("INT64_MIN")
#  pragma pop_macro("UINT32_MAX")
#  pragma pop_macro("INT32_MAX")
#  pragma pop_macro("INT32_MIN")
#  pragma pop_macro("UINT16_MAX")
#  pragma pop_macro("INT16_MAX")
#  pragma pop_macro("INT16_MIN")
#  pragma pop_macro("UINT8_MAX")
#  pragma pop_macro("INT8_MAX")
#  pragma pop_macro("INT8_MIN")
#  define OGI_POISON(p, n) ASAN_POISON_MEMORY_REGION((p), (n))
#  define OGI_UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION((p), (n))

namespace ogi::sanitizer {

inline bool address_is_poisoned(const void* p) noexcept {
  return __asan_address_is_poisoned(p) != 0;
}

inline bool range_is_poisoned(const void* p, magic::size_t n) noexcept {
  auto* b = static_cast<const unsigned char*>(p);
  for (magic::size_t i = 0; i < n; ++i)
    if (!address_is_poisoned(b + i)) return false;
  return true;
}

}  // namespace ogi::sanitizer

#else
#  define OGI_POISON(p, n) ((void)0)
#  define OGI_UNPOISON(p, n) ((void)0)

namespace ogi::sanitizer {

inline bool address_is_poisoned(const void*) noexcept { return false; }

inline bool range_is_poisoned(const void*, magic::size_t) noexcept {
  return false;
}

}  // namespace ogi::sanitizer

#endif
