#include <ogi/byte_build.hpp>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// This executable owns its allocation hooks. No test case needs heap storage.
static size_t cpp_allocation_calls;
void* operator new(size_t bytes) {
  ++cpp_allocation_calls;
  if (void* result = malloc(bytes ? bytes : 1)) return result;
  abort();
}
void* operator new[](size_t bytes) { return ::operator new(bytes); }
void operator delete(void* value) noexcept { free(value); }
void operator delete[](void* value) noexcept { free(value); }
void operator delete(void* value, size_t) noexcept { free(value); }
void operator delete[](void* value, size_t) noexcept { free(value); }
void* operator new(size_t bytes, std::align_val_t alignment) {
  ++cpp_allocation_calls;
  void* result{};
  if (!posix_memalign(&result, size_t(alignment), bytes ? bytes : 1)) return result;
  abort();
}
void* operator new[](size_t bytes, std::align_val_t alignment) {
  return ::operator new(bytes, alignment);
}
void operator delete(void* value, std::align_val_t) noexcept { free(value); }
void operator delete[](void* value, std::align_val_t) noexcept { free(value); }
void operator delete(void* value, size_t, std::align_val_t) noexcept { free(value); }
void operator delete[](void* value, size_t, std::align_val_t) noexcept { free(value); }

namespace {
int failures;
void check(bool condition, const char* label) {
  if (!condition) { fprintf(stderr, "byte-build354: %s\n", label); ++failures; }
}
using error = ogi::resource_errc;
constexpr size_t maximum = ~size_t{0};
constexpr uintptr_t address_maximum = ~uintptr_t{0};

template<class T>
bool refused(T const& result, error expected) {
  return !result && result.error() == expected;
}

void successful_binary_combinations() {
  // Each choice includes zero, NUL, high-bit bytes, and overlapping inputs.
  const unsigned char source[] = {0x00, 0x81, 0xff, 0x19, 0x00, 0x6d, 0x32, 0xc3};
  for (size_t first = 0; first <= 4; ++first) {
    for (size_t middle = 0; middle <= 4; ++middle) {
      for (size_t last = 0; last <= 4; ++last) {
        const ogi::byte_fragment fragments[] = {
          {source, first}, {nullptr, 0}, {source + 2, middle},
          {reinterpret_cast<const void*>(address_maximum), 0}, {source + 4, last}
        };
        unsigned char destination[32], expected[32];
        memset(destination, 0xa7, sizeof destination);
        memset(expected, 0xa7, sizeof expected);
        size_t at = 3;
        for (size_t i = 0; i < first; ++i) expected[at++] = source[i];
        for (size_t i = 0; i < middle; ++i) expected[at++] = source[2 + i];
        for (size_t i = 0; i < last; ++i) expected[at++] = source[4 + i];
        const size_t total = first + middle + last;
        const size_t before_allocations = cpp_allocation_calls;
        const auto measured = ogi::measure_byte_fragments(fragments, 5);
        const auto built = ogi::try_build_bytes(destination + 3, total, fragments, 5);
        check(cpp_allocation_calls == before_allocations, "binary operations allocate no C++ storage");
        check(measured && *measured == total, "independent concatenation extent");
        check(built && *built == total, "exact-capacity binary concatenation");
        check(!memcmp(destination, expected, sizeof expected), "payload and both guards match; no terminator");
      }
    }
  }
}

void empty_and_extent_contract() {
  const auto empty_measure = ogi::measure_byte_fragments(nullptr, 0);
  const auto empty_build = ogi::try_build_bytes(nullptr, 0, nullptr, 0);
  check(empty_measure && *empty_measure == 0, "null empty descriptor sequence");
  check(empty_build && *empty_build == 0, "null empty destination");
  const auto empty_rows = ogi::measure_byte_fragments(
      reinterpret_cast<const ogi::byte_fragment*>(uintptr_t{1}), 0);
  check(empty_rows && *empty_rows == 0, "zero count ignores descriptor pointer and alignment");
  const ogi::byte_fragment empty[] = {
    {nullptr, 0}, {reinterpret_cast<const void*>(address_maximum), 0}
  };
  const auto ignored_destination = ogi::try_build_bytes(
      reinterpret_cast<void*>(address_maximum), maximum, empty, 2);
  check(ignored_destination && *ignored_destination == 0, "zero extent ignores destination geometry");
  check(refused(ogi::measure_byte_fragments(nullptr, 1), error::invalid_region), "nonempty descriptor sequence needs storage");
  const ogi::byte_fragment unread_payload[] = {
    {reinterpret_cast<const void*>(uintptr_t{1}), 6},
    {reinterpret_cast<const void*>(uintptr_t{1}), 9}
  };
  const unsigned char live_payload[12]{};
  const ogi::byte_fragment overlapping_payload[] = {{live_payload, 6}, {live_payload + 3, 9}};
  const auto value_only = ogi::measure_byte_fragments(overlapping_payload, 2);
  check(value_only && *value_only == 15, "measurement accepts live overlapping sources at exact extent");
  unsigned char destination[16];
  memset(destination, 0x58, sizeof destination);
  const auto no_read = ogi::try_build_bytes(destination, 0, unread_payload, 2);
  check(refused(no_read, error::insufficient_bytes), "capacity refusal precedes payload access");
  for (unsigned char value : destination) check(value == 0x58, "capacity refusal preserves all bytes");
}

void metadata_and_overflow_preflight() {
  unsigned char destination[32], original[32];
  memset(destination, 0x4d, sizeof destination);
  ::memcpy(original, destination, sizeof original);
  const unsigned char live[] = {1, 2, 3, 4};
  const ogi::byte_fragment null_late[] = {{live, sizeof live}, {nullptr, 1}};
  check(refused(ogi::try_build_bytes(destination, sizeof destination, null_late, 2), error::invalid_region), "late null fragment refuses before first copy");
  check(refused(ogi::try_build_bytes(nullptr, 0, null_late, 2), error::invalid_region), "metadata precedes insufficient capacity and null destination");
  check(!memcmp(destination, original, sizeof original), "late metadata refusal preserves destination");

  const auto* unaligned = reinterpret_cast<const ogi::byte_fragment*>(
      reinterpret_cast<uintptr_t>(null_late) + 1);
  check(refused(ogi::measure_byte_fragments(unaligned, 1), error::invalid_alignment), "descriptor alignment checked before reading rows");
  check(refused(ogi::try_build_bytes(destination, 0, unaligned, 1), error::invalid_alignment), "alignment precedes capacity");

  const size_t overflow_count = maximum / sizeof(ogi::byte_fragment) + 1;
  check(refused(ogi::measure_byte_fragments(null_late, overflow_count), error::arithmetic_overflow), "descriptor count multiplication overflow");
  const uintptr_t last_aligned = address_maximum - address_maximum % alignof(ogi::byte_fragment);
  const auto* wrapping_rows = reinterpret_cast<const ogi::byte_fragment*>(last_aligned);
  check(refused(ogi::measure_byte_fragments(wrapping_rows, 1), error::arithmetic_overflow), "descriptor endpoint overflow before dereference");

  const ogi::byte_fragment wrapping_source[] = {
    {live, 1}, {reinterpret_cast<const void*>(address_maximum - 2), 4}
  };
  check(refused(ogi::try_build_bytes(destination, sizeof destination, wrapping_source, 2), error::arithmetic_overflow), "late source endpoint overflow");
  // Both individual intervals are representable; their mathematical sum is not.
  const size_t half = maximum / 2 + 1;
  const ogi::byte_fragment wrapping_sum[] = {
    {reinterpret_cast<const void*>(uintptr_t{1}), half},
    {reinterpret_cast<const void*>(uintptr_t{1}), half}
  };
  check(refused(ogi::measure_byte_fragments(wrapping_sum, 2), error::arithmetic_overflow), "total extent overflow");
  const ogi::byte_fragment valid[] = {{live, sizeof live}};
  check(refused(ogi::try_build_bytes(reinterpret_cast<void*>(address_maximum), 1, valid, 1), error::insufficient_bytes), "capacity precedes destination geometry");
  check(refused(ogi::try_build_bytes(nullptr, sizeof live, valid, 1), error::invalid_region), "positive destination needs storage");
  check(refused(ogi::try_build_bytes(reinterpret_cast<void*>(address_maximum - 1), sizeof live, valid, 1), error::arithmetic_overflow), "destination endpoint overflow");
  check(!memcmp(destination, original, sizeof original), "all geometry failures preserve destination");
}

void overlap_preflight_and_exact_write_extent() {
  unsigned char bytes[48], original[48];
  for (size_t i = 0; i < sizeof bytes; ++i) bytes[i] = static_cast<unsigned char>(i + 1);
  ::memcpy(original, bytes, sizeof original);
  const unsigned char external[] = {0xe1, 0, 0x92};
  const ogi::byte_fragment late_alias[] = {{external, 3}, {bytes + 5, 3}};
  check(refused(ogi::try_build_bytes(bytes + 2, 6, late_alias, 2), error::region_overlap), "late source alias checked before earlier copy");
  check(!memcmp(bytes, original, sizeof original), "late overlap leaves destination and source unchanged");
  const ogi::byte_fragment same[] = {{bytes + 8, 4}};
  check(refused(ogi::try_build_bytes(bytes + 8, 4, same, 1), error::region_overlap), "identity copy is an overlap refusal");
  const ogi::byte_fragment contains[] = {{bytes + 4, 12}};
  check(refused(ogi::try_build_bytes(bytes + 8, 12, contains, 1), error::region_overlap), "partial source/destination overlap");
  check(!memcmp(bytes, original, sizeof original), "all source alias refusals preserve storage");

  ogi::byte_fragment descriptors[] = {{external, sizeof external}, {nullptr, 0}};
  unsigned char descriptor_before[sizeof descriptors];
  ::memcpy(descriptor_before, descriptors, sizeof descriptors);
  check(refused(ogi::try_build_bytes(descriptors, sizeof descriptors, descriptors, 2), error::region_overlap), "descriptor overlap refused");
  check(!memcmp(descriptors, descriptor_before, sizeof descriptors), "descriptor representation unmodified on refusal");

  // Adjacent half-open intervals are disjoint. Unused capacity may hold input.
  const ogi::byte_fragment adjacent[] = {{bytes + 6, 3}, {bytes + 9, 3}};
  const auto adjacent_build = ogi::try_build_bytes(bytes, sizeof bytes, adjacent, 2);
  check(adjacent_build && *adjacent_build == 6, "source in unused trailing capacity is admitted");
  check(!memcmp(bytes, original + 6, 6), "adjacent binary payload copied exactly");
  check(!memcmp(bytes + 6, original + 6, sizeof bytes - 6), "unused capacity unchanged");

  struct storage {
    unsigned char output[8];
    ogi::byte_fragment rows[2];
  } separate{};
  memset(separate.output, 0xbc, sizeof separate.output);
  separate.rows[0] = {external, sizeof external};
  separate.rows[1] = {external, 0};
  unsigned char rows_before[sizeof separate.rows];
  ::memcpy(rows_before, separate.rows, sizeof rows_before);
  const auto trailing_descriptors = ogi::try_build_bytes(
      separate.output, sizeof separate, separate.rows, 2);
  check(trailing_descriptors && *trailing_descriptors == 3, "descriptors in unused trailing capacity are admitted");
  check(!memcmp(separate.output, external, 3), "trailing-descriptor payload");
  for (size_t i = 3; i < sizeof separate.output; ++i) check(separate.output[i] == 0xbc, "no terminator or padding writes");
  check(!memcmp(separate.rows, rows_before, sizeof rows_before), "unused descriptors remain immutable");
}
} // namespace

int main() {
  const size_t before_allocations = cpp_allocation_calls;
  successful_binary_combinations();
  empty_and_extent_contract();
  metadata_and_overflow_preflight();
  overlap_preflight_and_exact_write_extent();
  check(cpp_allocation_calls == before_allocations, "success and refusal paths allocate no C++ storage");
  return failures ? 1 : 0;
}
