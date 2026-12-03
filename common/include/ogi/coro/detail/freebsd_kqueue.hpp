#pragma once

#include <ogi/config.hpp>

#if OGI_PLATFORM_FREEBSD && OGI_HAVE_FREEBSD_KQUEUE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/event.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <ogi/capi/capi.hpp>
#include <ogi/expected.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi::detail {

// ── FreeBSD kqueue fd ownership ────────────────────────────────────

struct freebsd_kqueue_fd_deleter {
  void operator()(int fd) const noexcept {
    capi::wrap_errno_void<capi::ignore_policy>("close", ::close, fd);
  }
};

using freebsd_kqueue_fd =
    capi::c_resource<int, freebsd_kqueue_fd_deleter, -1>;

// ── Reactor control EVFILT_USER ids ────────────────────────────────

inline constexpr uintptr_t freebsd_kqueue_wake_ident = 1;

inline struct kevent make_freebsd_kqueue_user_event(
    uintptr_t ident, unsigned short flags, unsigned int fflags = 0,
    intptr_t data = 0, void* udata = nullptr) noexcept {
  struct kevent ev {};
  EV_SET(&ev, ident, EVFILT_USER, flags, fflags, data, udata);
  return ev;
}

inline struct kevent make_freebsd_kqueue_wake_add_event(
    void* udata = nullptr) noexcept {
  return make_freebsd_kqueue_user_event(freebsd_kqueue_wake_ident,
                                        EV_ADD | EV_CLEAR, 0, 0, udata);
}

inline struct kevent make_freebsd_kqueue_wake_trigger_event() noexcept {
  return make_freebsd_kqueue_user_event(freebsd_kqueue_wake_ident, 0,
                                        NOTE_TRIGGER);
}

// ── fd readiness events ───────────────────────────────────────────

inline struct kevent make_freebsd_kqueue_fd_event(
    int fd, short filter, unsigned short flags, unsigned int fflags = 0,
    intptr_t data = 0, void* udata = nullptr) noexcept {
  struct kevent ev {};
  EV_SET(&ev, static_cast<uintptr_t>(fd), filter, flags, fflags, data, udata);
  return ev;
}

inline struct kevent make_freebsd_kqueue_readiness_add_event(
    int fd, short filter, void* udata) noexcept {
  return make_freebsd_kqueue_fd_event(
      fd, filter, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0, udata);
}

// Data-transfer operations retain one EV_CLEAR registration across a
// readiness observation that loses a race and returns EAGAIN.  Readiness-only
// waits and connect retain EV_ONESHOT semantics.
inline struct kevent make_freebsd_kqueue_persistent_readiness_add_event(
    int fd, short filter, void* udata) noexcept {
  return make_freebsd_kqueue_fd_event(fd, filter, EV_ADD | EV_ENABLE | EV_CLEAR,
                                     0, 0, udata);
}

inline struct kevent make_freebsd_kqueue_readiness_delete_event(
    int fd, short filter) noexcept {
  return make_freebsd_kqueue_fd_event(fd, filter, EV_DELETE);
}

inline bool freebsd_kqueue_event_is_error(struct kevent const& ev) noexcept {
  return (ev.flags & EV_ERROR) != 0;
}

inline bool freebsd_kqueue_event_is_eof(struct kevent const& ev) noexcept {
  return (ev.flags & EV_EOF) != 0;
}

inline int freebsd_kqueue_event_error(struct kevent const& ev) noexcept {
  // EV_ERROR is the only fd-event flag whose data field is an errno.  EV_EOF
  // is a filter-specific readiness/hangup indication; callers must not treat
  // EOF fflags/data as an io_result error without a syscall saying so.
  return static_cast<int>(ev.data);
}

// ── wait result ────────────────────────────────────────────────────

enum class freebsd_kqueue_wait_status : uint8_t { events, interrupted };

struct freebsd_kqueue_wait_result {
  freebsd_kqueue_wait_status status = freebsd_kqueue_wait_status::events;
  int count = 0;

  bool interrupted() const noexcept {
    return status == freebsd_kqueue_wait_status::interrupted;
  }

  bool has_events() const noexcept { return !interrupted() && count > 0; }
};

