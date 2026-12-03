#include <ogi/memory.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using ogi::uint8_t;
using ogi::uint16_t;
using ogi::uint32_t;
using ogi::uint64_t;
using ogi::uintptr_t;

#include <ogi/test.hpp>

// ── basic typed allocation ──────────────────────────────────────────

static void test_alloc_single() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  auto* p = arena.alloc<uint32_t>(42u);
  CHECK(p != nullptr);
  CHECK(*p == 42u);
  CHECK(arena.used() > 0);

  auto* q = arena.alloc<uint64_t>(123456789ULL);
  CHECK(q != nullptr);
  CHECK(*q == 123456789ULL);

  printf("  alloc_single: ok\n");
}

// ── array allocation ────────────────────────────────────────────────

static void test_alloc_array() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  auto* arr = arena.alloc_array<uint32_t>(100);
  CHECK(arr != nullptr);

  for (uint32_t i = 0; i < 100; ++i) arr[i] = i * 7;
  for (uint32_t i = 0; i < 100; ++i) CHECK(arr[i] == i * 7);

  // Zero-count returns nullptr
  auto* z = arena.alloc_array<uint32_t>(0);
  CHECK(z == nullptr);

  printf("  alloc_array: ok\n");
}

static void test_alloc_array_overflow_is_pre_mutation() {
  alignas(64) ogi::byte storage[64]{};
  ogi::bump_allocator<64> arena{
      ogi::writable_memory<64>{storage, sizeof(storage)}};
  auto before = arena.used();
  auto overflowing = static_cast<ogi::uint64_t>(~ogi::size_t{0} /
                                                sizeof(ogi::uint64_t)) + 1;
  auto* p = arena.alloc_array<ogi::uint64_t>(overflowing);
  CHECK(p == nullptr);
  CHECK(arena.used() == before);

  auto* q = arena.alloc<ogi::uint64_t>(42);
  CHECK(q != nullptr);
  CHECK(*q == 42);
  printf("  alloc_array_overflow_is_pre_mutation: ok\n");
}

// ── alignment ───────────────────────────────────────────────────────

static void test_alignment() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  // Allocate a single byte to misalign the cursor
  auto* b = arena.alloc_array<uint8_t>(1);
  CHECK(b != nullptr);
  *b = 0xFF;

  // Next allocation of a uint64_t must be 8-byte aligned
  auto* q = arena.alloc<uint64_t>(0xDEADBEEFCAFEULL);
  CHECK(q != nullptr);
  CHECK(reinterpret_cast<uintptr_t>(q) % alignof(uint64_t) == 0);
  CHECK(*q == 0xDEADBEEFCAFEULL);

  // Array of 16-byte aligned structs
  struct alignas(16) big { char data[16]; };
  auto* a = arena.alloc_array<big>(4);
  CHECK(a != nullptr);
  CHECK(reinterpret_cast<uintptr_t>(a) % 16 == 0);

  printf("  alignment: ok\n");
}

// ── ChainAllocator interface ────────────────────────────────────────

static void test_chain_allocator_interface() {
  ogi::mapped_region<32> region{ogi::size_t{1} << 16};
  ogi::bump_allocator<32> arena{region.as_span()};

  // Verify the concept is satisfied
  static_assert(ogi::ChainAllocator<ogi::bump_allocator<32>>);

  auto seg = arena.allocate(256);
  CHECK(seg.data != nullptr);
  CHECK(seg.count == 256);

  // Write through the segment
  ::memset(seg.data, 0xAB, seg.count);

  // deallocate is a no-op — should not crash
  arena.deallocate(seg.data, seg.count);

  // Can still allocate after "deallocation"
  auto seg2 = arena.allocate(128);
  CHECK(seg2.data != nullptr);
  CHECK(seg2.count == 128);

  // Segments must not overlap
  CHECK(seg2.data >= seg.data + seg.count || seg.data >= seg2.data + seg2.count);

  // Raw allocate with 0 bytes returns null segment
  auto seg3 = arena.allocate(0);
  CHECK(seg3.data == nullptr);
  CHECK(seg3.count == 0);

  printf("  chain_allocator_interface: ok\n");
}

// ── raw allocation alignment ────────────────────────────────────────

static void test_raw_alignment() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  // First raw allocation at 16-byte aligned offset
  auto seg1 = arena.allocate(1);
  CHECK(seg1.data != nullptr);
  CHECK(reinterpret_cast<uintptr_t>(seg1.data) % 16 == 0);

  // Second raw allocation also 16-byte aligned
  auto seg2 = arena.allocate(1);
  CHECK(seg2.data != nullptr);
  CHECK(reinterpret_cast<uintptr_t>(seg2.data) % 16 == 0);

  printf("  raw_alignment: ok\n");
}

// ── reset ───────────────────────────────────────────────────────────

static void test_reset() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  auto* a = arena.alloc_array<uint32_t>(100);
  CHECK(a != nullptr);
  auto used_before = arena.used();
  CHECK(used_before > 0);

  arena.reset();
  CHECK(arena.used() == 0);

  // Allocating again after reset reuses the same memory
  auto* b = arena.alloc_array<uint32_t>(100);
  CHECK(b != nullptr);
  CHECK(b == a);

  printf("  reset: ok\n");
}

// ── capacity and used ───────────────────────────────────────────────

static void test_capacity() {
  constexpr ogi::size_t sz = 8192;
  ogi::mapped_region<32> region{sz};
  ogi::bump_allocator<32> arena{region.as_span()};

  CHECK(arena.capacity() == sz);
  CHECK(arena.used() == 0);

  arena.alloc_array<char>(100);
  CHECK(arena.used() == 100);

  arena.reset();
  CHECK(arena.used() == 0);
  CHECK(arena.capacity() == sz);

  printf("  capacity: ok\n");
}

