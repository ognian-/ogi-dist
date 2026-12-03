#include <ogi/bounded_natural.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Independent U293 original: HOST exact integers/column convolution and frozen
// public callback contracts, never a producer body. Literal event stores below
// come from integer partial-polynomial values, not copied carry-loop code.
namespace {
using word=ogi::uint32_t;using size_type=ogi::size_t;using input=ogi::span<const word>;using output=ogi::span<word>;
using result=ogi::expected<size_type,ogi::natural_errc>;using error=ogi::natural_errc;using step=ogi::natural_step;
constexpr step Z=step::zero,P=step::product,A=step::arithmetic,N=step::normalization;
constexpr size_type maximum=~size_type{0};
const char* stage="setup";size_type calls{},literal_calls{},interrupted_calls{},preflight_calls{};
#define CHECK(x) do{if(!(x)){fprintf(stderr,"natural_sparse:%d %s stage=%s calls=%llu\n", \
  __LINE__,#x,stage,(unsigned long long)calls);abort();}}while(false)
struct event {step kind;unsigned char index;word value;};
struct row {input a,b;const word* wanted;size_type used;const event* events;size_type count;};
struct frame {word data[64];};
void seed(frame& f){for(size_type i=0;i<64;++i)f.data[i]=0x8c000000u+word(i);}
result invoke(input a,input b,output scratch,size_type cap,ogi::natural_control control={}){
  ++calls;return ogi::natural_multiply(a,b,scratch,cap,control);
}
void expected_prefix(const frame& before,const frame& actual,const row& r,size_type accepted){
  frame expected=before;CHECK(accepted<=r.count);
  for(size_type i=0;i<accepted;++i)if(r.events[i].index!=255){CHECK(r.events[i].index<r.a.count+r.b.count);
    expected.data[2+r.events[i].index]=r.events[i].value;}
  CHECK(!memcmp(&expected,&actual,sizeof expected));
}
struct meter {const row* expected{};size_type limit{maximum},accepted{},seen{},kinds[4]{};bool denied{};};
bool charge(void* opaque,step kind) noexcept{
  auto& m=*static_cast<meter*>(opaque);const auto index=static_cast<unsigned>(kind);
  CHECK(index<4&&m.expected&&m.seen<m.expected->count&&kind==m.expected->events[m.seen].kind);++m.seen;
  if(m.accepted==m.limit){m.denied=true;return false;}
  ++m.accepted;++m.kinds[index];return true;
}
void kind_counts(const meter& observed,const row& r,size_type accepted){
  size_type counts[4]{};for(size_type i=0;i<accepted;++i)++counts[static_cast<unsigned>(r.events[i].kind)];
  for(unsigned k=0;k<4;++k)CHECK(observed.kinds[k]==counts[k]);
}
constexpr word plus[]{0x1u,0x0u,0x1u};
constexpr word low[]{0x0u,0x1u};
constexpr word dense24[]{0x3u,0x4u};
constexpr word carry3[]{0xffffffffu,0x0u,0xffffffffu};
constexpr word maximum2[]{0xffffffffu,0xffffffffu};
constexpr word power3[]{0x0u,0x0u,0x1u};
constexpr word sparse3[]{0x5u,0x0u,0x2u};
constexpr word maximum3[]{0xffffffffu,0xffffffffu,0xffffffffu};
constexpr word wide9[]{0x1u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x1u};
constexpr word shared[]{0x1u,0x0u,0x1u,0x2u};
constexpr word two[]{0x2u};
constexpr word want_square[]{0x1u,0x0u,0x2u,0x0u,0x1u};
constexpr event event_square[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{Z,4,0x0u},{Z,5,0x0u},
  {P,0,0x1u},{P,1,0x0u},{P,2,0x1u},{A,3,0x0u},{A,4,0x0u},{P,2,0x2u},
  {P,3,0x0u},{P,4,0x1u},{A,5,0x0u},{N,255,0x0u},{N,255,0x0u}
};
constexpr word want_low_dense[]{0x0u,0x3u,0x4u};
constexpr event event_low_dense[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{A,2,0x0u},{P,1,0x3u},
  {P,2,0x4u},{A,3,0x0u},{N,255,0x0u},{N,255,0x0u}
};
constexpr word want_dense_low[]{0x0u,0x3u,0x4u};
constexpr event event_dense_low[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{P,0,0x0u},{P,1,0x3u},
  {A,2,0x0u},{P,1,0x3u},{P,2,0x4u},{A,3,0x0u},{N,255,0x0u},{N,255,0x0u}
};
constexpr word want_sparse_carry[]{0x1u,0xffffffffu,0xffffffffu,0xffffffffu,0xfffffffeu};
constexpr event event_sparse_carry[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{Z,4,0x0u},{P,0,0x1u},
  {P,1,0xffffffffu},{A,2,0xfffffffeu},{A,3,0x0u},{P,2,0xffffffffu},{P,3,0xffffffffu},{A,4,0xfffffffeu},
  {N,255,0x0u}
};
constexpr word want_carry_sparse[]{0x1u,0xffffffffu,0xffffffffu,0xffffffffu,0xfffffffeu};
constexpr event event_carry_sparse[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{Z,4,0x0u},{P,0,0x1u},
  {P,1,0xfffffffeu},{P,2,0x1u},{A,3,0xfffffffeu},{P,1,0xffffffffu},{P,2,0xffffffffu},{P,3,0xffffffffu},
  {A,4,0xfffffffeu},{N,255,0x0u}
};
constexpr word want_low_rows[]{0x0u,0x0u,0x5u,0x0u,0x2u};
constexpr event event_low_rows[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{Z,4,0x0u},{Z,5,0x0u},
  {A,3,0x0u},{A,4,0x0u},{P,2,0x5u},{P,3,0x0u},{P,4,0x2u},{A,5,0x0u},
  {N,255,0x0u},{N,255,0x0u}
};
constexpr word want_inner_zeros[]{0x0u,0x0u,0x5u,0x0u,0x2u};
constexpr event event_inner_zeros[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{Z,4,0x0u},{Z,5,0x0u},
  {P,0,0x0u},{P,1,0x0u},{P,2,0x5u},{A,3,0x0u},{A,4,0x0u},{P,2,0x5u},
  {P,3,0x0u},{P,4,0x2u},{A,5,0x0u},{N,255,0x0u},{N,255,0x0u}
};
constexpr word want_dense_carry[]{0x1u,0x0u,0xfffffffeu,0xffffffffu};
constexpr event event_dense_carry[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{P,0,0x1u},{P,1,0xffffffffu},
  {A,2,0xfffffffeu},{P,1,0x0u},{P,2,0xfffffffeu},{A,3,0xffffffffu},{N,255,0x0u}
};
constexpr word want_prior_row_words[]{0xffffffffu,0xffffffffu,0xfffffffeu,0x0u,0x0u,0x1u};
constexpr event event_prior_row_words[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{Z,4,0x0u},{Z,5,0x0u},
  {P,0,0xffffffffu},{P,1,0xffffffffu},{P,2,0xffffffffu},{A,3,0x0u},{A,4,0x0u},{P,2,0xfffffffeu},
  {P,3,0x0u},{P,4,0x0u},{A,5,0x1u},{N,255,0x0u}
};
constexpr word want_sparse9[]{0x1u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x2u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x1u};
constexpr event event_sparse9[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{Z,4,0x0u},{Z,5,0x0u},
  {Z,6,0x0u},{Z,7,0x0u},{Z,8,0x0u},{Z,9,0x0u},{Z,10,0x0u},{Z,11,0x0u},
  {Z,12,0x0u},{Z,13,0x0u},{Z,14,0x0u},{Z,15,0x0u},{Z,16,0x0u},{Z,17,0x0u},
  {P,0,0x1u},{P,1,0x0u},{P,2,0x0u},{P,3,0x0u},{P,4,0x0u},{P,5,0x0u},
  {P,6,0x0u},{P,7,0x0u},{P,8,0x1u},{A,9,0x0u},{A,10,0x0u},{A,11,0x0u},
  {A,12,0x0u},{A,13,0x0u},{A,14,0x0u},{A,15,0x0u},{A,16,0x0u},{P,8,0x2u},
  {P,9,0x0u},{P,10,0x0u},{P,11,0x0u},{P,12,0x0u},{P,13,0x0u},{P,14,0x0u},
  {P,15,0x0u},{P,16,0x1u},{A,17,0x0u},{N,255,0x0u},{N,255,0x0u}
};
constexpr word want_partial_input_overlap[]{0x0u,0x1u,0x2u,0x1u,0x2u};
constexpr event event_partial_input_overlap[]{
  {Z,0,0x0u},{Z,1,0x0u},{Z,2,0x0u},{Z,3,0x0u},{Z,4,0x0u},{Z,5,0x0u},
  {P,0,0x0u},{P,1,0x1u},{P,2,0x2u},{A,3,0x0u},{A,4,0x0u},{P,2,0x2u},
  {P,3,0x1u},{P,4,0x2u},{A,5,0x0u},{N,255,0x0u},{N,255,0x0u}
};
constexpr word want_scalar_held[]{0x2u,0x0u,0x2u};
constexpr event event_scalar_held[]{
  {P,0,0x2u},{P,1,0x0u},{P,2,0x2u},{A,3,0x0u},{N,255,0x0u},{N,255,0x0u}
};
constexpr word want_scalar_held_reverse[]{0x2u,0x0u,0x2u};
constexpr event event_scalar_held_reverse[]{
  {P,0,0x2u},{P,1,0x0u},{P,2,0x2u},{A,3,0x0u},{N,255,0x0u},{N,255,0x0u}
};
const row rows[]{
  {{plus,3},{plus,3},want_square,5,event_square,17},
  {{low,2},{dense24,2},want_low_dense,3,event_low_dense,10},
  {{dense24,2},{low,2},want_dense_low,3,event_dense_low,12},
  {{carry3,3},{maximum2,2},want_sparse_carry,5,event_sparse_carry,13},
  {{maximum2,2},{carry3,3},want_carry_sparse,5,event_carry_sparse,14},
  {{power3,3},{sparse3,3},want_low_rows,5,event_low_rows,14},
  {{sparse3,3},{power3,3},want_inner_zeros,5,event_inner_zeros,17},
  {{maximum2,2},{maximum2,2},want_dense_carry,4,event_dense_carry,11},
  {{plus,3},{maximum3,3},want_prior_row_words,6,event_prior_row_words,16},
  {{wide9,9},{wide9,9},want_sparse9,17,event_sparse9,47},
  {{shared,3},{shared+1,3},want_partial_input_overlap,5,event_partial_input_overlap,17},
  {{plus,3},{two,1},want_scalar_held,3,event_scalar_held,6},
  {{two,1},{plus,3},want_scalar_held_reverse,3,event_scalar_held_reverse,6},
};

void all_literals_and_every_denied_prefix(){
  stage="literal_sparse_dense_orientations_carry_alias_and_exact_callback_stream";
  for(const auto& r:rows){CHECK(r.a.count<=9&&r.b.count<=9&&r.used&&r.wanted[r.used-1]);
    word saved_a[9]{},saved_b[9]{};memcpy(saved_a,r.a.data,r.a.count*sizeof(word));memcpy(saved_b,r.b.data,r.b.count*sizeof(word));
    const auto span=r.a.count+r.b.count+4;frame full;seed(full);const frame original=full;meter completed{&r};
    const auto value=invoke(r.a,r.b,{full.data+2,span},r.used,{&completed,charge});++literal_calls;
    CHECK(value&&*value==r.used&&completed.accepted==r.count&&completed.seen==r.count&&!completed.denied);
    kind_counts(completed,r,r.count);expected_prefix(original,full,r,r.count);
    for(size_type i=0;i<r.used;++i)CHECK(full.data[2+i]==r.wanted[i]);
    CHECK(!memcmp(saved_a,r.a.data,r.a.count*sizeof(word))&&!memcmp(saved_b,r.b.data,r.b.count*sizeof(word)));
    for(size_type limit=0;limit<r.count;++limit){frame scratch;seed(scratch);const frame before=scratch;meter stopped{&r,limit};
      const auto denied=invoke(r.a,r.b,{scratch.data+2,span},r.used,{&stopped,charge});++interrupted_calls;
      CHECK(!denied&&denied.error()==error::interrupted&&stopped.denied&&stopped.accepted==limit&&stopped.seen==limit+1);
      kind_counts(stopped,r,limit);expected_prefix(before,scratch,r,limit);
      CHECK(!memcmp(saved_a,r.a.data,r.a.count*sizeof(word))&&!memcmp(saved_b,r.b.data,r.b.count*sizeof(word)));
    }
  }
  CHECK(literal_calls==13&&interrupted_calls==200);
  // Scalar rows contain a zero wide limb yet retain all three product gates.
  CHECK(rows[11].count==6&&rows[12].count==6&&rows[0].count==17&&rows[9].count==47);
}
struct counter {size_type calls{};};
bool count(void* opaque,step kind) noexcept{CHECK(static_cast<unsigned>(kind)<4);++static_cast<counter*>(opaque)->calls;return true;}
void rejected(input a,input b,output scratch,size_type cap,error wanted,frame& frame_value){
  const frame before=frame_value;counter c;const auto value=invoke(a,b,scratch,cap,{&c,count});++preflight_calls;
  CHECK(!value&&value.error()==wanted&&!c.calls&&!memcmp(&before,&frame_value,sizeof before));
}
void unchanged_preflight_and_full_scratch_alias(){
  stage="invalid_normalization_NULL_alignment_cap_scratch_before_any_callback";
  frame f;seed(f);word invalid[]{1,0},all_zero[]{0,0};
  rejected({nullptr,2},{maximum2,2},{f.data+2,12},4,error::invalid_argument,f);
  rejected({maximum2,2},{nullptr,2},{f.data+2,12},4,error::invalid_argument,f);
  rejected({invalid,2},{maximum2,2},{f.data+2,12},4,error::invalid_argument,f);
  rejected({maximum2,2},{all_zero,2},{f.data+2,12},4,error::invalid_argument,f);
  rejected({nullptr,0},{invalid,2},{f.data+2,12},0,error::invalid_argument,f);
  rejected({plus,3},{plus,3},{f.data+2,5},5,error::insufficient_scratch,f);
  rejected({plus,3},{plus,3},{f.data+2,0},4,error::result_limit,f);
  rejected({maximum2,2},{maximum2,2},{nullptr,4},4,error::invalid_argument,f);
  alignas(word) unsigned char unaligned[32]{};counter c;const frame before=f;
  const auto bad_input=invoke({reinterpret_cast<const word*>(unaligned+1),2},{maximum2,2},{f.data+2,12},4,{&c,count});++preflight_calls;
  CHECK(!bad_input&&bad_input.error()==error::invalid_argument&&!c.calls&&!memcmp(&before,&f,sizeof before));
  unsigned char saved[sizeof unaligned];memcpy(saved,unaligned,sizeof saved);
  const auto bad_scratch=invoke({maximum2,2},{maximum2,2},{reinterpret_cast<word*>(unaligned+1),4},4,{&c,count});++preflight_calls;
  CHECK(!bad_scratch&&bad_scratch.error()==error::invalid_argument&&!c.calls&&!memcmp(saved,unaligned,sizeof saved));
  stage="entire_declared_scratch_disjointness_including_unused_tail_zero_result";
  for(unsigned kind=0;kind<4;++kind){frame alias;seed(alias);alias.data[1]=alias.data[2]=alias.data[10]=alias.data[11]=1;
    const input a=kind==0?input{alias.data+2,2}:kind==1?input{alias.data+10,2}:kind==2?input{alias.data+1,2}:input{nullptr,0};
    const input b=kind==3?input{alias.data+10,2}:input{maximum2,2};
    rejected(a,b,{alias.data+2,12},6,error::invalid_argument,alias);
  }
  CHECK(invalid[0]==1&&!invalid[1]&&!all_zero[0]&&!all_zero[1]);
}
void zero_optout_boundary_and_carry_cap(){
  stage="zero_cases_keep_storage_untouched_and_emit_no_callbacks";
  frame f;seed(f);const frame before=f;counter c;
  const auto a=invoke({nullptr,0},{plus,3},{nullptr,0},0,{&c,count});
  const auto b=invoke({plus,3},{nullptr,0},{f.data+2,12},0,{&c,count});
  const auto z=invoke({nullptr,0},{nullptr,0},{f.data+2,12},0,{&c,count});
  CHECK(a&&!*a&&b&&!*b&&z&&!*z&&!c.calls&&!memcmp(&before,&f,sizeof f));
  stage="callback_optout_still_gives_exact17_word_sparse_product";
  const auto& wide=rows[9];const auto opt=invoke(wide.a,wide.b,{f.data+2,22},17);
  CHECK(opt&&*opt==17);expected_prefix(before,f,wide,wide.count);
  stage="disjoint_halfopen_boundary_allows_adjacent_input_and_output";
  frame adjacent;seed(adjacent);adjacent.data[0]=adjacent.data[1]=1;const frame original=adjacent;constexpr word pair[]{1,1};counter observed;
  const auto joined=invoke({adjacent.data,2},{pair,2},{adjacent.data+2,6},3,{&observed,count});
  CHECK(joined&&*joined==3&&observed.calls==12&&adjacent.data[0]==1&&adjacent.data[1]==1&&
    adjacent.data[2]==1&&adjacent.data[3]==2&&adjacent.data[4]==1&&!adjacent.data[5]);
  for(size_type i=6;i<64;++i)CHECK(adjacent.data[i]==original.data[i]);
  stage="nonzero_high_carry_result_cap_rejects_after_full_real_stream";
  const auto& dense=rows[7];frame limited;seed(limited);const frame initial=limited;meter charged{&dense};
  const auto rejected_result=invoke(dense.a,dense.b,{limited.data+2,8},3,{&charged,charge});
  CHECK(!rejected_result&&rejected_result.error()==error::result_limit&&!charged.denied&&charged.accepted==dense.count&&charged.seen==dense.count);
  expected_prefix(initial,limited,dense,dense.count);kind_counts(charged,dense,dense.count);
}
} // namespace
int main(){all_literals_and_every_denied_prefix();unchanged_preflight_and_full_scratch_alias();zero_optout_boundary_and_carry_cap();
  CHECK(preflight_calls==14&&calls==233);
  puts("natural sparse rows: 13 literal orientations,200 exact interrupted prefixes,14 preflights; zero-row carry,full scratch guards and17-word product: PASS");
}
