#pragma once

#include <ogi/magic/runtime_mode.hpp>
#include <ogi/type_traits.hpp>

#if OGI_HOSTED_CXX_RUNTIME
#include <exception>
#endif

namespace ogi::detail {

#if OGI_HOSTED_CXX_RUNTIME

using captured_exception = std::exception_ptr;

inline captured_exception capture_current_exception() noexcept {
  return std::current_exception();
}

[[noreturn]] inline void rethrow_captured_exception(
    captured_exception exception) {
  std::rethrow_exception(exception);
}

#else

// Keeps conditional promise/result layouts syntactically complete without
// declaring or referencing the hosted exception-pointer ABI. CoroTraits
// rejects exception_capture when the hosted policy is absent.
struct captured_exception {
  constexpr explicit operator bool() const noexcept { return false; }
};

[[noreturn]] inline captured_exception capture_current_exception() noexcept {
  trap();
}

[[noreturn]] inline void rethrow_captured_exception(captured_exception) {
  trap();
}

#endif

}  // namespace ogi::detail
