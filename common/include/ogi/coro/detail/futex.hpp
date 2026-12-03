#pragma once

#include <errno.h>

#include <ogi/atomic.hpp>
#include <ogi/config.hpp>
#include <ogi/type_traits.hpp>

#if OGI_PLATFORM_FREEBSD && OGI_HAVE_FREEBSD_UMTX
#include <stdint.h>
#include <sys/types.h>
#include <sys/umtx.h>
#include <time.h>
#elif OGI_PLATFORM_LINUX && OGI_HAVE_LINUX_FUTEX
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#else
#error "libogi runtime wait/wake requires configured FreeBSD _umtx_op or Linux futex support"
#endif

namespace ogi::detail {

#ifdef OGI_FUTEX_TEST_HOOKS
// Translation-unit opt-in instrumentation. Production builds contain neither
// the counters nor the relaxed increments. Counts represent calls that reach
// the native wait/wake wrapper, which is the syscall boundary on both
// supported backends.
struct futex_test_snapshot {
  size_t waits{};
  size_t timed_waits{};
  size_t wake_ones{};
  size_t wake_alls{};
};

inline size_t futex_test_waits = 0;
inline size_t futex_test_timed_waits = 0;
inline size_t futex_test_wake_ones = 0;
inline size_t futex_test_wake_alls = 0;

inline void reset_futex_test_counters() noexcept {
  atomic_store(&futex_test_waits, size_t{0}, memory_order::relaxed);
  atomic_store(&futex_test_timed_waits, size_t{0}, memory_order::relaxed);
  atomic_store(&futex_test_wake_ones, size_t{0}, memory_order::relaxed);
  atomic_store(&futex_test_wake_alls, size_t{0}, memory_order::relaxed);
}

inline futex_test_snapshot read_futex_test_counters() noexcept {
  return {
      atomic_load(&futex_test_waits, memory_order::relaxed),
      atomic_load(&futex_test_timed_waits, memory_order::relaxed),
      atomic_load(&futex_test_wake_ones, memory_order::relaxed),
      atomic_load(&futex_test_wake_alls, memory_order::relaxed),
  };
}

inline void note_futex_test_wait() noexcept {
  atomic_fetch_add(&futex_test_waits, size_t{1}, memory_order::relaxed);
}
inline void note_futex_test_timed_wait() noexcept {
  atomic_fetch_add(&futex_test_timed_waits, size_t{1}, memory_order::relaxed);
}
inline void note_futex_test_wake_one() noexcept {
  atomic_fetch_add(&futex_test_wake_ones, size_t{1}, memory_order::relaxed);
}
inline void note_futex_test_wake_all() noexcept {
  atomic_fetch_add(&futex_test_wake_alls, size_t{1}, memory_order::relaxed);
}
#else
inline void note_futex_test_wait() noexcept {}
inline void note_futex_test_timed_wait() noexcept {}
inline void note_futex_test_wake_one() noexcept {}
inline void note_futex_test_wake_all() noexcept {}
#endif

#if OGI_PLATFORM_FREEBSD && OGI_HAVE_FREEBSD_UMTX

inline int futex_wait(uint32_t* addr, uint32_t expected) noexcept {
  note_futex_test_wait();
  return _umtx_op(addr, UMTX_OP_WAIT_UINT_PRIVATE,
                  static_cast<u_long>(expected), nullptr, nullptr);
}

inline int futex_wake_one(uint32_t* addr) noexcept {
  note_futex_test_wake_one();
  return _umtx_op(addr, UMTX_OP_WAKE_PRIVATE, 1, nullptr, nullptr);
}

inline int futex_wait_timed(uint32_t* addr, uint32_t expected,
                            unsigned ms) noexcept {
  note_futex_test_timed_wait();
  struct _umtx_time ut;
  ut._timeout.tv_sec = ms / 1000;
  ut._timeout.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
  ut._flags = 0;
  ut._clockid = CLOCK_MONOTONIC;
  return _umtx_op(addr, UMTX_OP_WAIT_UINT_PRIVATE,
                  static_cast<u_long>(expected),
                  reinterpret_cast<void*>(sizeof(ut)), &ut);
}

inline int futex_wake_all(uint32_t* addr) noexcept {
  note_futex_test_wake_all();
  return _umtx_op(addr, UMTX_OP_WAKE_PRIVATE,
                  static_cast<u_long>(__INT_MAX__), nullptr, nullptr);
}

#elif OGI_PLATFORM_LINUX && OGI_HAVE_LINUX_FUTEX

inline int futex_wait(uint32_t* addr, uint32_t expected) noexcept {
  note_futex_test_wait();
  return static_cast<int>(::syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE,
                                    expected, nullptr, nullptr, 0));
}

inline int futex_wake_one(uint32_t* addr) noexcept {
  note_futex_test_wake_one();
  return static_cast<int>(
      ::syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0));
}

inline int futex_wait_timed(uint32_t* addr, uint32_t expected,
                            unsigned ms) noexcept {
  note_futex_test_timed_wait();
  ::timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
  return static_cast<int>(::syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE,
                                    expected, &ts, nullptr, 0));
}

inline int futex_wake_all(uint32_t* addr) noexcept {
  note_futex_test_wake_all();
  return static_cast<int>(::syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE,
                                    __INT_MAX__, nullptr, nullptr, 0));
}

#endif

#if (OGI_PLATFORM_FREEBSD && OGI_HAVE_FREEBSD_UMTX) || \
    (OGI_PLATFORM_LINUX && OGI_HAVE_LINUX_FUTEX)

inline bool futex_wait_errno_is_ordinary(int err) noexcept {
  if (err == EINTR) return true;
#ifdef EAGAIN
  if (err == EAGAIN) return true;
#endif
#ifdef EBUSY
  if (err == EBUSY) return true;
#endif
  return false;
}

// Perform exactly one kernel wait attempt for a 32-bit sequence word.  This
// helper does not loop and does not re-check any higher-level predicate;
// callers must retry their queue-full/closed tests after every return.  Signal
// interruption and value-mismatch races are ordinary wake-loop outcomes and are
// normalized to a successful return code for platform-independent callers.
inline int wait_word_equal(uint32_t* word, uint32_t expected) noexcept {
  auto const rc = futex_wait(word, expected);
  if (rc == 0) return 0;
  if (rc < 0 && futex_wait_errno_is_ordinary(errno)) return 0;
  return rc;
}

#endif

}  // namespace ogi::detail
