// Independent C321 original: frozen public declaration and closed old fixtures.
#include <ogi/owned_aligned_region.hpp>
#include <ogi/type_traits.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
using size=ogi::size_t;
using code=ogi::resource_errc;
using owner=ogi::owned_aligned_region;
const char* stage="setup";
unsigned checks{},adoptions{},retirements{};
[[noreturn]] void fail(const char* expression,int line){fprintf(stderr,"owned_aligned_region:%d %s stage=%s\n",line,expression,stage);abort();}
#define CHECK(x) do{++checks;if(!(x))fail(#x,__LINE__);}while(false)
template<class T> concept copy_assignment=requires(T& a,const T& b){a=b;};
template<class T> concept move_assignment=requires(T& a,T&& b){a=static_cast<T&&>(b);};
static_assert(!ogi::is_constructible_v<owner,const owner&> && !ogi::is_constructible_v<owner,owner&&>);
static_assert(!copy_assignment<owner> && !move_assignment<owner>);
static_assert(noexcept(owner{}) && noexcept(((owner*)nullptr)->reset()) &&
 noexcept(((const owner*)nullptr)->data()) && noexcept(((const owner*)nullptr)->size()) &&
 noexcept(((const owner*)nullptr)->owns_allocation()) &&
 noexcept(ogi::plan_aligned_region(1,1)) &&
 noexcept(((owner*)nullptr)->adopt_fresh(nullptr,{},{})));

struct provider {
 struct block {void* system{};unsigned char* base{};size bytes{};bool live{};} blocks[32]{};
 unsigned acquired{},released{};bool active{true};void* last{};
 unsigned char* acquire(size bytes,size alignment){
  CHECK(active&&bytes&&bytes<=4096&&alignment&&alignment<=256&&acquired<32);
  auto* memory=static_cast<unsigned char*>(malloc(bytes+alignment+2));CHECK(memory);
  // This is real accessible storage. The declared original base is deliberately
  // unaligned when possible; the provider retains the separate malloc base.
  size shift=1;if(alignment>1&&reinterpret_cast<uintptr_t>(memory+shift)%alignment==0)++shift;
  auto* base=memory+shift;for(size i=0;i<bytes;++i)base[i]=static_cast<unsigned char>(0x35u+(i*29u)%173u);
  blocks[acquired++]={memory,base,bytes,true};return base;
 }
};
void release(void* context,void* allocation) noexcept {
 auto& p=*static_cast<provider*>(context);CHECK(p.active&&allocation);
 unsigned at{};while(at<p.acquired&&(!p.blocks[at].live||p.blocks[at].base!=allocation))++at;
 CHECK(at<p.acquired);p.blocks[at].live=false;++p.released;++retirements;p.last=allocation;free(p.blocks[at].system);
}
ogi::aligned_region_release bind(provider& p){return {&p,release};}
void empty(const owner& x){CHECK(!x.data()&&!x.size()&&!x.owns_allocation());}
ogi::aligned_region_plan plan(size bytes,size alignment){auto r=ogi::plan_aligned_region(bytes,alignment);CHECK(r);return *r;}
void rejected(owner& x,void* base,ogi::aligned_region_plan p,ogi::aligned_region_release r,code expected){
 void* old=x.data();const auto bytes=x.size();const bool owns=x.owns_allocation();
 auto result=x.adopt_fresh(base,p,r);++adoptions;CHECK(!result&&result.error()==expected);
 CHECK(x.data()==old&&x.size()==bytes&&x.owns_allocation()==owns);
}

