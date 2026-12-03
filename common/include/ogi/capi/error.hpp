#pragma once

#include <errno.h>
#include <source_location>

#include <ogi/expected.hpp>
#include <ogi/magic/runtime_mode.hpp>
#include <ogi/type_traits.hpp>

#if OGI_HOSTED_CXX_RUNTIME
#include <ogi/magic/abi_exception.hpp>
#endif

#include <ogi/capi/detail/call_site.hpp>

namespace ogi::capi {

// ── capi_exception ──────────────────────────────────────────────────

#if OGI_HOSTED_CXX_RUNTIME
class capi_exception : public std::exception {
  int code_;
  const char* context_;
  std::source_location location_;

 public:
  capi_exception(int code, const char* ctx, std::source_location loc) noexcept
      : code_{code}, context_{ctx}, location_{loc} {}

  int code() const noexcept { return code_; }
  const char* context() const noexcept { return context_; }

  const std::source_location& location() const noexcept { return location_; }

  const char* what() const noexcept override { return context_; }
};
#endif

// ── Error info (POD, no optional needed) ────────────────────────────

namespace detail {

struct error_info {
  int error;
  const char* context;
  std::source_location location;

  explicit operator bool() const noexcept { return error != 0; }
};

}  // namespace detail

// ── Policies ────────────────────────────────────────────────────────

struct throw_policy {};
struct expected_policy {};
struct ignore_policy {};
struct trap_policy {};

// ── result_t ────────────────────────────────────────────────────────

template <class T, class Policy>
using result_t = ogi::conditional_t<ogi::is_same_v<Policy, expected_policy>,
                                    ogi::expected<T, int>, T>;

// Return a deterministic policy-shaped failure without calling a C API. This
// is used by capability-selected wrappers when configure proved that an
// optional facility is absent. In particular, expected_policy preserves the
// native ENOTSUP value instead of turning an unavailable API into a compile
// failure or a platform-family assumption.
template <class Policy, class T>
result_t<T, Policy> error_result(
    int error, detail::call_site cs,
    T ignored_value = {}) noexcept(!ogi::is_same_v<Policy, throw_policy>) {
  if constexpr (ogi::is_same_v<Policy, throw_policy>) {
#if OGI_HOSTED_CXX_RUNTIME
    throw capi_exception{error, cs.ctx, cs.loc};
#else
    static_assert(!ogi::is_same_v<Policy, throw_policy>,
                  "capi::throw_policy requires ogi::hosted");
#endif
  } else if constexpr (ogi::is_same_v<Policy, expected_policy>) {
    return ogi::unexpected{error};
  } else if constexpr (ogi::is_same_v<Policy, trap_policy>) {
    trap();
  } else {
    return ignored_value;
  }
}

// ── Sources ─────────────────────────────────────────────────────────

struct errno_source {
  using error_type = int;

  static void prepare() noexcept { errno = 0; }

  template <class T>
  static detail::error_info check(T retval, const char* ctx,
                                  std::source_location loc) noexcept {
    bool failed = false;
    if constexpr (ogi::is_pointer_v<T>)
      failed = (retval == nullptr);
    else if constexpr (ogi::is_signed_v<T>)
      failed = (retval < 0);
    if (failed) {
      return {.error = errno, .context = ctx, .location = loc};
    }
    return {.error = 0, .context = ctx, .location = loc};
  }
};

namespace detail {

struct is_zero {
  constexpr bool operator()(auto code) const noexcept { return code == 0; }
};

struct is_nonneg {
  constexpr bool operator()(auto code) const noexcept { return code >= 0; }
};

struct is_pos {
  constexpr bool operator()(auto code) const noexcept { return code > 0; }
};

template <auto Val>
struct is_eq {
  constexpr bool operator()(auto code) const noexcept { return code == Val; }
};

}  // namespace detail

template <class IsSuccess>
struct retcode_source {
  using error_type = int;
  [[no_unique_address]] IsSuccess is_success;

  static constexpr void prepare() noexcept {}

