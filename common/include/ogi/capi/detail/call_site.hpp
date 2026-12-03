#pragma once

#include <source_location>

namespace ogi::capi::detail {

struct call_site {
  const char* ctx;
  std::source_location loc;

  constexpr call_site(
      const char* c,
      std::source_location l = std::source_location::current()) noexcept
      : ctx{c}, loc{l} {}
};

}  // namespace ogi::capi::detail
