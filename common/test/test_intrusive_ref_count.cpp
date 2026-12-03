// Independent C322 generic original: frozen declarations and closed public
// atomic/exchange interfaces only. No selected producer header body was read.
#include <ogi/intrusive_ref_count.hpp>
#include <ogi/utility.hpp>
#include <ogi/new.hpp>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// Allocation observations are restricted to serial primitive-only calls.
// The immutable controller identity is published once; other threads return
// before touching any plain observation state. No executable TLS is introduced.
static bool cost_ready{},cost_armed{};
static pthread_t cost_owner{};
static uint64_t cost_calls{};
static void allocation_call() noexcept {
 if(!ogi::atomic_load(&cost_ready,ogi::memory_order::acquire)||!pthread_equal(pthread_self(),cost_owner))return;
 if(cost_armed)++cost_calls;
}
extern "C" void* __real_malloc(size_t);
extern "C" void* __real_calloc(size_t,size_t);
extern "C" void* __real_realloc(void*,size_t);
extern "C" void __real_free(void*);
extern "C" void* __real_aligned_alloc(size_t,size_t);
extern "C" int __real_posix_memalign(void**,size_t,size_t);
extern "C" void* __wrap_malloc(size_t n){allocation_call();return __real_malloc(n);}
extern "C" void* __wrap_calloc(size_t n,size_t s){allocation_call();return __real_calloc(n,s);}
extern "C" void* __wrap_realloc(void* p,size_t n){allocation_call();return __real_realloc(p,n);}
extern "C" void __wrap_free(void* p){allocation_call();__real_free(p);}
extern "C" void* __wrap_aligned_alloc(size_t a,size_t n){allocation_call();return __real_aligned_alloc(a,n);}
extern "C" int __wrap_posix_memalign(void** p,size_t a,size_t n){allocation_call();return __real_posix_memalign(p,a,n);}

