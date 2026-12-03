// Independent public-contract original; no selected template/consumer body read.
#include <ogi/owned_object_array.hpp>
#include <ogi/byte_callback_allocator.hpp>
#include <ogi/resource.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
using size=ogi::size_t;
using error=ogi::resource_errc;
using allocator=ogi::byte_callback_allocator;
const char* stage="setup";
[[noreturn]]void failure(const char* expression,int line){fprintf(stderr,"owned_object_array:%d %s stage=%s\n",line,expression,stage);abort();}
#define CHECK(x) do{if(!(x))failure(#x,__LINE__);}while(false)
struct log {
  unsigned born{},dead{},live{};int ended[64]{};const void* addresses[64]{};
};
struct alignas(64) cell {
  log* history;int id;int value;
  cell(log& l,int identity,int number) noexcept:history{&l},id{identity},value{number}{++l.born;++l.live;}
  ~cell() noexcept {CHECK(history->dead<64&&history->live);history->ended[history->dead]=id;history->addresses[history->dead++]=this;--history->live;}
  cell(const cell&)=delete;cell(cell&&)=delete;
  cell& operator=(const cell&)=delete;cell& operator=(cell&&)=delete;
};
using array=ogi::owned_object_array<cell>;
static_assert(!ogi::is_constructible_v<cell,const cell&> && !ogi::is_constructible_v<cell,cell&&>);
static_assert(!ogi::is_constructible_v<array,const array&> && ogi::is_constructible_v<array,array&&>);
static_assert(noexcept(array{})&&noexcept(((array*)nullptr)->try_allocate(0,{}))&&
  noexcept(((array*)nullptr)->try_emplace_back(*((log*)nullptr),0,0))&&
  noexcept(((array*)nullptr)->try_reconstruct_at(0,*((log*)nullptr),0,0))&&
  noexcept(((array*)nullptr)->clear())&&noexcept(((array*)nullptr)->reset()));

struct provider {
  struct block{void* allocation{};void* raw{};size bytes{};bool live{};unsigned dead_at_release{};} blocks[16]{};
  log* history{};bool active{true},fail_next{};
  size limit{~size{0}},current{},peak{},last_live_before{},requests[32]{};
  unsigned attempts{},allocations{},releases{};void* last_released{};
};
void* allocate(void* context,size bytes) noexcept {
  auto& p=*static_cast<provider*>(context);CHECK(p.active&&bytes&&p.attempts<32);
  p.requests[p.attempts++]=bytes;p.last_live_before=p.current;
  if(p.fail_next){p.fail_next=false;return nullptr;}
  CHECK(p.current<=p.limit);
  if(bytes>p.limit-p.current)return nullptr;
  CHECK(bytes<=4096&&p.allocations<16);
  void* allocation=malloc(bytes+2);CHECK(allocation);
  // Deliberately byte-aligned RAW storage, with exactly the advertised bytes
  // available. The owner must use its declared padding for cell alignment.
  const auto address=reinterpret_cast<uintptr_t>(allocation);
  const size shift=(address+1)%alignof(cell)?1:2;
  auto* raw=static_cast<unsigned char*>(allocation)+shift;
  CHECK(reinterpret_cast<uintptr_t>(raw)%alignof(cell));
  p.blocks[p.allocations++]={allocation,raw,bytes,true,0};p.current+=bytes;
  if(p.current>p.peak)p.peak=p.current;
  return raw;
}
void release(void* context,void* raw) noexcept {
  auto& p=*static_cast<provider*>(context);CHECK(p.active&&raw);
  unsigned at{};while(at<p.allocations&&(!p.blocks[at].live||p.blocks[at].raw!=raw))++at;
  CHECK(at<p.allocations&&p.current>=p.blocks[at].bytes);
  auto& b=p.blocks[at];b.live=false;b.dead_at_release=p.history->dead;p.current-=b.bytes;
  ++p.releases;p.last_released=raw;free(b.allocation);
}
allocator bind(provider& p){return {&p,allocate,release};}
size plan(size capacity){const auto p=array::allocation_bytes(capacity);CHECK(p);return p.value();}
void balanced(const provider& p){CHECK(!p.current&&p.allocations==p.releases);}
void empty(const array& a){CHECK(!a.data()&&!a.size()&&!a.capacity());}
void alive(const array& a,cell* pointer,size count,size capacity,int first,int second){
  CHECK(a.data()==pointer&&a.size()==count&&a.capacity()==capacity&&a[0].value==first&&a[1].value==second);
}