  template <class T>
  constexpr detail::error_info check(T retval, const char* ctx,
                                     std::source_location loc) const noexcept {
    if (!is_success(retval)) {
      return {
          .error = static_cast<int>(retval), .context = ctx, .location = loc};
    }
    return {.error = 0, .context = ctx, .location = loc};
  }
};

inline constexpr auto retcode_zero = retcode_source{detail::is_zero{}};
inline constexpr auto retcode_nonneg = retcode_source{detail::is_nonneg{}};
inline constexpr auto retcode_pos = retcode_source{detail::is_pos{}};

template <class Code, Code Val>
inline constexpr auto retcode_eq = retcode_source{detail::is_eq<Val>{}};

// ── wrap_call (detail impl) ────────────────────────────────────────

namespace detail {

template <class Policy, class Source, class Fn, class... Args>
auto wrap_call_impl(Source src, call_site cs, Fn&& fn, Args&&... args) {
  src.prepare();
  auto retval = static_cast<Fn&&>(fn)(static_cast<Args&&>(args)...);
  using ret_t = ogi::remove_cvref_t<decltype(retval)>;
  auto err = src.check(retval, cs.ctx, cs.loc);

  if constexpr (ogi::is_same_v<Policy, throw_policy>) {
#if OGI_HOSTED_CXX_RUNTIME
    if (err) {
      throw capi_exception{err.error, err.context, err.location};
    }
    return retval;
#else
    static_assert(!ogi::is_same_v<Policy, throw_policy>,
                  "capi::throw_policy requires ogi::hosted");
#endif
  } else if constexpr (ogi::is_same_v<Policy, expected_policy>) {
    if (err) {
      return ogi::expected<ret_t, int>{ogi::unexpected{err.error}};
    }
    return ogi::expected<ret_t, int>{retval};
  } else if constexpr (ogi::is_same_v<Policy, trap_policy>) {
    if (err) trap();
    return retval;
  } else {
    // ignore_policy
    if (err) return ret_t{};
    return retval;
  }
}

template <class Policy, class Resource, class Source, class Fn, class... Args>
auto adopt_impl(Source src, call_site cs, Fn&& fn, Args&&... args) {
  using err_t = int;

  if constexpr (ogi::is_same_v<Policy, expected_policy>) {
    auto result = wrap_call_impl<Policy>(static_cast<Source&&>(src), cs,
                                         static_cast<Fn&&>(fn),
                                         static_cast<Args&&>(args)...);
    if (result) {
      return ogi::expected<Resource, err_t>{Resource{*result}};
    }
    return ogi::expected<Resource, err_t>{ogi::unexpected{result.error()}};
  } else {
    auto handle = wrap_call_impl<Policy>(static_cast<Source&&>(src), cs,
                                         static_cast<Fn&&>(fn),
                                         static_cast<Args&&>(args)...);
    return Resource{handle};
  }
}

}  // namespace detail

// ── wrap_call (public) ──────────────────────────────────────────────

template <class Policy, class Source, class Fn, class... Args>
auto wrap_call(Source src, detail::call_site cs, Fn&& fn, Args&&... args) {
  return detail::wrap_call_impl<Policy>(static_cast<Source&&>(src), cs,
                                        static_cast<Fn&&>(fn),
                                        static_cast<Args&&>(args)...);
}

// ── Convenience aliases ─────────────────────────────────────────────

template <class Policy, class Fn, class... Args>
auto wrap_errno(detail::call_site cs, Fn&& fn, Args&&... args) {
  return detail::wrap_call_impl<Policy>(
      errno_source{}, cs, static_cast<Fn&&>(fn), static_cast<Args&&>(args)...);
}

// ── wrap_errno_void: errno wrapper for C calls whose return is discarded ──

template <class Policy, class Fn, class... Args>
result_t<void, Policy> wrap_errno_void(detail::call_site cs, Fn&& fn,
                                       Args&&... args) {
  if constexpr (ogi::is_same_v<Policy, expected_policy>) {
    auto ret = detail::wrap_call_impl<Policy>(
        errno_source{}, cs, static_cast<Fn&&>(fn),
        static_cast<Args&&>(args)...);
    if (!ret) return ogi::unexpected{ret.error()};
    return {};
  } else {
    detail::wrap_call_impl<Policy>(errno_source{}, cs, static_cast<Fn&&>(fn),
                                   static_cast<Args&&>(args)...);
  }
}

// ── wrap_errno_cast: errno wrapper with static_cast on the result ──

template <class To, class Policy, class Fn, class... Args>
result_t<To, Policy> wrap_errno_cast(detail::call_site cs, Fn&& fn,
                                     Args&&... args) {
  if constexpr (ogi::is_same_v<Policy, expected_policy>) {
    auto ret = detail::wrap_call_impl<Policy>(
        errno_source{}, cs, static_cast<Fn&&>(fn),
        static_cast<Args&&>(args)...);
    if (!ret) return ogi::unexpected{ret.error()};
    return static_cast<To>(*ret);
  } else {
    return static_cast<To>(detail::wrap_call_impl<Policy>(
        errno_source{}, cs, static_cast<Fn&&>(fn),
        static_cast<Args&&>(args)...));
  }
}

// ── wrap_errno_out: errno wrapper with out-parameter + transform ────

template <class OutC, class Policy, class Xform, class Fn, class... Args>
auto wrap_errno_out(detail::call_site cs, Xform&& xf, Fn&& fn,
                    Args&&... args) {
  OutC out;
  if constexpr (ogi::is_same_v<Policy, expected_policy>) {
    auto ret = detail::wrap_call_impl<Policy>(
        errno_source{}, cs, static_cast<Fn&&>(fn),
        static_cast<Args&&>(args)..., &out);
    using To = decltype(static_cast<Xform&&>(xf)(out));
    if (!ret) return ogi::expected<To, int>{ogi::unexpected{ret.error()}};
    return ogi::expected<To, int>{static_cast<Xform&&>(xf)(out)};
  } else {
    detail::wrap_call_impl<Policy>(errno_source{}, cs, static_cast<Fn&&>(fn),
                                   static_cast<Args&&>(args)..., &out);
    return static_cast<Xform&&>(xf)(out);
  }
}

// ── wrap_errno_with: errno wrapper with transform on the return value ──

template <class Policy, class Xform, class Fn, class... Args>
auto wrap_errno_with(detail::call_site cs, Xform&& xf, Fn&& fn,
                     Args&&... args) {
  if constexpr (ogi::is_same_v<Policy, expected_policy>) {
    auto ret = detail::wrap_call_impl<Policy>(
        errno_source{}, cs, static_cast<Fn&&>(fn),
        static_cast<Args&&>(args)...);
    using To = decltype(static_cast<Xform&&>(xf)(*ret));
    if (!ret) return ogi::expected<To, int>{ogi::unexpected{ret.error()}};
    return ogi::expected<To, int>{static_cast<Xform&&>(xf)(*ret)};
  } else {
    auto ret = detail::wrap_call_impl<Policy>(
        errno_source{}, cs, static_cast<Fn&&>(fn),
        static_cast<Args&&>(args)...);
    return static_cast<Xform&&>(xf)(ret);
  }
}

}  // namespace ogi::capi
