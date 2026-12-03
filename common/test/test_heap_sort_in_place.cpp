// Independent C302 original: literal heap-tree/extraction results, not a
// replacement sorting model or selected producer implementation.
#include <ogi/sort.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
using u64=ogi::uint64_t;
using size=ogi::size_t;
const char* stage="setup";
unsigned cases{},calls{};
#define CHECK(x) do { if (!(x)) { ::fprintf(stderr,"heap_sort_in_place:%d %s case=%s\n",__LINE__,#x,stage); ::abort(); } } while(false)
char payloads[][8]{"zero","one","two","three","four","five","left","right"};
struct row { u64 key{},id{},marker{};const char* text{};size bytes{}; };
static_assert(__is_trivially_copyable(row));
row make(u64 key,u64 id) {
  const auto index=id<6?id:id==90?6:7;
  return {key,id,0xabc0000000000000ULL|id,payloads[index],::strlen(payloads[index])};
}
struct pair { u64 left{},right{}; };
struct trace { pair pairs[32]{};size count{};bool greater{}; };
struct compare {
  trace* observed{};
  bool operator()(const row& left,const row& right) const noexcept {
    CHECK(observed&&observed->count<32);
    observed->pairs[observed->count++]={left.id,right.id};
    return observed->greater?left.key>right.key:left.key<right.key;
  }
};
void preserved(const row* after,const row* before,size count,const u64* expected) {
  for(size i=0;i<count;++i){
    const row* original=nullptr;
    for(size j=0;j<count;++j)if(before[j].id==expected[i]){CHECK(!original);original=before+j;}
    CHECK(original&&after[i].id==original->id&&after[i].key==original->key&&
      after[i].marker==original->marker&&after[i].text==original->text&&after[i].bytes==original->bytes&&
      !::memcmp(after[i].text,original->text,original->bytes));
  }
}
void exact_trace(const trace& observed,const pair* expected,size count) {
  CHECK(observed.count==count);
  for(size i=0;i<count;++i)CHECK(observed.pairs[i].left==expected[i].left&&observed.pairs[i].right==expected[i].right);
}
template<size N>
void run(const char* name,row (&values)[N],const u64 (&expected)[N],bool greater=false,
         const pair* pairs=nullptr,size pair_count=0) {
  stage=name;++cases;row before[N];char owner[sizeof payloads];
  ::memcpy(before,values,sizeof before);::memcpy(owner,payloads,sizeof owner);
  trace observed{};observed.greater=greater;++calls;
  ogi::heap_sort_in_place(values,values+N,compare{&observed});
  preserved(values,before,N,expected);CHECK(!::memcmp(owner,payloads,sizeof owner));
  if(pairs)exact_trace(observed,pairs,pair_count);
  ::printf("C302 %s:literal complete POD permutation/view ownership comparisons=%llu PASS\n",name,
    static_cast<unsigned long long>(observed.count));
}
} // namespace

int main() {
  {
    stage="G1";++cases;row* empty=nullptr;trace observed{};++calls;
    char owner[sizeof payloads];::memcpy(owner,payloads,sizeof owner);
    ogi::heap_sort_in_place(empty,empty,compare{&observed});
    CHECK(!observed.count&&!::memcmp(owner,payloads,sizeof owner));
    ::puts("C302 G1:null equal endpoints,no comparisons PASS");
  }
  {
    stage="G2";++cases;row values[]{make(__UINT64_MAX__,90),make(0,91)},before[2];
    char owner[sizeof payloads];::memcpy(owner,payloads,sizeof owner);
    ::memcpy(before,values,sizeof before);trace observed{};++calls;
    ogi::heap_sort_in_place(values+1,values+1,compare{&observed});
    CHECK(!observed.count&&!::memcmp(values,before,sizeof before)&&!::memcmp(owner,payloads,sizeof owner));
    ::puts("C302 G2:live empty range,whole canaries held PASS");
  }
  {
    stage="G3";++cases;row values[]{make(__UINT64_MAX__,90),make(7,0),make(0,91)},before[3];
    char owner[sizeof payloads];::memcpy(owner,payloads,sizeof owner);
    ::memcpy(before,values,sizeof before);trace observed{};++calls;
    ogi::heap_sort_in_place(values+1,values+2,compare{&observed});
    CHECK(!observed.count&&!::memcmp(values,before,sizeof before)&&!::memcmp(owner,payloads,sizeof owner));
    ::puts("C302 G3:singleton,no comparisons,whole fields/canaries held PASS");
  }
  {
    row values[]{make(7,0),make(7,1),make(7,2),make(7,3)};
    constexpr u64 expected[]{1,2,3,0};
    constexpr pair pairs[]{{1,3},{1,2},{0,1},{1,2},{3,1},{2,1}};
    run("G4",values,expected,false,pairs,6);
  }
  {
    row values[]{make(2,0),make(1,1),make(2,2),make(1,3)};
    constexpr u64 expected[]{1,3,2,0};
    constexpr pair pairs[]{{1,3},{1,2},{0,2},{1,2},{3,2},{3,1}};
    run("G5",values,expected,false,pairs,6);
  }
  {
    row values[]{make(__UINT64_MAX__,0),make(u64{1}<<63,1),make(17,2),make(1,3),make(0,4)};
    constexpr u64 expected[]{4,3,2,1,0};run("G6",values,expected);
  }
  {
    row values[]{make(0,0),make(__UINT64_MAX__,1),make(17,2),make(u64{1}<<63,3)};
    constexpr u64 expected[]{1,3,2,0};run("G7",values,expected,true);
  }
  {
    stage="G8";++cases;
    row values[]{make(__UINT64_MAX__,90),make(7,0),make(7,1),make(7,2),make(7,3),make(0,91)},before[6];
    char owner[sizeof payloads];::memcpy(before,values,sizeof before);::memcpy(owner,payloads,sizeof owner);
    trace observed{};++calls;ogi::heap_sort_in_place(values+1,values+5,compare{&observed});
    constexpr u64 expected[]{90,1,2,3,0,91};preserved(values,before,6,expected);
    CHECK(!::memcmp(values,before,sizeof(row))&&!::memcmp(values+5,before+5,sizeof(row))&&
      !::memcmp(owner,payloads,sizeof owner));
    ::puts("C302 G8:partial equal-key range,exact permutation and raw outside canaries PASS");
  }
  CHECK(cases==8&&calls==8);
  ::puts("C302 public heap:8 generic cases,null/live-empty/singleton/equal/mixed/full-u64/greater/subrange;literal value traces and borrowed POD payload PASS");
}
