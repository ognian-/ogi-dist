#include <ogi/new.hpp>
#include <ogi/expected.hpp>
#include <ogi/resource.hpp>
#include <ogi/format.hpp>
#include <ogi/type_traits.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Literal public-API originals: no private factory/helper or formatter oracle.
namespace {
using size_type=ogi::size_t;
using value_type=ogi::uint64_t;
using error=ogi::resource_errc;
using result=ogi::expected<size_type,error>;
using operation=result (*)(char*,size_type,value_type) noexcept;
constexpr operation decimal=&ogi::try_format_decimal_u64;
static_assert(ogi::is_same_v<decltype(&ogi::try_format_decimal_u64),operation>);
constexpr value_type maximum=~value_type{0};
size_type calls{},successes{},short_failures{},null_failures{};
#define CHECK(x) do {if(!(x)){fprintf(stderr,"try_decimal:%d %s calls=%llu\n", \
  __LINE__,#x,(unsigned long long)calls);abort();}}while(false)
struct guarded {char bytes[40];};
struct literal {value_type value;const char* text;size_type width;};
constexpr literal rows[]{
  {0,"0",1},{1,"1",1},{9,"9",1},{10,"10",2},{99,"99",2},{100,"100",3},
  {999,"999",3},{1000,"1000",4},{999999999,"999999999",9},{1000000000,"1000000000",10},
  {4294967295ULL,"4294967295",10},{4294967296ULL,"4294967296",10},
  {9223372036854775807ULL,"9223372036854775807",19},
  {9223372036854775808ULL,"9223372036854775808",19},
  {9999999999999999999ULL,"9999999999999999999",19},
  {10000000000000000000ULL,"10000000000000000000",20},
  {1234567890123456789ULL,"1234567890123456789",19},
  {maximum,"18446744073709551615",20}
};
void seed(guarded& g) {
  for(size_type i=0;i<sizeof g.bytes;++i)g.bytes[i]=char('A'+i%26);
  g.bytes[0]=g.bytes[7]=g.bytes[39]=0;
}
result invoke(char* destination,size_type capacity,value_type value) {
  ++calls;return decimal(destination,capacity,value);
}
void success(const literal& row,size_type capacity) {
  guarded g;seed(g);CHECK(capacity<=sizeof g.bytes-4&&capacity>=row.width);
  // A new NUL immediately after the digits would overwrite this nonzero byte.
  g.bytes[4+row.width]='!';g.bytes[4+row.width+2]=0;
  const guarded before=g;const auto actual=invoke(g.bytes+4,capacity,row.value);
  CHECK(actual&&*actual==row.width);
  for(size_type i=0;i<sizeof g.bytes;++i) {
    if(i>=4&&i<4+row.width)CHECK(g.bytes[i]==row.text[i-4]);
    else CHECK(g.bytes[i]==before.bytes[i]);
  }
  ++successes;
}
void insufficient(value_type value,size_type capacity) {
  guarded g;seed(g);CHECK(capacity<=sizeof g.bytes-4);const guarded before=g;
  const auto actual=invoke(g.bytes+4,capacity,value);
  CHECK(!actual&&actual.error()==error::insufficient_bytes&&!memcmp(before.bytes,g.bytes,sizeof g.bytes));
  ++short_failures;
}
void null_region(value_type value,size_type capacity) {
  const auto actual=invoke(nullptr,capacity,value);
  CHECK(!actual&&actual.error()==error::invalid_region);++null_failures;
}
} // namespace
int main() {
  for(const auto& row:rows) {
    success(row,row.width);success(row,28);
    insufficient(row.value,row.width-1);
  }
  // Nonnull zero/one-byte regions cannot partially publish the20-digit maximum.
  insufficient(maximum,0);insufficient(maximum,1);
  // Null-region priority precedes insufficient capacity and value staging.
  null_region(0,0);null_region(maximum,0);null_region(maximum,1);
  null_region(0,20);null_region(maximum,20);
  CHECK(calls==61&&successes==36&&short_failures==20&&null_failures==5);
  puts("decimal u64:61 literal exact/spare/short/null calls; whole-array strong failure and noNUL: PASS");
}
