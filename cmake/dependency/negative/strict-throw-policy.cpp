#include <ogi/capi/error.hpp>

static int fail() noexcept { return 1; }

int main() {
  return ogi::capi::wrap_call<ogi::capi::throw_policy>(
      ogi::capi::retcode_zero, {"strict throw probe"}, &fail);
}
