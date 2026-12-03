#include <ogi/capi/error.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/unique_ptr.hpp>

static int hosted_failure() noexcept { return 17; }

int main() {
  static_assert(ogi::magic::hosted_cxx_runtime);
  static_assert(ogi::hybrid_trait::error_mode ==
                ogi::error_kind::exception_capture);

  auto value = ogi::make_unique<int>(23);
  try {
    (void)ogi::capi::wrap_call<ogi::capi::throw_policy>(
        ogi::capi::retcode_zero, {"hosted compatibility"}, &hosted_failure);
  } catch (ogi::capi::capi_exception const& error) {
    return *value == 23 && error.code() == 17 ? 0 : 1;
  }
  return 2;
}
