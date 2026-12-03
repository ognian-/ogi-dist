#pragma once

#include <ogi/coro/frame_domain.hpp>

namespace ogi {

// Compatibility page-class view over an instance-owned frame_domain. The
// caller's plan must provide a page-aligned class large enough for every
// request; there is no lazy 4 GiB mapping, singleton, or leaked metadata.
class frame_page_alloc {
  frame_domain_ref domain_{};

 public:
  explicit frame_page_alloc(frame_domain_ref domain) noexcept
      : domain_{domain} {
    auto descriptor = domain_.descriptor();
    if (!domain_ ||
        descriptor.oversize_policy !=
            frame_oversize_policy::planned_page_class ||
        descriptor.page_class_index == no_frame_class ||
        descriptor.maximum_alignment < size_t{4096})
      trap();
  }

  [[nodiscard]] expected<void*, resource_errc> try_allocate(
      size_t bytes) noexcept {
    return domain_.try_allocate(bytes);
  }

  void* allocate(size_t bytes) noexcept {
    auto result = try_allocate(bytes);
    if (!result) trap();
    return *result;
  }

  [[nodiscard]] expected<void, resource_errc> try_deallocate(
      void* ptr, size_t bytes) noexcept {
    return frame_domain_ref::try_deallocate(ptr, bytes);
  }

  void deallocate(void* ptr, size_t bytes) noexcept {
    if (!try_deallocate(ptr, bytes)) trap();
  }

  [[nodiscard]] frame_domain_ref domain() const noexcept { return domain_; }
  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return domain_.snapshot();
  }
};

}  // namespace ogi
