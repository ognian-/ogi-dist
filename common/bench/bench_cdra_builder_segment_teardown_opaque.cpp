#include <stddef.h>
#include <stdint.h>

// Keep realistic destructor work opaque to the translation unit containing
// the two reverse-loop kernels.  This prevents whole-TU folding from turning
// the realistic control into another counter-only destructor.
extern "C" __attribute__((noinline)) void
ogi_cdra_builder_segment_opaque_destroy(int value, size_t* expected_reverse,
                                        size_t* destructor_calls,
                                        size_t* reverse_failures,
                                        uint64_t* checksum) noexcept {
  if (*expected_reverse == 0) {
    ++*reverse_failures;
  } else {
    --*expected_reverse;
    if (static_cast<size_t>(value) != *expected_reverse) ++*reverse_failures;
  }

  auto mixed = static_cast<uint64_t>(static_cast<unsigned int>(value));
  mixed ^= mixed << 13;
  mixed ^= mixed >> 7;
  mixed ^= mixed << 17;
  *checksum = (*checksum * UINT64_C(0x9e3779b185ebca87)) ^ mixed;
  ++*destructor_calls;
  __asm__ __volatile__("" : : "r"(*checksum) : "memory");
}
