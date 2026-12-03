#ifndef OGI_MAGIC_CONSTEVAL_ONLY_HPP
#define OGI_MAGIC_CONSTEVAL_ONLY_HPP

namespace ogi::magic::detail {

#if __has_attribute(error)
[[gnu::error(
    "cppmagic std::vector/std::string/std::optional replacements are "
    "consteval-only")]] void consteval_replacement_runtime_use();
#else
void consteval_replacement_runtime_use();
#endif

constexpr void require_consteval_replacement() {
  if consteval {
    return;
  } else {
    consteval_replacement_runtime_use();
  }
}

}  // namespace ogi::magic::detail

#endif  // OGI_MAGIC_CONSTEVAL_ONLY_HPP