namespace {
using word=ogi::uint64_t;
using confined=ogi::confined_ref_count_ops;
using atomic=ogi::atomic_ref_count_ops;
constexpr word maximum=~word{0},payload=0x6a32e417d08bc955ULL;
constexpr unsigned threads=4,rounds=8,iterations=4096;
const char* stage="setup";
[[noreturn]]void fail(const char* text,int line){fprintf(stderr,"intrusive_ref_count:%d %s stage=%s\n",line,text,stage);abort();}
#define CHECK(x) do{if(!(x))fail(#x,__LINE__);}while(false)
using operation=bool(*)(word&) noexcept;
static_assert(ogi::is_same_v<decltype(&confined::try_retain),operation> && ogi::is_same_v<decltype(&confined::release_last),operation>);
static_assert(ogi::is_same_v<decltype(&atomic::try_retain),operation> && ogi::is_same_v<decltype(&atomic::release_last),operation>);
static_assert(ogi::is_empty_v<confined> && ogi::is_empty_v<atomic>);
static_assert(ogi::atomic_always_lock_free(sizeof(word),static_cast<const volatile void*>(nullptr)));
struct guarded_word{word before{0x356b61ae40c2d719ULL};word count{};word after{0xc47a208df3169e55ULL};};
static_assert(offsetof(guarded_word,count)%alignof(word)==0);
void canaries(const guarded_word& w){CHECK(w.before==0x356b61ae40c2d719ULL&&w.after==0xc47a208df3169e55ULL);}
template<class Ops>word read(const word& w){if constexpr(ogi::is_same_v<Ops,atomic>)return ogi::atomic_load(&w,ogi::memory_order::relaxed);else return w;}
void start_cost(){CHECK(!cost_armed);cost_calls=0;cost_armed=true;}
void finish_cost(){cost_armed=false;CHECK(!cost_calls);}

template<class Ops>void word_boundaries(){
 stage=ogi::is_same_v<Ops,atomic>?"atomic live standalone boundary words":"confined live standalone boundary words";
 guarded_word zero{},full{};full.count=maximum;
 CHECK(reinterpret_cast<uintptr_t>(&zero.count)%alignof(word)==0);
 CHECK(ogi::atomic_is_lock_free(sizeof(word),&zero.count));
 start_cost();
 CHECK(!Ops::try_retain(zero.count)&&read<Ops>(zero.count)==0);canaries(zero);
 CHECK(!Ops::try_retain(full.count)&&read<Ops>(full.count)==maximum);canaries(full);
 // Only the new successful reference is consumed at this artificial boundary.
 // No production-private owner count is seeded and no enormous baseline of
 // references is released or treated as a materialized consumer population.
 guarded_word high{};high.count=maximum-1;
 CHECK(Ops::try_retain(high.count)&&read<Ops>(high.count)==maximum);
 CHECK(!Ops::try_retain(high.count)&&read<Ops>(high.count)==maximum);
 CHECK(!Ops::release_last(high.count)&&read<Ops>(high.count)==maximum-1);canaries(high);
 // A real initial strong reference, followed by two separately acquired refs.
 guarded_word ordinary{};ordinary.count=1;
 CHECK(Ops::try_retain(ordinary.count)&&read<Ops>(ordinary.count)==2);
 CHECK(Ops::try_retain(ordinary.count)&&read<Ops>(ordinary.count)==3);
 CHECK(!Ops::release_last(ordinary.count)&&read<Ops>(ordinary.count)==2);
 CHECK(!Ops::release_last(ordinary.count)&&read<Ops>(ordinary.count)==1);
 CHECK(Ops::release_last(ordinary.count)&&read<Ops>(ordinary.count)==0);
 CHECK(!Ops::try_retain(ordinary.count)&&read<Ops>(ordinary.count)==0);canaries(ordinary);
 finish_cost();
 // In particular release_last is NEVER called on zero, nor is a reference
 // consumed twice. Terminal words remain real live objects until this returns.
}

struct owner;
struct observations{owner** final_slot{};unsigned destructed{},released{};bool active{true};void* original{};};
struct owner{
 word references{1};const word value{payload};observations* events{};
 explicit owner(observations& e):events{&e}{}
 ~owner() noexcept{CHECK(events->active&&events->final_slot&&!*events->final_slot&&value==payload);++events->destructed;}
};
owner* create(observations& e){void* p=malloc(sizeof(owner));CHECK(p);e.original=p;return ::new(p)owner{e};}
void destroy(owner* p){auto& e=*p->events;CHECK(e.active&&e.original==p&&e.destructed==e.released);p->~owner();++e.released;free(p);}
// A deliberately small concrete consumer. It supplies its own storage and
// destruction; the count operations neither publish this slot nor own a hook.
template<class Ops>struct handle{
 owner* pointer{};
 handle()=default;handle(const handle&)=delete;handle& operator=(const handle&)=delete;
 handle(handle&&)=delete;handle& operator=(handle&&)=delete;
 ~handle(){clear();}
 void take_initial(owner* p){CHECK(!pointer&&p&&read<Ops>(p->references)==1);pointer=p;}
 void clear(){auto* old=ogi::exchange(pointer,static_cast<owner*>(nullptr));if(old&&Ops::release_last(old->references))destroy(old);}
 bool assign(const handle& source,bool fail_staging=false){
  if(pointer==source.pointer)return true;
  auto* fresh=source.pointer;CHECK(fresh); // source already protects its owner
  if(!Ops::try_retain(fresh->references))return false;
  if(fail_staging){CHECK(!Ops::release_last(fresh->references));return false;}
  clear();pointer=fresh;return true;
 }
};
template<class Ops>void consumer_lifetime(){
 stage=ogi::is_same_v<Ops,atomic>?"atomic count concrete serial consumer lifetime":"confined count concrete consumer lifetime";
 observations a{},b{},automatic{};handle<Ops> first{},second{},selected{};
 first.take_initial(create(a));second.take_initial(create(b));a.final_slot=&first.pointer;b.final_slot=&selected.pointer;
 auto* one=first.pointer;auto* two=second.pointer;
 CHECK(selected.assign(first)&&selected.pointer==one&&read<Ops>(one->references)==2);
 CHECK(!selected.assign(second,true)&&selected.pointer==one&&read<Ops>(one->references)==2&&read<Ops>(two->references)==1);
 CHECK(!a.destructed&&!a.released&&!b.destructed&&!b.released);
 CHECK(selected.assign(second)&&selected.pointer==two&&read<Ops>(one->references)==1&&read<Ops>(two->references)==2);
 first.clear();CHECK(!first.pointer&&a.destructed==1&&a.released==1);first.clear();CHECK(a.released==1);
 second.clear();CHECK(!second.pointer&&!b.released&&read<Ops>(selected.pointer->references)==1);
 selected.clear();CHECK(!selected.pointer&&b.destructed==1&&b.released==1);selected.clear();CHECK(b.released==1);
 {handle<Ops> local{};local.take_initial(create(automatic));automatic.final_slot=&local.pointer;CHECK(local.pointer->value==payload);}
 CHECK(automatic.destructed==1&&automatic.released==1);
 a.active=b.active=automatic.active=false;
}

struct stress_context{handle<atomic> owned{};bool* start{};word retains{},releases{},values{};};
void* stress_worker(void* argument){auto& c=*static_cast<stress_context*>(argument);
 while(!ogi::atomic_load(c.start,ogi::memory_order::acquire))sched_yield();
 for(unsigned i=0;i<iterations;++i){auto* p=c.owned.pointer;CHECK(p&&atomic::try_retain(p->references));++c.retains;
  CHECK(p->value==payload);++c.values;CHECK(!atomic::release_last(p->references));++c.releases;}
 // Each worker owns a DIFFERENT slot. The main anchor remains alive through
 // every join, so no worker is entitled to destroy the immutable payload.
 c.owned.clear();CHECK(!c.owned.pointer);return nullptr;
}
void anchored_atomic_threads(){
 stage="four distinct atomic handles protected by main strong anchor";
 for(unsigned round=0;round<rounds;++round){observations e{};handle<atomic> anchor{};anchor.take_initial(create(e));e.final_slot=&anchor.pointer;
  bool start{};stress_context contexts[threads]{};pthread_t native[threads]{};
  for(unsigned i=0;i<threads;++i){contexts[i].start=&start;CHECK(contexts[i].owned.assign(anchor));}
  CHECK(read<atomic>(anchor.pointer->references)==threads+1);
  // Immutable payload publication is pthread_create, not relaxed retention.
  for(unsigned i=0;i<threads;++i)CHECK(pthread_create(&native[i],nullptr,stress_worker,&contexts[i])==0);
  ogi::atomic_store(&start,true,ogi::memory_order::release);
  for(unsigned i=0;i<threads;++i)CHECK(pthread_join(native[i],nullptr)==0);
  for(const auto& c:contexts)CHECK(!c.owned.pointer&&c.retains==iterations&&c.releases==iterations&&c.values==iterations);
  CHECK(read<atomic>(anchor.pointer->references)==1&&!e.destructed&&!e.released&&anchor.pointer->value==payload);
  anchor.clear();CHECK(!anchor.pointer&&e.destructed==1&&e.released==1);e.active=false;
 }
}
struct release_context{word* reference{};bool* start{};bool last{};};
void* release_worker(void* argument){auto& c=*static_cast<release_context*>(argument);
 while(!ogi::atomic_load(c.start,ogi::memory_order::acquire))sched_yield();
 auto* counted=ogi::exchange(c.reference,static_cast<word*>(nullptr));CHECK(counted);c.last=atomic::release_last(*counted);return nullptr;
}
void unique_last_atomic_threads(){
 stage="four valid references, one concurrent final transition";
 for(unsigned round=0;round<rounds;++round){word count{1};for(unsigned i=1;i<threads;++i)CHECK(atomic::try_retain(count));CHECK(read<atomic>(count)==threads);
  bool start{};release_context contexts[threads]{};pthread_t native[threads]{};
  // Transfer the initial reference and the three successfully acquired refs.
  // Count STORAGE remains live until all joins, even after the terminal0.
  for(unsigned i=0;i<threads;++i){contexts[i]={&count,&start,false};CHECK(pthread_create(&native[i],nullptr,release_worker,&contexts[i])==0);}
  ogi::atomic_store(&start,true,ogi::memory_order::release);for(unsigned i=0;i<threads;++i)CHECK(pthread_join(native[i],nullptr)==0);
  unsigned last{};for(const auto& c:contexts){CHECK(!c.reference);last+=unsigned(c.last);}
  CHECK(last==1&&read<atomic>(count)==0&&!atomic::try_retain(count));
 }
}
}
int main(){cost_owner=pthread_self();ogi::atomic_store(&cost_ready,true,ogi::memory_order::release);
 word_boundaries<confined>();word_boundaries<atomic>();consumer_lifetime<confined>();consumer_lifetime<atomic>();anchored_atomic_threads();unique_last_atomic_threads();
 printf("intrusive strong counts PASS policies=2 threads=%u rounds=%u paired-retains-per-thread=%u word-bytes=%zu word-align=%zu count-offset=%zu consumer-bytes=%zu\n",threads,rounds,iterations,sizeof(word),alignof(word),offsetof(guarded_word,count),sizeof(owner));return 0;}
