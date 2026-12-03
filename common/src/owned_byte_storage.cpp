#include <ogi/owned_byte_storage.hpp>
#include <string.h>

namespace ogi {

owned_byte_storage::owned_byte_storage() noexcept=default;
owned_byte_storage::owned_byte_storage(byte_storage_release release) noexcept:release_{release}{}
owned_byte_storage::~owned_byte_storage() noexcept {reset();}
owned_byte_storage::owned_byte_storage(owned_byte_storage&& other) noexcept
    :release_{other.release_},data_{other.data_},capacity_{other.capacity_}{
  other.data_=nullptr;other.capacity_=0;
}
owned_byte_storage& owned_byte_storage::operator=(owned_byte_storage&& other) noexcept {
  if(this!=&other){
    reset();release_=other.release_;data_=other.data_;capacity_=other.capacity_;
    other.data_=nullptr;other.capacity_=0;
  }
  return *this;
}
expected<void,resource_errc> owned_byte_storage::reserve_exact(
    size_t required,size_t live,byte_storage_call call) noexcept {
  if(live>capacity_||required<live)return unexpected{resource_errc::invalid_region};
  if(required<=capacity_)return {};
  if(!release_.release||!call.allocate)return unexpected{resource_errc::invalid_region};
  auto* next=call.allocate(call.context,required);
  if(!next)return unexpected{resource_errc::capacity_exhausted};
  if(live)::memcpy(next,data_,live);
  if(call.observe_growth)call.observe_growth(call.context,live);
  if(data_)release_.release(release_.context,data_);
  data_=next;capacity_=required;return {};
}
void owned_byte_storage::reset() noexcept {
  auto* old=data_;data_=nullptr;capacity_=0;
  if(old)release_.release(release_.context,old);
}
} // namespace ogi
