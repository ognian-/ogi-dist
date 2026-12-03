#include <ogi/storage_geometry.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Independent U296 public-contract original. No selected new geometry header,
// C frontend or Native backend body/diff was read by this author. ROOT alone
// installs/builds/runs after its all-production source-first barrier.
namespace {
using ogi::address_range;
using u64 = ogi::uint64_t;
using uptr = ogi::uintptr_t;
constexpr uptr M = ~uptr{0};
constexpr u64 U = ~u64{0};
static_assert(sizeof(uptr) <= sizeof(u64) && M >= 1024);
static_assert(ogi::is_same_v<uptr,::uintptr_t>);
static_assert(ogi::is_same_v<u64,::uint64_t>);
using checker = bool (*)(const void*,u64,u64,u64,address_range&) noexcept;
static_assert(ogi::is_same_v<decltype(&ogi::checked_storage_range),checker>);
static_assert(noexcept(ogi::address_ranges_overlap(address_range{},address_range{})));
static_assert(ogi::address_ranges_overlap({2,7},{3,4}));
static_assert(ogi::address_ranges_overlap({2,7},{2,7}));
static_assert(!ogi::address_ranges_overlap({2,7},{7,9}));
static_assert(!ogi::address_ranges_overlap({4,4},{2,7}));
static_assert(!ogi::address_ranges_overlap({7,2},{2,7}));
static_assert(!ogi::address_ranges_overlap({},{2,7}));
static_assert(ogi::address_ranges_overlap({M-7,M},{M-1,M}));

const char* stage = "setup";
u64 range_cases{},range_success{},range_failure{},overlap_cases{},intersections{},canary_cases{},narrow_cases{};
#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr,"storage_geometry:%d %s stage=%s\n",__LINE__,#x,stage); abort(); \
} } while (false)

struct guarded_output {
  u64 before[2]{0x123456789abcdef0ULL,0xfedcba9876543210ULL};
  address_range value{17,29};
  u64 after[2]{0x55aa55aa55aa55aaULL,0xaa55aa55aa55aa55ULL};
};
void range(const void* data,u64 count,u64 width,u64 alignment,bool expected,
           uptr first=0,uptr last=0) {
  // A fresh nonempty sentinel on EVERY call makes failed-output clearing
  // observable even across repeated failures with identical expected status.
  guarded_output out{};
  const bool got=ogi::checked_storage_range(data,count,width,alignment,out.value);
  CHECK(got==expected);
  CHECK(out.value.begin==first && out.value.end==last);
  CHECK(out.before[0]==0x123456789abcdef0ULL && out.before[1]==0xfedcba9876543210ULL);
  CHECK(out.after[0]==0x55aa55aa55aa55aaULL && out.after[1]==0xaa55aa55aa55aa55ULL);
  ++range_cases; if (got) ++range_success; else ++range_failure;
}
const void* numeric(uptr address) {
  return address ? reinterpret_cast<const void*>(address) : nullptr;
}
void overlap(address_range a,address_range b,bool expected) {
  const bool got=ogi::address_ranges_overlap(a,b);
  CHECK(got==expected); ++overlap_cases; if (got) ++intersections;
}

void literal_ranges() {
  stage="literal empty,metadata,alignment,product and endpoint boundaries";
  struct example { uptr address; u64 count,width,alignment; bool accepted; uptr begin,end; };
  constexpr u64 third=u64(M)/3;
  const example examples[]{
    {0,0,0,0,true,0,0},
    {0,0,U,U,true,0,0},
    {1,0,U,0,true,0,0},
    {M,0,U,U,true,0,0},
    {97,0,0,3,true,0,0},
    {0,1,1,1,false,0,0},
    {8,1,0,1,false,0,0},
    {8,1,1,0,false,0,0},
    {8,1,0,0,false,0,0},
    {96,2,3,3,true,96,102},
    {97,2,3,3,false,0,0},
    {128,3,4,8,true,128,140},
    {1,1,1,1,true,1,2},
    {M-8,1,8,1,true,M-8,M},
    {M-7,1,8,1,false,0,0},
    {M,1,1,1,false,0,0},
    {1,u64(M)-1,1,1,true,1,M},
    {1,u64(M),1,1,false,0,0},
    {1,U,2,1,false,0,0},
    {1,2,U,1,false,0,0},
    {1,1,U,1,false,0,0},
    {1,1,1,U,false,0,0},
    {1,third+1,3,1,false,0,0},
    {1,third-1,3,1,true,1,uptr(1+3*(third-1))},
    {uptr(M & ~uptr{7}),1,8,8,false,0,0},
  };
  for (const auto& x:examples)
    range(numeric(x.address),x.count,x.width,x.alignment,x.accepted,x.begin,x.end);
  if constexpr (sizeof(uptr)<sizeof(u64)) {
    // Only exercised on an actually narrower target, never represented as
    // 32-bit native evidence from this test's ordinary 64-bit execution.
    constexpr u64 too_wide=u64(M)+1;
    range(numeric(1),too_wide,1,1,false); ++narrow_cases;
    range(numeric(1),1,too_wide,1,false); ++narrow_cases;
    range(numeric(1),1,1,too_wide,false); ++narrow_cases;
    range(numeric(1),0,too_wide,too_wide,true); ++narrow_cases;
  }
}

