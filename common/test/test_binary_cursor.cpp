#include <ogi/io/binary_cursor.hpp>
#include <ogi/type_traits.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" void* __real_malloc(size_t);
extern "C" void* __real_calloc(size_t,size_t);
extern "C" void* __real_realloc(void*,size_t);
extern "C" void* __real_aligned_alloc(size_t,size_t);
extern "C" int __real_posix_memalign(void**,size_t,size_t);

namespace {
using cursor=ogi::io::binary_cursor;
using slice=ogi::io::binary_slice;
using mode=ogi::io::binary_cursor_mode;
using result=ogi::io::binary_cursor_error;
using sink=ogi::io::binary_sink;
constexpr uint64_t seed=14695981039346656037ULL,maximum=__UINT64_MAX__;
bool watch_allocations{};
uint64_t allocations{},groups{};
const char* stage="entry";
[[noreturn]] void failed(const char* text,int line){
  watch_allocations=false;
  fprintf(stderr,"binary cursor:%d %s stage=%s\n",line,text,stage);abort();
}
#define CHECK(x) do{if(!(x))failed(#x,__LINE__);}while(false)
static_assert(!ogi::is_constructible_v<cursor,const cursor&>);
static_assert(!ogi::is_constructible_v<cursor,cursor&&>);
template<class A,class B> concept assignable=requires(A a,B&& b){a=static_cast<B&&>(b);};
static_assert(!assignable<cursor&,const cursor&> && !assignable<cursor&,cursor>);
static_assert(unsigned(mode::read)==0 && unsigned(mode::write)==1 && unsigned(mode::measure)==2);
static_assert(unsigned(result::none)==0 && unsigned(result::invalid_arguments)==1 && unsigned(result::limit)==2);
static_assert(unsigned(result::truncated)==3 && unsigned(result::unavailable)==4 && unsigned(result::sink)==5);
static_assert(unsigned(result::trailer)==6 && unsigned(result::trailing)==7);
static_assert(ogi::io::binary_trailer_size==24 && ogi::io::binary_marker_size==8);

uint64_t fold(const uint8_t* p,size_t n,uint64_t h=seed){
  for(size_t i=0;i<n;++i){h^=p[i];h*=1099511628211ULL;}return h;
}
bool same(slice a,slice b){return a.data==b.data&&a.size==b.size&&a.offset==b.offset;}
struct observation {
  mode selected;result terminal;uint64_t position,offset,remaining,hash;
};
observation observe(const cursor& c){return {c.mode(),c.terminal_error(),c.position(),c.offset(),c.remaining(),c.hash()};}
void held(const cursor& c,const observation& x){
  CHECK(c.mode()==x.selected&&c.terminal_error()==x.terminal&&c.position()==x.position&&
        c.offset()==x.offset&&c.remaining()==x.remaining&&c.hash()==x.hash);
}
struct receiver {
  uint8_t bytes[256]{};size_t used{};
  uint64_t calls{},fail_call{};size_t failed_prefix{};
  static bool write(void* p,ogi::span<const uint8_t> bytes) noexcept {
    auto& r=*static_cast<receiver*>(p);++r.calls;
    const bool failure=r.fail_call==r.calls;
    const auto amount=failure?(r.failed_prefix<bytes.count?r.failed_prefix:bytes.count):bytes.count;
    CHECK(amount<=sizeof r.bytes-r.used);
    if(amount)memcpy(r.bytes+r.used,bytes.data,amount);
    r.used+=amount;return !failure;
  }
  sink target(){return {this,write};}
};
uint64_t null_context_calls{};
bool null_context(void* p,ogi::span<const uint8_t> data) noexcept {
  CHECK(!p&&data.count==0);++null_context_calls;return true;
}
constexpr uint8_t payload[]{0x34,0xf2,0x10,0x32,0x54,0x76,0x98,0xba,0xdc,0xfe,0x00,0xff,0x80};
constexpr uint8_t marker[]{'B','Y','T','E','E','N','D',0};

void reads_offsets_and_staging(){
  stage="unaligned literal reads, pure preflight and bounded borrowed skips";
  uint8_t unaligned[sizeof payload+2]{};memcpy(unaligned+1,payload,sizeof payload);
  cursor c{{unaligned+1,sizeof payload,41},sizeof payload};
  CHECK(c.mode()==mode::read&&c.position()==0&&c.offset()==41&&c.remaining()==sizeof payload&&c.hash()==seed);
  const auto before=observe(c);CHECK(c.preflight(sizeof payload)==result::none);held(c,before);
  CHECK(c.complete()==result::trailing);held(c,before);
  uint16_t a=0x1111;uint64_t b=0x2222222222222222ULL;
  CHECK(c.fixed16(a)==result::none&&a==0xf234&&c.position()==2&&c.offset()==43);
  CHECK(c.fixed64(b)==result::none&&b==0xfedcba9876543210ULL&&c.position()==10&&c.offset()==51);
  slice raw{marker,2,999};CHECK(c.raw(raw)==result::none);
  CHECK(same(raw,{unaligned+11,2,51})&&c.position()==12&&c.remaining()==1&&c.hash()==seed);
  slice skipped{marker,7,777};CHECK(c.skip(1,skipped)==result::none&&same(skipped,{unaligned+13,1,53}));
  CHECK(c.position()==13&&c.offset()==54&&!c.remaining()&&c.complete()==result::none&&c.hash()==seed);
  a=0x5555;const auto end=observe(c);CHECK(c.fixed16(a)==result::limit&&a==0x5555);held(c,end);
  slice zero{marker,0,919};CHECK(c.raw(zero)==result::none&&same(zero,{unaligned+14,0,54}));
  CHECK(c.complete()==result::none);++groups;

  cursor short_read{{payload,3,7},64};
  a=0xbeef;b=0x8877665544332211ULL;const auto short_before=observe(short_read);
  CHECK(short_read.fixed64(b)==result::truncated&&b==0x8877665544332211ULL);held(short_read,short_before);
  slice staged{marker,5,123},saved=staged;
  CHECK(short_read.raw(staged)==result::truncated&&same(staged,saved));held(short_read,short_before);
  CHECK(short_read.preflight(65)==result::limit);held(short_read,short_before);
  CHECK(short_read.fixed16(a)==result::none&&a==0xf234&&short_read.position()==2);
  staged={marker,2,909};saved=staged;const auto tail=observe(short_read);
  CHECK(short_read.skip(2,staged)==result::truncated&&same(staged,saved));held(short_read,tail);
  CHECK(short_read.skip(1,staged)==result::none&&staged.data==payload+2&&staged.offset==9);
  CHECK(short_read.complete()==result::none&&short_read.terminal_error()==result::none);++groups;

  cursor bounded{{payload,sizeof payload,0},1};
  b=91;const auto cap=observe(bounded);
  CHECK(bounded.fixed64(b)==result::limit&&b==91);held(bounded,cap);
  CHECK(bounded.preflight(maximum)==result::limit);held(bounded,cap);
  staged={marker,1,42};CHECK(bounded.raw(staged)==result::none&&staged.data==payload&&staged.offset==0);
  CHECK(bounded.remaining()==sizeof payload-1&&bounded.complete()==result::trailing&&bounded.terminal_error()==result::none);++groups;
}

void empty_and_invalid_construction(){
  stage="null empty spans, constructor failures and terminal precedence";
  cursor empty{{nullptr,0,maximum},0};slice out{marker,0,3};
  CHECK(empty.preflight(0)==result::none&&empty.raw(out)==result::none&&same(out,{nullptr,0,maximum}));
  out={marker,8,9};CHECK(empty.skip(0,out)==result::none&&same(out,{nullptr,0,maximum}));
  CHECK(empty.complete()==result::none&&empty.position()==0&&empty.offset()==maximum&&empty.hash()==seed);
  uint16_t v=77;CHECK(empty.fixed16(v)==result::limit&&v==77);
  for(unsigned which=0;which<2;++which){
    cursor bad{which?slice{payload,2,maximum}:slice{nullptr,1,0},maximum};
    CHECK(bad.terminal_error()==result::invalid_arguments);
    const auto old=observe(bad);out={marker,1,33};const auto original=out;uint64_t wide=111;
    CHECK(bad.preflight(0)==result::invalid_arguments&&bad.raw(out)==result::invalid_arguments&&same(out,original));
    CHECK(bad.fixed64(wide)==result::invalid_arguments&&wide==111);
    CHECK(bad.skip(0,out)==result::invalid_arguments&&same(out,original)&&bad.complete()==result::invalid_arguments);held(bad,old);
  }
  receiver r;
  cursor no_sink{mode::write,64};cursor wrong_read{mode::read,64,r.target()};
  cursor wrong_mode{static_cast<mode>(9),64};cursor bound_measure{mode::measure,64,r.target()};
  cursor context_measure{mode::measure,64,{&r,nullptr}};
  cursor* invalid[]{&no_sink,&wrong_read,&wrong_mode,&bound_measure,&context_measure};
  for(auto* c:invalid){CHECK(c->terminal_error()==result::invalid_arguments&&c->preflight(0)==result::invalid_arguments&&c->complete()==result::invalid_arguments);}
  CHECK(!r.calls);
  {cursor null_sink{mode::write,0,{nullptr,null_context}};out={nullptr,0,maximum};
    CHECK(null_sink.raw(out)==result::none&&null_sink.complete()==result::none&&null_context_calls==1);}
  CHECK(null_context_calls==1);++groups;
}

void writes_measure_and_partition_digest(){
  stage="literal encoding, synchronous callback count, measure and hash partition invariance";
  receiver r;
  {cursor c{mode::write,sizeof payload,r.target()};uint16_t low=0xf234;uint64_t high=0xfedcba9876543210ULL;
    CHECK(c.fixed16(low)==result::none&&low==0xf234&&c.fixed64(high)==result::none&&high==0xfedcba9876543210ULL);
    slice tail{payload+10,3,maximum};const auto held_tail=tail;
    CHECK(c.raw(tail)==result::none&&same(tail,held_tail)&&c.position()==sizeof payload&&c.remaining()==0);
    CHECK(c.hash()==fold(payload,sizeof payload)&&r.calls==3&&r.used==sizeof payload&&!memcmp(r.bytes,payload,sizeof payload));
    CHECK(c.complete()==result::none);
    const auto old=observe(c);slice absent{nullptr,1,0};CHECK(c.raw(absent)==result::limit);held(c,old);
  }
  CHECK(r.calls==3);
  receiver split,whole;
  {cursor a{mode::write,sizeof payload,split.target()},b{mode::write,sizeof payload,whole.target()};
    slice zero{nullptr,0,maximum};CHECK(a.raw(zero)==result::none&&split.calls==1&&!split.used);
    slice x{payload,5,0},y{payload+5,sizeof payload-5,0},all{payload,sizeof payload,77};
    CHECK(a.raw(x)==result::none&&a.raw(y)==result::none&&b.raw(all)==result::none);
    CHECK(a.hash()==b.hash()&&a.hash()==fold(payload,sizeof payload)&&a.position()==b.position());
    CHECK(split.calls==3&&whole.calls==1&&split.used==whole.used&&!memcmp(split.bytes,whole.bytes,whole.used));
  }
  cursor count{mode::measure,sizeof payload};uint16_t low=17;uint64_t high=91;
  CHECK(count.fixed16(low)==result::none&&count.fixed64(high)==result::none&&low==17&&high==91);
  slice absent{nullptr,3,maximum};const auto same_absent=absent;
  CHECK(count.raw(absent)==result::none&&same(absent,same_absent)&&count.position()==sizeof payload&&count.hash()==seed&&count.complete()==result::none);
  slice wrong{marker,1,7};const auto old_wrong=wrong;const auto old=observe(count);
  CHECK(count.skip(0,wrong)==result::invalid_arguments&&same(wrong,old_wrong));held(count,old);
  CHECK(count.fixed16(low)==result::limit&&low==17);held(count,old);
  if constexpr(sizeof(size_t)==8){
    cursor full{mode::measure,maximum};slice enormous{nullptr,size_t(maximum),maximum};
    CHECK(full.preflight(maximum)==result::none&&full.raw(enormous)==result::none&&full.position()==maximum&&full.offset()==maximum&&!full.remaining());
    const auto last=observe(full);CHECK(full.preflight(1)==result::limit);held(full,last);
    CHECK(full.raw(enormous)==result::limit);held(full,last);
    slice zero{nullptr,0,0};CHECK(full.raw(zero)==result::none&&full.position()==maximum&&full.hash()==seed);
  }
  ++groups;
}

void unavailable_and_partial_sink_are_distinct(){
  stage="ordinary unavailable retry versus terminal downstream prefix and attempted digest";
  receiver r;cursor c{mode::write,16,r.target()};slice missing{nullptr,2,maximum};const auto old=observe(c);
  CHECK(c.raw(missing)==result::unavailable&&same(missing,{nullptr,2,maximum}));held(c,old);CHECK(!r.calls);
  slice first{payload,2,93};CHECK(c.raw(first)==result::none&&c.position()==2&&r.calls==1&&r.used==2);
  r.fail_call=2;r.failed_prefix=1;slice second{payload+2,3,97};const auto held_second=second;
  CHECK(c.raw(second)==result::sink&&same(second,held_second)&&c.position()==2&&r.calls==2&&r.used==3);
  CHECK(c.hash()==fold(payload,5)&&c.terminal_error()==result::sink&&!memcmp(r.bytes,payload,3));
  const auto terminal=observe(c);uint16_t short_value=19;uint64_t wide=23;slice output{marker,0,44};const auto saved=output;
  CHECK(c.preflight(0)==result::sink&&c.raw(output)==result::sink&&same(output,saved));
  CHECK(c.fixed16(short_value)==result::sink&&short_value==19&&c.fixed64(wide)==result::sink&&wide==23);
  CHECK(c.skip(0,output)==result::sink&&same(output,saved)&&c.complete()==result::sink);held(c,terminal);CHECK(r.calls==2&&r.used==3);
  receiver fixed;fixed.fail_call=1;fixed.failed_prefix=1;
  {cursor x{mode::write,2,fixed.target()};uint16_t v=0xf234;CHECK(x.fixed16(v)==result::sink&&v==0xf234&&x.position()==0&&x.hash()==fold(payload,2));}
  CHECK(fixed.calls==1&&fixed.used==1&&fixed.bytes[0]==0x34);++groups;
}

void trailers_are_staged_and_schema_free(){
  stage="literal tail, contained body, no implicit checksum and failure output staging";
  ogi::io::binary_trailer tail{};const uint64_t digest=0xfedcba9876543210ULL;
  CHECK(ogi::io::make_binary_trailer(13,digest,{marker,sizeof marker},tail)==result::none);
  constexpr uint8_t expected[]{13,0,0,0,0,0,0,0,0x10,0x32,0x54,0x76,0x98,0xba,0xdc,0xfe,'B','Y','T','E','E','N','D',0};
  CHECK(!memcmp(tail.bytes,expected,sizeof expected));
  uint8_t archive[sizeof payload+24]{};memcpy(archive,payload,sizeof payload);memcpy(archive+sizeof payload,tail.bytes,24);
  ogi::io::binary_frame frame{};CHECK(ogi::io::inspect_binary_trailer({archive,sizeof archive,57},{marker,8},frame)==result::none);
  CHECK(same(frame.body,{archive,sizeof payload,57})&&frame.expected_hash==digest);
  archive[0]^=0xff;CHECK(ogi::io::inspect_binary_trailer({archive,sizeof archive,57},{marker,8},frame)==result::none);
  CHECK(frame.expected_hash==digest);archive[0]^=0xff;
  const auto unchanged=frame;
  auto check_held=[&](){CHECK(same(frame.body,unchanged.body)&&frame.expected_hash==unchanged.expected_hash);};
  archive[sizeof archive-1]^=1;
  CHECK(ogi::io::inspect_binary_trailer({archive,sizeof archive,57},{marker,8},frame)==result::trailer);check_held();archive[sizeof archive-1]^=1;
  archive[sizeof payload]^=1;
  CHECK(ogi::io::inspect_binary_trailer({archive,sizeof archive,57},{marker,8},frame)==result::trailer);check_held();archive[sizeof payload]^=1;
  CHECK(ogi::io::inspect_binary_trailer({archive,23,57},{marker,8},frame)==result::truncated);check_held();
  CHECK(ogi::io::inspect_binary_trailer({nullptr,24,0},{marker,8},frame)==result::invalid_arguments);check_held();
  CHECK(ogi::io::inspect_binary_trailer({archive,sizeof archive,maximum},{marker,8},frame)==result::invalid_arguments);check_held();
  CHECK(ogi::io::inspect_binary_trailer({archive,sizeof archive,0},{marker,7},frame)==result::invalid_arguments);check_held();
  CHECK(ogi::io::inspect_binary_trailer({archive,sizeof archive,0},{nullptr,8},frame)==result::invalid_arguments);check_held();
  const auto held_tail=tail;
  CHECK(ogi::io::make_binary_trailer(0,0,{marker,7},tail)==result::invalid_arguments&&!memcmp(tail.bytes,held_tail.bytes,24));
  CHECK(ogi::io::make_binary_trailer(0,0,{nullptr,8},tail)==result::invalid_arguments&&!memcmp(tail.bytes,held_tail.bytes,24));
  CHECK(ogi::io::make_binary_trailer(0,seed,{marker,8},tail)==result::none);
  CHECK(ogi::io::inspect_binary_trailer({tail.bytes,24,81},{marker,8},frame)==result::none);
  CHECK(same(frame.body,{tail.bytes,0,81})&&frame.expected_hash==seed);
  CHECK(ogi::io::make_binary_trailer(maximum,maximum,{marker,8},tail)==result::none);
  for(unsigned i=0;i<16;++i)CHECK(tail.bytes[i]==255);
  CHECK(!memcmp(tail.bytes+16,marker,8));++groups;
}
}

extern "C" void* __wrap_malloc(size_t n){if(watch_allocations)++allocations;return __real_malloc(n);}
extern "C" void* __wrap_calloc(size_t n,size_t s){if(watch_allocations)++allocations;return __real_calloc(n,s);}
extern "C" void* __wrap_realloc(void* p,size_t n){if(watch_allocations)++allocations;return __real_realloc(p,n);}
extern "C" void* __wrap_aligned_alloc(size_t a,size_t n){if(watch_allocations)++allocations;return __real_aligned_alloc(a,n);}
extern "C" int __wrap_posix_memalign(void** p,size_t a,size_t n){if(watch_allocations)++allocations;return __real_posix_memalign(p,a,n);}

int main(){
  watch_allocations=true;
  reads_offsets_and_staging();empty_and_invalid_construction();writes_measure_and_partition_digest();
  unavailable_and_partial_sink_are_distinct();trailers_are_staged_and_schema_free();
  watch_allocations=false;CHECK(groups==7&&!allocations);
  printf("PASS binary_cursor groups=%llu allocation_calls=%llu\n",(unsigned long long)groups,(unsigned long long)allocations);
}
