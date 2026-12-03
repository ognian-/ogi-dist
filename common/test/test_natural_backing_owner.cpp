#include "c327_storage_fixture.hpp"
namespace {
using namespace c327_storage;using event=ogi::natural_storage_event;using error=ogi::natural_storage_errc;
#define CHECK(x) C327_STORAGE_CHECK(x)
struct call {
  heap& h;bool alive=true,deny_growth{},deny_checkpoint{};size_t observed_copies{},allow_copies=SIZE_MAX,growths{},checkpoints{};
  void const* old{};uint32_t prefix[32]{};size_t live_words{};
  static void* allocate(void* context,size_t bytes) noexcept {auto& c=*static_cast<call*>(context);CHECK(c.alive);return c.h.get(bytes);}
  static bool admit(void* context,event what,size_t n) noexcept {
    auto& c=*static_cast<call*>(context);CHECK(c.alive);
    if(what==event::growth){c.h.event('G');return !c.deny_growth;}
    if(what==event::checkpoint){CHECK(!n);++c.checkpoints;c.h.event('K');return !c.deny_checkpoint;}
    CHECK(what==event::copy&&n==1);c.h.event('C');return c.observed_copies<c.allow_copies;
  }
  static void observe(void* context,event what,size_t n) noexcept {
    auto& c=*static_cast<call*>(context);CHECK(c.alive);
    if(what==event::growth){c.h.event('O');++c.growths;CHECK(n==c.live_words);if(c.old)CHECK(c.h.contains(c.old));
      const auto* data=static_cast<const uint32_t*>(c.h.newest);for(size_t i=0;i<n;++i)CHECK(data[i]==c.prefix[i]);
      for(size_t i=n*4;i<c.h.last_request;++i)CHECK(static_cast<const unsigned char*>(c.h.newest)[i]==0xa5);
    }else{CHECK(what==event::copy&&n==1);++c.observed_copies;c.h.event('c');}
  }
  ogi::natural_storage_call storage() noexcept {return {this,allocate,admit,observe};}
};
void reserve_order_and_failure() noexcept {
  phase="natural adapter exact growth/order/copy/refusal and no-growth validation";
  heap h;ogi::owned_natural_words w{h.natural_release()};const uint32_t input[]{17,0xffffffffu,29};
  {call c{h};CHECK(w.reserve_exact(3,c.storage())&&w.capacity()==3&&h.last_request==12&&!strcmp(h.events,"GAO"));
    size_t at=91;CHECK(w.append({input,3},at,c.storage())&&at==0);words(w.view(),input,3);c.alive=false;}
  const auto* old=w.data();h.clear_events();
  {call c{h};c.old=old;c.live_words=3;memcpy(c.prefix,input,sizeof input);CHECK(w.reserve_exact(7,c.storage())&&w.capacity()==7&&h.last_request==28&&h.peak==40&&h.live==28&&!strcmp(h.events,"GAOR")&&c.growths==1);c.alive=false;}
  words(w.view(),input,3);old=w.data();h.clear_events();const auto requested=h.requests;
  {call c{h};c.deny_growth=true;h.refuse=true;CHECK(w.reserve_exact(7,c.storage())&&w.reserve(2,1,c.storage())&&!h.event_count&&h.requests==requested);
    natural_error(w.reserve_exact(9,c.storage()),error::interrupted);CHECK(!strcmp(h.events,"G")&&h.requests==requested&&w.data()==old&&w.capacity()==7);c.alive=false;}
  h.clear_events();
  {call c{h};natural_error(w.reserve_exact(9,c.storage()),error::allocation_failure);CHECK(!strcmp(h.events,"GF")&&w.data()==old&&w.capacity()==7&&w.size()==3&&h.live==28&&!c.growths);c.alive=false;}
  h.refuse=false;h.clear_events();
  {call retry{h};retry.old=old;retry.live_words=3;memcpy(retry.prefix,input,sizeof input);CHECK(w.reserve_exact(9,retry.storage())&&w.capacity()==9&&h.last_request==36&&h.peak==64&&!strcmp(h.events,"GAOR"));retry.alive=false;}
  words(w.view(),input,3);h.clear_events();const auto calls=h.requests;
  {call c{h};natural_error(w.reserve_exact(SIZE_MAX,c.storage()),error::extent_overflow);CHECK(!h.event_count&&h.requests==calls);c.alive=false;}
  w.reset();CHECK(!w.data()&&!w.size()&&!w.capacity()&&!h.live);
}
void wrapper_provider_move_and_reuse() noexcept {
  phase="natural wrapper persistent provider across move and call-context retirement";heap a,b;
  ogi::owned_natural_words source{a.natural_release()},destination{b.natural_release()};const uint32_t input[]{5,7,11};
  {call ca{a},cb{b};size_t at{};CHECK(source.append({input,3},at,ca.storage()));CHECK(destination.reserve_exact(2,cb.storage()));ca.alive=cb.alive=false;}
  const auto* p=source.data();const auto capacity=source.capacity();const auto freed=b.releases;
  destination=static_cast<ogi::owned_natural_words&&>(source);CHECK(destination.data()==p&&destination.size()==3&&destination.capacity()==capacity&&!source.data()&&!source.size()&&!source.capacity()&&b.releases==freed+1&&!b.live);
  destination=static_cast<ogi::owned_natural_words&&>(destination);CHECK(destination.data()==p);words(destination.view(),input,3);
  {call again{a};size_t at=91;CHECK(source.append({input+1,2},at,again.storage())&&at==0&&source.size()==2);again.alive=false;}
  source.reset();destination.reset();CHECK(!a.live&&!b.live);
}
void partial_copy_and_operand_exclusion() noexcept {
  phase="natural adapter word-copy interruption/prefix recovery and whole-backing alias";heap h;ogi::owned_natural_words w{h.natural_release()};const uint32_t input[]{17,23,29};
  {call c{h};CHECK(w.reserve_exact(4,c.storage()));size_t at{};CHECK(w.append({input,2},at,c.storage()));c.alive=false;}
  h.clear_events();const auto* old=w.data();
  {call limited{h};limited.old=old;limited.live_words=2;memcpy(limited.prefix,input,8);limited.allow_copies=1;size_t begin=71;
    natural_error(w.append({input,3},begin,limited.storage()),error::interrupted);CHECK(begin==2&&w.size()==3&&w.capacity()==8&&h.last_request==32&&limited.growths==1&&limited.observed_copies==1);
    const uint32_t expected[]{17,23,17};words(w.view(),expected,3);limited.alive=false;}
  {call retry{h};size_t begin=71;CHECK(w.append({input+1,2},begin,retry.storage())&&begin==3);const uint32_t expected[]{17,23,17,23,29};words(w.view(),expected,5);retry.alive=false;}
  h.clear_events();const auto allocations=h.acquisitions;
  {call no_callbacks{h};size_t begin=71;const auto* inactive=reinterpret_cast<const uint32_t*>(reinterpret_cast<const unsigned char*>(w.data())+(w.capacity()-1)*4);
    natural_error(w.append({inactive,1},begin,no_callbacks.storage()),error::invalid_argument);CHECK(begin==71&&w.size()==5&&!h.event_count&&h.acquisitions==allocations);
    natural_error(w.assign({input,3},2,no_callbacks.storage()),error::result_limit);CHECK(w.size()==5&&!h.event_count);no_callbacks.alive=false;}
  w.reset();
  ogi::owned_natural_words scratch{h.natural_release()};
  {call c{h};CHECK(scratch.reserve_exact(4,c.storage()));c.alive=false;}
  h.clear_events();
  {call overwrite{h};overwrite.old=scratch.data();ogi::span<uint32_t> out{};CHECK(scratch.prepare_overwrite(5,16,out,overwrite.storage())&&out.count==5&&scratch.size()==0&&scratch.capacity()==8&&overwrite.growths==1&&!overwrite.live_words);
    for(size_t i=0;i<out.count;++i)out[i]=uint32_t(i+51);overwrite.alive=false;}
  h.clear_events();uint32_t sentinel=91;ogi::span<uint32_t> out{&sentinel,1};
  {call stopped{h};stopped.deny_checkpoint=true;natural_error(scratch.prepare_overwrite(3,16,out,stopped.storage()),error::interrupted);CHECK(out.data==&sentinel&&out.count==1&&sentinel==91&&!stopped.growths);stopped.alive=false;}
  scratch.reset();
}
void real_two_lane_arithmetic() noexcept {
  phase="natural two-lane carry/product, exact values, operand lanes and field staging";heap h;ogi::natural_workspace w{h.natural_release()};uint32_t ff[17];for(auto& x:ff)x=0xffffffffu;const uint32_t one[]{1},three[]{3};
  ogi::span<const uint32_t> result{};call c{h};
  CHECK(w.add({ff,17},{one,1},18,ogi::natural_add_limit_order::minimum_before_storage,c.storage(),{},result));
  CHECK(result.count==18&&result.data==w.data(0));for(unsigned i=0;i<17;++i)CHECK(!result[i]);CHECK(result[17]==1);const auto lane0=result;
  h.clear_events();CHECK(w.multiply(lane0,{three,1},19,c.storage(),{},result));CHECK(result.count==18&&result.data==w.data(1));for(unsigned i=0;i<17;++i)CHECK(!result[i]);CHECK(result[17]==3);const auto lane1=result;
  const auto allocations=h.acquisitions;uint32_t sentinel=97;result={&sentinel,1};natural_error(w.add(lane0,lane1,19,ogi::natural_add_limit_order::at_kernel,c.storage(),{},result),error::invalid_argument);
  CHECK(result.data==&sentinel&&result.count==1&&sentinel==97&&h.acquisitions==allocations&&lane0[17]==1&&lane1[17]==3);
  h.clear_events();CHECK(w.add({one,1},{one,1},2,ogi::natural_add_limit_order::at_kernel,c.storage(),{},result)&&result.count==1&&result[0]==2&&h.acquisitions==allocations&&lane1[17]==3);
  c.alive=false;w.reset();CHECK(!h.live&&!w.data(0)&&!w.data(1));
}
}
int main(){reserve_order_and_failure();wrapper_provider_move_and_reuse();partial_copy_and_operand_exclusion();real_two_lane_arithmetic();printf("C327 natural backing adapter PASS assertions=%u sizeof-words=%zu; real growth/copy/provider/refusal/cancel/alias/twolane arithmetic controls\n",assertions,sizeof(ogi::owned_natural_words));}
