#pragma once
#include <ogi/resource.hpp>

namespace ogi {

struct aligned_region_plan {
  size_t backing_bytes{},alignment{1},allocation_bytes{};
};
[[nodiscard]] expected<aligned_region_plan,resource_errc> plan_aligned_region(
  size_t backing_bytes,size_t alignment) noexcept;

struct aligned_region_release {
  void* context{};
  void (*release)(void*,void*) noexcept{};
};

// Owns an original allocation while exposing only its aligned backing. The
// caller chooses allocation/error policy and retires all borrowers first.
// Adoption failure never consumes incoming storage or changes a live owner.
class owned_aligned_region {
  void* allocation_{};
  void* data_{};
  size_t size_{};
  aligned_region_release release_{};
 public:
  owned_aligned_region() noexcept;
  ~owned_aligned_region() noexcept;
  owned_aligned_region(const owned_aligned_region&) = delete;
  owned_aligned_region& operator=(const owned_aligned_region&) = delete;
  owned_aligned_region(owned_aligned_region&&) = delete;
  owned_aligned_region& operator=(owned_aligned_region&&) = delete;

  [[nodiscard]] expected<void,resource_errc> adopt_fresh(
    void* allocation,aligned_region_plan,aligned_region_release) noexcept;
  // Disarm before one release of the original base. No join/stop is hidden.
  void reset() noexcept;
  [[nodiscard]] void* data() const noexcept;
  [[nodiscard]] size_t size() const noexcept;
  [[nodiscard]] bool owns_allocation() const noexcept;
};

} // namespace ogi