void plans_and_invalid_providers(){
  stage="public exact geometry, overflow before provider validation, empty/full guards";
  CHECK(plan(0)==0&&plan(1)==sizeof(cell)+alignof(cell)-1&&plan(3)==3*sizeof(cell)+alignof(cell)-1);
  const size largest=(~size{0}-(alignof(cell)-1))/sizeof(cell);
  CHECK(plan(largest)==largest*sizeof(cell)+alignof(cell)-1);
  const auto overflow=array::allocation_bytes(largest+1);CHECK(!overflow&&overflow.error()==error::arithmetic_overflow);
  log events{};provider p{.history=&events};array a;empty(a);
  auto add=a.try_emplace_back(events,1,1);CHECK(!add&&add.error()==error::insufficient_slots&&!events.born);
  auto rebuild=a.try_reconstruct_at(0,events,1,1);CHECK(!rebuild&&rebuild.error()==error::insufficient_slots&&!events.born);
  allocator invalid[]{allocator{},allocator{&p,allocate,nullptr},allocator{&p,nullptr,release}};
  for(auto bad:invalid){
    auto too_large=a.try_allocate(largest+1,bad);CHECK(!too_large&&too_large.error()==error::arithmetic_overflow);empty(a);
    auto denied=a.try_allocate(1,bad);CHECK(!denied&&denied.error()==error::invalid_region);empty(a);
    CHECK(a.try_allocate(0,bad));empty(a);
  }
  a.clear();a.reset();CHECK(!p.attempts&&!p.releases&&!events.born&&!events.dead);
}

void stable_prefix_and_reverse_cleanup(){
  stage="immovable aligned prefix, full capacity, clear/reuse and RAW release";
  log events{};provider p{.history=&events};array a;CHECK(a.try_allocate(4,bind(p)));
  CHECK(p.attempts==1&&p.requests[0]==plan(4)&&a.capacity()==4&&!a.size());
  cell* first{};
  for(int i=1;i<=4;++i){auto result=a.try_emplace_back(events,i,i*10);CHECK(result);
    if(i==1)first=result.value();
    CHECK(result.value()==&a[size(i-1)]&&a.data()==first&&reinterpret_cast<uintptr_t>(result.value())%alignof(cell)==0);
    CHECK(reinterpret_cast<uintptr_t>(result.value())==reinterpret_cast<uintptr_t>(first)+size(i-1)*sizeof(cell));
  }
  const array& view=a;CHECK(view.data()==first&&&view[2]==&a[2]&&view[2].value==30);
  auto full=a.try_emplace_back(events,5,50);CHECK(!full&&full.error()==error::insufficient_slots);
  CHECK(a.size()==4&&events.born==4&&!events.dead&&events.live==4&&p.attempts==1);
  a.clear();CHECK(!a.size()&&a.capacity()==4&&a.data()==first&&!p.releases&&events.dead==4&&!events.live);
  for(unsigned i=0;i<4;++i)CHECK(events.ended[i]==int(4-i));
  a.clear();CHECK(events.dead==4);
  CHECK(a.try_emplace_back(events,6,60).value()==first);a.reset();empty(a);
  CHECK(events.dead==5&&events.ended[4]==6&&p.releases==1&&p.last_released==p.blocks[0].raw&&p.blocks[0].dead_at_release==5);
  a.reset();balanced(p);
  // Capacity is not a constructed-prefix count.
  array partial;CHECK(partial.try_allocate(4,bind(p)));
  CHECK(partial.try_emplace_back(events,7,70)&&partial.try_emplace_back(events,8,80));
  partial.reset();CHECK(events.dead==7&&events.ended[5]==8&&events.ended[6]==7&&events.born==7);balanced(p);
}

