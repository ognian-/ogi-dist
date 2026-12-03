#include <ogi/io/protobuf_reader.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Independent literal oracle. Only the declaration packet was read; neither
// the old wire parser nor the selected compiled reader was inspected.
namespace {
using namespace ogi::io::protobuf;
using ogi::uint8_t;
using ogi::uint32_t;
using ogi::uint64_t;
bool watch_heap{};
unsigned heap_calls{}, groups{};
#define CHECK(x) do { if (!(x)) { watch_heap=false; fprintf(stderr,"protobuf_reader:%d %s\n",__LINE__,#x); abort(); } } while (false)
bool is(field a, uint32_t number, uint8_t type, ogi::size_t offset) {
  return a.number==number && a.type==type && a.offset==offset;
}
void failed(const reader& r, fault f, ogi::size_t at, ogi::size_t cursor, ogi::size_t left) {
  CHECK(!r.good() && !r.done() && r.problem()==f && r.error_offset()==at);
  CHECK(r.offset()==cursor && r.remaining()==left);
}
void empty_and_copies() {
  reader empty{slice{}}; field item{71,5,91};
  CHECK(empty.good() && empty.done() && empty.offset()==0 && empty.remaining()==0);
  CHECK(empty.problem()==fault::none && empty.error_offset()==0);
  CHECK(!empty.next(item) && is(item,71,5,91) && empty.good());
  const uint8_t bytes[]{1,2}; reader a{bytes,sizeof bytes,41}; reader b=a;
  uint64_t x=99,y=88;
  CHECK(a.varint(x) && x==1 && a.offset()==42 && b.offset()==41);
  CHECK(b.varint(y) && y==1 && b.varint(y) && y==2 && b.done());
  CHECK(a.remaining()==1 && !a.done() && a.varint(x) && x==2 && a.done());
  CHECK(!a.next(item) && is(item,71,5,91));
  reader odd{bytes,sizeof bytes,20};
  CHECK(!odd.reject(fault::none,777) && odd.good() && !odd.done());
  CHECK(odd.problem()==fault::none && odd.error_offset()==777 && odd.offset()==20);
  CHECK(odd.varint(x) && x==1 && odd.error_offset()==777);
  CHECK(!odd.reject(fault::truncated,901));
  CHECK(!odd.reject(fault::invalid_tag,902));
  failed(odd,fault::truncated,901,21,1);
  CHECK(odd.expect({2,5,100},5)); // Same type is true even after an earlier fault.
  CHECK(!odd.expect({2,1,333},5));
  failed(odd,fault::truncated,901,21,1); ++groups;
}
void varints() {
  const uint8_t data[]{0,0x7f,0x80,1,0xac,2,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,1};
  reader r{data,sizeof data,100}; uint64_t out=999;
  CHECK(r.varint(out) && out==0 && r.offset()==101);
  CHECK(r.varint(out) && out==127 && r.offset()==102);
  CHECK(r.varint(out) && out==128 && r.offset()==104);
  CHECK(r.varint(out) && out==300 && r.offset()==106);
  CHECK(r.varint(out) && out==__UINT64_MAX__ && r.done() && r.offset()==116);
  const uint8_t overlong[]{0x80,0,0x81,0}; reader n{overlong,sizeof overlong};
  CHECK(n.varint(out) && out==0 && n.varint(out) && out==1 && n.done());
  const uint8_t partial[]{0x96,0x81}; reader p{partial,sizeof partial,12};
  CHECK(!p.varint(out) && out==150); failed(p,fault::truncated,14,14,0);
  out=777; CHECK(!p.varint(out) && out==777); failed(p,fault::truncated,14,14,0);
  reader zero{slice{}}; out=999; CHECK(!zero.varint(out) && out==0);
  failed(zero,fault::truncated,0,0,0);
  uint8_t overflow[]{0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,2,0};
  constexpr unsigned last_bytes[]{2,129};
  for (unsigned last : last_bytes) {
    overflow[9]=uint8_t(last); reader bad{overflow,sizeof overflow,31}; out=0;
    CHECK(!bad.varint(out) && out==0x7fffffffffffffffULL);
    failed(bad,fault::varint_overflow,31,41,1);
  }
  const uint8_t tenth_zero[]{0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0};
  reader ten{tenth_zero,sizeof tenth_zero}; CHECK(ten.varint(out) && out==0 && ten.done()); ++groups;
}
void tags() {
  field item{77,5,999}; const uint8_t zero[]{0}; reader a{zero,1,9};
  CHECK(!a.next(item) && is(item,77,5,9)); failed(a,fault::invalid_tag,9,10,0);
  const uint8_t too_big[]{0x80,0x80,0x80,0x80,0x10}; reader b{too_big,5,19};
  CHECK(!b.next(item) && is(item,77,5,19)); failed(b,fault::invalid_tag,19,24,0);
  const uint8_t maximum[]{0xfd,0xff,0xff,0xff,0x0f}; reader c{maximum,5,29};
  CHECK(c.next(item) && is(item,0x1fffffff,5,29) && c.done());
  const uint8_t invalid[]{0x0e,0x0f};
  for (unsigned i=0;i<2;++i) {
    reader r{invalid+i,1,39+i}; item={77,2,999};
    CHECK(!r.next(item) && is(item,1,uint8_t(6+i),39+i));
    failed(r,fault::invalid_wire_type,39+i,40+i,0);
  }
  const uint8_t prefix[]{0x80}; reader p{prefix,1,49}; item={77,2,999};
  CHECK(!p.next(item) && is(item,77,2,49)); failed(p,fault::truncated,50,50,0);
  const auto held=item; CHECK(!p.next(item) && is(item,held.number,held.type,held.offset));
  const uint8_t six[]{8,9,10,11,12,13}; reader t{six,6,60};
  for (uint8_t type=0;type<6;++type) CHECK(t.next(item) && is(item,1,type,60+type));
  CHECK(t.done()); ++groups;
}
void fixed_values() {
  // The eight-byte read is deliberately unaligned.
  alignas(8) const uint8_t data[]{0xaa,0x78,0x56,0x34,0x12,0x08,0x07,0x06,0x05,0x04,0x03,0x02,0x01,0xbb};
  reader r{data+1,12,700}; uint32_t x=88; uint64_t y=99;
  CHECK(r.fixed32(x) && x==0x12345678 && r.offset()==704);
  CHECK(r.fixed64(y) && y==0x0102030405060708ULL && r.done());
  reader four{data+1,3,22}; CHECK(!four.fixed32(x) && x==0x12345678);
  failed(four,fault::truncated,22,22,3);
  CHECK(!four.fixed64(y) && y==0x0102030405060708ULL);
  reader eight{data+1,7,33}; CHECK(!eight.fixed64(y) && y==0x0102030405060708ULL);
  failed(eight,fault::truncated,33,33,7); ++groups;
}
void byte_slices() {
  const uint8_t data[]{3,'a',0,255,0}; reader r{data,5,1000}; slice out{};
  CHECK(r.bytes(out) && out.data==data+1 && out.size==3 && out.offset==1001);
  CHECK(out.data[0]=='a' && out.data[1]==0 && out.data[2]==255 && r.offset()==1004);
  CHECK(r.bytes(out) && out.data==data+5 && !out.size && out.offset==1005 && r.done());
  const uint8_t payload[]{4,'a','b'}; reader short_payload{payload,3,70};
  out={data+1,3,1001}; CHECK(!short_payload.bytes(out));
  CHECK(out.data==data+1 && out.size==3 && out.offset==1001);
  failed(short_payload,fault::truncated,71,71,2);
  const uint8_t prefix[]{0x80}; reader short_prefix{prefix,1,80};
  CHECK(!short_prefix.bytes(out) && out.data==data+1 && out.size==3 && out.offset==1001);
  failed(short_prefix,fault::truncated,81,81,0); ++groups;
}
void skipping() {
  const uint8_t data[]{8,0xac,2,17,8,7,6,5,4,3,2,1,26,2,0,255,37,0xef,0xbe,0xad,0xde,43,8,1,44};
  const uint32_t numbers[]{1,2,3,4,5}; const uint8_t types[]{0,1,2,5,3};
  const ogi::size_t positions[]{0,3,12,16,21}; reader r{data,sizeof data,400}; field item{};
  for (unsigned i=0;i<5;++i) {
    CHECK(r.next(item) && is(item,numbers[i],types[i],400+positions[i])); CHECK(r.skip(item));
  }
  CHECK(r.done() && r.offset()==425);
  const uint8_t mismatch[]{11,20}; reader wrong{mismatch,2,500};
  CHECK(wrong.next(item) && !wrong.skip(item)); failed(wrong,fault::group_mismatch,501,502,0);
  const uint8_t missing[]{11,8,1}; reader end{missing,3,600};
  CHECK(end.next(item) && !end.skip(item)); failed(end,fault::truncated,603,603,0);
  const uint8_t bad_inner[]{11,0,12}; reader inner{bad_inner,3,650};
  CHECK(inner.next(item) && !inner.skip(item)); failed(inner,fault::invalid_tag,651,652,1);
  const uint8_t standalone[]{12}; reader bare{standalone,1,660};
  CHECK(bare.next(item) && !bare.skip(item)); failed(bare,fault::group_mismatch,660,661,0);
  const uint8_t noop[]{0}; reader unsupported{noop,1,670};
  CHECK(!unsupported.skip({3,6,671})); failed(unsupported,fault::invalid_wire_type,671,670,1); ++groups;
}
void depth_boundary() {
  // Repeated literal start/end tags, not a second decoder or generated oracle.
  uint8_t admitted[128]{}, denied[130]{};
  for (unsigned i=0;i<64;++i) { admitted[i]=11; admitted[64+i]=12; }
  for (unsigned i=0;i<65;++i) { denied[i]=11; denied[65+i]=12; }
  reader a{admitted,128,900}; field item{};
  CHECK(a.next(item) && a.skip(item) && a.done() && a.offset()==1028);
  reader b{denied,130,1200}; CHECK(b.next(item) && !b.skip(item));
  failed(b,fault::depth_limit,1264,1265,65); ++groups;
}
void conversions_and_descriptions() {
  CHECK(as_int32(0xffffffffULL)==-1 && as_int32(0x100000001ULL)==1);
  CHECK(as_int32(0x80000000ULL)==(-2147483647-1));
  CHECK(as_int64(__UINT64_MAX__)==-1 && as_int64(0x8000000000000000ULL)==(-9223372036854775807LL-1));
  CHECK(as_int64(0x7fffffffffffffffULL)==9223372036854775807LL);
  const char* expected[]{"no wire error","truncated protobuf field","protobuf varint exceeds 64 bits",
    "invalid protobuf field number","invalid protobuf wire type","unmatched protobuf group",
    "protobuf group nesting exceeds 64"};
  for (unsigned i=0;i<7;++i) CHECK(!::strcmp(describe(static_cast<fault>(i)),expected[i]));
  CHECK(!::strcmp(describe(static_cast<fault>(99)),"unknown wire error")); ++groups;
}
} // namespace
extern "C" void* __real_malloc(size_t);
extern "C" void* __real_calloc(size_t,size_t);
extern "C" void* __real_realloc(void*,size_t);
extern "C" void* __wrap_malloc(size_t n) { if(watch_heap) ++heap_calls; return __real_malloc(n); }
extern "C" void* __wrap_calloc(size_t n,size_t w) { if(watch_heap) ++heap_calls; return __real_calloc(n,w); }
extern "C" void* __wrap_realloc(void* p,size_t n) { if(watch_heap) ++heap_calls; return __real_realloc(p,n); }
int main() {
  static_assert(noexcept(reader{slice{}}));
  watch_heap=true; empty_and_copies(); varints(); tags(); fixed_values(); byte_slices();
  skipping(); depth_boundary(); conversions_and_descriptions(); watch_heap=false;
  CHECK(groups==8 && heap_calls==0);
  printf("protobuf_reader groups=8 admitted_group_depth=64 denied_group_depth=65 heap_calls=0 PASS\n");
}
