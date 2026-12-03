#include <ogi/c_string_build.hpp>
#include <ogi/string_view.hpp>
#include <ogi/resource.hpp>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Independent external originals derived from utility-scope-proposal c71b06.
// NOT COMPILED OR RUN BY THE AUTHOR. ROOT source-first and original peer gates
// precede installation, compilation and execution.
namespace {
using size_type = ogi::size_t;
using address_type = ogi::uintptr_t;
using view = ogi::string_view;
using error = ogi::resource_errc;
using result = ogi::expected<size_type, error>;
using builder = result (*)(char*, size_type, const view*, size_type) noexcept;
constexpr builder build = &ogi::try_build_c_string;
static_assert(noexcept(ogi::try_build_c_string(
    static_cast<char*>(nullptr), size_type{}, static_cast<const view*>(nullptr),
    size_type{})));
constexpr size_type size_max = static_cast<size_type>(-1);
constexpr address_type address_max = static_cast<address_type>(-1);
const char* stage = "setup";
#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr, "c_string_build:%d: %s stage=%s\n", __LINE__, #x, stage); \
  abort(); \
} } while (false)

struct guarded {
  unsigned char bytes[96]{};
};
void seed(guarded& output) {
  for (size_type i = 0; i < sizeof output.bytes; ++i)
    output.bytes[i] = static_cast<unsigned char>(0x41u + i % 47u);
  // An existing complete string is part of the strong-failure snapshot.
  memcpy(output.bytes + 8, "old.path", sizeof "old.path");
}
void unchanged(const void* before, const void* after, size_type bytes) {
  CHECK(memcmp(before, after, bytes) == 0);
}
void failed(guarded& output, size_type offset, size_type capacity,
            const view* pieces, size_type count, error wanted) {
  CHECK(offset <= sizeof output.bytes &&
        capacity <= sizeof output.bytes - offset);
  unsigned char before[sizeof output.bytes]{};
  memcpy(before, output.bytes, sizeof before);
  const auto got = build(reinterpret_cast<char*>(output.bytes + offset),
                         capacity, pieces, count);
  CHECK(!got && got.error() == wanted);
  unchanged(before, output.bytes, sizeof before);
}
void succeeded(guarded& output, size_type offset, size_type capacity,
               const view* pieces, size_type count,
               const unsigned char* payload, size_type bytes) {
  CHECK(offset <= sizeof output.bytes &&
        capacity <= sizeof output.bytes - offset && bytes < capacity);
  unsigned char before[sizeof output.bytes]{};
  memcpy(before, output.bytes, sizeof before);
  const auto got = build(reinterpret_cast<char*>(output.bytes + offset),
                         capacity, pieces, count);
  CHECK(got && *got == bytes);
  for (size_type i = 0; i < sizeof output.bytes; ++i) {
    if (i >= offset && i - offset < bytes)
      CHECK(output.bytes[i] == payload[i - offset]);
    else if (i == offset + bytes)
      CHECK(output.bytes[i] == 0);
    else
      CHECK(output.bytes[i] == before[i]);
  }
}
void literal(guarded& output, size_type offset, size_type capacity,
             const view* pieces, size_type count,
             const char* payload, size_type bytes) {
  succeeded(output, offset, capacity, pieces, count,
            reinterpret_cast<const unsigned char*>(payload), bytes);
}

void sized_payload_success_and_exact_write_footprint() {
  stage = "zero_empty_exact_and_multifragment";
  guarded output{};
  seed(output);
  literal(output, 8, 1, nullptr, 0, "", 0);
  // An unused descriptor pointer is never dereferenced at count0.
  view unused{"unused"};
  literal(output, 8, 12, &unused, 0, "", 0);

  const view empty[]{view{}, view{"", 0},
                     view{static_cast<const char*>(nullptr), 19}};
  CHECK(empty[2].data() == nullptr && empty[2].size() == 0);
  literal(output, 8, 1, empty, 3, "", 0);

  const view one[]{"abc"};
  literal(output, 8, 4, one, 1, "abc", 3);
  const view pieces[]{view{}, "ab", "", "c", view{}, ".tmp"};
  literal(output, 8, 8, pieces, 6, "abc.tmp", 7);
  literal(output, 8, 48, pieces, 6, "abc.tmp", 7);
  const view empty_self[]{
      view{reinterpret_cast<const char*>(output.bytes + 8), 0}, "ok"};
  literal(output, 8, 3, empty_self, 2, "ok", 2);

  stage = "explicit_bytes_embedded_NUL_and_high_bits";
  const char bytes[]{'A', 0, static_cast<char>(0x80),
                     static_cast<char>(0xff), 'Z'};
  const unsigned char wanted[]{'A', 0, 0x80, 0xff, 'Z', '!'};
  const view binary[]{view{bytes, sizeof bytes}, "!"};
  succeeded(output, 8, 7, binary, 2, wanted, sizeof wanted);
  // Returned length is6, including the embeddedNUL payload byte; no strlen
  // or filesystem encoding/normalization contract is imposed.
  CHECK(output.bytes[9] == 0 && output.bytes[14] == 0);
}

