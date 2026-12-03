#include <ogi/bounded_natural.hpp>
#include <ogi/type_traits.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Run4 independent external original: NOT COMPILED OR RUN BY AUTHOR.
// The compiled kernel body is not an expected-value oracle.
namespace {
using word=ogi::uint32_t;
using size_type=ogi::size_t;
using input=ogi::span<const word>;
using output=ogi::span<word>;
using result=ogi::expected<size_type,ogi::natural_errc>;
using error=ogi::natural_errc;
using step=ogi::natural_step;
using operation=result (*)(input,input,output,size_type,ogi::natural_control) noexcept;
constexpr operation add=&ogi::natural_add,multiply=&ogi::natural_multiply;
constexpr size_type maximum=static_cast<size_type>(-1);
const char* stage="setup";
uint64_t calls{};
#define CHECK(x) do { if(!(x)) {fprintf(stderr,"bounded_natural:%d: %s stage=%s calls=%llu\n", \
 __LINE__,#x,stage,static_cast<unsigned long long>(calls));abort();} } while(false)
struct guarded {word data[24]{};};
void seed(guarded& g) {for(size_type i=0;i<24;++i)g.data[i]=0x6a000000u+word(i);}
void outside(const guarded& before,const guarded& after,size_type count) {
  for(size_type i=0;i<24;++i)if(i<2||i>=2+count)CHECK(before.data[i]==after.data[i]);
}
result invoke(operation fn,input a,input b,output scratch,size_type cap,
    ogi::natural_control control={}) {
  ++calls;return fn(a,b,scratch,cap,control);
}
void success(operation fn,input a,input b,size_type scratch_count,size_type cap,
    const word* wanted,size_type used) {
  CHECK(a.count<=16&&b.count<=16&&scratch_count<=20);
  word saved_a[16]{},saved_b[16]{};
  if(a.count)memcpy(saved_a,a.data,a.count*sizeof(word));
  if(b.count)memcpy(saved_b,b.data,b.count*sizeof(word));
  guarded g;seed(g);const guarded before=g;
  const auto got=invoke(fn,a,b,{scratch_count?g.data+2:nullptr,scratch_count},cap);
  CHECK(got&&*got==used);
  for(size_type i=0;i<used;++i)CHECK(g.data[2+i]==wanted[i]);
  if(used)CHECK(g.data[1+used]!=0);
  outside(before,g,scratch_count);
  if(a.count)CHECK(!memcmp(saved_a,a.data,a.count*sizeof(word)));
  if(b.count)CHECK(!memcmp(saved_b,b.data,b.count*sizeof(word)));
}
void preflight(operation fn,input a,input b,size_type scratch_count,size_type cap,error wanted) {
  guarded g;seed(g);const guarded before=g;
  const auto got=invoke(fn,a,b,{g.data+2,scratch_count},cap);
  CHECK(!got&&got.error()==wanted&&!memcmp(&before,&g,sizeof g));
}
void arithmetic_failure(operation fn,input a,input b,size_type scratch_count,size_type cap) {
  guarded g;seed(g);const guarded before=g;
  const auto got=invoke(fn,a,b,{g.data+2,scratch_count},cap);
  CHECK(!got&&got.error()==error::result_limit);
  // Scratch may contain an arithmetic prefix; no returned length is read.
  outside(before,g,scratch_count);
}
struct meter {
  size_type limit{maximum},accepted{},seen{};
  size_type kinds[4]{};bool denied{};
};
bool charge(void* context,step kind) noexcept {
  auto& m=*static_cast<meter*>(context);const unsigned index=static_cast<unsigned>(kind);
  CHECK(index<4);++m.seen;++m.kinds[index];
  if(m.accepted==m.limit){m.denied=true;return false;}
  ++m.accepted;return true;
}
size_type every_interruptible_prefix(operation fn,input a,input b,size_type scratch_count,
    size_type cap,const word* wanted,size_type used,step required) {
  guarded full;seed(full);const guarded original=full;meter complete;
  const auto got=invoke(fn,a,b,{full.data+2,scratch_count},cap,{&complete,charge});
  CHECK(got&&*got==used&&complete.seen==complete.accepted&&!complete.denied&&complete.accepted);
  CHECK(complete.kinds[static_cast<unsigned>(required)]>0);
  if(fn==multiply)CHECK(complete.kinds[static_cast<unsigned>(step::zero)]>0&&
    complete.kinds[static_cast<unsigned>(step::normalization)]>0);
  for(size_type i=0;i<used;++i)CHECK(full.data[2+i]==wanted[i]);
  outside(original,full,scratch_count);
  for(size_type prefix=0;prefix<complete.accepted;++prefix) {
    guarded g;seed(g);const guarded before=g;meter stopped;stopped.limit=prefix;
    const auto denied=invoke(fn,a,b,{g.data+2,scratch_count},cap,{&stopped,charge});
    CHECK(!denied&&denied.error()==error::interrupted&&stopped.denied&&
      stopped.accepted==prefix&&stopped.seen==prefix+1);
    // The first denied step cannot have changed scratch. Later accepted
    // steps may have done so; only the outer guards must remain unchanged.
    if(!prefix)CHECK(!memcmp(&before,&g,sizeof g));
    outside(before,g,scratch_count);
  }
  printf("bounded_natural complete_steps=%llu interrupted_prefixes=%llu\n",
    static_cast<unsigned long long>(complete.accepted),
    static_cast<unsigned long long>(complete.accepted));
  return complete.accepted;
}

void literal_arithmetic() {
  stage="literal_zero_carry_square_and_wide_values";
  word one[]{1},two[]{2},all[]{0xffffffffu};
  constexpr word three[]{3},carry[]{0,1},twice_plus[]{2,0,2};
  word plus[]{1,0,1};constexpr word square[]{1,0,2,0,1};
  word long_carry[]{0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,
    0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu};
  constexpr word power256[]{0,0,0,0,0,0,0,0,1};
  word power257[]{0,0,0,0,0,0,0,0,2};
  constexpr word power258[]{0,0,0,0,0,0,0,0,4};
  success(add,{nullptr,0},{nullptr,0},0,0,nullptr,0);
  success(multiply,{nullptr,0},{one,1},0,0,nullptr,0);
  success(multiply,{one,1},{nullptr,0},0,0,nullptr,0);
  success(add,{nullptr,0},{one,1},2,1,one,1);
  success(add,{one,1},{two,1},2,1,three,1);
  success(add,{all,1},{one,1},2,2,carry,2);
  success(add,{long_carry,8},{one,1},9,9,power256,9);
  success(multiply,{plus,3},{plus,3},6,5,square,5);
  success(multiply,{power257,9},{two,1},10,9,power258,9);
  // Input/input aliasing is allowed; both full inputs are protected.
  success(add,{plus,3},{plus,3},4,3,twice_plus,3);
  word overlapping[]{1,2,3};constexpr word overlap_sum[]{3,5};
  success(add,{overlapping,2},{overlapping+1,2},3,2,overlap_sum,2);
  CHECK(one[0]==1&&two[0]==2&&all[0]==0xffffffffu&&plus[0]==1&&plus[1]==0&&plus[2]==1);
  stage="normalized_width_limit_is_not_scratch_upper_bound";
  arithmetic_failure(add,{all,1},{one,1},2,1);
  arithmetic_failure(multiply,{plus,3},{plus,3},6,4);
  arithmetic_failure(multiply,{plus,3},{plus,3},6,1);
  CHECK(all[0]==0xffffffffu&&one[0]==1&&plus[0]==1&&plus[1]==0&&plus[2]==1);
}

void metadata_scratch_and_alias_preflight() {
  stage="malformed_metadata_and_insufficient_scratch_before_writes";
  word one[]{1},plus[]{1,0,1},unnormalized[]{1,0},nonempty_zero[]{0};
  preflight(add,{nullptr,1},{one,1},4,4,error::invalid_argument);
  preflight(multiply,{one,1},{nullptr,1},4,4,error::invalid_argument);
  preflight(add,{unnormalized,2},{one,1},4,4,error::invalid_argument);
  preflight(multiply,{nonempty_zero,1},{one,1},4,4,error::invalid_argument);
  preflight(add,{one,1},{one,1},1,2,error::insufficient_scratch);
  preflight(multiply,{plus,3},{plus,3},5,5,error::insufficient_scratch);
  stage="full_scratch_disjointness_including_unused_tail";
  for(unsigned kind=0;kind<3;++kind) {
    guarded g;seed(g);g.data[2]=1;g.data[10]=1;const guarded before=g;
    const input source=kind==0?input{g.data+2,1}:kind==1?input{g.data+10,1}:input{g.data+1,2};
    const output scratch=kind==2?output{g.data+2,4}:output{g.data+2,12};
    const auto got=invoke(add,source,{one,1},scratch,16);
    CHECK(!got&&got.error()==error::invalid_argument&&!memcmp(&before,&g,sizeof g));
  }
  stage="sized_pointer_overflow_is_not_payload_readability_validation";
  guarded g;seed(g);const guarded before=g;
  const auto null_scratch=invoke(add,{one,1},{one,1},{nullptr,2},2);
  CHECK(!null_scratch&&null_scratch.error()==error::invalid_argument);
  constexpr auto address_max=static_cast<ogi::uintptr_t>(-1);
  constexpr auto aligned_end=address_max-address_max%static_cast<ogi::uintptr_t>(alignof(word));
  const auto* impossible=reinterpret_cast<const word*>(aligned_end);
  preflight(add,{impossible,2},{one,1},4,4,error::invalid_argument);
  preflight(add,{one,maximum/sizeof(word)+1},{one,1},4,4,error::invalid_argument);
  const auto address_overflow=invoke(add,{one,1},{one,1},
    {reinterpret_cast<word*>(aligned_end),2},2);
  CHECK(!address_overflow&&address_overflow.error()==error::invalid_argument);
  const auto size_overflow=invoke(add,{one,1},{one,1},{g.data+2,maximum/sizeof(word)+1},2);
  CHECK(!size_overflow&&size_overflow.error()==error::invalid_argument&&!memcmp(&before,&g,sizeof g));
  CHECK(one[0]==1&&plus[0]==1&&plus[1]==0&&plus[2]==1&&
    unnormalized[0]==1&&!unnormalized[1]&&!nonempty_zero[0]);
}

void interruption_is_before_each_actual_step() {
  stage="all_actual_callback_prefixes_without_private_order_assumptions";
  word all[]{0xffffffffu,0xffffffffu},one[]{1},plus[]{1,0,1};
  constexpr word carry[]{0,0,1},square[]{1,0,2,0,1};
  const auto add_steps=every_interruptible_prefix(add,{all,2},{one,1},3,3,carry,3,step::arithmetic);
  const auto multiply_steps=every_interruptible_prefix(multiply,{plus,3},{plus,3},6,5,square,5,step::product);
  CHECK(all[0]==0xffffffffu&&all[1]==0xffffffffu&&one[0]==1&&plus[0]==1&&plus[1]==0&&plus[2]==1);
  //30 fixed calls plus one interrupted call per actual accepted callback in
  // each complete literal operation. These are API calls, not child processes.
  CHECK(calls==30+add_steps+multiply_steps);
}
} // namespace

int main() {
  literal_arithmetic();metadata_scratch_and_alias_preflight();
  interruption_is_before_each_actual_step();
  puts("bounded natural literal arithmetic, preflight, alias boundaries and actual interruption prefixes: PASS");
}
