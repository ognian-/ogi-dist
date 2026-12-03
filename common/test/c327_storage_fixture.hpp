#pragma once
#include <ogi/owned_byte_storage.hpp>
#include <ogi/owned_natural.hpp>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

namespace c327_storage {
inline const char* phase="setup";inline unsigned assertions{};
[[noreturn]] inline void fail(const char* x,int line) noexcept {fprintf(stderr,"C327 backing-original:%d %s phase=%s\n",line,x,phase);abort();}
#define C327_STORAGE_CHECK(x) do{++::c327_storage::assertions;if(!(x))::c327_storage::fail(#x,__LINE__);}while(false)
struct allocation {unsigned char* base{};void* data{};size_t bytes{};};
// This provider's 16-byte guards are test overhead. Only the exact extent
// requested by the owner contributes to the visible live/peak byte oracle.
struct heap {
  allocation blocks[32]{};size_t live{},peak{},acquisitions{},releases{},requests{},last_request{};
  char events[256]{};size_t event_count{};bool refuse{};
  void* newest{};ogi::owned_byte_storage const* observe_empty{};
  void event(char e) noexcept {C327_STORAGE_CHECK(event_count+1<sizeof events);events[event_count++]=e;events[event_count]=0;}
  void clear_events() noexcept {event_count=0;events[0]=0;}
  bool contains(void const* p) const noexcept {if(!p)return false;for(const auto& b:blocks)if(b.data==p)return true;return false;}
  void* get(size_t bytes) noexcept {
    ++requests;last_request=bytes;event(refuse?'F':'A');if(refuse)return nullptr;
    C327_STORAGE_CHECK(bytes&&bytes<=SIZE_MAX-32);auto* p=static_cast<unsigned char*>(malloc(bytes+32));C327_STORAGE_CHECK(p);
    memset(p,0x37,16);memset(p+16,0xa5,bytes);memset(p+16+bytes,0x79,16);
    for(auto& b:blocks)if(!b.base){b={p,p+16,bytes};newest=b.data;live+=bytes;if(live>peak)peak=live;++acquisitions;return b.data;}
    C327_STORAGE_CHECK(false);return nullptr;
  }
  void put(void* pointer) noexcept {
    C327_STORAGE_CHECK(pointer);
    if(observe_empty)C327_STORAGE_CHECK(!observe_empty->data()&&!observe_empty->capacity_bytes());
    for(auto& b:blocks)if(b.data==pointer){
      for(unsigned i=0;i<16;++i)C327_STORAGE_CHECK(b.base[i]==0x37&&b.base[16+b.bytes+i]==0x79);
      event('R');live-=b.bytes;++releases;free(b.base);b={};return;
    }C327_STORAGE_CHECK(false);
  }
  static void release(void* context,void* pointer) noexcept {static_cast<heap*>(context)->put(pointer);}
  ogi::byte_storage_release byte_release() noexcept {return {this,release};}
  ogi::natural_storage_release natural_release() noexcept {return {this,release};}
  ~heap(){C327_STORAGE_CHECK(!live&&acquisitions==releases);}
};
struct byte_call {
  heap& provider;bool alive=true;size_t observed{},copied{};
  void const* old{};unsigned char prefix[128]{};size_t expected_live{};
  static void* allocate(void* context,size_t bytes) noexcept {auto& c=*static_cast<byte_call*>(context);C327_STORAGE_CHECK(c.alive);return c.provider.get(bytes);}
  static void observe(void* context,size_t bytes) noexcept {
    auto& c=*static_cast<byte_call*>(context);C327_STORAGE_CHECK(c.alive&&bytes==c.expected_live);c.provider.event('O');++c.observed;c.copied+=bytes;
    if(c.old)C327_STORAGE_CHECK(c.provider.contains(c.old));
    C327_STORAGE_CHECK(c.provider.newest&&c.provider.contains(c.provider.newest));
    const auto* p=static_cast<const unsigned char*>(c.provider.newest);
    for(size_t i=0;i<bytes;++i)C327_STORAGE_CHECK(p[i]==c.prefix[i]);
    for(size_t i=bytes;i<c.provider.last_request;++i)C327_STORAGE_CHECK(p[i]==0xa5);
  }
  ogi::byte_storage_call call() noexcept {return {this,allocate,observe};}
};
inline void resource_error(ogi::expected<void,ogi::resource_errc> result,ogi::resource_errc e) noexcept {C327_STORAGE_CHECK(!result&&result.error()==e);}
inline void natural_error(ogi::expected<void,ogi::natural_storage_errc> result,ogi::natural_storage_errc e) noexcept {C327_STORAGE_CHECK(!result&&result.error()==e);}
inline void bytes(void const* p,const unsigned char* wanted,size_t n) noexcept {C327_STORAGE_CHECK(p);for(size_t i=0;i<n;++i)C327_STORAGE_CHECK(static_cast<const unsigned char*>(p)[i]==wanted[i]);}
inline void words(ogi::span<const uint32_t> p,const uint32_t* wanted,size_t n) noexcept {C327_STORAGE_CHECK(p.count==n);for(size_t i=0;i<n;++i)C327_STORAGE_CHECK(p[i]==wanted[i]);}
}