void planning(){
 stage="exact plans and alignment-before-overflow";
 constexpr size invalid_alignments[]{0,3,6};
 for(size a:invalid_alignments){
  auto zero=ogi::plan_aligned_region(0,a);CHECK(!zero&&zero.error()==code::invalid_alignment);
  auto maximal=ogi::plan_aligned_region(~size{0},a);CHECK(!maximal&&maximal.error()==code::invalid_alignment);
 }
 constexpr size valid_alignments[]{1,2,8,64,256};
 for(size a:valid_alignments){
  const auto z=plan(0,a);CHECK(!z.backing_bytes&&z.alignment==a&&!z.allocation_bytes);
  const auto one=plan(1,a);CHECK(one.backing_bytes==1&&one.alignment==a&&one.allocation_bytes==a);
  const size largest=~size{0}-(a-1);CHECK(plan(largest,a).allocation_bytes==~size{0});
  if(a>1){auto bad=ogi::plan_aligned_region(largest+1,a);CHECK(!bad&&bad.error()==code::arithmetic_overflow);}
 }
 CHECK(plan(3,8).allocation_bytes==10&&plan(65,64).allocation_bytes==128&&plan(73,1).allocation_bytes==73);
}
void fresh_rejections(){
 stage="empty staged rejection with real storage and untouched payload";
 provider p{};owner x;empty(x);auto* base=p.acquire(128,64);unsigned char saved[128];memcpy(saved,base,128);
 rejected(x,base,{65,0,128},bind(p),code::invalid_alignment);
 rejected(x,base,{~size{0},2,0},bind(p),code::arithmetic_overflow);
 rejected(x,base,{65,64,127},bind(p),code::invalid_region);
 rejected(x,base,{65,64,129},bind(p),code::invalid_region);
 rejected(x,base,{0,64,1},bind(p),code::invalid_region);
 rejected(x,base,plan(0,64),bind(p),code::invalid_region);
 rejected(x,nullptr,plan(65,64),bind(p),code::invalid_region);
 rejected(x,base,plan(65,64),{&p,nullptr},code::invalid_region);
 empty(x);CHECK(!p.released&&!memcmp(saved,base,128));
 // All failed inputs remain caller-owned. The generic owner cannot retire them.
 release(&p,base);CHECK(p.released==1&&p.last==base);x.reset();empty(x);CHECK(p.released==1);
}
void exact_geometry(){
 stage="real unaligned originals, exact visible backing, no initialization or copy";
 constexpr size backings[]{1,3,65,73};constexpr size alignments[]{1,2,8,64,256};
 for(size b:backings)for(size a:alignments){
  provider p{};const auto geometry=plan(b,a);auto* base=p.acquire(geometry.allocation_bytes,a);
  unsigned char saved[4096];memcpy(saved,base,geometry.allocation_bytes);
  {owner x;auto adopted=x.adopt_fresh(base,geometry,bind(p));++adoptions;CHECK(adopted&&x.owns_allocation()&&x.size()==b);
   auto* visible=static_cast<unsigned char*>(x.data());const auto begin=reinterpret_cast<uintptr_t>(base),address=reinterpret_cast<uintptr_t>(visible);
   const size offset=(a-begin%a)%a;CHECK(address%a==0&&visible==base+offset&&offset<a&&offset+b<=geometry.allocation_bytes);
   CHECK(!memcmp(saved,base,geometry.allocation_bytes)&&!p.released);
   for(size i=0;i<b;++i)visible[i]=static_cast<unsigned char>(0xc1u+(i%31u));
   for(size i=0;i<geometry.allocation_bytes;++i)CHECK(base[i]==(i>=offset&&i<offset+b?static_cast<unsigned char>(0xc1u+((i-offset)%31u)):saved[i]));
   const owner& read=x;CHECK(read.data()==visible&&read.size()==b&&read.owns_allocation());
   x.reset();empty(x);CHECK(p.released==1&&p.last==base);x.reset();CHECK(p.released==1);
  }CHECK(p.acquired==p.released);
 }
}
void occupied_precedence(){
 stage="occupied policy first, old payload stable, incoming responsibility retained";
 provider p{};owner x;auto* first=p.acquire(10,8);auto geometry=plan(3,8);CHECK(x.adopt_fresh(first,geometry,bind(p)));++adoptions;
 auto* visible=static_cast<unsigned char*>(x.data());visible[0]=17;visible[1]=29;visible[2]=41;
 auto* incoming=p.acquire(128,64);unsigned char saved[128];memcpy(saved,incoming,128);
 rejected(x,incoming,{~size{0},0,0},{},code::policy_mismatch);
 rejected(x,nullptr,plan(0,1),{},code::policy_mismatch);
 rejected(x,first,geometry,bind(p),code::policy_mismatch);
 CHECK(!p.released&&visible[0]==17&&visible[1]==29&&visible[2]==41&&!memcmp(saved,incoming,128));
 release(&p,incoming);CHECK(p.released==1&&p.last==incoming&&x.data()==visible&&x.size()==3);
 x.reset();empty(x);CHECK(p.released==2&&p.last==first);
 auto* next=p.acquire(128,64);CHECK(x.adopt_fresh(next,plan(65,64),bind(p)));++adoptions;x.reset();CHECK(p.released==3&&p.last==next);
}
unsigned null_context_releases{};void* null_context_base{};
void release_without_context(void* context,void* base) noexcept {CHECK(!context&&base==null_context_base);++null_context_releases;free(base);}
void zero_and_lifetime(){
 stage="zero retains no provider; stable context outlives temporary release facade";
 provider p{};
 constexpr size zero_alignments[]{1,64};
 {owner x;for(size a:zero_alignments){CHECK(x.adopt_fresh(nullptr,plan(0,a),{}));++adoptions;empty(x);CHECK(x.adopt_fresh(nullptr,plan(0,a),bind(p)));++adoptions;empty(x);}
  x.reset();CHECK(!p.released&&!p.acquired);
  auto* original=p.acquire(128,64);
  {const auto facade=bind(p);CHECK(x.adopt_fresh(original,plan(65,64),facade));++adoptions;}
  CHECK(x.owns_allocation()&&!p.released);static_cast<unsigned char*>(x.data())[64]=0x7b;
 }CHECK(p.released==1&&p.last==p.blocks[0].base&&p.active);
 {owner x;null_context_base=malloc(10);CHECK(null_context_base);CHECK(x.adopt_fresh(null_context_base,plan(3,8),{nullptr,release_without_context}));++adoptions;CHECK(x.size()==3&&x.owns_allocation());}
 CHECK(null_context_releases==1);null_context_base=nullptr;p.active=false;
}
}
int main(){planning();fresh_rejections();exact_geometry();occupied_precedence();zero_and_lifetime();
 printf("owned aligned region public laws PASS checks=%u adoptions=%u original_base_releases=%u null_context_releases=%u\n",checks,adoptions,retirements,null_context_releases);return 0;}