struct wrapped_provider{unsigned allocations{},releases{};void* raw{};size bytes{};};
void* wrapped_allocate(void* context,size bytes) noexcept {
  auto& p=*static_cast<wrapped_provider*>(context);++p.allocations;p.bytes=bytes;
  p.raw=reinterpret_cast<void*>(~uintptr_t{0}-3);return p.raw;
}
void wrapped_release(void* context,void* raw) noexcept {
  auto& p=*static_cast<wrapped_provider*>(context);CHECK(raw==p.raw);++p.releases;
}
void staged_replacement_and_charged_overlap(){
  stage="failed replacements hold all old lifetimes; accepted overlap is charged";
  static_assert(sizeof(uintptr_t)==sizeof(size));
  log events{};provider p{.history=&events};array a;CHECK(a.try_allocate(3,bind(p)));
  CHECK(a.try_emplace_back(events,10,100)&&a.try_emplace_back(events,20,200));
  auto* first=a.data();const size held=plan(3),next=plan(4);CHECK(p.current==held);
  p.fail_next=true;auto denied=a.try_allocate(4,bind(p));CHECK(!denied&&denied.error()==error::capacity_exhausted);
  alive(a,first,2,3,100,200);CHECK(!events.dead&&!p.releases&&p.current==held);
  auto invalid=a.try_allocate(4,{});CHECK(!invalid&&invalid.error()==error::invalid_region);alive(a,first,2,3,100,200);
  const size largest=(~size{0}-(alignof(cell)-1))/sizeof(cell);
  const auto attempts=p.attempts;auto overflow=a.try_allocate(largest+1,{});
  CHECK(!overflow&&overflow.error()==error::arithmetic_overflow&&p.attempts==attempts);alive(a,first,2,3,100,200);
  // Terminal numeric rejection only: this address is never mapped or accessed.
  wrapped_provider bad{};auto range=a.try_allocate(1,{&bad,wrapped_allocate,wrapped_release});
  CHECK(!range&&range.error()==error::arithmetic_overflow&&bad.allocations==1&&bad.releases==1&&bad.bytes==plan(1));
  alive(a,first,2,3,100,200);CHECK(!events.dead&&!p.releases);
  p.limit=held+next-1;auto limited=a.try_allocate(4,bind(p));
  CHECK(!limited&&limited.error()==error::capacity_exhausted&&p.current==held&&p.last_live_before==held);
  alive(a,first,2,3,100,200);CHECK(!events.dead&&!p.releases);
  const auto old_address=reinterpret_cast<uintptr_t>(first);p.limit=held+next;
  CHECK(a.try_allocate(4,bind(p)));
  CHECK(a.size()==0&&a.capacity()==4&&reinterpret_cast<uintptr_t>(a.data())!=old_address);
  CHECK(p.last_live_before==held&&p.peak==held+next&&p.current==next&&p.releases==1&&
    p.blocks[0].dead_at_release==2&&events.dead==2&&events.ended[0]==20&&events.ended[1]==10);
  CHECK(a.try_emplace_back(events,30,300));a.reset();balanced(p);CHECK(!events.live&&events.born==events.dead);
}

void reconstruction_is_in_place(){
  stage="checked index, same placement address, consumer-forward and final-reverse order";
  log events{};provider p{.history=&events};array a;CHECK(a.try_allocate(3,bind(p)));
  uintptr_t locations[3]{};
  for(int i=0;i<3;++i){auto r=a.try_emplace_back(events,i+1,(i+1)*10);CHECK(r);locations[i]=reinterpret_cast<uintptr_t>(r.value());}
  const auto attempts=p.attempts;const auto charge=p.current;
  const size invalid_indices[]{3,~size{0}};
  for(size i:invalid_indices){auto r=a.try_reconstruct_at(i,events,9,90);CHECK(!r&&r.error()==error::insufficient_slots);}
  CHECK(!events.dead&&events.born==3);
  auto replacement=a.try_reconstruct_at(1,events,9,90);CHECK(replacement&&reinterpret_cast<uintptr_t>(replacement.value())==locations[1]);
  CHECK(events.dead==1&&events.ended[0]==2&&reinterpret_cast<uintptr_t>(events.addresses[0])==locations[1]&&a[1].value==90);
  for(size i=0;i<3;++i){auto r=a.try_reconstruct_at(i,events,int(i)+11,int(i)+110);
    CHECK(r&&reinterpret_cast<uintptr_t>(r.value())==locations[i]&&reinterpret_cast<uintptr_t>(&a[i])==locations[i]);}
  CHECK(a.size()==3&&a.capacity()==3&&p.attempts==attempts&&p.current==charge&&!p.releases);
  CHECK(events.dead==4&&events.ended[1]==1&&events.ended[2]==9&&events.ended[3]==3);
  a.reset();CHECK(events.dead==7&&events.ended[4]==13&&events.ended[5]==12&&events.ended[6]==11&&
    !events.live&&events.born==7);balanced(p);
}

