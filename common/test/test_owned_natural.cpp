// Independent C318 public storage/workspace original. No producer body read.
#include <ogi/owned_natural.hpp>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

namespace {
using err=ogi::natural_storage_errc;using event=ogi::natural_storage_event;
unsigned groups{},releases{},checks{};const char* phase="setup";
#define CHECK(x) do{++checks;if(!(x)){fprintf(stderr,"owned_natural:%d %s phase=%s\n",__LINE__,#x,phase);abort();}}while(false)
struct block {unsigned char* base{};void* data{};size_t bytes{};};
struct heap {
  block blocks[32]{};size_t live{},peak{},allocations{},frees{},requested{};bool fail{};
  void* get(size_t bytes){if(fail)return nullptr;CHECK(bytes&&bytes%4==0);unsigned char* p=static_cast<unsigned char*>(malloc(bytes+32));CHECK(p);memset(p,0xc7,16);memset(p+16+bytes,0xd9,16);for(auto& b:blocks)if(!b.base){b={p,p+16,bytes};live+=bytes;if(live>peak)peak=live;++allocations;requested=bytes;return p+16;}CHECK(false);return nullptr;}
  void put(void* p){for(auto& b:blocks)if(b.data==p){for(unsigned i=0;i<16;++i)CHECK(b.base[i]==0xc7&&b.base[16+b.bytes+i]==0xd9);live-=b.bytes;++frees;++releases;free(b.base);b={};return;}CHECK(false);}
  static void release(void* p,void* allocation)noexcept{static_cast<heap*>(p)->put(allocation);}
  ogi::natural_storage_release owner(){return {this,release};}
  ~heap(){CHECK(!live&&allocations==frees);}
};
struct call {
  heap& h;size_t growth{},copies{},checkpoints{},moved{},bytes{},steps{},allow_steps=SIZE_MAX;
  size_t allow_copies=SIZE_MAX;bool deny_growth{},deny_checkpoint{};bool alive=true;
  static void* allocate(void* p,size_t n)noexcept{auto& c=*static_cast<call*>(p);CHECK(c.alive);return c.h.get(n);}
  static bool admit(void* p,event e,size_t n)noexcept{auto& c=*static_cast<call*>(p);CHECK(c.alive);
    if(e==event::growth){++c.growth;return !c.deny_growth;}
    if(e==event::checkpoint){CHECK(!n);++c.checkpoints;return !c.deny_checkpoint;}
    CHECK(e==event::copy&&n==1);return c.copies<c.allow_copies;}
  static void observe(void* p,event e,size_t n)noexcept{auto& c=*static_cast<call*>(p);CHECK(c.alive&&e!=event::checkpoint);if(e==event::growth)c.moved+=n;else{CHECK(n==1);++c.copies;}c.bytes+=4*n;}
  static bool step(void* p,ogi::natural_step)noexcept{auto& c=*static_cast<call*>(p);CHECK(c.alive);if(c.steps==c.allow_steps)return false;++c.steps;return true;}
  ogi::natural_storage_call storage(){return {this,allocate,admit,observe};}
  ogi::natural_control control(){return {this,step};}
};
void error(ogi::expected<void,err> r,err wanted){CHECK(!r&&r.error()==wanted);}
void words(ogi::span<const uint32_t> value,const uint32_t* expected,size_t n){CHECK(value.count==n&&(!n||value.data));for(size_t i=0;i<n;++i)CHECK(value[i]==expected[i]);}
void held(ogi::span<const uint32_t> a,ogi::span<const uint32_t> b){CHECK(a.data==b.data&&a.count==b.count);}
void* raw_allocate(void*,size_t bytes)noexcept{return malloc(bytes);}
void raw_release(void*,void* p)noexcept{++releases;free(p);}

void lifecycle(){phase="exact_geometric_move_release_and_call_retirement";++groups;heap a,b;
  ogi::owned_natural_words empty;CHECK(!empty.data()&&!empty.size()&&!empty.capacity());CHECK(empty.reserve_exact(0,{}));error(empty.reserve_exact(1,{}),err::invalid_argument);
  ogi::owned_natural_words first{a.owner()},second{b.owner()};const uint32_t v[]{5,7,11};
  {call c{a};CHECK(first.reserve_exact(3,c.storage())&&first.capacity()==3&&a.requested==12);size_t begin=99;CHECK(first.append({v,3},begin,c.storage())&&begin==0);words(first.view(),v,3);const auto before=a.allocations;CHECK(first.reserve(2,0,c.storage())&&a.allocations==before);CHECK(first.reserve_exact(5,c.storage())&&first.capacity()==5&&a.requested==20&&a.peak==32&&c.moved==3);words(first.view(),v,3);c.alive=false;}
  call d{b};CHECK(second.reserve(2,64,d.storage())&&second.capacity()==16);const auto* pointer=first.data();const auto freed=b.frees;second=static_cast<ogi::owned_natural_words&&>(first);CHECK(b.frees==freed+1&&second.data()==pointer&&second.size()==3&&!first.data()&&!first.size()&&!first.capacity());second=static_cast<ogi::owned_natural_words&&>(second);CHECK(second.data()==pointer);words(second.view(),v,3);ogi::owned_natural_words third{static_cast<ogi::owned_natural_words&&>(second)};CHECK(third.data()==pointer&&!second.data());third.clear();CHECK(!third.size()&&third.capacity()==5&&third.data()==pointer);third.reset();CHECK(!third.data()&&!third.capacity());const auto frees=a.frees;third.reset();CHECK(a.frees==frees);call again{a};CHECK(third.reserve_exact(1,again.storage()));third.reset();
  {ogi::owned_natural_words raw{{nullptr,raw_release}};const ogi::natural_storage_call optional{nullptr,raw_allocate,nullptr,nullptr};size_t begin=77;CHECK(raw.append({v,3},begin,optional)&&begin==0);words(raw.view(),v,3);const auto before=releases;raw.reset();CHECK(releases==before+1);}
  printf("owned_natural G1 exact/geometric ownership,moves,self-move,old destination free,persistent release after retired call,clear/reset,null-context optional callbacks\n");}

void admission(){phase="geometry_priority_prefixes_and_allocation_failure";++groups;heap h;call c{h};ogi::owned_natural_words w{h.owner()};const uint32_t input[]{13,0,17,19};size_t begin=77;CHECK(w.append({input,2},begin,c.storage())&&begin==0&&w.capacity()==16);const auto* p=w.data();const auto allocations=h.allocations;const auto callbacks=c.checkpoints+c.growth+c.copies;
  error(w.append({nullptr,SIZE_MAX/4+1},begin,c.storage()),err::extent_overflow);CHECK(begin==0&&w.data()==p&&w.size()==2);
  begin=77;error(w.append({nullptr,1},begin,c.storage()),err::invalid_argument);CHECK(begin==77);
  alignas(uint32_t) unsigned char unaligned[8]{};error(w.append({reinterpret_cast<const uint32_t*>(unaligned+1),1},begin,c.storage()),err::invalid_argument);CHECK(begin==77);
  error(w.assign({nullptr,2},1,c.storage()),err::result_limit);
  error(w.assign({nullptr,1},4,c.storage()),err::invalid_argument);words(w.view(),input,2);
  const uint32_t* inactive=reinterpret_cast<const uint32_t*>(reinterpret_cast<const unsigned char*>(w.data())+4*8);
  error(w.append({inactive,1},begin,c.storage()),err::invalid_argument);error(w.assign({inactive,1},8,c.storage()),err::invalid_argument);CHECK(begin==77&&w.size()==2&&h.allocations==allocations&&c.checkpoints+c.growth+c.copies==callbacks);
  const auto old_capacity=w.capacity();h.fail=true;error(w.reserve_exact(20,c.storage()),err::allocation_failure);CHECK(w.data()==p&&w.capacity()==old_capacity&&w.size()==2);h.fail=false;
  c.deny_growth=true;error(w.reserve_exact(20,c.storage()),err::interrupted);CHECK(w.data()==p&&w.size()==2);c.deny_growth=false;
  c.deny_checkpoint=true;begin=77;error(w.append({nullptr,0},begin,c.storage()),err::interrupted);CHECK(begin==2&&w.size()==2);c.deny_checkpoint=false;
  call prefix{h};prefix.allow_copies=2;begin=77;error(w.append({input,4},begin,prefix.storage()),err::interrupted);CHECK(begin==2&&w.size()==4);const uint32_t expected[]{13,0,13,0};words(w.view(),expected,4);call retry{h};CHECK(w.append({input+2,2},begin,retry.storage())&&begin==4&&w.size()==6);
  call replacement{h};replacement.allow_copies=1;error(w.assign({input,4},8,replacement.storage()),err::interrupted);CHECK(w.size()==1&&w.view()[0]==13);w.reset();
  printf("owned_natural G2 extent-before-metadata/cap-before-clear/full-backing-alias;actual allocation/cancel/prefix/retry laws by named errors\n");}

void overwrite(){phase="overwrite_lifetimes_staged_span_and_no_old_scratch_copy";++groups;heap h;call c{h};ogi::owned_natural_words w{h.owner()};uint32_t sentinel=91;ogi::span<uint32_t> out{&sentinel,1};CHECK(w.prepare_overwrite(2,64,out,c.storage())&&out.count==2&&w.size()==0&&w.capacity()==16);out[0]=23;out[1]=29;const auto before=h.allocations;
  CHECK(w.prepare_overwrite(18,64,out,c.storage())&&out.count==18&&w.size()==0&&w.capacity()==32&&h.allocations==before+1&&!c.moved&&!c.bytes);for(size_t i=0;i<out.count;++i)out[i]=0xa55a0000u+uint32_t(i);
  c.deny_checkpoint=true;out={&sentinel,1};error(w.prepare_overwrite(3,64,out,c.storage()),err::interrupted);CHECK(out.data==&sentinel&&out.count==1&&sentinel==91);c.deny_checkpoint=false;
  error(w.prepare_overwrite(40,33,out,c.storage()),err::storage_limit);CHECK(out.data==&sentinel&&out.count==1);
  w.clear();const uint32_t one[]{1};size_t begin{};CHECK(w.append({one,1},begin,c.storage()));error(w.prepare_overwrite(1,64,out,c.storage()),err::invalid_argument);CHECK(w.size()==1&&out.data==&sentinel);w.reset();
  printf("owned_natural G3 overwrite starts uninitialized lifetimes,poison-before-read,logical0,no growth copies,output fields staged\n");}

void workspace(){phase="two_lane_arithmetic_literal_inputs_and_failure_fields";++groups;heap h;call c{h};ogi::natural_workspace w{h.owner()};CHECK(!w.capacity(0)&&!w.capacity(1)&&!w.capacity(2)&&!w.data(2)&&!w.data(~0u));uint32_t ff[17];for(auto& x:ff)x=0xffffffffu;const uint32_t one[]{1},two[]{2};uint32_t sentinel=71;ogi::span<const uint32_t> result{&sentinel,1};
  const auto metadata_output=result;const auto callbacks=c.growth+c.checkpoints+c.copies+c.steps;alignas(uint32_t) unsigned char raw[8]{};
  const ogi::span<const uint32_t> malformed[]{{nullptr,1},{reinterpret_cast<const uint32_t*>(raw+1),1},{one,SIZE_MAX/4+1},{reinterpret_cast<const uint32_t*>(UINTPTR_MAX&~uintptr_t(3)),2}};
  for(const auto input:malformed){error(w.add(input,{one,1},18,ogi::natural_add_limit_order::at_kernel,c.storage(),c.control(),result),err::invalid_argument);held(result,metadata_output);error(w.multiply({one,1},input,18,c.storage(),c.control(),result),err::invalid_argument);held(result,metadata_output);CHECK(!h.allocations&&!h.live&&!w.data(0)&&!w.data(1)&&!w.capacity(0)&&!w.capacity(1)&&c.growth+c.checkpoints+c.copies+c.steps==callbacks&&sentinel==71);}
  CHECK(w.add({ff,17},{one,1},18,ogi::natural_add_limit_order::minimum_before_storage,c.storage(),c.control(),result));CHECK(result.count==18&&result.data==w.data(0)&&w.capacity(1)==0);for(size_t i=0;i<17;++i)CHECK(!result[i]);CHECK(result[17]==1);const auto lane0=result;
  CHECK(w.multiply(lane0,{two,1},18,c.storage(),c.control(),result));CHECK(result.data==w.data(1)&&result.count==18&&result[17]==2);for(size_t i=0;i<17;++i)CHECK(!result[i]);const auto lane1=result;const auto allocations=h.allocations;auto held_result=result;
  error(w.add(lane0,lane1,19,ogi::natural_add_limit_order::at_kernel,c.storage(),c.control(),result),err::invalid_argument);held(result,held_result);CHECK(h.allocations==allocations&&lane0[17]==1&&lane1[17]==2);
  CHECK(w.add({one,1},{one,1},2,ogi::natural_add_limit_order::at_kernel,c.storage(),c.control(),result));const uint32_t sum[]{2};words(result,sum,1);CHECK(result.data==w.data(0)&&lane1[17]==2&&h.allocations==allocations);
  // Inputs overlap each other, but remain separate from selected scratch.
  CHECK(w.add({ff,2},{ff,2},3,ogi::natural_add_limit_order::at_kernel,c.storage(),c.control(),result));const uint32_t twice[]{0xfffffffeu,0xffffffffu,1};words(result,twice,3);
  held_result={&sentinel,1};result=held_result;call stopped{h};stopped.allow_steps=0;error(w.multiply({ff,2},{two,1},3,stopped.storage(),stopped.control(),result),err::interrupted);held(result,held_result);CHECK(!stopped.steps&&sentinel==71); // no stale lane payload reads
  const auto calls=c.growth+c.checkpoints+c.copies;CHECK(w.add({nullptr,0},{nullptr,0},0,ogi::natural_add_limit_order::at_kernel,c.storage(),c.control(),result)&&!result.count);CHECK(c.growth+c.checkpoints+c.copies==calls);
  w.reset();CHECK(!w.data(0)&&!w.data(1)&&!h.live);
  printf("owned_natural G4 workspace null/unaligned/wrapping operand metadata staged before callbacks/allocation;literal17-limb carry/product,borrowed lane selection,no third lane,input overlap,zero plan,interruption field-only staging\n");}

void priorities(){phase="add_policy_width_priority_and_move_workspace";++groups;heap h;call c{h};ogi::natural_workspace fresh{h.owner()};uint32_t high[]{0xffffffffu,1},one[]{1},sentinel=19;ogi::span<const uint32_t> out{&sentinel,1};
  error(fresh.add({high,2},{one,1},1,ogi::natural_add_limit_order::minimum_before_storage,c.storage(),c.control(),out),err::result_limit);CHECK(!h.allocations&&!c.growth&&!c.checkpoints&&out.data==&sentinel);
  error(fresh.add({high,2},{one,1},1,ogi::natural_add_limit_order::at_kernel,c.storage(),c.control(),out),err::storage_limit);CHECK(!h.allocations&&out.data==&sentinel);
  CHECK(fresh.add({high,2},{one,1},3,ogi::natural_add_limit_order::at_kernel,c.storage(),c.control(),out));const auto pointer=fresh.data(0);call stopped{h};stopped.deny_checkpoint=true;out={&sentinel,1};error(fresh.add({high,2},{one,1},1,ogi::natural_add_limit_order::at_kernel,stopped.storage(),stopped.control(),out),err::interrupted);CHECK(out.data==&sentinel&&out.count==1&&fresh.data(0)==pointer);
  const auto polls=stopped.checkpoints;error(fresh.multiply({high,2},{high,2},2,stopped.storage(),stopped.control(),out),err::result_limit);CHECK(stopped.checkpoints==polls);
  ogi::natural_workspace moved{static_cast<ogi::natural_workspace&&>(fresh)};CHECK(moved.data(0)==pointer&&!fresh.data(0)&&!fresh.capacity(0));moved=static_cast<ogi::natural_workspace&&>(moved);CHECK(moved.data(0)==pointer);CHECK(moved.add({one,1},{one,1},SIZE_MAX,ogi::natural_add_limit_order::at_kernel,c.storage(),{},out));const uint32_t two[]{2};words(out,two,1);moved.reset();
  {heap origin,destination;ogi::natural_workspace src{origin.owner()},dst{destination.owner()};call source_call{origin},destination_call{destination};ogi::span<const uint32_t> first{},second{},discard{};const uint32_t two_words[]{2};
    CHECK(src.add({one,1},{one,1},2,ogi::natural_add_limit_order::at_kernel,source_call.storage(),source_call.control(),first));CHECK(src.multiply(first,{two_words,1},2,source_call.storage(),source_call.control(),second));CHECK(first.data==src.data(0)&&second.data==src.data(1));
    CHECK(dst.add({one,1},{one,1},2,ogi::natural_add_limit_order::at_kernel,destination_call.storage(),destination_call.control(),discard));CHECK(dst.multiply(discard,{two_words,1},2,destination_call.storage(),destination_call.control(),discard));
    const auto* p0=src.data(0);const auto* p1=src.data(1);const auto c0=src.capacity(0),c1=src.capacity(1);CHECK(origin.allocations==2&&destination.allocations==2&&!origin.frees&&!destination.frees);source_call.alive=false;destination_call.alive=false;
    ogi::natural_workspace transfer{static_cast<ogi::natural_workspace&&>(src)};CHECK(transfer.data(0)==p0&&transfer.data(1)==p1&&transfer.capacity(0)==c0&&transfer.capacity(1)==c1&&!src.data(0)&&!src.data(1)&&!src.capacity(0)&&!src.capacity(1)&&!origin.frees);
    dst=static_cast<ogi::natural_workspace&&>(transfer);CHECK(destination.frees==2&&!destination.live&&origin.frees==0&&origin.allocations==2&&destination.allocations==2&&dst.data(0)==p0&&dst.data(1)==p1&&dst.capacity(0)==c0&&dst.capacity(1)==c1&&!transfer.data(0)&&!transfer.data(1));
    // Reborrow through the new owner; both prior result views expired at move.
    CHECK(dst.data(0)[0]==2&&dst.data(1)[0]==4);dst.reset();CHECK(origin.frees==2&&!origin.live&&destination.frees==2);}
  printf("owned_natural G5 distinct DAG/hist ADD priorities,MUL lower bound,clamped public limit,two-live-lane move/assignment across persistent providers after call retirement,staged named errors\n");}
}
int main(){lifecycle();admission();overwrite();workspace();priorities();CHECK(groups==5);printf("owned_natural groups=%u checks=%u releases=%u;public storage/callback/lane semantics only;real DAG+hist suffixes and strong exact parents retained\n",groups,checks,releases);}
