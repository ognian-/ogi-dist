#include <ogi/owned_natural.hpp>
#include <ogi/capacity_plan.hpp>
#include <ogi/new.hpp>
#include <ogi/storage_geometry.hpp>

namespace ogi {
namespace {
constexpr size_t maximum_words=~size_t{0}/sizeof(uint32_t);
bool admit(natural_storage_call call,natural_storage_event event,size_t words) noexcept {
  return !call.admit||call.admit(call.context,event,words);
}
void observe(natural_storage_call call,natural_storage_event event,size_t words) noexcept {
  if(call.observe)call.observe(call.context,event,words);
}
bool word_range(span<const uint32_t> source,address_range& out) noexcept {
  return source.count<=maximum_words&&checked_storage_range(source.data,source.count,
      sizeof(uint32_t),alignof(uint32_t),out);
}
bool disjoint(const owned_natural_words& owner,span<const uint32_t> source) noexcept {
  address_range input{},backing{};
  return word_range(source,input)&&checked_storage_range(owner.data(),owner.capacity(),
      sizeof(uint32_t),alignof(uint32_t),backing)&&!address_ranges_overlap(input,backing);
}
expected<unsigned,natural_storage_errc> select_lane(const owned_natural_words (&lanes)[2],
    span<const uint32_t> a,span<const uint32_t> b) noexcept {
  address_range ar{},br{};
  if(!word_range(a,ar)||!word_range(b,br))return unexpected{natural_storage_errc::invalid_argument};
  for(unsigned i=0;i<2;++i){
    address_range backing{};
    if(!checked_storage_range(lanes[i].data(),lanes[i].capacity(),sizeof(uint32_t),alignof(uint32_t),backing))
      return unexpected{natural_storage_errc::invalid_argument};
    if(!address_ranges_overlap(backing,ar)&&!address_ranges_overlap(backing,br))return i;
  }
  return unexpected{natural_storage_errc::invalid_argument};
}
size_t scratch_ceiling(size_t limit) noexcept {
  return limit>=maximum_words?maximum_words:limit+1;
}
natural_storage_errc arithmetic_error(natural_errc error) noexcept {
  if(error==natural_errc::interrupted)return natural_storage_errc::interrupted;
  if(error==natural_errc::result_limit)return natural_storage_errc::result_limit;
  return natural_storage_errc::invalid_argument;
}
}

owned_natural_words::owned_natural_words() noexcept=default;
owned_natural_words::owned_natural_words(natural_storage_release release) noexcept
    :backing_{byte_storage_release{release.context,release.release}}{}
owned_natural_words::~owned_natural_words(){reset();}
owned_natural_words::owned_natural_words(owned_natural_words&& other) noexcept
    :backing_{static_cast<owned_byte_storage&&>(other.backing_)},size_{other.size_}{
  other.size_=0;
}
owned_natural_words& owned_natural_words::operator=(owned_natural_words&& other) noexcept {
  if(this!=&other){
    reset();backing_=static_cast<owned_byte_storage&&>(other.backing_);size_=other.size_;
    other.size_=0;
  }
  return *this;
}
void owned_natural_words::reset() noexcept {
  size_=0;backing_.reset();
}
expected<void,natural_storage_errc> owned_natural_words::reserve_exact(
    size_t required,natural_storage_call call) noexcept {
  if(required<=capacity())return {};
  if(required>maximum_words)return unexpected{natural_storage_errc::extent_overflow};
  if(!backing_.release_binding().release||!call.allocate)return unexpected{natural_storage_errc::invalid_argument};
  if(!admit(call,natural_storage_event::growth,size_))return unexpected{natural_storage_errc::interrupted};
  struct acquisition {natural_storage_call call;size_t words;};
  acquisition current{call,size_};
  const byte_storage_call storage_call{
    &current,
    [](void* context,size_t bytes) noexcept -> void* {
      auto& value=*static_cast<acquisition*>(context);
      return value.call.allocate(value.call.context,bytes);
    },
    [](void* context,size_t) noexcept {
      auto& value=*static_cast<acquisition*>(context);
      observe(value.call,natural_storage_event::growth,value.words);
    }};
  const auto reserved=backing_.reserve_exact(required*sizeof(uint32_t),size_*sizeof(uint32_t),storage_call);
  if(!reserved)return unexpected{reserved.error()==resource_errc::capacity_exhausted?
    natural_storage_errc::allocation_failure:natural_storage_errc::invalid_argument};
  return {};
}
expected<void,natural_storage_errc> owned_natural_words::reserve(
    size_t required,size_t limit,natural_storage_call call) noexcept {
  if(required<=capacity())return {};
  const auto next=try_geometric_capacity(capacity(),required,limit,16);
  if(!next)return unexpected{natural_storage_errc::storage_limit};
  return reserve_exact(*next,call);
}
expected<void,natural_storage_errc> owned_natural_words::append(
    span<const uint32_t> source,size_t& begin,natural_storage_call call) noexcept {
  if(size_>maximum_words||source.count>maximum_words-size_)
    return unexpected{natural_storage_errc::extent_overflow};
  if(!disjoint(*this,source))return unexpected{natural_storage_errc::invalid_argument};
  begin=size_;
  const auto reserved=reserve(size_+source.count,maximum_words,call);
  if(!reserved)return reserved;
  if(!admit(call,natural_storage_event::checkpoint,0))return unexpected{natural_storage_errc::interrupted};
  for(size_t i=0;i<source.count;++i){
    if(!admit(call,natural_storage_event::copy,1))return unexpected{natural_storage_errc::interrupted};
    ::new(static_cast<void*>(static_cast<uint32_t*>(backing_.data())+size_)) uint32_t(source.data[i]);++size_;
    observe(call,natural_storage_event::copy,1);
  }
  return {};
}
expected<void,natural_storage_errc> owned_natural_words::assign(
    span<const uint32_t> source,size_t limit,natural_storage_call call) noexcept {
  if(source.count>limit)return unexpected{natural_storage_errc::result_limit};
  if(!disjoint(*this,source))return unexpected{natural_storage_errc::invalid_argument};
  clear();const auto reserved=reserve(source.count,limit,call);
  if(!reserved)return reserved;
  size_t begin{};return append(source,begin,call);
}
expected<void,natural_storage_errc> owned_natural_words::prepare_overwrite(
    size_t required,size_t limit,span<uint32_t>& output,natural_storage_call call) noexcept {
  if(size_)return unexpected{natural_storage_errc::invalid_argument};
  const auto reserved=reserve(required,limit,call);if(!reserved)return reserved;
  if(!admit(call,natural_storage_event::checkpoint,0))return unexpected{natural_storage_errc::interrupted};
  auto* data=static_cast<uint32_t*>(backing_.data());
  for(size_t i=0;i<required;++i)::new(static_cast<void*>(data+i)) uint32_t;
  output={data,required};return {};
}

natural_workspace::natural_workspace(natural_storage_release release) noexcept
    :lanes_{owned_natural_words{release},owned_natural_words{release}}{}
natural_workspace::~natural_workspace()=default;
natural_workspace::natural_workspace(natural_workspace&& other) noexcept
    :lanes_{static_cast<owned_natural_words&&>(other.lanes_[0]),static_cast<owned_natural_words&&>(other.lanes_[1])}{}
natural_workspace& natural_workspace::operator=(natural_workspace&& other) noexcept {
  if(this!=&other){lanes_[0]=static_cast<owned_natural_words&&>(other.lanes_[0]);lanes_[1]=static_cast<owned_natural_words&&>(other.lanes_[1]);}
  return *this;
}
void natural_workspace::reset() noexcept {lanes_[0].reset();lanes_[1].reset();}
expected<void,natural_storage_errc> natural_workspace::add(
    span<const uint32_t> a,span<const uint32_t> b,size_t limit,natural_add_limit_order order,
    natural_storage_call call,natural_control control,span<const uint32_t>& result) noexcept {
  address_range ar{},br{};
  if((order!=natural_add_limit_order::minimum_before_storage&&order!=natural_add_limit_order::at_kernel)||
     !word_range(a,ar)||!word_range(b,br))return unexpected{natural_storage_errc::invalid_argument};
  const auto plan=natural_add_size_plan(a.count,b.count);
  if(!plan)return unexpected{natural_storage_errc::invalid_argument};
  if(!plan->scratch_limbs){result={};return {};}
  if(order==natural_add_limit_order::minimum_before_storage&&plan->minimum_result_limbs>limit)
    return unexpected{natural_storage_errc::result_limit};
  const auto selected=select_lane(lanes_,a,b);if(!selected)return unexpected{selected.error()};
  auto& lane=lanes_[*selected];span<uint32_t> output{};
  const auto prepared=lane.prepare_overwrite(plan->scratch_limbs,scratch_ceiling(limit),output,call);
  if(!prepared)return prepared;
  const auto value=natural_add(a,b,output,limit,control);
  if(!value)return unexpected{arithmetic_error(value.error())};
  result={lane.data(),*value};return {};
}
expected<void,natural_storage_errc> natural_workspace::multiply(
    span<const uint32_t> a,span<const uint32_t> b,size_t limit,natural_storage_call call,
    natural_control control,span<const uint32_t>& result) noexcept {
  address_range ar{},br{};
  if(!word_range(a,ar)||!word_range(b,br))return unexpected{natural_storage_errc::invalid_argument};
  const auto plan=natural_multiply_size_plan(a.count,b.count);
  if(!plan)return unexpected{natural_storage_errc::extent_overflow};
  if(!plan->scratch_limbs){result={};return {};}
  if(plan->minimum_result_limbs>limit)return unexpected{natural_storage_errc::result_limit};
  const auto selected=select_lane(lanes_,a,b);if(!selected)return unexpected{selected.error()};
  auto& lane=lanes_[*selected];span<uint32_t> output{};
  const auto prepared=lane.prepare_overwrite(plan->scratch_limbs,scratch_ceiling(limit),output,call);
  if(!prepared)return prepared;
  const auto value=natural_multiply(a,b,output,limit,control);
  if(!value)return unexpected{arithmetic_error(value.error())};
  result={lane.data(),*value};return {};
}

} // namespace ogi