// ── RAII kqueue wrapper ────────────────────────────────────────────

class freebsd_kqueue {
  freebsd_kqueue_fd fd_;

  explicit freebsd_kqueue(freebsd_kqueue_fd fd) noexcept : fd_{move(fd)} {}

  static expected<void, int> set_close_on_exec(int fd) {
    auto flags = capi::wrap_errno<capi::expected_policy>("fcntl(F_GETFD)",
                                                         ::fcntl, fd, F_GETFD);
    if (!flags) return unexpected{flags.error()};

    auto set = capi::wrap_errno<capi::expected_policy>(
        "fcntl(F_SETFD)", ::fcntl, fd, F_SETFD, *flags | FD_CLOEXEC);
    if (!set) return unexpected{set.error()};

    return {};
  }

 public:
  using native_handle_type = int;

  freebsd_kqueue() noexcept = default;
  freebsd_kqueue(freebsd_kqueue&&) noexcept = default;
  freebsd_kqueue& operator=(freebsd_kqueue&&) noexcept = default;

  freebsd_kqueue(freebsd_kqueue const&) = delete;
  freebsd_kqueue& operator=(freebsd_kqueue const&) = delete;

  static expected<freebsd_kqueue, int> create() {
    auto raw =
        capi::wrap_errno<capi::expected_policy>("kqueue", ::kqueue);
    if (!raw) return unexpected{raw.error()};

    freebsd_kqueue_fd fd{*raw};
    auto cloexec = set_close_on_exec(fd.get());
    if (!cloexec) return unexpected{cloexec.error()};

    return freebsd_kqueue{move(fd)};
  }

  native_handle_type native_handle() const noexcept { return fd_.get(); }
  native_handle_type get() const noexcept { return fd_.get(); }
  explicit operator bool() const noexcept { return static_cast<bool>(fd_); }

  native_handle_type release() noexcept { return fd_.release(); }

  void reset(native_handle_type fd = -1) noexcept { fd_.reset(fd); }

  expected<void, int> apply_one(struct kevent const& change) const {
    if (!fd_) trap();

    auto ret = capi::wrap_errno<capi::expected_policy>(
        "kevent(change)", ::kevent, fd_.get(), &change, 1,
        static_cast<struct kevent*>(nullptr), 0,
        static_cast<struct ::timespec const*>(nullptr));
    if (!ret) return unexpected{ret.error()};

    return {};
  }

  expected<int, int> apply_receipts(struct kevent const* changes,
                                    size_t change_count,
                                    struct kevent* receipts,
                                    size_t receipt_capacity) const {
    if (!fd_ || !changes || !receipts || change_count == 0 ||
        change_count > static_cast<size_t>(INT_MAX) ||
        receipt_capacity < change_count ||
        receipt_capacity > static_cast<size_t>(INT_MAX))
      trap();

    auto ret = capi::wrap_errno<capi::expected_policy>(
        "kevent(receipts)", ::kevent, fd_.get(), changes,
        static_cast<int>(change_count), receipts,
        static_cast<int>(receipt_capacity),
        static_cast<struct ::timespec const*>(nullptr));
    if (!ret) return unexpected{ret.error()};
    return *ret;
  }

  expected<freebsd_kqueue_wait_result, int> wait(
      struct kevent* events, size_t event_count,
      struct ::timespec const* timeout = nullptr) const {
    if (!fd_ || events == nullptr || event_count == 0 ||
        event_count > static_cast<size_t>(INT_MAX))
      trap();

    auto ret = capi::wrap_errno<capi::expected_policy>(
        "kevent(wait)", ::kevent, fd_.get(),
        static_cast<struct kevent const*>(nullptr), 0, events,
        static_cast<int>(event_count), timeout);

    if (!ret) {
      if (ret.error() == EINTR) {
        return freebsd_kqueue_wait_result{
            .status = freebsd_kqueue_wait_status::interrupted, .count = 0};
      }
      return unexpected{ret.error()};
    }

    return freebsd_kqueue_wait_result{
        .status = freebsd_kqueue_wait_status::events, .count = *ret};
  }
};

}  // namespace ogi::detail

#endif  // configured FreeBSD kqueue backend
