#pragma once

#include <span>
#include <stdlib.h>
#include <string_view>

#include <ogi/capi/resource.hpp>
#include <ogi/optional.hpp>

namespace ogi::capi {

// ── to_sv / to_sv_or / to_span ─────────────────────────────────────

[[nodiscard]] inline ogi::optional<std::string_view> to_sv(
    const char* s) noexcept {
  if (!s) return ogi::nullopt;
  return std::string_view{s};
}

[[nodiscard]] inline std::string_view to_sv_or(
    const char* s, std::string_view fallback = {}) noexcept {
  if (!s) return fallback;
  return std::string_view{s};
}

template <class T>
[[nodiscard]] constexpr std::span<T> to_span(T* ptr, size_t count) noexcept {
  return std::span<T>{ptr, count};
}

// ── c_string ────────────────────────────────────────────────────────

namespace detail {

struct free_deleter {
  void operator()(char* p) const noexcept { ::free(p); }
};

}  // namespace detail

class c_string {
  c_resource<char*, detail::free_deleter, nullptr> res_;

 public:
  c_string() noexcept = default;
  explicit c_string(char* p) noexcept : res_{p} {}

  c_string(c_string&&) noexcept = default;
  c_string& operator=(c_string&&) noexcept = default;
  c_string(const c_string&) = delete;
  c_string& operator=(const c_string&) = delete;

  [[nodiscard]] const char* c_str() const noexcept { return res_.get(); }

  [[nodiscard]] std::string_view view() const noexcept {
    auto* p = res_.get();
    return p ? std::string_view{p} : std::string_view{};
  }

  operator std::string_view() const noexcept { return view(); }

  explicit operator bool() const noexcept { return static_cast<bool>(res_); }

  char* release() noexcept { return res_.release(); }

  template <class Policy, class Source, class Fn, class... Args>
  static auto from(Source src, detail::call_site cs, Fn&& fn, Args&&... args) {
    return detail::adopt_impl<Policy, c_string>(static_cast<Source&&>(src), cs,
                                                static_cast<Fn&&>(fn),
                                                static_cast<Args&&>(args)...);
  }
};

}  // namespace ogi::capi
