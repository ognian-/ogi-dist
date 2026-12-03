#include <ogi/bounded_natural.hpp>
#include <stdio.h>

// Independent installed-component literal consumer. ROOT executes only after
// source-first/original review/install gates. No build-tree header dependency.
int main() {
  using word=ogi::uint32_t;
  const word plus[]{1,0,1},expected[]{1,0,2,0,1};word scratch[6]{};
  const auto square=ogi::natural_multiply({plus,3},{plus,3},{scratch,6},5);
  if(!square||*square!=5)return 1;
  for(ogi::size_t i=0;i<5;++i)if(scratch[i]!=expected[i])return 2;
  const word high[]{0xffffffffu},one[]{1};word carry[2]{};
  const auto sum=ogi::natural_add({high,1},{one,1},{carry,2},2);
  if(!sum||*sum!=2||carry[0]||carry[1]!=1)return 3;
  const auto zero=ogi::natural_add({nullptr,0},{nullptr,0},{nullptr,0},0);
  if(!zero||*zero)return 4;
  puts("installed natural component literal PASS");
}
