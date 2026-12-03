#include <ogi/bounded_natural.hpp>
#include <ogi/type_traits.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Independent U290 original; NOT COMPILED OR RUN BY AUTHOR.
// Expected limbs come from integer identities and independent host-integer
// arithmetic. The changed multiply implementation was not read as an oracle.
namespace {
using word=ogi::uint32_t;using size_type=ogi::size_t;
using input=ogi::span<const word>;using output=ogi::span<word>;
using error=ogi::natural_errc;using step=ogi::natural_step;
using result=ogi::expected<size_type,error>;
using operation=result (*)(input,input,output,size_type,ogi::natural_control) noexcept;
constexpr operation multiply=&ogi::natural_multiply;
static_assert(ogi::is_same_v<decltype(&ogi::natural_multiply),operation>);
constexpr size_type maximum=~size_type{0};
const char* stage="setup";size_type calls{},literal_calls{},interruptions{},preflights{};
#define CHECK(x) do {if(!(x)){fprintf(stderr,"scalar_natural:%d %s stage=%s calls=%llu\n", \
  __LINE__,#x,stage,(unsigned long long)calls);abort();}}while(false)
struct frame {word data[48];};
void seed(frame& f){for(size_type i=0;i<48;++i)f.data[i]=0xb5c00000u+word(i);}
result invoke(input a,input b,output scratch,size_type limit,ogi::natural_control control={}) {
  ++calls;return multiply(a,b,scratch,limit,control);
}
void guards(const frame& before,const frame& after,size_type span) {
  for(size_type i=0;i<48;++i)if(i<2||i>=2+span)CHECK(before.data[i]==after.data[i]);
}
struct meter {
  size_type n{},normalizations{},limit{maximum},accepted{},seen{},kinds[4]{};bool denied{};
};
bool scalar_step(void* opaque,step kind) noexcept {
  auto& m=*static_cast<meter*>(opaque);CHECK(m.seen<m.n+1+m.normalizations);
  const auto expected=m.seen<m.n?step::product:m.seen==m.n?step::arithmetic:step::normalization;
  CHECK(kind==expected);++m.seen;
  if(m.accepted==m.limit){m.denied=true;return false;}
  ++m.accepted;++m.kinds[static_cast<unsigned>(kind)];return true;
}
struct literal_row {const word* words;size_type n;word scalar;const word* expected;size_type used;};
void prefix_words(const frame& initial,const frame& actual,const literal_row& row,size_type accepted) {
  const auto written=accepted<row.n+1?accepted:row.n+1;
  for(size_type i=0;i<row.n+4;++i) {
    const auto wanted=i<written?(i<row.used?row.expected[i]:0u):initial.data[2+i];
    CHECK(actual.data[2+i]==wanted);
  }
  guards(initial,actual,row.n+4);
}
void scalar_literal(const literal_row& row,bool reverse) {
  CHECK(row.n&&row.n<=33&&(row.used==row.n||row.used==row.n+1)&&row.expected[row.used-1]);
  word scalar=row.scalar,saved[33];memcpy(saved,row.words,row.n*sizeof(word));
  const input wide{row.words,row.n},factor{&scalar,1},a=reverse?factor:wide,b=reverse?wide:factor;
  const size_type normalizations=row.used==row.n?2u:1u,steps=row.n+1+normalizations;
  frame full;seed(full);const frame initial=full;meter completed{row.n,normalizations};
  const auto got=invoke(a,b,{full.data+2,row.n+4},row.used,{&completed,scalar_step});++literal_calls;
  CHECK(got&&*got==row.used&&!completed.denied&&completed.accepted==steps&&completed.seen==steps&&
    completed.kinds[static_cast<unsigned>(step::product)]==row.n&&
    completed.kinds[static_cast<unsigned>(step::arithmetic)]==1&&
    completed.kinds[static_cast<unsigned>(step::normalization)]==normalizations&&
    !completed.kinds[static_cast<unsigned>(step::zero)]);
  prefix_words(initial,full,row,row.n+1);
  CHECK(!memcmp(saved,row.words,row.n*sizeof(word))&&scalar==row.scalar);
  for(size_type prefix=0;prefix<steps;++prefix) {
    frame scratch;seed(scratch);const frame before=scratch;meter stopped{row.n,normalizations,prefix};
    const auto rejected=invoke(a,b,{scratch.data+2,row.n+4},row.used,{&stopped,scalar_step});++interruptions;
    CHECK(!rejected&&rejected.error()==error::interrupted&&stopped.denied&&
      stopped.accepted==prefix&&stopped.seen==prefix+1);
    // Product/carry stores correspond exactly to accepted callbacks. A denied
    // callback performs no store; accepted normalization only reads words.
    prefix_words(before,scratch,row,prefix);
    CHECK(!memcmp(saved,row.words,row.n*sizeof(word))&&scalar==row.scalar);
  }
}

constexpr word one[]{1},two[]{2},maximum_word[]{0xffffffffu},high[]{0x80000000u};
constexpr word six[]{6},max_squared[]{1,0xfffffffeu},power32[]{0,1},max_twice[]{0xfffffffeu,1};
constexpr word plus[]{1,0,1},triple_plus[]{3,0,3},all2[]{0xffffffffu,0xffffffffu};
constexpr word all2_max[]{1,0xffffffffu,0xfffffffeu},power64[]{0,0,1},power_max[]{0,0,0xffffffffu};
constexpr word sparse[]{0x80000000u,0,1,0,0x80000000u},sparse_triple[]{0x80000000u,1,3,0,0x80000000u,1};
constexpr word sparse2[]{0xffffffffu,0,0xffffffffu},sparse2_max[]{1,0xfffffffeu,1,0xfffffffeu};
constexpr word all17[]{0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu};
constexpr word all17_twice[]{0xfffffffeu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu,1};
constexpr word all17_max[]{1,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu,0xfffffffeu};
constexpr word all33[]{0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
  0xffffffffu,0xffffffffu,0xffffffffu};
constexpr word mixed[]{0x12345678u,0x9abcdef0u,0x80000000u},mixed_half_base[]{0,0x091a2b3cu,0x4d5e6f78u,0x40000000u};
void all_scalar_literals_and_prefixes() {
  stage="literal_scalar_values_both_orders_and_every_interruption_prefix";
  const literal_row rows[]{
    {one,1,1,one,1},{two,1,3,six,1},{maximum_word,1,0xffffffffu,max_squared,2},
    {high,1,2,power32,2},{maximum_word,1,2,max_twice,2},{plus,3,3,triple_plus,3},
    {all2,2,0xffffffffu,all2_max,3},{all2,2,1,all2,2},{power64,3,0xffffffffu,power_max,3},
    {sparse,5,3,sparse_triple,6},{sparse2,3,0xffffffffu,sparse2_max,4},
    {all17,17,2,all17_twice,18},{all17,17,0xffffffffu,all17_max,18},
    {all33,33,1,all33,33},{mixed,3,0x80000000u,mixed_half_base,4}
  };
  for(const auto& row:rows){scalar_literal(row,false);scalar_literal(row,true);}
  CHECK(literal_calls==30&&interruptions==258);
}
struct counter {size_type calls{},kinds[4]{};};
bool count(void* opaque,step kind) noexcept {
  auto& c=*static_cast<counter*>(opaque);const auto index=static_cast<unsigned>(kind);CHECK(index<4);
  ++c.calls;++c.kinds[index];return true;
}
void preflight(input a,input b,output scratch,size_type limit,error wanted) {
  CHECK(scratch.count<=40);word saved[40];if(scratch.count)memcpy(saved,scratch.data,scratch.count*sizeof(word));
  counter c;const auto rejected=invoke(a,b,scratch,limit,{&c,count});++preflights;
  CHECK(!rejected&&rejected.error()==wanted&&!c.calls);
  if(scratch.count)CHECK(!memcmp(saved,scratch.data,scratch.count*sizeof(word)));
}
void preflight_zero_and_alias_boundaries() {
  stage="held_preflight_order_and_zero_without_any_write_or_callback";
  frame f;seed(f);const frame initial=f;word scalar=2,unnormalized[]{1,0},nonempty_zero[]{0};
  counter c;
  const auto z1=invoke({nullptr,0},{&scalar,1},{nullptr,0},0,{&c,count});
  const auto z2=invoke({&scalar,1},{nullptr,0},{f.data+2,12},0,{&c,count});
  const auto z3=invoke({nullptr,0},{nullptr,0},{f.data+2,12},0,{&c,count});
  CHECK(z1&&!*z1&&z2&&!*z2&&z3&&!*z3&&!c.calls&&!memcmp(&initial,&f,sizeof f)&&scalar==2);
  preflight({nullptr,1},{one,1},{f.data+2,12},4,error::invalid_argument);
  preflight({one,1},{nullptr,1},{f.data+2,12},4,error::invalid_argument);
  preflight({unnormalized,2},{one,1},{f.data+2,12},4,error::invalid_argument);
  preflight({one,1},{nonempty_zero,1},{f.data+2,12},4,error::invalid_argument);
  preflight({nullptr,0},{nonempty_zero,1},{f.data+2,12},4,error::invalid_argument);
  preflight({plus,3},{two,1},{f.data+2,3},4,error::insufficient_scratch);
  preflight({plus,3},{one,1},{f.data+2,4},2,error::result_limit);
  preflight({plus,3},{one,1},{f.data+2,0},2,error::result_limit);
  preflight({one,1},{one,1},{f.data+2,2},0,error::result_limit);
  preflight({one,maximum/sizeof(word)+1},{one,1},{f.data+2,12},4,error::invalid_argument);
  alignas(word) unsigned char unaligned[16]{};
  preflight({reinterpret_cast<const word*>(unaligned+1),1},{one,1},{f.data+2,12},4,error::invalid_argument);
  counter invalid;const auto null_scratch=invoke({one,1},{one,1},{nullptr,2},2,{&invalid,count});
  CHECK(!null_scratch&&null_scratch.error()==error::invalid_argument&&!invalid.calls);
  const auto huge_scratch=invoke({one,1},{one,1},{f.data+2,maximum/sizeof(word)+1},2,{&invalid,count});
  CHECK(!huge_scratch&&huge_scratch.error()==error::invalid_argument&&!invalid.calls&&!memcmp(&initial,&f,sizeof f));
  stage="complete_scratch_alias_rejection_including_unused_tail_and_zero_case";
  for(unsigned kind=0;kind<5;++kind) {
    frame alias;seed(alias);alias.data[2]=1;alias.data[10]=3;alias.data[19]=1;const frame before=alias;
    const input a=kind==0?input{alias.data+2,1}:kind==1?input{alias.data+10,1}:
      kind==2?input{alias.data+1,2}:kind==3?input{alias.data+17,3}:input{nullptr,0};
    const input b=kind>=3?input{alias.data+10,1}:input{one,1};
    counter observed;const auto rejected=invoke(a,b,{alias.data+2,12},20,{&observed,count});
    CHECK(!rejected&&rejected.error()==error::invalid_argument&&!observed.calls&&!memcmp(&before,&alias,sizeof alias));
  }
  CHECK(unnormalized[0]==1&&!unnormalized[1]&&!nonempty_zero[0]&&scalar==2);
}
void input_overlap_carry_cap_and_multiword_control() {
  stage="input_input_overlap_remains_allowed";
  word shared[]{3,5,7};const word saved[]{3,5,7},expected[]{15,25,35};
  for(unsigned reverse=0;reverse<2;++reverse) {
    frame f;seed(f);const frame before=f;meter m{3,2};
    const input wide{shared,3},scalar{shared+1,1};
    const auto value=invoke(reverse?scalar:wide,reverse?wide:scalar,{f.data+2,7},3,{&m,scalar_step});
    CHECK(value&&*value==3&&m.accepted==6&&!memcmp(shared,saved,sizeof shared));
    const literal_row row{shared,3,5,expected,3};prefix_words(before,f,row,4);
  }
  stage="carry_result_cap_rejects_after_computation_without_returned_length";
  for(unsigned reverse=0;reverse<2;++reverse) {
    frame f;seed(f);const frame before=f;meter m{1,1};
    const input a{maximum_word,1},b{two,1};
    const auto rejected=invoke(reverse?b:a,reverse?a:b,{f.data+2,5},1,{&m,scalar_step});
    CHECK(!rejected&&rejected.error()==error::result_limit&&m.accepted==3&&!m.denied);
    const literal_row row{maximum_word,1,2,max_twice,2};prefix_words(before,f,row,2);
  }
  stage="retained_multiword_path_still_clears_and_multiplies";
  frame f;seed(f);const frame before=f;counter c;constexpr word square[]{1,0,2,0,1};
  const auto value=invoke({plus,3},{plus,3},{f.data+2,9},5,{&c,count});
  CHECK(value&&*value==5&&c.calls==17&&c.kinds[static_cast<unsigned>(step::zero)]==6&&
    c.kinds[static_cast<unsigned>(step::product)]==6&&c.kinds[static_cast<unsigned>(step::arithmetic)]==3&&
    c.kinds[static_cast<unsigned>(step::normalization)]==2);
  for(size_type i=0;i<6;++i)CHECK(f.data[2+i]==(i<5?square[i]:0u));
  for(size_type i=6;i<9;++i)CHECK(f.data[2+i]==before.data[2+i]);guards(before,f,9);
}
} // namespace
int main() {
  all_scalar_literals_and_prefixes();preflight_zero_and_alias_boundaries();
  input_overlap_carry_cap_and_multiword_control();CHECK(preflights==11&&calls==314);
  printf("scalar natural literal_calls=%llu every_prefix_interruptions=%llu total_calls=%llu: PASS\n",
    (unsigned long long)literal_calls,(unsigned long long)interruptions,(unsigned long long)calls);
}
