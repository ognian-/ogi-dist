#include <ogi/new.hpp>
#include <ogi/expected.hpp>
#include <ogi/bounded_natural.hpp>
#include <ogi/type_traits.hpp>
#include <stdio.h>
#include <stdlib.h>

// Independent scalar literals; no arithmetic body, pointers or allocator oracle.
namespace {
using size_type=ogi::size_t;
using plan=ogi::natural_size_plan;
using error=ogi::natural_errc;
using result=ogi::expected<plan,error>;
using operation=result (*)(size_type,size_type) noexcept;
constexpr operation add=&ogi::natural_add_size_plan,multiply=&ogi::natural_multiply_size_plan;
static_assert(ogi::is_same_v<decltype(&ogi::natural_add_size_plan),operation>);
static_assert(ogi::is_same_v<decltype(&ogi::natural_multiply_size_plan),operation>);
constexpr size_type maximum=~size_type{0},lower_half=maximum/2,upper_half=lower_half+1;
size_type calls{},successes{},rejections{};
#define CHECK(x) do {if(!(x)){fprintf(stderr,"natural_size_plan:%d %s calls=%llu\n", \
  __LINE__,#x,(unsigned long long)calls);abort();}}while(false)
struct accepted {size_type a,b,scratch,minimum;};
struct denied {size_type a,b;};
void success(operation fn,const accepted& row) {
  ++calls;const auto actual=fn(row.a,row.b);CHECK(actual);
  const plan value=*actual;CHECK(value.scratch_limbs==row.scratch&&value.minimum_result_limbs==row.minimum);
  ++successes;
}
void failure(operation fn,const denied& row) {
  ++calls;const auto actual=fn(row.a,row.b);
  CHECK(!actual&&actual.error()==error::invalid_argument);++rejections;
  // No plan/length is read from an unexpected result.
}
void addition() {
  // The spare carry word is not an exact normalized-result width or a cap.
  const accepted rows[]{
    {0,0,0,0},{0,1,2,1},{1,0,2,1},{1,1,2,1},
    {2,5,6,5},{5,2,6,5},
    {0,maximum-1,maximum,maximum-1},{maximum-1,0,maximum,maximum-1},
    {maximum-1,maximum-1,maximum,maximum-1},{1,maximum-1,maximum,maximum-1}
  };
  for(const auto& row:rows)success(add,row);
  const denied overflow[]{ {maximum,0},{0,maximum},{maximum,1},{1,maximum},{maximum,maximum} };
  for(const auto& row:overflow)failure(add,row);
}
void multiplication() {
  // Zero x SIZE_MAX is a scalar zero plan; no fabricated huge span is supplied.
  const accepted rows[]{
    {0,0,0,0},{0,1,0,0},{1,0,0,0},{0,maximum,0,0},{maximum,0,0,0},
    {1,1,2,1},{2,5,7,6},{5,2,7,6},{3,3,6,5},
    {1,maximum-1,maximum,maximum-1},{maximum-1,1,maximum,maximum-1},
    {lower_half,upper_half,maximum,maximum-1},{upper_half,lower_half,maximum,maximum-1}
  };
  for(const auto& row:rows)success(multiply,row);
  // True addition overflow requires two positive lengths; zero+MAX does not overflow.
  const denied overflow[]{ {maximum,1},{1,maximum},{maximum,maximum},
    {maximum-1,2},{2,maximum-1},{upper_half,upper_half} };
  for(const auto& row:overflow)failure(multiply,row);
}
} // namespace
int main() {
  addition();multiplication();CHECK(calls==34&&successes==23&&rejections==11);
  puts("natural size plan:34 literal calls, zero-first multiplication and checked size boundaries: PASS");
}
