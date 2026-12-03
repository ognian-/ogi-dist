#include <ogi/type_traits.hpp>
#include <ogi/fallible_sort_u64.hpp>

namespace {
using callback = bool (*)(void*, ogi::uint64_t, ogi::uint64_t, int&) noexcept;
static_assert(ogi::is_same_v<callback, ogi::compare_u64_fallible>);
bool compare(void* context, ogi::uint64_t a, ogi::uint64_t b, int& order) noexcept {
  ++*static_cast<ogi::size_t*>(context);
  order = a < b ? -1 : a > b ? 1 : 0;
  return true;
}
} // namespace
int main() {
  ogi::uint64_t values[]{3, 1, 2};
  ogi::size_t calls{};
  callback typed = compare;
  if (!ogi::fallible_sort_u64(values, 3, typed, &calls)) return 1;
  return calls && values[0] == 1 && values[1] == 2 && values[2] == 3 ? 0 : 2;
}
