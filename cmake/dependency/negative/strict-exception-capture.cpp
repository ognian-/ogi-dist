#include <ogi/coro/task.hpp>

struct forbidden_exception_trait : ogi::planned_inline_trait {
  static constexpr ogi::error_kind error_mode =
      ogi::error_kind::exception_capture;
};

static_assert(ogi::CoroTraits<forbidden_exception_trait>);

int main() { return 0; }
