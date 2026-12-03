#include <ogi/external_id_index.hpp>
#include <ogi/storage_geometry.hpp>

namespace ogi {
namespace {
expected<size_t,external_id_index_errc> slot_count(const uint64_t* data,uint64_t count) noexcept {
  if(!count||(count&(count-1))||!data||reinterpret_cast<uintptr_t>(data)%alignof(uint64_t))
    return unexpected{external_id_index_errc::invalid_geometry};
  if(count>~size_t{0}/sizeof(uint64_t))return unexpected{external_id_index_errc::extent_overflow};
  address_range storage{};
  if(!checked_storage_range(data,count,sizeof(uint64_t),alignof(uint64_t),storage))
    return unexpected{external_id_index_errc::extent_overflow};
  return size_t(count);
}
expected<external_id_index_position,external_id_index_errc> probe(
    const uint64_t* slots,size_t count,uint64_t hash,external_id_index_visitor visitor) noexcept {
  size_t slot=size_t(hash)&(count-1);
  for(size_t visited=0;visited<count;++visited) {
    const auto id=slots[slot];
    const auto action=visitor.visit?visitor.visit(visitor.context,id):external_id_index_action::next;
    switch(action) {
      case external_id_index_action::match:
        if(!id)return unexpected{external_id_index_errc::invalid_callback};
        return external_id_index_position{slot,id};
      case external_id_index_action::reject:return unexpected{external_id_index_errc::visitor_rejected};
      case external_id_index_action::next:break;
      default:return unexpected{external_id_index_errc::invalid_callback};
    }
    if(!id)return external_id_index_position{slot,0};
    slot=(slot+1)&(count-1);
  }
  return unexpected{external_id_index_errc::exhausted};
}
} // namespace

expected<external_id_index_position,external_id_index_errc> probe_external_ids(
    span<const uint64_t> slots,uint64_t hash,external_id_index_visitor visitor) noexcept {
  const auto count=slot_count(slots.data,slots.count);
  if(!count)return unexpected{count.error()};
  return probe(slots.data,*count,hash,visitor);
}

expected<void,external_id_index_errc> rebuild_external_ids(
    span<uint64_t> destination,uint64_t row_count,external_id_index_hash source) noexcept {
  const auto count=slot_count(destination.data,destination.count);
  if(!count)return unexpected{count.error()};
  if(row_count>=*count)return unexpected{external_id_index_errc::exhausted};
  if(row_count&&!source.hash)return unexpected{external_id_index_errc::invalid_callback};
  for(uint64_t id=1;id<=row_count;++id) {
    const auto position=probe(destination.data,*count,source.hash(source.context,id),{});
    if(!position)return unexpected{position.error()};
    destination.data[position->slot]=id;
  }
  return {};
}

} // namespace ogi
