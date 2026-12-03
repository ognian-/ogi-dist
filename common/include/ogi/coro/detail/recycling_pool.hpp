#pragma once

#include <ogi/coro/frame_domain.hpp>

namespace ogi {

// Compatibility view over an instance-owned frame_domain. The former process
// singleton, TLS buckets, hidden mmap growth, and oversized mmap fallback have
// been removed. Size classes, counts, and oversized behavior now belong to the
// supplied frame-domain plan.
class recycling_pool {
  frame_domain_ref domain_{};

 public:
  explicit constexpr recycling_pool(frame_domain_ref domain) noexcept
      : domain_{domain} {
    if (!domain_) trap();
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
