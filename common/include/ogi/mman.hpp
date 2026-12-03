#pragma once

#include <errno.h>
#include <sys/mman.h>

#include <ogi/capi/enum.hpp>
#include <ogi/capi/error.hpp>

#include <ogi/atomic.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── mmap error source ──────────────────────────────────────────────

namespace detail {

#ifdef OGI_RUNTIME_TEST_HOOKS
enum class runtime_backing_call : uint8_t {
  map,
  unmap,
  advise,
  residency,
  lock,
  unlock,
};

// Test-only interposition for project wrappers. Native tracing remains the
// authority for libc-internal and direct syscalls; this hook gives unit tests
// deterministic denial and per-class attribution at wrapper boundaries.
struct runtime_backing_test_hooks {
  size_t map_calls{};
  size_t unmap_calls{};
  size_t advise_calls{};
  size_t residency_calls{};
  size_t lock_calls{};
  size_t unlock_calls{};
  uint8_t deny{};
};

inline runtime_backing_test_hooks* runtime_backing_active_test_hooks{};

inline void runtime_backing_test_hook(runtime_backing_call call) noexcept {
  auto* hooks = atomic_load(&runtime_backing_active_test_hooks,
                            memory_order::acquire);
  if (!hooks) return;
  size_t* counter{};
  switch (call) {
    case runtime_backing_call::map:
      counter = &hooks->map_calls;
      break;
    case runtime_backing_call::unmap:
      counter = &hooks->unmap_calls;
      break;
    case runtime_backing_call::advise:
      counter = &hooks->advise_calls;
      break;
    case runtime_backing_call::residency:
      counter = &hooks->residency_calls;
      break;
    case runtime_backing_call::lock:
      counter = &hooks->lock_calls;
      break;
    case runtime_backing_call::unlock:
      counter = &hooks->unlock_calls;
      break;
  }
  atomic_fetch_add(counter, size_t{1}, memory_order::relaxed);
  if (atomic_load(&hooks->deny, memory_order::acquire) != 0) trap();
}
#else
enum class runtime_backing_call : uint8_t {
  map,
  unmap,
  advise,
  residency,
  lock,
  unlock,
};
inline constexpr void runtime_backing_test_hook(runtime_backing_call) noexcept {}
#endif

struct mmap_errno_source {
  using error_type = int;

  static void prepare() noexcept { errno = 0; }

  static capi::detail::error_info check(void* retval, const char* ctx,
                                        std::source_location loc) noexcept {
    if (retval == MAP_FAILED) {
      return {.error = errno, .context = ctx, .location = loc};
    }
    return {.error = 0, .context = ctx, .location = loc};
  }
};

}  // namespace detail

// ── enums ──────────────────────────────────────────────────────────

enum class prot : int {
  none = PROT_NONE,
  read = PROT_READ,
  write = PROT_WRITE,
  exec = PROT_EXEC,
};

enum class map_flag : int {
  shared = MAP_SHARED,
  private_ = MAP_PRIVATE,
  fixed = MAP_FIXED,
  anon = MAP_ANON,
  stack = MAP_STACK,
#ifdef MAP_NOSYNC
  nosync = MAP_NOSYNC,
#endif
#ifdef MAP_GUARD
  guard = MAP_GUARD,
#endif
#ifdef MAP_EXCL
  excl = MAP_EXCL,
#endif
#ifdef MAP_NOCORE
  nocore = MAP_NOCORE,
#endif
#ifdef MAP_PREFAULT_READ
  prefault_read = MAP_PREFAULT_READ,
#endif
#ifdef MAP_ALIGNED_SUPER
  aligned_super = MAP_ALIGNED_SUPER,
#endif
};

enum class madv : int {
  normal = MADV_NORMAL,
  random = MADV_RANDOM,
  sequential = MADV_SEQUENTIAL,
  willneed = MADV_WILLNEED,
  dontneed = MADV_DONTNEED,
  free_ = MADV_FREE,
#ifdef MADV_NOSYNC
  nosync = MADV_NOSYNC,
#endif
#ifdef MADV_AUTOSYNC
  autosync = MADV_AUTOSYNC,
#endif
#ifdef MADV_NOCORE
  nocore = MADV_NOCORE,
#endif
#ifdef MADV_CORE
  core = MADV_CORE,
#endif
#ifdef MADV_PROTECT
  protect = MADV_PROTECT,
#endif
};

// ── wrappers ───────────────────────────────────────────────────────

template <class Policy = capi::trap_policy>
capi::result_t<void*, Policy> mmap(
    void* addr, size_t len, capi::enum_set<prot> protection,
    capi::enum_set<map_flag> flags, int fd, int64_t offset,
    capi::detail::call_site cs = {
        "mmap"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
  detail::runtime_backing_test_hook(detail::runtime_backing_call::map);
  return capi::wrap_call<Policy>(detail::mmap_errno_source{}, cs, ::mmap, addr,
                                 len, protection.raw(), flags.raw(), fd,
                                 static_cast<off_t>(offset));
}

template <class Policy = capi::trap_policy>
capi::result_t<int, Policy> munmap(
    void* addr, size_t len,
    capi::detail::call_site cs = {
        "munmap"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
  detail::runtime_backing_test_hook(detail::runtime_backing_call::unmap);
  return capi::wrap_errno<Policy>(cs, ::munmap, addr, len);
}

template <class Policy = capi::trap_policy>
capi::result_t<int, Policy> madvise(
    void* addr, size_t len, madv behavior,
    capi::detail::call_site cs = {
        "madvise"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
  detail::runtime_backing_test_hook(detail::runtime_backing_call::advise);
  return capi::wrap_errno<Policy>(cs, ::madvise, addr, len,
                                  static_cast<int>(behavior));
}

template <class Policy = capi::trap_policy>
capi::result_t<int, Policy> mincore(
    const void* addr, size_t len, char* vec,
    capi::detail::call_site cs = {
        "mincore"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
  detail::runtime_backing_test_hook(detail::runtime_backing_call::residency);
#ifdef __linux__
  return capi::wrap_errno<Policy>(cs, ::mincore, const_cast<void*>(addr), len,
                                  reinterpret_cast<unsigned char*>(vec));
#else
  return capi::wrap_errno<Policy>(cs, ::mincore, addr, len, vec);
#endif
}

template <class Policy = capi::trap_policy>
capi::result_t<int, Policy> mlock(
    const void* addr, size_t len,
    capi::detail::call_site cs = {
        "mlock"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
  detail::runtime_backing_test_hook(detail::runtime_backing_call::lock);
  return capi::wrap_errno<Policy>(cs, ::mlock, addr, len);
}

template <class Policy = capi::trap_policy>
capi::result_t<int, Policy> munlock(
    const void* addr, size_t len,
    capi::detail::call_site cs = {
        "munlock"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
  detail::runtime_backing_test_hook(detail::runtime_backing_call::unlock);
  return capi::wrap_errno<Policy>(cs, ::munlock, addr, len);
}

}  // namespace ogi
