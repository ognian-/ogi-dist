#pragma once
#include <ogi/sanitizer.hpp>
#include <ogi/memory.hpp>
#include <ogi/chain.hpp>
#include <ogi/owned_object_array.hpp>
#include <ogi/storage_geometry.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
namespace { namespace u333_header {
[[noreturn]]inline void die(const char* s,int line){fprintf(stderr,"U333 header:%d %s\\n",line,s);abort();}
#define U333_HEADER_CHECK(x) do{if(!(x))die(#x,__LINE__);}while(false)
struct history {unsigned live{},dead{},order[4]{};};
struct alignas(32) cell {history* events;unsigned id;cell(history& h,unsigned n) noexcept:events{&h},id{n}{++h.live;}~cell() noexcept{U333_HEADER_CHECK(events->live);--events->live;events->order[events->dead++]=id;}cell(const cell&)=delete;cell(cell&&)=delete;};
struct provider {alignas(32) unsigned char raw[1024]{};ogi::size_t limit{},current{},request{};unsigned calls{},releases{};history* events{};};
inline void* acquire(void* context,ogi::size_t bytes) noexcept{auto& p=*static_cast<provider*>(context);++p.calls;p.request=bytes;U333_HEADER_CHECK(bytes<sizeof(p.raw)-17);const auto charge=bytes+16;if(charge>p.limit-p.current)return nullptr;p.current+=charge;return p.raw+17;}
inline void release(void* context,void* raw) noexcept{auto& p=*static_cast<provider*>(context);U333_HEADER_CHECK(raw==p.raw+17&&!p.events->live&&p.current==p.request+16);p.current=0;++p.releases;}
inline void banks(){using bank=ogi::owned_object_array<cell>;constexpr ogi::size_t expected=3*sizeof(cell)+alignof(cell)-1;const auto plan=bank::allocation_bytes(3);U333_HEADER_CHECK(plan&&*plan==expected);const auto empty=bank::allocation_bytes(0);U333_HEADER_CHECK(empty&&!*empty);const auto largest=(~ogi::size_t{0}-(alignof(cell)-1))/sizeof(cell);for(unsigned prefix=0;prefix<=3;++prefix){history h{};provider p{};p.events=&h;p.limit=expected+16;ogi::byte_callback_allocator callbacks{&p,acquire,release};{bank a;U333_HEADER_CHECK(a.try_allocate(0,callbacks)&&!p.calls);U333_HEADER_CHECK(!a.try_allocate(largest+1,callbacks)&&!p.calls);p.limit=expected+15;U333_HEADER_CHECK(!a.try_allocate(3,callbacks)&&p.calls==1&&!p.current);p.limit=expected+16;U333_HEADER_CHECK(a.try_allocate(3,callbacks)&&p.calls==2&&p.current==expected+16&&!a.size()&&a.capacity()==3);for(unsigned n=0;n<prefix;++n){auto value=a.try_emplace_back(h,n);U333_HEADER_CHECK(value&&reinterpret_cast<ogi::uintptr_t>(*value)%alignof(cell)==0);}U333_HEADER_CHECK(h.live==prefix&&a.size()==prefix);if(prefix==3)U333_HEADER_CHECK(!a.try_emplace_back(h,3));}U333_HEADER_CHECK(!p.current&&p.releases==1&&h.dead==prefix);for(unsigned n=0;n<prefix;++n)U333_HEADER_CHECK(h.order[n]==prefix-1-n);}}
inline bool exercise(){
  alignas(64) ogi::byte backing[65536]{};
  {ogi::bump_allocator<32> allocator{ogi::writable_memory<32>{backing,sizeof(backing)}};
  {ogi::chain<int,ogi::bump_allocator<32>> values{allocator};int first[]{3,5,7},second[]{11,13};values.append_range(first,3);auto* retained=values.iter_at(1).stable_ptr();values.insert_range(values.begin(),second,2);U333_HEADER_CHECK(values.size()==5&&*retained==5&&values.at(0)==11&&values.at(4)==7);ogi::address_range actual{},overlap{},empty{};U333_HEADER_CHECK(ogi::checked_storage_range(retained,1,sizeof(int),alignof(int),actual));U333_HEADER_CHECK(ogi::checked_storage_range(retained,1,1,1,overlap)&&ogi::address_ranges_overlap(actual,overlap));U333_HEADER_CHECK(ogi::checked_storage_range(nullptr,0,0,0,empty)&&!empty.begin&&!empty.end);U333_HEADER_CHECK(!ogi::checked_storage_range(retained,~ogi::uint64_t{0},sizeof(int),alignof(int),actual)&&!actual.begin&&!actual.end);
    const auto child=fork();U333_HEADER_CHECK(child>=0);if(!child){values.append_range(retained,1);_exit(0);}int status{};U333_HEADER_CHECK(waitpid(child,&status,0)==child&&WIFSIGNALED(status));
  }
  }
  // Both the chain's typed objects and its borrowed bump arena have retired.
  // Reclaim this fixture-owned external span before a later stack reuse.
  OGI_UNPOISON(backing,sizeof(backing));
  alignas(8) unsigned char probe[32]{};OGI_POISON(probe,16);
#if defined(OGI_ASAN)
  U333_HEADER_CHECK(ogi::sanitizer::range_is_poisoned(probe,16)&&!ogi::sanitizer::address_is_poisoned(probe+16));
#else
  U333_HEADER_CHECK(!ogi::sanitizer::address_is_poisoned(probe)&&!ogi::sanitizer::range_is_poisoned(probe,16));
#endif
  OGI_UNPOISON(probe,16);U333_HEADER_CHECK(!ogi::sanitizer::address_is_poisoned(probe));probe[0]=23;U333_HEADER_CHECK(probe[0]==23);banks();return true;
}
} }