void capacity_and_invalid_metadata_preserve_every_destination_byte() {
  stage = "zero_or_short_capacity";
  guarded output{};
  seed(output);
  const view one[]{"abcd"};
  failed(output, 8, 0, nullptr, 0, error::insufficient_bytes);
  failed(output, 8, 4, one, 1, error::insufficient_bytes);
  const view later[]{"a", "bc", "de"};
  failed(output, 8, 5, later, 3, error::insufficient_bytes);

  stage = "required_destination_and_descriptors";
  unsigned char before[sizeof output.bytes]{};
  memcpy(before, output.bytes, sizeof before);
  const auto null_output = build(nullptr, 4, one, 1);
  CHECK(!null_output && null_output.error() == error::invalid_region);
  unchanged(before, output.bytes, sizeof before);
  failed(output, 8, 32, nullptr, 1, error::invalid_region);

  stage = "actual_malformed_null_nonzero_after_a_good_prefix";
  view malformed{};
  malformed.data_ = nullptr;
  malformed.size_ = 1;
  const view invalid[]{"earlier-prefix", malformed};
  failed(output, 8, 48, invalid, 2, error::invalid_region);
}

void representational_failures_precede_payload_access() {
  stage = "descriptor_count_multiply_overflow";
  guarded output{};
  seed(output);
  const view descriptor[]{"x"};
  failed(output, 8, 32, descriptor,
         size_max / sizeof(view) + 1, error::arithmetic_overflow);

  stage = "descriptor_address_extent_overflow";
  // Deliberately unrepresentable metadata extents are rejected before any
  // descriptor/payload read. These addresses are never dereferenced by tests;
  // this asserts checked arithmetic, not arbitrary-address validity.
  const address_type aligned_end =
      address_max - address_max % static_cast<address_type>(alignof(view));
  const auto* impossible_descriptors =
      reinterpret_cast<const view*>(aligned_end);
  failed(output, 8, 32, impossible_descriptors, 1,
         error::arithmetic_overflow);

  stage = "full_declared_output_address_extent_overflow";
  unsigned char before[sizeof output.bytes]{};
  memcpy(before, output.bytes, sizeof before);
  const auto huge_output = build(reinterpret_cast<char*>(output.bytes + 8),
                                  size_max, descriptor, 1);
  CHECK(!huge_output && huge_output.error() == error::arithmetic_overflow);
  unchanged(before, output.bytes, sizeof before);
  const auto impossible_output = build(
      reinterpret_cast<char*>(address_max - 3), 8, descriptor, 1);
  CHECK(!impossible_output &&
        impossible_output.error() == error::arithmetic_overflow);
  unchanged(before, output.bytes, sizeof before);

  stage = "source_address_extent_overflow_after_a_good_prefix";
  const view overflowing_source[]{
      "prefix", view{reinterpret_cast<const char*>(address_max - 1), 4}};
  failed(output, 8, 48, overflowing_source, 2, error::arithmetic_overflow);

  // Each forged source extent below is individually representable. Neither
  // points to payload that may be read: whole-size rejection must come first.
  // The initial ordinary fragment catches premature prefix publication.
  stage = "payload_sum_overflow";
  constexpr size_type half = size_max / 2 + 1;
  const auto* unread_payload = reinterpret_cast<const char*>(address_type{1});
  const view sum_overflow[]{"prefix", view{unread_payload, half},
                            view{unread_payload, half}};
  failed(output, 8, 48, sum_overflow, 3, error::arithmetic_overflow);

  stage = "payload_fits_but_final_NUL_overflows";
  const view terminator_overflow[]{view{unread_payload, half},
                                  view{unread_payload, half - 1}};
  failed(output, 8, 48, terminator_overflow, 2, error::arithmetic_overflow);
}

