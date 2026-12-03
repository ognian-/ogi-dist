#include "c327_storage_fixture.hpp"
namespace {
using namespace c327_storage;using error=ogi::resource_errc;
#define CHECK(x) C327_STORAGE_CHECK(x)
void validation_order() noexcept {
  phase="exact extent validation precedes no-growth and bindings";
  ogi::owned_byte_storage empty;CHECK(!empty.data()&&!empty.capacity_bytes()&&!empty.release_binding().release);
  CHECK(empty.reserve_exact(0,0,{}));resource_error(empty.reserve_exact(0,1,{}),error::invalid_region);
  heap h;byte_call c{h};resource_error(empty.reserve_exact(8,0,c.call()),error::invalid_region);CHECK(!h.requests&&!c.observed);
  ogi::owned_byte_storage bound{h.byte_release()};resource_error(bound.reserve_exact(8,0,{}),error::invalid_region);CHECK(!h.requests);
  CHECK(bound.reserve_exact(13,0,c.call())&&bound.capacity_bytes()==13&&h.last_request==13&&!strcmp(h.events,"AO")&&c.observed==1&&!c.copied);
  auto* pointer=bound.data();const auto requests=h.requests;h.clear_events();
  resource_error(bound.reserve_exact(8,14,{}),error::invalid_region);resource_error(bound.reserve_exact(3,4,{}),error::invalid_region);
  CHECK(bound.reserve_exact(9,4,{})&&bound.data()==pointer&&bound.capacity_bytes()==13&&h.requests==requests&&!h.event_count);
  h.observe_empty=&bound;bound.reset();h.observe_empty=nullptr;CHECK(!bound.data()&&!bound.capacity_bytes()&&bound.release_binding().context==&h&&bound.release_binding().release==heap::release);
}
void copy_refusal_and_context_lifetime() noexcept {
  phase="exact prefix copy, old/new overlap, observer order, refusal and retry";heap h;ogi::owned_byte_storage owner{h.byte_release()};
  const unsigned char expected[]{3,5,7,11};
  {byte_call initial{h};CHECK(owner.reserve_exact(13,0,initial.call()));initial.alive=false;}
  memset(owner.data(),0xe7,13);memcpy(owner.data(),expected,4);void* old=owner.data();h.clear_events();
  {byte_call growth{h};growth.old=old;growth.expected_live=4;memcpy(growth.prefix,expected,4);
    CHECK(owner.reserve_exact(29,4,growth.call())&&owner.data()!=old&&owner.capacity_bytes()==29&&h.last_request==29&&h.peak==42&&h.live==29);
    CHECK(!strcmp(h.events,"AOR")&&growth.observed==1&&growth.copied==4);bytes(owner.data(),expected,4);growth.alive=false;
  }
  old=owner.data();h.clear_events();h.refuse=true;
  {byte_call denied{h};denied.old=old;denied.expected_live=4;memcpy(denied.prefix,expected,4);resource_error(owner.reserve_exact(61,4,denied.call()),error::capacity_exhausted);
    CHECK(owner.data()==old&&owner.capacity_bytes()==29&&h.live==29&&!strcmp(h.events,"F")&&!denied.observed&&owner.release_binding().context==&h&&owner.release_binding().release==heap::release);bytes(owner.data(),expected,4);denied.alive=false;
  }
  h.refuse=false;h.clear_events();
  {byte_call retry{h};retry.old=old;retry.expected_live=4;memcpy(retry.prefix,expected,4);CHECK(owner.reserve_exact(61,4,retry.call())&&h.live==61&&h.peak==90&&!strcmp(h.events,"AOR"));retry.alive=false;}
  bytes(owner.data(),expected,4);h.observe_empty=&owner;owner.reset();h.observe_empty=nullptr;CHECK(!h.live&&h.acquisitions==h.releases);
  const auto released=h.releases;owner.reset();CHECK(h.releases==released);
}
void persistent_provider_moves() noexcept {
  phase="provider survives call death, cross-provider overwrite, reuse and self-move";heap a,b;
  ogi::owned_byte_storage source{a.byte_release()},destination{b.byte_release()};
  {byte_call ca{a},cb{b};CHECK(source.reserve_exact(17,0,ca.call())&&destination.reserve_exact(11,0,cb.call()));memset(source.data(),0x4d,17);ca.alive=cb.alive=false;}
  auto* p=source.data();const auto freed=b.releases;b.observe_empty=&destination;
  destination=static_cast<ogi::owned_byte_storage&&>(source);b.observe_empty=nullptr;
  CHECK(b.releases==freed+1&&!b.live&&destination.data()==p&&destination.capacity_bytes()==17&&!source.data()&&!source.capacity_bytes());
  CHECK(destination.release_binding().context==&a&&source.release_binding().context==&a&&destination.release_binding().release==heap::release&&source.release_binding().release==heap::release);
  const auto allocations=a.acquisitions,releases=a.releases;destination=static_cast<ogi::owned_byte_storage&&>(destination);CHECK(destination.data()==p&&a.acquisitions==allocations&&a.releases==releases);
  ogi::owned_byte_storage moved{static_cast<ogi::owned_byte_storage&&>(destination)};CHECK(moved.data()==p&&!destination.data()&&destination.release_binding().context==&a);
  {byte_call reuse{a};CHECK(source.reserve_exact(7,0,reuse.call())&&source.data()!=p);reuse.alive=false;}
  for(unsigned i=0;i<17;++i)CHECK(static_cast<unsigned char*>(moved.data())[i]==0x4d);
  a.observe_empty=&source;source.reset();a.observe_empty=&moved;moved.reset();a.observe_empty=nullptr;CHECK(!a.live&&!b.live);
}
}
int main(){validation_order();copy_refusal_and_context_lifetime();persistent_provider_moves();printf("C327 compiled byte owner PASS assertions=%u sizeof-owner=%zu; exactbytes/prefix/order/overlap/refusal/provider/move/reset contracts\n",assertions,sizeof(ogi::owned_byte_storage));}
