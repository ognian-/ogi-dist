#pragma once

#include <ogi/interval.hpp>

namespace ogi {

struct sha256_digest { uint8_t bytes[32]{}; };

namespace sha256_detail {

inline constexpr uint32_t constants[]{
  0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
  0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
  0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
  0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
  0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
  0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
  0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
  0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

constexpr uint32_t rotate_right(uint32_t value,unsigned shift) noexcept {
  return (value>>shift)|(value<<(32-shift));
}

constexpr void compress(uint32_t (&state)[8],const uint8_t* block) noexcept {
  uint32_t words[64]{};
  for(size_t i=0;i<16;++i){
    const auto* bytes=block+i*4;
    words[i]=(uint32_t(bytes[0])<<24)|(uint32_t(bytes[1])<<16)|(uint32_t(bytes[2])<<8)|bytes[3];
  }
  for(size_t i=16;i<64;++i){
    const auto x=words[i-15],y=words[i-2];
    words[i]=words[i-16]+(rotate_right(x,7)^rotate_right(x,18)^(x>>3))+words[i-7]+
      (rotate_right(y,17)^rotate_right(y,19)^(y>>10));
  }
  auto a=state[0],b=state[1],c=state[2],d=state[3],e=state[4],f=state[5],g=state[6],h=state[7];
  for(size_t i=0;i<64;++i){
    const auto t1=h+(rotate_right(e,6)^rotate_right(e,11)^rotate_right(e,25))+((e&f)^(~e&g))+constants[i]+words[i];
    const auto t2=(rotate_right(a,2)^rotate_right(a,13)^rotate_right(a,22))+((a&b)^(a&c)^(b&c));
    h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
  }
  state[0]+=a;state[1]+=b;state[2]+=c;state[3]+=d;
  state[4]+=e;state[5]+=f;state[6]+=g;state[7]+=h;
}

} // namespace sha256_detail

// One-shot SHA-256 with the standard big-endian wire digest. No allocation.
// Reject a nonempty null input or a length whose bit count cannot fit the
// SHA-256 length field. Failure leaves the caller's digest unchanged.
[[nodiscard]] constexpr bool sha256(span<const uint8_t> bytes,sha256_digest& digest) noexcept {
  if((bytes.size()&&!bytes.data)||bytes.size()>uint64_t(-1)/8)return false;
  uint32_t state[]{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  size_t offset{};
  for(;bytes.size()-offset>=64;offset+=64)
    sha256_detail::compress(state,bytes.data+offset);
  const auto remainder=bytes.size()-offset;
  uint8_t tail[128]{};
  for(size_t i=0;i<remainder;++i)tail[i]=bytes[offset+i];
  tail[remainder]=0x80;
  const auto padded=remainder<56?64u:128u;
  const auto bits=uint64_t(bytes.size())*8;
  for(unsigned i=0;i<8;++i)tail[padded-1-i]=uint8_t(bits>>(8*i));
  sha256_detail::compress(state,tail);
  if(padded==128)sha256_detail::compress(state,tail+64);
  for(size_t i=0;i<8;++i){
    for(unsigned j=0;j<4;++j)digest.bytes[4*i+j]=uint8_t(state[i]>>(24-8*j));
  }
  return true;
}

} // namespace ogi
