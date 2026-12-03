#include <ogi/string_view.hpp>

extern "C" int ogi_dependency_common_probe() noexcept {
  constexpr ogi::string_view value{"common"};
  return value.size() == 6 ? 0 : 1;
}