// ── out of space ────────────────────────────────────────────────────

static void test_out_of_space() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  // Exhaust the arena
  auto* p = arena.alloc_array<char>(4096);
  CHECK(p != nullptr);

  // Next allocation should fail
  auto* q = arena.alloc<uint32_t>(0u);
  CHECK(q == nullptr);

  auto seg = arena.allocate(1);
  CHECK(seg.data == nullptr);

  // After reset, allocation works again
  arena.reset();
  auto* r = arena.alloc<uint32_t>(99u);
  CHECK(r != nullptr);
  CHECK(*r == 99u);

  printf("  out_of_space: ok\n");
}

// ── many small allocations ──────────────────────────────────────────

static void test_many_small() {
  ogi::mapped_region<32> region{ogi::size_t{1} << 20};  // 1 MiB
  ogi::bump_allocator<32> arena{region.as_span()};

  constexpr int N = 10000;
  uint32_t* ptrs[N];

  for (int i = 0; i < N; ++i) {
    ptrs[i] = arena.alloc<uint32_t>(static_cast<uint32_t>(i));
    CHECK(ptrs[i] != nullptr);
  }

  // Verify all values survived (no aliasing)
  for (int i = 0; i < N; ++i) {
    CHECK(*ptrs[i] == static_cast<uint32_t>(i));
  }

  printf("  many_small: ok\n");
}

// ── mixed types ─────────────────────────────────────────────────────

static void test_mixed_types() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  auto* a = arena.alloc<uint8_t>(uint8_t{0x42});
  auto* b = arena.alloc<uint32_t>(0xDEADBEEFu);
  auto* c = arena.alloc<uint64_t>(0x0123456789ABCDEFULL);
  auto* d = arena.alloc_array<uint16_t>(4);

  CHECK(a && *a == 0x42);
  CHECK(b && *b == 0xDEADBEEFu);
  CHECK(c && *c == 0x0123456789ABCDEFULL);
  CHECK(d != nullptr);

  d[0] = 10;
  d[1] = 20;
  d[2] = 30;
  d[3] = 40;
  CHECK(d[0] == 10 && d[3] == 40);

  // All properly aligned
  CHECK(reinterpret_cast<uintptr_t>(b) % alignof(uint32_t) == 0);
  CHECK(reinterpret_cast<uintptr_t>(c) % alignof(uint64_t) == 0);
  CHECK(reinterpret_cast<uintptr_t>(d) % alignof(uint16_t) == 0);

  printf("  mixed_types: ok\n");
}

// ── multiple reset cycles ───────────────────────────────────────────

static void test_reset_cycles() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  for (int round = 0; round < 100; ++round) {
    auto* arr = arena.alloc_array<uint32_t>(50);
    CHECK(arr != nullptr);
    for (int i = 0; i < 50; ++i)
      arr[i] = static_cast<uint32_t>(round * 50 + i);
    for (int i = 0; i < 50; ++i)
      CHECK(arr[i] == static_cast<uint32_t>(round * 50 + i));
    arena.reset();
  }

  printf("  reset_cycles: ok\n");
}

// ── value-initialized array ────────────────────────────────────────

static void test_alloc_array_zero() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  auto* arr = arena.alloc_array_zero<uint32_t>(100);
  CHECK(arr != nullptr);
  for (uint32_t i = 0; i < 100; ++i) CHECK(arr[i] == 0);

  // Zero-count returns nullptr
  auto* z = arena.alloc_array_zero<uint32_t>(0);
  CHECK(z == nullptr);

  printf("  alloc_array_zero: ok\n");
}

// ── over-aligned types ─────────────────────────────────────────────

static void test_over_aligned() {
  ogi::mapped_region<32> region{ogi::size_t{1} << 16};
  ogi::bump_allocator<32> arena{region.as_span()};

  struct alignas(32) big32 { char data[32]; };
  struct alignas(64) big64 { char data[64]; };

  // Misalign cursor
  arena.alloc_array<uint8_t>(1);

  auto* a = arena.alloc_array<big32>(2);
  CHECK(a != nullptr);
  CHECK(reinterpret_cast<uintptr_t>(a) % 32 == 0);

  auto* b = arena.alloc_array<big64>(3);
  CHECK(b != nullptr);
  CHECK(reinterpret_cast<uintptr_t>(b) % 64 == 0);

  printf("  over_aligned: ok\n");
}

// ── used() accounts for alignment padding ──────────────────────────

static void test_used_with_alignment() {
  ogi::mapped_region<32> region{4096};
  ogi::bump_allocator<32> arena{region.as_span()};

  arena.alloc<uint8_t>(uint8_t{0xFF});
  CHECK(arena.used() == 1);

  // uint64_t needs 8-byte alignment: 7 bytes padding after the 1-byte alloc.
  arena.alloc<uint64_t>(0ull);
  // used = 1 (uint8_t) + 7 (padding) + 8 (uint64_t) = 16
  CHECK(arena.used() == 16);

  printf("  used_with_alignment: ok\n");
}

int main() {
  test_alloc_single();
  test_alloc_array();
  test_alloc_array_overflow_is_pre_mutation();
  test_alloc_array_zero();
  test_alignment();
  test_over_aligned();
  test_chain_allocator_interface();
  test_raw_alignment();
  test_reset();
  test_capacity();
  test_out_of_space();
  test_many_small();
  test_mixed_types();
  test_reset_cycles();
  test_used_with_alignment();

  return ::ogi::test::report("test_bump_allocator");
}
