// Independent C324 original: frozen U-contract and pre-existing count laws.
// No selected intrusive_owner or migrated consumer implementation was read.
#include <ogi/intrusive_owner.hpp>
#include <ogi/intrusive_ref_count.hpp>
#include <ogi/new.hpp>
#include <ogi/type_traits.hpp>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// The controller observes allocation cost only during serial handle operations.
// Worker threads never touch the plain armed/counter fields.
static bool allocation_observer_ready{},allocation_observer_armed{};
static pthread_t allocation_controller{};
static uint64_t observed_allocations{},observed_frees{};
static void allocation_event(bool freeing) noexcept {
  if(!__atomic_load_n(&allocation_observer_ready,__ATOMIC_ACQUIRE)||
     !pthread_equal(pthread_self(),allocation_controller))return;
  if(allocation_observer_armed){if(freeing)++observed_frees;else ++observed_allocations;}
}
extern "C" void* __real_malloc(size_t);
extern "C" void* __real_calloc(size_t,size_t);
extern "C" void* __real_realloc(void*,size_t);
extern "C" void __real_free(void*);
extern "C" void* __real_aligned_alloc(size_t,size_t);
extern "C" int __real_posix_memalign(void**,size_t,size_t);
extern "C" void* __wrap_malloc(size_t n){allocation_event(false);return __real_malloc(n);}
extern "C" void* __wrap_calloc(size_t n,size_t s){allocation_event(false);return __real_calloc(n,s);}
extern "C" void* __wrap_realloc(void* p,size_t n){allocation_event(false);return __real_realloc(p,n);}
extern "C" void __wrap_free(void* p){allocation_event(true);__real_free(p);}
extern "C" void* __wrap_aligned_alloc(size_t a,size_t n){allocation_event(false);return __real_aligned_alloc(a,n);}
extern "C" int __wrap_posix_memalign(void** p,size_t a,size_t n){allocation_event(false);return __real_posix_memalign(p,a,n);}