void shallow_moves_and_context_lifetime(){
  stage="facade-value lifetime, shallow moves, destination retirement, self move and reuse";
  log events{};provider p{.history=&events},q{.history=&events};array destination;
  CHECK(destination.try_allocate(1,bind(q))&&destination.try_emplace_back(events,90,900));
  cell* first{};
  {
    array source;
    {auto local_facade=bind(p);CHECK(source.try_allocate(2,local_facade));local_facade=allocator{};}
    CHECK(source.try_emplace_back(events,1,10)&&source.try_emplace_back(events,2,20));first=source.data();
    const auto born=events.born,dead=events.dead;array transferred{static_cast<array&&>(source)};
    empty(source);alive(transferred,first,2,2,10,20);CHECK(events.born==born&&events.dead==dead&&p.attempts==1);
    CHECK(source.try_allocate(1,bind(q))&&source.try_emplace_back(events,3,30));source.reset();empty(source);
    destination=static_cast<array&&>(transferred);empty(transferred);alive(destination,first,2,2,10,20);
    CHECK(events.dead==2&&events.ended[0]==3&&events.ended[1]==90&&q.releases==2&&!p.releases);
  }
  alive(destination,first,2,2,10,20);const auto born=events.born,dead=events.dead,requests=p.attempts;
  destination=static_cast<array&&>(destination);alive(destination,first,2,2,10,20);
  CHECK(events.born==born&&events.dead==dead&&p.attempts==requests);
  destination.reset();CHECK(events.dead==4&&events.ended[2]==2&&events.ended[3]==1&&events.born==4&&!events.live);
  balanced(p);balanced(q);p.active=q.active=false; // Empty destructors invoke no callback.
}

provider* null_context_provider{};
void* null_allocate(void* context,size bytes) noexcept {CHECK(!context&&null_context_provider);return allocate(null_context_provider,bytes);}
void null_release(void* context,void* raw) noexcept {CHECK(!context&&null_context_provider);release(null_context_provider,raw);}
void zero_replacement_and_null_context(){
  stage="zero replacement releases through original provider; callback context may be null";
  log events{};provider p{.history=&events},unused{.history=&events};array a;
  CHECK(a.try_allocate(2,bind(p))&&a.try_emplace_back(events,1,10)&&a.try_emplace_back(events,2,20));
  CHECK(a.try_allocate(0,{&unused,allocate,nullptr}));empty(a);
  CHECK(events.dead==2&&events.ended[0]==2&&events.ended[1]==1&&!unused.attempts&&!unused.releases);balanced(p);
  null_context_provider=&p;CHECK(a.try_allocate(1,{nullptr,null_allocate,null_release}));
  CHECK(a.try_emplace_back(events,3,30));a.reset();null_context_provider=nullptr;
  CHECK(events.dead==3&&events.ended[2]==3&&!events.live);balanced(p);balanced(unused);
}
}

int main(){
  plans_and_invalid_providers();stable_prefix_and_reverse_cleanup();staged_replacement_and_charged_overlap();
  reconstruction_is_in_place();shallow_moves_and_context_lifetime();zero_replacement_and_null_context();
  puts("PASS: immovable owned arrays, exact padded requests, staged replacement, in-place reconstruction, reverse cleanup and shallow moves");
}
