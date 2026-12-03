#include <ogi/fallible_sort_u64.hpp>

namespace ogi {
bool controlled_fallible_sort_u64(uint64_t* values,size_t count,
    compare_u64_fallible compare,void* context,fallible_sort_u64_control control) noexcept {
  return fallible_sort_u64_detail::run(values,count,compare,context,control);
}
} // namespace ogi
