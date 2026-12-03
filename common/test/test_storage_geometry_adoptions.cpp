#include <ogi/c_string_build.hpp>
#include <ogi/bounded_natural.hpp>
#include <ogi/resource.hpp>
#include <ogi/string_view.hpp>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Independent U298 public-consumer original. No selected new implementation
// body/diff was read. Root alone installs/builds/runs after all-four source-first.
namespace {
using size_type=ogi::size_t;
using address_type=ogi::uintptr_t;
using view=ogi::string_view;
using word=ogi::uint32_t;
using input=ogi::span<const word>;
using output=ogi::span<word>;
using string_error=ogi::resource_errc;
using natural_error=ogi::natural_errc;
using string_result=ogi::expected<size_type,string_error>;
using natural_result=ogi::expected<size_type,natural_error>;
using operation=natural_result (*)(input,input,output,size_type,ogi::natural_control) noexcept;
constexpr size_type size_max=~size_type{0};
constexpr address_type address_max=~address_type{0};
static_assert(size_max==address_max,"S07 explicitly selects equal size/address maxima");
static_assert(alignof(word)>1,"N02/N03 require base+1 to be misaligned");
static_assert(sizeof(word)==4);
const char* stage="setup";
size_type string_calls{},natural_calls{};
#define CHECK(x) do { if(!(x)) {fprintf(stderr,"geometry_adoptions:%d %s stage=%s strings=%llu naturals=%llu\n", \
  __LINE__,#x,stage,static_cast<unsigned long long>(string_calls),static_cast<unsigned long long>(natural_calls));abort();} } while(false)

struct string_owner { unsigned char bytes[96]{}; };
void seed(string_owner& x) {
  for(size_type i=0;i<sizeof x.bytes;++i)x.bytes[i]=static_cast<unsigned char>(0x51u+(i*13u)%97u);
  ::memcpy(x.bytes+8,"held.path",sizeof "held.path");
}
void same(const void* before,const void* after,size_type bytes) { CHECK(!memcmp(before,after,bytes)); }
string_result build(char* destination,size_type capacity,const view* parts,size_type count) {
  ++string_calls;return ogi::try_build_c_string(destination,capacity,parts,count);
}
void string_failure(const string_result& r,string_error expected) { CHECK(!r&&r.error()==expected); }
void exact_bytes(const string_owner& before,const string_owner& after,size_type at,
                 const unsigned char* expected,size_type size) {
  CHECK(at+size<=sizeof after.bytes);
  for(size_type i=0;i<sizeof after.bytes;++i)
    CHECK(after.bytes[i]==(i>=at&&i<at+size?expected[i-at]:before.bytes[i]));
}

void string_controls() {
  { stage="S01 null destination before zero capacity";
    string_owner out;seed(out);const auto before=out;char source[]{'q'};const char saved[]{'q'};
    const view parts[]{view{source,1}};unsigned char metadata[sizeof parts];::memcpy(metadata,parts,sizeof parts);
    string_failure(build(nullptr,0,parts,1),string_error::invalid_region);
    same(&before,&out,sizeof out);same(saved,source,sizeof source);same(metadata,parts,sizeof parts);
  }
  { stage="S02 required descriptors before zero capacity";
    string_owner out;seed(out);const auto before=out;
    string_failure(build(reinterpret_cast<char*>(out.bytes+8),0,nullptr,1),string_error::invalid_region);
    same(&before,&out,sizeof out);
  }
  { stage="S03 zero capacity before descriptor product";
    string_owner out;seed(out);const auto before=out;char source[]{'r'};const char saved[]{'r'};
    const view parts[]{view{source,1}};unsigned char metadata[sizeof parts];::memcpy(metadata,parts,sizeof parts);
    string_failure(build(reinterpret_cast<char*>(out.bytes+8),0,parts,size_max/sizeof(view)+1),string_error::insufficient_bytes);
    same(&before,&out,sizeof out);same(saved,source,sizeof source);same(metadata,parts,sizeof parts);
  }
  { stage="S04 late malformed metadata before capacity and commit";
    string_owner out;seed(out);const auto before=out;char source[]{'s'};const char saved[]{'s'};
    view malformed{};malformed.data_=nullptr;malformed.size_=1;
    const view parts[]{view{source,1},malformed};unsigned char metadata[sizeof parts];::memcpy(metadata,parts,sizeof parts);
    string_failure(build(reinterpret_cast<char*>(out.bytes+8),1,parts,2),string_error::invalid_region);
    same(&before,&out,sizeof out);same(saved,source,sizeof source);same(metadata,parts,sizeof parts);
  }
  { stage="S05 late source endpoint before short capacity";
    string_owner out;seed(out);const auto before=out;char source[]{'t'};const char saved[]{'t'};
    const view parts[]{view{source,1},view{reinterpret_cast<const char*>(address_max-1),4}};
    unsigned char metadata[sizeof parts];::memcpy(metadata,parts,sizeof parts);
    // The numeric source is only terminal-negative metadata; never read it.
    string_failure(build(reinterpret_cast<char*>(out.bytes+8),1,parts,2),string_error::arithmetic_overflow);
    same(&before,&out,sizeof out);same(saved,source,sizeof source);same(metadata,parts,sizeof parts);
  }
  { stage="S06 short capacity before source alias";
    string_owner out;seed(out);const auto before=out;
    const view parts[]{view{reinterpret_cast<const char*>(out.bytes+8),1}};
    unsigned char metadata[sizeof parts];::memcpy(metadata,parts,sizeof parts);
    string_failure(build(reinterpret_cast<char*>(out.bytes+8),1,parts,1),string_error::insufficient_bytes);
    same(&before,&out,sizeof out);same(metadata,parts,sizeof parts);
  }
  { stage="S07 full capacity geometry on zero fragments";
    string_owner out;seed(out);const auto before=out;char* destination=reinterpret_cast<char*>(out.bytes+8);
    CHECK(reinterpret_cast<address_type>(destination)!=0);
    // size_max==address_max plus a nonzero begin proves endpoint overflow.
    string_failure(build(destination,size_max,nullptr,0),string_error::arithmetic_overflow);
    same(&before,&out,sizeof out);
  }
  { stage="S08 ignored odd descriptor pointer at count zero";
    string_owner out;seed(out);const auto before=out;
    alignas(view) unsigned char unused[sizeof(view)+2];memset(unused,0xa7,sizeof unused);
    unsigned char saved[sizeof unused];::memcpy(saved,unused,sizeof unused);
    const auto* never_read=reinterpret_cast<const view*>(unused+1);
    const auto r=build(reinterpret_cast<char*>(out.bytes+8),3,never_read,0);
    CHECK(r&&*r==0);constexpr unsigned char expected[]{0};exact_bytes(before,out,8,expected,1);
    same(saved,unused,sizeof unused);
  }
  { stage="S09 overlapping readonly binary fragments";
    string_owner out;seed(out);const auto before=out;
    char source[]{'X',0,static_cast<char>(255),'Y'};unsigned char saved[sizeof source];::memcpy(saved,source,sizeof source);
    const view parts[]{view{source,3},view{source+1,3}};
    unsigned char metadata[sizeof parts];::memcpy(metadata,parts,sizeof parts);
    const auto r=build(reinterpret_cast<char*>(out.bytes+8),7,parts,2);
    constexpr unsigned char expected[]{0x58,0,0xff,0,0xff,0x59,0};
    CHECK(r&&*r==6);exact_bytes(before,out,8,expected,sizeof expected);
    same(saved,source,sizeof source);same(metadata,parts,sizeof parts);
  }
  { stage="S10 source and live descriptors in unused output tail";
    struct owner { unsigned char front[32]{};view parts[1]{};unsigned char after[16]{}; } box{};
    memset(box.front,0x65,sizeof box.front);memset(box.after,0x97,sizeof box.after);
    ::memcpy(box.front+4,"xyz",3);box.parts[0]=view{reinterpret_cast<const char*>(box.front+4),3};
    unsigned char before[sizeof box];::memcpy(before,&box,sizeof box);
    CHECK(reinterpret_cast<char*>(&box)==reinterpret_cast<char*>(box.front));
    const auto r=build(reinterpret_cast<char*>(&box),sizeof box,box.parts,1);
    CHECK(r&&*r==3);constexpr unsigned char expected[]{'x','y','z',0};
    const auto* actual=reinterpret_cast<const unsigned char*>(&box);
    for(size_type i=0;i<sizeof box;++i)CHECK(actual[i]==(i<4?expected[i]:before[i]));
  }
  { stage="S11 final NUL must not hit last descriptor byte";
    struct owner { unsigned char before[16]{};view parts[2]{};unsigned char after[16]{}; } box{};
    memset(box.before,0x38,sizeof box.before);memset(box.after,0x9b,sizeof box.after);
    unsigned char saved[sizeof box];::memcpy(saved,&box,sizeof box);
    char* destination=reinterpret_cast<char*>(box.parts+1)+sizeof(view)-1;
    string_failure(build(destination,1,box.parts,2),string_error::region_overlap);
    same(saved,&box,sizeof box);
  }
  { stage="S12 source overlaps only final NUL";
    string_owner out;seed(out);const auto before=out;
    const view parts[]{view{reinterpret_cast<const char*>(out.bytes+9),1}};
    unsigned char metadata[sizeof parts];::memcpy(metadata,parts,sizeof parts);
    string_failure(build(reinterpret_cast<char*>(out.bytes+8),16,parts,1),string_error::region_overlap);
    same(&before,&out,sizeof out);same(metadata,parts,sizeof parts);
  }
}

struct numeric_owner { word words[12]{}; };
void seed(numeric_owner& x) { for(size_type i=0;i<12;++i)x.words[i]=0x6a100000u+word(i*3); }
void outside(const numeric_owner& before,const numeric_owner& after,size_type first,size_type count) {
  for(size_type i=0;i<12;++i)if(i<first||i>=first+count)CHECK(before.words[i]==after.words[i]);
}
struct meter { size_type calls{},accepted{};ogi::natural_step first{};bool deny{}; };
bool charge(void* context,ogi::natural_step kind) noexcept {
  auto& m=*static_cast<meter*>(context);CHECK(static_cast<unsigned>(kind)<4);
  if(!m.calls)m.first=kind;
  ++m.calls;
  if(m.deny)return false;
  ++m.accepted;
  return true;
}
natural_result calculate(operation fn,input a,input b,output scratch,size_type cap,meter& m) {
  ++natural_calls;return fn(a,b,scratch,cap,{&m,charge});
}
void natural_failure(const natural_result& r,natural_error expected,const meter& m) {
  CHECK(!r&&r.error()==expected&&!m.calls&&!m.accepted);
}
void natural_controls() {
  { stage="N01 malformed b before zero product";
    alignas(word) unsigned char unused[16];memset(unused,0xa1,sizeof unused);unsigned char saved[sizeof unused];::memcpy(saved,unused,sizeof unused);
    numeric_owner out;seed(out);const auto before=out;meter m;
    natural_failure(calculate(&ogi::natural_multiply,{reinterpret_cast<const word*>(unused+1),0},{nullptr,1},{out.words+2,4},4,m),natural_error::invalid_argument,m);
    same(&before,&out,sizeof out);same(saved,unused,sizeof unused);
  }
  { stage="N02 malformed full scratch before zero MUL";
    alignas(word) unsigned char bytes[32];memset(bytes,0xb2,sizeof bytes);unsigned char saved[sizeof bytes];::memcpy(saved,bytes,sizeof bytes);
    word source[]{0x12345678,1,0xabcdef01};word held[3];::memcpy(held,source,sizeof source);meter m;
    natural_failure(calculate(&ogi::natural_multiply,{nullptr,0},{source+1,1},{reinterpret_cast<word*>(bytes+1),1},4,m),natural_error::invalid_argument,m);
    same(saved,bytes,sizeof bytes);same(held,source,sizeof source);
  }
  { stage="N03 malformed full scratch before zero ADD";
    alignas(word) unsigned char bytes[32];memset(bytes,0xc3,sizeof bytes);unsigned char saved[sizeof bytes];::memcpy(saved,bytes,sizeof bytes);meter m;
    natural_failure(calculate(&ogi::natural_add,{nullptr,0},{nullptr,0},{reinterpret_cast<word*>(bytes+1),1},0,m),natural_error::invalid_argument,m);
    same(saved,bytes,sizeof bytes);
  }
  { stage="N04 scratch alias before insufficient scratch";
    word a[]{11,1,12},b[]{21,1,22},held_a[3],held_b[3];::memcpy(held_a,a,sizeof a);::memcpy(held_b,b,sizeof b);meter m;
    natural_failure(calculate(&ogi::natural_add,{a+1,1},{b+1,1},{a+1,1},2,m),natural_error::invalid_argument,m);
    same(held_a,a,sizeof a);same(held_b,b,sizeof b);
  }
  { stage="N05 alias only in unused full scratch tail";
    numeric_owner out;seed(out);out.words[6]=5;out.words[7]=1;const auto before=out;
    word b[]{0x11112222,7,2,0x33334444},held_b[4];::memcpy(held_b,b,sizeof b);meter m;
    natural_failure(calculate(&ogi::natural_multiply,{out.words+6,2},{b+1,2},{out.words+2,6},3,m),natural_error::invalid_argument,m);
    same(&before,&out,sizeof out);same(held_b,b,sizeof b);
  }
  { stage="N06 all metadata before any final-limb read";
    numeric_owner out;seed(out);const auto before=out;meter m;
    // Representable/aligned numeric a is only a terminal-negative control.
    // Malformed b MUST reject before a's final limb is read. Never dereference
    // this pointer in the fixture or pass it as an admitted arithmetic input.
    const auto* opaque=reinterpret_cast<const word*>(address_type(alignof(word)));
    natural_failure(calculate(&ogi::natural_add,{opaque,1},{nullptr,1},{out.words+2,4},4,m),natural_error::invalid_argument,m);
    same(&before,&out,sizeof out);
  }
  { stage="N07 partially overlapping inputs remain allowed";
    word source[]{0x10203040,1,2,3,0x50607080},held[5];::memcpy(held,source,sizeof source);
    numeric_owner out;seed(out);const auto before=out;meter m;
    const auto r=calculate(&ogi::natural_multiply,{source+1,2},{source+2,2},{out.words+2,4},3,m);
    CHECK(r&&*r==3&&out.words[2]==2&&out.words[3]==7&&out.words[4]==6&&m.calls&&m.calls==m.accepted);
    // (1+2B)*(2+3B)=2+7B+6B^2, B=2^32.
    outside(before,out,2,4);same(held,source,sizeof source);
  }
  { stage="N08 literal ADD with spare carry word";
    word a[]{31,5,1,32},b[]{41,7,2,42},held_a[4],held_b[4];::memcpy(held_a,a,sizeof a);::memcpy(held_b,b,sizeof b);
    numeric_owner out;seed(out);const auto before=out;meter m;
    const auto r=calculate(&ogi::natural_add,{a+1,2},{b+1,2},{out.words+2,3},2,m);
    CHECK(r&&*r==2&&out.words[2]==12&&out.words[3]==3&&m.calls&&m.calls==m.accepted);
    // (B+5)+(2B+7)=3B+12; no assertion about unused scratch interior.
    outside(before,out,2,3);same(held_a,a,sizeof a);same(held_b,b,sizeof b);
  }
  { stage="N09 first denied general MUL step is zero before store";
    word a[]{51,5,1,52},b[]{61,7,2,62},held_a[4],held_b[4];::memcpy(held_a,a,sizeof a);::memcpy(held_b,b,sizeof b);
    numeric_owner out;seed(out);const auto before=out;meter m;m.deny=true;
    const auto r=calculate(&ogi::natural_multiply,{a+1,2},{b+1,2},{out.words+2,4},3,m);
    CHECK(!r&&r.error()==natural_error::interrupted&&m.calls==1&&!m.accepted&&m.first==ogi::natural_step::zero);
    same(&before,&out,sizeof out);same(held_a,a,sizeof a);same(held_b,b,sizeof b);
  }
  { stage="N10 insufficient scratch invokes no callback";
    word a[]{71,5,1,72},b[]{81,7,2,82},held_a[4],held_b[4];::memcpy(held_a,a,sizeof a);::memcpy(held_b,b,sizeof b);
    numeric_owner out;seed(out);const auto before=out;meter m;
    natural_failure(calculate(&ogi::natural_add,{a+1,2},{b+1,2},{out.words+2,2},2,m),natural_error::insufficient_scratch,m);
    same(&before,&out,sizeof out);same(held_a,a,sizeof a);same(held_b,b,sizeof b);
  }
  { stage="N11 empty odd-pointer geometry is unused";
    alignas(word) unsigned char unused[16];memset(unused,0xd4,sizeof unused);unsigned char saved[sizeof unused];::memcpy(saved,unused,sizeof unused);
    word b[]{91,1,92},held_b[3];::memcpy(held_b,b,sizeof b);meter m;
    const auto* empty_input=reinterpret_cast<const word*>(unused+1);auto* empty_output=reinterpret_cast<word*>(unused+1);
    const auto r=calculate(&ogi::natural_multiply,{empty_input,0},{b+1,1},{empty_output,0},0,m);
    CHECK(r&&*r==0&&!m.calls&&!m.accepted);same(saved,unused,sizeof unused);same(held_b,b,sizeof b);
  }
}
}
int main() {
  string_controls();natural_controls();CHECK(string_calls==12&&natural_calls==11);
  puts("PASS U298 geometry consumers: string_calls=12 natural_calls=11; ordered preflight, exact writes, alias/empty and first zero-step controls");
}
