#include <ogi/utf8_scalar.hpp>
#include <ogi/storage_geometry.hpp>

namespace ogi {

utf8_status decode_utf8_scalar(span<const char> left,span<const char> right,
    size_t first,utf8_scalar& out) noexcept {
  address_range a{},b{},output{};
  if(left.count>~size_t{0}-right.count||
     !checked_storage_range(left.data,left.count,1,1,a)||
     !checked_storage_range(right.data,right.count,1,1,b)||
     !checked_storage_range(&out,1,sizeof out,alignof(utf8_scalar),output)||
     address_ranges_overlap(output,a)||address_ranges_overlap(output,b))
    return utf8_status::invalid;
  const size_t size=left.count+right.count;
  if(first>=size)return first==size?utf8_status::absent:utf8_status::invalid;
  const auto byte_at=[&](size_t at) noexcept {
    return static_cast<unsigned char>(at<left.count?left.data[at]:right.data[at-left.count]);
  };
  const auto head=byte_at(first);
  if(head<0x80){out={head,first+1,head,head};return utf8_status::matched;}
  size_t width{};uint32_t value{},minimum{},maximum{};
  if(head>=0xc2&&head<=0xdf){width=2;value=head&0x1f;minimum=0x80;maximum=0x7ff;}
  else if(head>=0xe0&&head<=0xef) {
    width=3;value=head&0x0f;minimum=0x800;maximum=head==0xed?0xd7ff:0xffff;
  } else if(head>=0xf0&&head<=0xf4) {
    width=4;value=head&0x07;minimum=0x10000;maximum=0x10ffff;
  } else return utf8_status::invalid;
  const auto available=size-first<width?size-first:width;
  for(size_t i=1;i<available;++i) {
    const auto next=byte_at(first+i);
    if(next<0x80||next>0xbf)return utf8_status::invalid;
    value=(value<<6)|(next&0x3f);
  }
  const auto bits=6*(width-available);
  auto low=value<<bits,high=low|((uint32_t{1}<<bits)-1);
  if(low<minimum)low=minimum;
  if(high>maximum)high=maximum;
  if(low>high)return utf8_status::invalid;
  if(available!=width) {
    out={value,size,low,high};return utf8_status::incomplete;
  }
  out={value,first+width,value,value};return utf8_status::matched;
}

size_t utf8_scalar_bytes(uint32_t value) noexcept {
  if(value>0x10ffff||(value>=0xd800&&value<=0xdfff))return 0;
  return value<=0x7f?1:value<=0x7ff?2:value<=0xffff?3:4;
}
expected<size_t,resource_errc> try_encode_utf8_scalar(
    uint32_t value,char* destination,size_t capacity) noexcept {
  const auto count=utf8_scalar_bytes(value);
  if(!count||!destination)return unexpected{resource_errc::invalid_region};
  if(capacity<count)return unexpected{resource_errc::insufficient_bytes};
  address_range output{};
  if(!checked_storage_range(destination,count,1,1,output))
    return unexpected{resource_errc::arithmetic_overflow};
  char bytes[4]{};
  if(count==1)bytes[0]=char(value);
  else {
    constexpr unsigned char heads[]{0,0,0xc0,0xe0,0xf0};
    auto rest=value;
    for(size_t i=count-1;i;--i){bytes[i]=char(0x80|(rest&0x3f));rest>>=6;}
    bytes[0]=char(heads[count]|rest);
  }
  __builtin_memcpy(destination,bytes,count);return count;
}

} // namespace ogi
