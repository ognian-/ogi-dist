#include <ogi/bounded_natural.hpp>
#include <ogi/storage_geometry.hpp>

namespace ogi {
namespace {
bool valid(span<const uint32_t> a,span<const uint32_t> b,span<uint32_t> scratch) noexcept {
  address_range ar{},br{},sr{};
  constexpr auto maximum=~size_t{0}/sizeof(uint32_t);
  if(a.count>maximum||!checked_storage_range(a.data,a.count,sizeof(uint32_t),alignof(uint32_t),ar)||
     b.count>maximum||!checked_storage_range(b.data,b.count,sizeof(uint32_t),alignof(uint32_t),br)||
     scratch.count>maximum||!checked_storage_range(scratch.data,scratch.count,sizeof(uint32_t),alignof(uint32_t),sr)||
     address_ranges_overlap(sr,ar)||address_ranges_overlap(sr,br))return false;
  return (!a.count||a.data[a.count-1])&&(!b.count||b.data[b.count-1]);
}
bool step(natural_control control,natural_step kind) noexcept {
  return !control.step||control.step(control.context,kind);
}
expected<size_t,natural_errc> normalized(span<uint32_t> scratch,size_t used,
    size_t limit,natural_control control) noexcept {
  while(used){
    if(!step(control,natural_step::normalization))return unexpected{natural_errc::interrupted};
    if(scratch.data[used-1])break;
    --used;
  }
  if(used>limit)return unexpected{natural_errc::result_limit};
  return used;
}
}

expected<natural_size_plan,natural_errc> natural_add_size_plan(
    size_t a_limbs,size_t b_limbs) noexcept {
  const auto length=a_limbs>b_limbs?a_limbs:b_limbs;
  if(!length)return natural_size_plan{};
  if(length==~size_t{0})return unexpected{natural_errc::invalid_argument};
  return natural_size_plan{length+1,length};
}

expected<natural_size_plan,natural_errc> natural_multiply_size_plan(
    size_t a_limbs,size_t b_limbs) noexcept {
  if(!a_limbs||!b_limbs)return natural_size_plan{};
  if(a_limbs>~size_t{0}-b_limbs)return unexpected{natural_errc::invalid_argument};
  const auto length=a_limbs+b_limbs;
  return natural_size_plan{length,length-1};
}

expected<size_t,natural_errc> natural_add(span<const uint32_t> a,span<const uint32_t> b,
    span<uint32_t> scratch,size_t limit,natural_control control) noexcept {
  if(!valid(a,b,scratch))return unexpected{natural_errc::invalid_argument};
  const auto plan=natural_add_size_plan(a.count,b.count);
  if(!plan)return unexpected{plan.error()};
  const auto length=plan->minimum_result_limbs;
  if(!length)return size_t{0};
  if(length>limit)return unexpected{natural_errc::result_limit};
  if(scratch.count<plan->scratch_limbs)return unexpected{natural_errc::insufficient_scratch};
  uint64_t carry{};
  for(size_t i=0;i<length;++i){
    if(!step(control,natural_step::arithmetic))return unexpected{natural_errc::interrupted};
    const auto value=uint64_t(i<a.count?a.data[i]:0)+uint64_t(i<b.count?b.data[i]:0)+carry;
    scratch.data[i]=uint32_t(value);carry=value>>32;
  }
  if(!step(control,natural_step::arithmetic))return unexpected{natural_errc::interrupted};
  scratch.data[length]=uint32_t(carry);return normalized(scratch,plan->scratch_limbs,limit,control);
}

expected<size_t,natural_errc> natural_multiply(span<const uint32_t> a,span<const uint32_t> b,
    span<uint32_t> scratch,size_t limit,natural_control control) noexcept {
  if(!valid(a,b,scratch))return unexpected{natural_errc::invalid_argument};
  const auto plan=natural_multiply_size_plan(a.count,b.count);
  if(!plan)return unexpected{plan.error()};
  const auto length=plan->scratch_limbs;
  if(!length)return size_t{0};
  if(plan->minimum_result_limbs>limit)return unexpected{natural_errc::result_limit};
  if(scratch.count<length)return unexpected{natural_errc::insufficient_scratch};
  if(a.count==1||b.count==1){
    const auto wide=a.count==1?b:a;
    const auto scalar=a.count==1?a.data[0]:b.data[0];
    uint64_t carry{};
    for(size_t i=0;i<wide.count;++i){
      if(!step(control,natural_step::product))return unexpected{natural_errc::interrupted};
      // carry <= scalar-1, so word*scalar+carry is below 2^64.
      const auto value=uint64_t(wide.data[i])*scalar+carry;
      scratch.data[i]=uint32_t(value);carry=value>>32;
    }
    if(!step(control,natural_step::arithmetic))return unexpected{natural_errc::interrupted};
    scratch.data[wide.count]=uint32_t(carry);
    return normalized(scratch,length,limit,control);
  }
  for(size_t i=0;i<length;++i){
    if(!step(control,natural_step::zero))return unexpected{natural_errc::interrupted};
    scratch.data[i]=0;
  }
  for(size_t i=0;i<a.count;++i){
    uint64_t carry{};
    if(a.data[i])for(size_t j=0;j<b.count;++j){
      if(!step(control,natural_step::product))return unexpected{natural_errc::interrupted};
      // A u32 product plus the existing word and carry is at most2^64-1.
      const auto value=uint64_t(a.data[i])*b.data[j]+scratch.data[i+j]+carry;
      scratch.data[i+j]=uint32_t(value);carry=value>>32;
    }
    if(!step(control,natural_step::arithmetic))return unexpected{natural_errc::interrupted};
    scratch.data[i+b.count]=uint32_t(carry);
  }
  return normalized(scratch,length,limit,control);
}
} // namespace ogi