void independent_small_extent_oracle() {
  stage="bounded arithmetic extent and enumerated-divisor oracle";
  // This model never needs overflow guards: extent<=16 and endpoint<=31.
  // Alignment uses membership in an enumerated set of multiples, not the
  // production modulo/division guard sequence. Synthetic numeric addresses
  // are passed ONLY to this pure geometry API, never dereferenced.
  for (uptr address=0;address<16;++address)
    for (u64 count=0;count<5;++count)
      for (u64 width=0;width<5;++width)
        for (u64 alignment=0;alignment<6;++alignment) {
          bool multiple{};
          if (alignment) for (u64 k=0;k<=31;++k)
            multiple |= k*alignment==u64(address);
          const bool accepted=!count || (address && width && alignment && multiple);
          const uptr first=accepted && count?address:0;
          const uptr last=accepted && count?uptr(address+count*width):0;
          range(numeric(address),count,width,alignment,accepted,first,last);
        }
}

struct alignas(16) row { u64 first,second; };
void real_storage_canaries() {
  stage="actual constructed aligned row array and payload canaries";
  struct owned { u64 before[2]; row rows[5]; u64 after[2]; } data{};
  data.before[0]=0xabcdef0123456789ULL; data.before[1]=0x0102030405060708ULL;
  data.after[0]=0x8877665544332211ULL; data.after[1]=0xff00aa55cc33ee77ULL;
  for (u64 i=0;i<5;++i) data.rows[i]={100+i,0xffff000000000000ULL+i*17};
  unsigned char saved[sizeof data]; memcpy(saved,&data,sizeof data);
  const auto unchanged=[&] { CHECK(!memcmp(saved,&data,sizeof data)); ++canary_cases; };
  const auto first=reinterpret_cast<uptr>(data.rows);
  const auto end=reinterpret_cast<uptr>(data.rows+5);
  range(data.rows,5,sizeof(row),alignof(row),true,first,end); unchanged();
  range(data.rows+2,2,sizeof(row),alignof(row),true,
        reinterpret_cast<uptr>(data.rows+2),reinterpret_cast<uptr>(data.rows+4)); unchanged();
  range(data.rows+4,1,sizeof(row),alignof(row),true,
        reinterpret_cast<uptr>(data.rows+4),end); unchanged();
  range(data.rows+2,0,0,0,true); unchanged();
  const auto* misaligned=reinterpret_cast<const unsigned char*>(data.rows)+1;
  range(misaligned,1,sizeof(row),alignof(row),false); unchanged();
}

void literal_overlap_table() {
  stage="literal half-open overlap including empty,reversed and high endpoints";
  struct example { address_range a,b; bool intersects; };
  const example examples[]{
    {{1,4},{4,8},false},{{1,4},{5,8},false},{{1,4},{1,4},true},
    {{1,8},{3,4},true},{{3,4},{1,8},true},{{1,5},{4,9},true},
    {{5,5},{1,9},false},{{1,9},{5,5},false},{{9,1},{1,9},false},
    {{0,0},{0,0},false},{{0,1},{0,1},true},{{0,1},{1,2},false},
    {{M-8,M},{M-1,M},true},{{M-8,M-1},{M-1,M},false},
    {{M,M},{M-8,M},false},{{M,M-8},{M-8,M},false},
  };
  for (const auto& x:examples) {
    overlap(x.a,x.b,x.intersects); overlap(x.b,x.a,x.intersects);
  }
}
unsigned occupied_cells(address_range x) {
  // Independent finite-set interpretation: seven endpoints delimit six byte
  // cells. Reversed and empty ranges simply contain no cells.
  unsigned bits{};
  for (uptr cell=0;cell<6;++cell)
    if (cell>=x.begin && cell<x.end) bits|=1u<<unsigned(cell);
  return bits;
}
void independent_overlap_set_oracle() {
  stage="all49 small intervals against independent byte-set intersection";
  for (uptr a=0;a<7;++a) for (uptr b=0;b<7;++b)
    for (uptr c=0;c<7;++c) for (uptr d=0;d<7;++d) {
      const address_range left{a,b},right{c,d};
      const bool intersects=(occupied_cells(left)&occupied_cells(right))!=0;
      overlap(left,right,intersects);
    }
}
} // namespace

int main() {
  literal_ranges(); independent_small_extent_oracle(); real_storage_canaries();
  literal_overlap_table(); independent_overlap_set_oracle();
  CHECK(range_cases==2430+narrow_cases && overlap_cases==2433 && canary_cases==5);
  CHECK(narrow_cases==0 || narrow_cases==4);
  CHECK(range_success==1023+narrow_cases/4 && range_failure==1407+3*(narrow_cases/4));
  CHECK(intersections==313 && range_success+range_failure==range_cases);
  printf("storage_geometry range_cases=%llu successes=%llu failures=%llu overlap_cases=%llu intersections=%llu payload_canaries=%llu narrower_uintptr_cases=%llu PASS; numerical geometry only,no mapped-memory or ownership certificate\n",
    static_cast<unsigned long long>(range_cases),static_cast<unsigned long long>(range_success),
    static_cast<unsigned long long>(range_failure),static_cast<unsigned long long>(overlap_cases),static_cast<unsigned long long>(intersections),
    static_cast<unsigned long long>(canary_cases),static_cast<unsigned long long>(narrow_cases));
}