void source_overlap_is_transactionally_rejected() {
  stage = "source_at_destination_start";
  guarded output{};
  seed(output);
  const view exact[]{view{reinterpret_cast<const char*>(output.bytes + 8), 3}};
  failed(output, 8, 32, exact, 1, error::region_overlap);

  stage = "source_crosses_write_start";
  const view crossing[]{
      view{reinterpret_cast<const char*>(output.bytes + 6), 4}};
  failed(output, 8, 32, crossing, 1, error::region_overlap);

  stage = "later_fragment_clobber_must_not_publish_earlier_prefix";
  const view later[]{"abcd",
      view{reinterpret_cast<const char*>(output.bytes + 9), 2}};
  failed(output, 8, 32, later, 2, error::region_overlap);

  stage = "only_terminator_overlaps_source";
  const view terminator[]{
      view{reinterpret_cast<const char*>(output.bytes + 9), 1}};
  // Payload writes at8; finalNUL at9 is still an overlapping write.
  failed(output, 8, 32, terminator, 1, error::region_overlap);
}

void descriptor_array_overlap_including_NUL_is_rejected() {
  stage = "protect_entire_live_descriptor_array";
  struct descriptor_box {
    unsigned char before[16]{};
    view pieces[2]{view{}, view{}};
    unsigned char after[16]{};
  } box{};
  memset(box.before, 0x65, sizeof box.before);
  memset(box.after, 0x76, sizeof box.after);
  unsigned char snapshot[sizeof box]{};
  memcpy(snapshot, &box, sizeof snapshot);
  char* last_descriptor_byte =
      reinterpret_cast<char*>(&box.pieces[1]) + sizeof box.pieces[1] - 1;
  // Empty payload still writes one NUL. It must not corrupt even the final
  // byte of the second descriptor, not just a descriptor already visited.
  const auto got = build(last_descriptor_byte, 1, box.pieces, 2);
  CHECK(!got && got.error() == error::region_overlap);
  unchanged(snapshot, &box, sizeof snapshot);
}

void independent_sources_can_overlap_and_can_use_unused_output_tail() {
  stage = "mutually_overlapping_readonly_sources";
  guarded output{};
  seed(output);
  const char source[]{'a', 'b', 'c', 'd'};
  const char before[]{'a', 'b', 'c', 'd'};
  const view shared[]{view{source, 3}, view{source + 1, 2}};
  literal(output, 8, 6, shared, 2, "abcbc", 5);
  unchanged(before, source, sizeof source);

  stage = "source_begins_exactly_after_final_NUL";
  seed(output);
  memcpy(output.bytes + 12, "xyz", 3);
  const view adjacent[]{
      view{reinterpret_cast<const char*>(output.bytes + 12), 3}};
  // Actual writes are[8,12); declared capacity extends to56. No overlap.
  literal(output, 8, 48, adjacent, 1, "xyz", 3);

  stage = "source_within_unused_declared_output_capacity";
  seed(output);
  memcpy(output.bytes + 32, "tail", 4);
  const view tail[]{
      view{reinterpret_cast<const char*>(output.bytes + 32), 4}, "!"};
  literal(output, 8, 48, tail, 2, "tail!", 5);

  stage = "live_descriptors_can_use_unused_declared_output_tail";
  struct output_with_descriptors {
    unsigned char front[16]{};
    view pieces[1]{"QR"};
    unsigned char after[16]{};
  } box{};
  memset(box.front, 0x35, sizeof box.front);
  memset(box.after, 0x79, sizeof box.after);
  unsigned char snapshot[sizeof box]{};
  memcpy(snapshot, &box, sizeof snapshot);
  const auto got = build(reinterpret_cast<char*>(&box), sizeof box,
                         box.pieces, 1);
  CHECK(got && *got == 2 && box.front[0] == 'Q' &&
        box.front[1] == 'R' && box.front[2] == 0);
  const auto* current = reinterpret_cast<const unsigned char*>(&box);
  for (size_type i = 3; i < sizeof box; ++i)
    CHECK(current[i] == snapshot[i]);
}

} // namespace

int main() {
  sized_payload_success_and_exact_write_footprint();
  capacity_and_invalid_metadata_preserve_every_destination_byte();
  representational_failures_precede_payload_access();
  source_overlap_is_transactionally_rejected();
  descriptor_array_overlap_including_NUL_is_rejected();
  independent_sources_can_overlap_and_can_use_unused_output_tail();
  puts("c_string_build: sized success, exact writes and strong preflight failures PASS");
}
