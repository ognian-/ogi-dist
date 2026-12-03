#include <ogi/owned_aligned_region.hpp>
#include <ogi/storage_geometry.hpp>

namespace ogi {

expected<aligned_region_plan,resource_errc> plan_aligned_region(
    size_t backing_bytes,size_t alignment) noexcept {
  if(!resource_detail::valid_alignment(alignment))
    return unexpected{resource_errc::invalid_alignment};
  if(!backing_bytes)return aligned_region_plan{0,alignment,0};
  size_t allocation_bytes{};
  if(!resource_detail::checked_add(backing_bytes,alignment-1,allocation_bytes))
    return unexpected{resource_errc::arithmetic_overflow};
  return aligned_region_plan{backing_bytes,alignment,allocation_bytes};
}

owned_aligned_region::owned_aligned_region() noexcept = default;
owned_aligned_region::~owned_aligned_region() noexcept {reset();}

expected<void,resource_errc> owned_aligned_region::adopt_fresh(
    void* allocation,aligned_region_plan plan,aligned_region_release release) noexcept {
  if(allocation_)return unexpected{resource_errc::policy_mismatch};
  const auto checked=plan_aligned_region(plan.backing_bytes,plan.alignment);
  if(!checked)return unexpected{checked.error()};
  if(plan.allocation_bytes!=checked->allocation_bytes)
    return unexpected{resource_errc::invalid_region};
  if(!plan.backing_bytes) {
    if(allocation)return unexpected{resource_errc::invalid_region};
    return {};
  }
  if(!allocation||!release.release)return unexpected{resource_errc::invalid_region};
  address_range original{};
  if(!checked_storage_range(allocation,plan.allocation_bytes,1,1,original))
    return unexpected{resource_errc::arithmetic_overflow};
  constexpr auto maximum=~uintptr_t{0};
  if(plan.alignment-1>maximum)return unexpected{resource_errc::arithmetic_overflow};
  const auto mask=uintptr_t(plan.alignment-1);
  if(original.begin>maximum-mask)return unexpected{resource_errc::arithmetic_overflow};
  const auto aligned=(original.begin+mask)&~mask;
  if(aligned<original.begin||aligned>original.end||plan.backing_bytes>original.end-aligned)
    return unexpected{resource_errc::insufficient_bytes};
  allocation_=allocation;data_=reinterpret_cast<void*>(aligned);
  size_=plan.backing_bytes;release_=release;
  return {};
}
void owned_aligned_region::reset() noexcept {
  const auto allocation=allocation_;const auto release=release_;
  allocation_=data_=nullptr;size_=0;release_={};
  if(allocation)release.release(release.context,allocation);
}
void* owned_aligned_region::data() const noexcept {return data_;}
size_t owned_aligned_region::size() const noexcept {return size_;}
bool owned_aligned_region::owns_allocation() const noexcept {return allocation_!=nullptr;}

} // namespace ogi