namespace {
using word=ogi::uint64_t;
using confined=ogi::confined_ref_count_ops;
using atomic=ogi::atomic_ref_count_ops;
constexpr word maximum=~word{0},immutable_value=0x472b918ace30d65fULL;
constexpr unsigned thread_count=4,round_count=4,iterations=4096;
const char* phase="setup";
unsigned groups{},ordering_observations{};
[[noreturn]]void failure(const char* expression,int line){
  fprintf(stderr,"intrusive_owner:%d %s phase=%s\n",line,expression,phase);abort();
}
#define CHECK(x) do{if(!(x))failure(#x,__LINE__);}while(false)

// These declarations intentionally instantiate owners before the payload exists.
struct record;
template<class Ops>struct policy {
  static bool try_retain(record*) noexcept;
  static void release(record*) noexcept;
};
template<class Ops>using handle=ogi::intrusive_owner<record,policy<Ops>>;
struct incomplete_payload_holder {handle<confined> owned{};};
static_assert(sizeof(incomplete_payload_holder)==sizeof(record*));
static_assert(sizeof(handle<confined>)==sizeof(record*)&&sizeof(handle<atomic>)==sizeof(record*));
static_assert(!ogi::is_constructible_v<handle<confined>,const handle<confined>&>);
template<class T>concept copy_assignable=requires(T& target,const T& source){target=source;};
static_assert(!copy_assignable<handle<confined>>);
static_assert(noexcept(handle<confined>{}));
static_assert(noexcept(handle<confined>{static_cast<handle<confined>&&>(*static_cast<handle<confined>*>(nullptr))}));
static_assert(noexcept(static_cast<handle<confined>*>(nullptr)->clear()));
static_assert(noexcept(static_cast<handle<confined>*>(nullptr)->release()));
static_assert(noexcept(static_cast<handle<confined>*>(nullptr)->reset_adopt(nullptr)));
static_assert(noexcept(static_cast<handle<confined>*>(nullptr)->try_share_from(*static_cast<const handle<confined>*>(nullptr))));
static_assert(noexcept(*static_cast<handle<confined>*>(nullptr)=static_cast<handle<confined>&&>(*static_cast<handle<confined>*>(nullptr))));
static_assert(noexcept(static_cast<const handle<confined>*>(nullptr)->get()));
static_assert(noexcept(static_cast<const handle<confined>*>(nullptr)->operator->()));

struct provider {
  bool active{true};
  unsigned allocated{},destructed{},freed{};
  word retain_calls{},release_calls{},retain_failures{};
};
enum class gate : unsigned char {open,zero,saturated};
struct record {
  alignas(8) word references{1};
  const word value{immutable_value};
  provider* original{};
  gate acquire_gate{gate::open};
  void* observer_context{};
  void (*observe)(void*,record*,bool disposal) noexcept{};
  explicit record(provider& p) noexcept:original{&p}{}
  ~record() noexcept {
    CHECK(original&&original->active&&value==immutable_value);
    if(observe)observe(observer_context,this,true);
    __atomic_fetch_add(&original->destructed,1u,__ATOMIC_RELAXED);
  }
};
static_assert(offsetof(record,references)%alignof(word)==0);

template<class Ops>word count(record const& r) noexcept {
  if constexpr(ogi::is_same_v<Ops,atomic>)return __atomic_load_n(&r.references,__ATOMIC_RELAXED);
  else return r.references;
}
template<class Ops>bool policy<Ops>::try_retain(record* r) noexcept {
  CHECK(r&&r->original&&r->original->active&&r->value==immutable_value);
  __atomic_fetch_add(&r->original->retain_calls,word{1},__ATOMIC_RELAXED);
  // The handle source ALWAYS owns a valid live reference. A separate acquisition
  // gate exercises genuine checked0/MAX refusal without adopting an invalid
  // true-zero payload or pretending to materialize MAX physical strong handles.
  if(r->acquire_gate!=gate::open){
    word boundary=r->acquire_gate==gate::zero?word{0}:maximum;
    const word before=boundary;
    CHECK(!Ops::try_retain(boundary)&&boundary==before);
    __atomic_fetch_add(&r->original->retain_failures,word{1},__ATOMIC_RELAXED);
    return false;
  }
  return Ops::try_retain(r->references);
}
template<class Ops>void policy<Ops>::release(record* r) noexcept {
  CHECK(r&&r->original&&r->original->active&&r->value==immutable_value);
  auto* original=r->original;
  __atomic_fetch_add(&original->release_calls,word{1},__ATOMIC_RELAXED);
  if(r->observe)r->observe(r->observer_context,r,false);
  if(Ops::release_last(r->references)){
    r->~record();
    __atomic_fetch_add(&original->freed,1u,__ATOMIC_RELAXED);
    free(r);
  }
}
record* create(provider& p){
  CHECK(p.active);void* raw=malloc(sizeof(record));CHECK(raw);++p.allocated;
  return ::new(raw)record{p};
}
void balanced(provider const& p){CHECK(p.allocated==p.destructed&&p.destructed==p.freed);}
void start_cost(){CHECK(!allocation_observer_armed);observed_allocations=observed_frees=0;allocation_observer_armed=true;}
void finish_cost(word frees=0){allocation_observer_armed=false;CHECK(!observed_allocations&&observed_frees==frees);}

template<class Ops>struct observation {
  const handle<Ops>* cleared_slot{};
  const handle<Ops>* emptied_source{};
  record* acquired_before_replace{};
  word acquired_count{};
  unsigned release_calls{},disposal_calls{};
};
template<class Ops>void observe(void* context,record* r,bool disposal) noexcept {
  auto& o=*static_cast<observation<Ops>*>(context);
  CHECK(o.cleared_slot&&!o.cleared_slot->get());
  if(o.emptied_source)CHECK(!o.emptied_source->get());
  if(o.acquired_before_replace)CHECK(count<Ops>(*o.acquired_before_replace)==o.acquired_count);
  if(disposal){CHECK(count<Ops>(*r)==0);++o.disposal_calls;}
  else {CHECK(count<Ops>(*r)>0);++o.release_calls;}
  ++ordering_observations;
}
template<class Ops>void observe_releases(record& r,observation<Ops>& o){r.observer_context=&o;r.observe=observe<Ops>;}

template<class Ops>void empty_and_adopt(){
  phase=ogi::is_same_v<Ops,atomic>?"atomic empty/adopt/dereference/destructor":"confined empty/adopt/dereference/destructor";++groups;
  provider p{};handle<Ops> a{},b{};
  start_cost();CHECK(!a&&!a.get()&&a.try_share_from(b));a.clear();a.clear();a.reset_adopt(nullptr);CHECK(!a.release());
  a=static_cast<handle<Ops>&&>(b);handle<Ops> moved_empty{static_cast<handle<Ops>&&>(a)};a=static_cast<handle<Ops>&&>(a);
  CHECK(!a&&!b&&!moved_empty);finish_cost();
  CHECK(!p.retain_calls&&!p.release_calls);
  auto* one=create(p);observation<Ops> o{.cleared_slot=&a};observe_releases(*one,o);
  start_cost();a.reset_adopt(one);CHECK(a&&a.get()==one&&a.operator->()==one&& &*a==one&&a->value==immutable_value);
  CHECK(!p.retain_calls&&!p.release_calls&&count<Ops>(*one)==1);finish_cost();
  start_cost();a.reset_adopt(nullptr);CHECK(!a&&p.destructed==1&&p.freed==1&&o.release_calls==1&&o.disposal_calls==1);finish_cost(1);
  a.clear();balanced(p);
  {
    handle<Ops> local{};auto* two=create(p);o={.cleared_slot=&local};observe_releases(*two,o);local.reset_adopt(two);
  }
  CHECK(o.release_calls==1&&o.disposal_calls==1);balanced(p);p.active=false;
}

template<class Ops>void sharing_replacement_and_failures(){
  phase=ogi::is_same_v<Ops,atomic>?"atomic acquire-before-replace and failed gates":"confined acquire-before-replace and failed gates";++groups;
  provider first{},second{};handle<Ops> anchor{},destination{},empty{};
  auto* a=create(first);auto* b=create(second);anchor.reset_adopt(a);destination.reset_adopt(b);
  observation<Ops> old_destination{.cleared_slot=&destination,.acquired_before_replace=a,.acquired_count=2};
  observe_releases(*b,old_destination);
  start_cost();CHECK(destination.try_share_from(anchor));CHECK(destination.get()==a&&anchor.get()==a&&count<Ops>(*a)==2);finish_cost(1);
  CHECK(first.retain_calls==1&&!first.release_calls&&second.release_calls==1&&second.destructed==1&&second.freed==1);
  CHECK(old_destination.release_calls==1&&old_destination.disposal_calls==1);
  const auto retains=first.retain_calls,releases=first.release_calls;
  start_cost();CHECK(destination.try_share_from(anchor)&&anchor.try_share_from(anchor));finish_cost();
  CHECK(first.retain_calls==retains&&first.release_calls==releases&&count<Ops>(*a)==2);
  // Replacement is staged: failure from either documented count gate leaves
  // destination's DIFFERENT current root, source root and true counts intact.
  auto* c=create(second);handle<Ops> retained{};retained.reset_adopt(c);
  const gate refusals[]{gate::zero,gate::saturated};
  for(auto refusal:refusals){
    a->acquire_gate=refusal;const auto previous_releases=second.release_calls;
    start_cost();CHECK(!retained.try_share_from(anchor));finish_cost();
    CHECK(retained.get()==c&&anchor.get()==a&&destination.get()==a&&count<Ops>(*a)==2&&count<Ops>(*c)==1&&second.release_calls==previous_releases);
  }
  CHECK(first.retain_failures==2);a->acquire_gate=gate::open;
  observation<Ops> removed{.cleared_slot=&retained,.acquired_before_replace=a,.acquired_count=3};observe_releases(*c,removed);
  start_cost();CHECK(retained.try_share_from(anchor));finish_cost(1);
  CHECK(retained.get()==a&&count<Ops>(*a)==3&&removed.release_calls==1&&removed.disposal_calls==1);
  start_cost();CHECK(retained.try_share_from(empty));finish_cost();CHECK(!retained&&count<Ops>(*a)==2);
  destination.clear();CHECK(count<Ops>(*a)==1&&!first.freed);
  observation<Ops> final{.cleared_slot=&anchor};observe_releases(*a,final);
  anchor.clear();CHECK(final.release_calls==1&&final.disposal_calls==1);balanced(first);balanced(second);first.active=second.active=false;
}

template<class Ops>void moves_raw_transfer_and_same_pointer_adopt(){
  phase=ogi::is_same_v<Ops,atomic>?"atomic moves/raw ownership/same-pointer adoption":"confined moves/raw ownership/same-pointer adoption";++groups;
  provider p{},q{};handle<Ops> source{},destination{};
  auto* a=create(p);source.reset_adopt(a);auto* b=create(q);destination.reset_adopt(b);
  observation<Ops> old{.cleared_slot=&destination,.emptied_source=&source};observe_releases(*b,old);
  const auto retain_calls=p.retain_calls;
  start_cost();destination=static_cast<handle<Ops>&&>(source);finish_cost(1);
  CHECK(!source&&destination.get()==a&&count<Ops>(*a)==1&&p.retain_calls==retain_calls&&old.release_calls==1&&old.disposal_calls==1);
  start_cost();destination=static_cast<handle<Ops>&&>(destination);finish_cost();CHECK(destination.get()==a&&count<Ops>(*a)==1);
  CHECK(source.try_share_from(destination)&&count<Ops>(*a)==2);
  observation<Ops> alias_move{.cleared_slot=&destination,.emptied_source=&source};observe_releases(*a,alias_move);
  const auto before_alias_move=p.retain_calls;
  start_cost();destination=static_cast<handle<Ops>&&>(source);finish_cost();
  CHECK(!source&&destination.get()==a&&count<Ops>(*a)==1&&p.retain_calls==before_alias_move&&alias_move.release_calls==1&&!alias_move.disposal_calls);
  a->observe=nullptr;a->observer_context=nullptr;
  const auto before_move_construct=p.retain_calls;
  start_cost();handle<Ops> moved{static_cast<handle<Ops>&&>(destination)};finish_cost();
  CHECK(!destination&&moved.get()==a&&p.retain_calls==before_move_construct&&count<Ops>(*a)==1);
  // The raw transfer consumes no reference; the provider binding stays inside
  // the payload after every facade/handle that first supplied it has moved.
  const auto before_raw_release=p.release_calls;
  start_cost();auto* raw=moved.release();finish_cost();CHECK(raw==a&&!moved&&count<Ops>(*raw)==1&&p.release_calls==before_raw_release);
  destination.reset_adopt(raw);CHECK(destination.get()==a);
  CHECK(policy<Ops>::try_retain(a)&&count<Ops>(*a)==2);
  observation<Ops> same{.cleared_slot=&destination};observe_releases(*a,same);
  const auto before_retain=p.retain_calls;
  start_cost();destination.reset_adopt(a);finish_cost();
  CHECK(destination.get()==a&&count<Ops>(*a)==1&&same.release_calls==1&&!same.disposal_calls&&p.retain_calls==before_retain);
  // release() transfers the final owned reference. Disposal occurs exactly once
  // through its original provider, never through a moved-from or empty handle.
  start_cost();raw=destination.release();finish_cost();CHECK(raw==a&&!destination&&same.release_calls==1);
  policy<Ops>::release(raw);CHECK(same.release_calls==2&&same.disposal_calls==1);balanced(p);balanced(q);
  // Different-pointer adoption consumes an already owned incoming reference;
  // it neither retains it nor publishes it before releasing the old pointer.
  auto* old_adopt=create(q);auto* new_adopt=create(p);destination.reset_adopt(old_adopt);
  observation<Ops> adoption{.cleared_slot=&destination,.acquired_before_replace=new_adopt,.acquired_count=1};observe_releases(*old_adopt,adoption);
  const auto p_retains=p.retain_calls,q_retains=q.retain_calls;
  start_cost();destination.reset_adopt(new_adopt);finish_cost(1);
  CHECK(destination.get()==new_adopt&&count<Ops>(*new_adopt)==1&&p.retain_calls==p_retains&&q.retain_calls==q_retains&&adoption.release_calls==1&&adoption.disposal_calls==1);
  observation<Ops> empty_move{.cleared_slot=&destination,.emptied_source=&source};observe_releases(*new_adopt,empty_move);
  start_cost();destination=static_cast<handle<Ops>&&>(source);finish_cost(1);
  CHECK(!source&&!destination&&empty_move.release_calls==1&&empty_move.disposal_calls==1);
  balanced(p);balanced(q);p.active=q.active=false;
}

struct stress_context {
  handle<atomic> owned{};
  bool* start{};
  word accepted{},values{};
};
void* stress_worker(void* argument){
  auto& c=*static_cast<stress_context*>(argument);
  while(!__atomic_load_n(c.start,__ATOMIC_ACQUIRE))sched_yield();
  for(unsigned i=0;i<iterations;++i){
    handle<atomic> staged{};CHECK(staged.try_share_from(c.owned));++c.accepted;
    CHECK(staged->value==immutable_value&&c.owned->value==immutable_value);++c.values;
    handle<atomic> moved{static_cast<handle<atomic>&&>(staged)};CHECK(!staged&&moved);
    staged=static_cast<handle<atomic>&&>(moved);CHECK(!moved&&staged);staged.clear();CHECK(!staged);
  }
  c.owned.clear();CHECK(!c.owned);return nullptr;
}
void atomic_anchored_handles(){
  phase="four separately owned atomic handles, immutable published payload, main anchor until joins";++groups;
  for(unsigned round=0;round<round_count;++round){
    provider p{};handle<atomic> anchor{};auto* r=create(p);anchor.reset_adopt(r);
    bool start{};stress_context contexts[thread_count]{};pthread_t workers[thread_count]{};
    for(unsigned i=0;i<thread_count;++i){contexts[i].start=&start;CHECK(contexts[i].owned.try_share_from(anchor));}
    CHECK(count<atomic>(*r)==thread_count+1);
    for(unsigned i=0;i<thread_count;++i)CHECK(!pthread_create(&workers[i],nullptr,stress_worker,&contexts[i]));
    __atomic_store_n(&start,true,__ATOMIC_RELEASE);
    for(unsigned i=0;i<thread_count;++i)CHECK(!pthread_join(workers[i],nullptr));
    for(const auto& c:contexts)CHECK(!c.owned&&c.accepted==iterations&&c.values==iterations);
    CHECK(count<atomic>(*r)==1&&!p.destructed&&!p.freed&&anchor->value==immutable_value);
    CHECK(p.retain_calls==word(thread_count)*(iterations+1)&&p.release_calls==word(thread_count)*(iterations+1));
    observation<atomic> final{.cleared_slot=&anchor};observe_releases(*r,final);anchor.clear();
    CHECK(final.release_calls==1&&final.disposal_calls==1&&p.release_calls==p.retain_calls+1);balanced(p);p.active=false;
  }
}
void* drop_worker(void* argument){
  auto& c=*static_cast<stress_context*>(argument);
  while(!__atomic_load_n(c.start,__ATOMIC_ACQUIRE))sched_yield();
  c.owned.clear();CHECK(!c.owned);return nullptr;
}
void atomic_unique_final_disposal(){
  phase="distinct concurrent final clears cause exactly one provider destruction";++groups;
  for(unsigned round=0;round<round_count;++round){
    provider p{};bool start{};stress_context contexts[thread_count]{};pthread_t workers[thread_count]{};
    contexts[0].owned.reset_adopt(create(p));
    for(unsigned i=1;i<thread_count;++i)CHECK(contexts[i].owned.try_share_from(contexts[0].owned));
    for(unsigned i=0;i<thread_count;++i){contexts[i].start=&start;CHECK(!pthread_create(&workers[i],nullptr,drop_worker,&contexts[i]));}
    __atomic_store_n(&start,true,__ATOMIC_RELEASE);
    for(unsigned i=0;i<thread_count;++i)CHECK(!pthread_join(workers[i],nullptr));
    for(const auto& c:contexts)CHECK(!c.owned);
    CHECK(p.retain_calls==thread_count-1&&p.release_calls==thread_count&&p.destructed==1&&p.freed==1);balanced(p);p.active=false;
  }
}
}

int main(){
  allocation_controller=pthread_self();__atomic_store_n(&allocation_observer_ready,true,__ATOMIC_RELEASE);
  empty_and_adopt<confined>();empty_and_adopt<atomic>();
  sharing_replacement_and_failures<confined>();sharing_replacement_and_failures<atomic>();
  moves_raw_transfer_and_same_pointer_adopt<confined>();moves_raw_transfer_and_same_pointer_adopt<atomic>();
  atomic_anchored_handles();atomic_unique_final_disposal();
  CHECK(groups==8&&ordering_observations>=36&&!allocation_observer_armed);
  printf("intrusive_owner PASS groups=%u policies=2 one-pointer/incomplete/move/failure-order/provider laws; anchored threads=%u rounds=%u acquisitions-per-thread=%u ordering-observations=%u\n",
    groups,thread_count,round_count,iterations,ordering_observations);
}
