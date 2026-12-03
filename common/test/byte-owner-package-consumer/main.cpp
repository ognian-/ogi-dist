// Installed-only consumer; natural mode deliberately does not explicitly link
// memory. The compiled owner symbols must arrive through natural's PUBLIC edge.
#include <ogi/interval.hpp>
#include <stdio.h>
#if TEST_MODE_NUMBER != 0
#include <ogi/owned_byte_storage.hpp>
#include <stdlib.h>
#include <string.h>
#endif
#if TEST_MODE_NUMBER == 2
#include <ogi/owned_natural.hpp>
#endif

#if TEST_MODE_NUMBER != 0
namespace {
unsigned releases{};
void release(void*,void* p) noexcept {++releases;free(p);}
void* acquire(void*,ogi::size_t n) noexcept {return malloc(n);}
}
#endif
int main(){
  const ogi::uint32_t entries[]{3,5,7};ogi::span<const ogi::uint32_t> view{entries,3};
  if(view.count!=3||view[0]+view[1]+view[2]!=15)return 1;
#if TEST_MODE_NUMBER != 0
  {
    ogi::owned_byte_storage owner{{nullptr,release}};
    if(!owner.reserve_exact(13,0,{nullptr,acquire,nullptr})||owner.capacity_bytes()!=13)return 2;
    const unsigned char prefix[]{2,3,5,7,11};memcpy(owner.data(),prefix,5);
    if(!owner.reserve_exact(29,5,{nullptr,acquire,nullptr})||owner.capacity_bytes()!=29||memcmp(owner.data(),prefix,5))return 3;
    owner.reset();if(owner.data()||owner.capacity_bytes()||releases!=2)return 4;
  }
#endif
#if TEST_MODE_NUMBER == 2
  {
    ogi::owned_natural_words words{{nullptr,release}};
    ogi::natural_storage_call call{nullptr,acquire,nullptr,nullptr};
    const ogi::uint32_t input[]{17,0xffffffffu,29};ogi::size_t begin=99;
    if(!words.append({input,3},begin,call)||begin||words.size()!=3)return 5;
    if(!words.reserve_exact(19,call)||words.capacity()!=19)return 6;
    for(ogi::size_t i=0;i<3;++i)if(words.data()[i]!=input[i])return 7;
  }
  if(releases!=4)return 9;
  const ogi::uint32_t high[]{0xffffffffu},one[]{1};ogi::uint32_t out[2]{};
  const auto sum=ogi::natural_add({high,1},{one,1},{out,2},2);
  if(!sum||*sum!=2||out[0]||out[1]!=1)return 8;
#endif
  puts("C327 installed byte-owner consumer PASS");
}
