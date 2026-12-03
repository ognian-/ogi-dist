#ifndef OGI_MAGIC_ABI_EXCEPTION_BASE_HPP
#define OGI_MAGIC_ABI_EXCEPTION_BASE_HPP

namespace std {

// Minimal language-facing base needed by the consteval reflection surface.
// Runtime exception capture/rethrow declarations live in abi_exception.hpp and
// are not pulled into strict production headers transitively.
class exception {
 public:
  exception() noexcept = default;
  exception(const exception&) noexcept = default;
  exception& operator=(const exception&) noexcept = default;
  virtual ~exception() noexcept;
  virtual const char* what() const noexcept;
};

}  // namespace std

#endif  // OGI_MAGIC_ABI_EXCEPTION_BASE_HPP
