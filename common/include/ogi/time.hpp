#pragma once

#include <time.h>

#include <compare>

#include <ogi/capi/error.hpp>

#include <ogi/type_traits.hpp>

namespace ogi {

// ── clock_id ────────────────────────────────────────────────────────

enum class clock_id : clockid_t {
  realtime = CLOCK_REALTIME,
  monotonic = CLOCK_MONOTONIC,
#ifdef CLOCK_UPTIME
  uptime = CLOCK_UPTIME,
#endif
  process_cpu = CLOCK_PROCESS_CPUTIME_ID,
  thread_cpu = CLOCK_THREAD_CPUTIME_ID,
};

// ── timespec ────────────────────────────────────────────────────────

struct timespec {
  int64_t sec;
  int32_t nsec;  // [0, 999'999'999]

  // ── C interop ─────────────────────────────────────────────────────

  static constexpr timespec from_c(::timespec ts) noexcept {
    return {.sec = static_cast<int64_t>(ts.tv_sec),
            .nsec = static_cast<int32_t>(ts.tv_nsec)};
  }

  constexpr ::timespec to_c() const noexcept {
    return {.tv_sec = static_cast<time_t>(sec),
            .tv_nsec = static_cast<long>(nsec)};
  }

  // ── comparison ────────────────────────────────────────────────────

  constexpr bool operator==(const timespec&) const = default;
  constexpr auto operator<=>(const timespec&) const = default;

  // ── arithmetic ────────────────────────────────────────────────────

  constexpr timespec operator+(timespec rhs) const noexcept {
    auto s = sec + rhs.sec;
    auto n = nsec + rhs.nsec;
    if (n >= 1'000'000'000) {
      s++;
      n -= 1'000'000'000;
    }
    return {.sec = s, .nsec = n};
  }

  constexpr timespec operator-(timespec rhs) const noexcept {
    auto s = sec - rhs.sec;
    auto n = nsec - rhs.nsec;
    if (n < 0) {
      s--;
      n += 1'000'000'000;
    }
    return {.sec = s, .nsec = n};
  }

  // ── unit conversions ──────────────────────────────────────────────

  constexpr int64_t to_ms() const noexcept {
    return sec * 1'000 + nsec / 1'000'000;
  }

  constexpr int64_t to_us() const noexcept {
    return sec * 1'000'000 + nsec / 1'000;
  }

  constexpr int64_t to_ns() const noexcept {
    return sec * 1'000'000'000 + nsec;
  }

  static constexpr timespec from_ms(int64_t ms) noexcept {
    auto s = ms / 1'000;
    auto rem = static_cast<int32_t>(ms % 1'000);
    if (rem < 0) {
      s--;
      rem += 1'000;
    }
    return {.sec = s, .nsec = rem * 1'000'000};
  }

  static constexpr timespec from_us(int64_t us) noexcept {
    auto s = us / 1'000'000;
    auto rem = static_cast<int32_t>(us % 1'000'000);
    if (rem < 0) {
      s--;
      rem += 1'000'000;
    }
    return {.sec = s, .nsec = rem * 1'000};
  }

  static constexpr timespec from_ns(int64_t ns) noexcept {
    auto s = ns / 1'000'000'000;
    auto rem = static_cast<int32_t>(ns % 1'000'000'000);
    if (rem < 0) {
      s--;
      rem += 1'000'000'000;
    }
    return {.sec = s, .nsec = rem};
  }
};

// ── now ─────────────────────────────────────────────────────────────

template <class Policy = capi::trap_policy>
capi::result_t<timespec, Policy> now(
    clock_id id = clock_id::monotonic,
    capi::detail::call_site cs =
        {"clock_gettime"}) noexcept(!ogi::is_same_v<Policy,
                                                    capi::throw_policy>) {
  return capi::wrap_errno_out<::timespec, Policy>(
      cs, timespec::from_c, ::clock_gettime, static_cast<clockid_t>(id));
}

}  // namespace ogi
