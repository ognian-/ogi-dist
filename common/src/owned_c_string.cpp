#include <ogi/owned_c_string.hpp>
#include <ogi/c_string_build.hpp>
#include <ogi/utility.hpp>

namespace ogi {

expected<size_t,resource_errc> try_assign_c_string(
    owned_byte_storage& destination,const string_view* fragments,
    size_t fragment_count,byte_storage_call call) noexcept {
  address_range descriptors{};
  const auto extent=c_string_build_detail::extent(fragments,fragment_count,descriptors);
  if(!extent)return unexpected{extent.error()};
  owned_byte_storage candidate{destination.release_binding()};
  // Raw acquisition copies no prefix; construction below accounts for the
  // actual fragment copies as one completed observation.
  auto acquired=candidate.reserve_exact(*extent,0,{call.context,call.allocate,nullptr});
  if(!acquired)return unexpected{acquired.error()};
  const auto built=try_build_c_string(static_cast<char*>(candidate.data()),
    candidate.capacity_bytes(),fragments,fragment_count);
  if(!built)return unexpected{built.error()};
  if(call.observe_growth)call.observe_growth(call.context,*built);
  destination=ogi::move(candidate);
  return *built;
}

} // namespace ogi
