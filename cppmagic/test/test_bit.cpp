#include <ogi/magic/bit.hpp>

#include <stdio.h>
#include <stdlib.h>

using namespace ogi::magic;

// static_assert: bit_cast round-trip
static_assert(bit_cast<unsigned>(bit_cast<float>(0x3F800000u)) == 0x3F800000u);

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

int main() {
  // countl_zero (unsigned)
  CHECK(countl_zero(0u) == 32, "countl_zero(0)");
  CHECK(countl_zero(1u) == 31, "countl_zero(1)");
  CHECK(countl_zero(0x80000000u) == 0, "countl_zero(0x80000000)");

  // countr_zero (unsigned)
  CHECK(countr_zero(0u) == 32, "countr_zero(0)");
  CHECK(countr_zero(1u) == 0, "countr_zero(1)");
  CHECK(countr_zero(8u) == 3, "countr_zero(8)");

  // popcount (unsigned)
  CHECK(popcount(0u) == 0, "popcount(0)");
  CHECK(popcount(0xFFu) == 8, "popcount(0xFF)");
  CHECK(popcount(0x55555555u) == 16, "popcount(0x55555555)");

  // parity (unsigned)
  CHECK(parity(0u) == 0, "parity(0)");
  CHECK(parity(1u) == 1, "parity(1)");
  CHECK(parity(3u) == 0, "parity(3)");
  CHECK(parity(7u) == 1, "parity(7)");

  // find_first_set (int)
  CHECK(find_first_set(0) == 0, "ffs(0)");
  CHECK(find_first_set(1) == 1, "ffs(1)");
  CHECK(find_first_set(8) == 4, "ffs(8)");

  // bswap
  CHECK(bswap(static_cast<uint16_t>(0x1234)) == 0x3412, "bswap16");
  CHECK(bswap(bswap(static_cast<uint32_t>(0x12345678))) == 0x12345678u,
        "bswap32 round-trip");
  CHECK(bswap(bswap(static_cast<uint64_t>(0x123456789ABCDEF0ull))) ==
            0x123456789ABCDEF0ull,
        "bswap64 round-trip");

  // countl_zero (unsigned long long)
  CHECK(countl_zero(0ull) == 64, "countl_zero_ull(0)");
  CHECK(countl_zero(1ull) == 63, "countl_zero_ull(1)");

  // countr_zero (unsigned long long)
  CHECK(countr_zero(0ull) == 64, "countr_zero_ull(0)");
  CHECK(countr_zero(1ull) == 0, "countr_zero_ull(1)");

  printf("PASS: bit\n");
  return EXIT_SUCCESS;
}
