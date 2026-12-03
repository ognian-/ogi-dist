#pragma once

#include <ogi/interval.hpp>
#include <ogi/resource.hpp>

namespace ogi {

enum class utf8_status : uint8_t {absent,matched,incomplete,invalid};
struct utf8_scalar {
  uint32_t value{};
  size_t end{};
  uint32_t minimum{},maximum{};
};

// Read one strict UTF-8 scalar at first in the exact concatenation of two
// borrowed byte spans. The spans may overlap each other; they stay live and
// immutable throughout the call. No borrowed pointer or callback is retained.
// Geometry/combined-size overflow, first beyond EOF, malformed continuations,
// overlong forms, surrogates and values above U+10FFFF are invalid. U+0000 and
// Unicode noncharacters are scalars; language/encoding policy stays in callers.
//
// matched publishes the scalar, its exclusive end, and minimum==maximum==value.
// incomplete means a nonempty EOF prefix has a valid strict completion: value
// is the accumulated prefix payload bits, end is the concatenated EOF, and
// [minimum,maximum] is the EXACT inclusive interval of possible scalar values.
// The fixed lead keeps this interval on one side of the surrogate hole (ED
// prefixes end at D7FF); E0/F0 minima exclude overlongs and F4 ends at 10FFFF.
// No missing byte is read. first==EOF is absent. Invalid/absent preserve out.
// out must be disjoint from both input spans; overlap is invalid before writes.
// Geometry/size/output-overlap checks precede EOF or byte classification.
// Address geometry checks cannot establish arbitrary memory accessibility.
[[nodiscard]] utf8_status decode_utf8_scalar(span<const char> left,
    span<const char> right,size_t first,utf8_scalar& out) noexcept;

// Canonical encoded byte count, or zero for a nonscalar. No encoding prefix,
// normalization, repertoire, escape, locale or execution-character policy.
[[nodiscard]] size_t utf8_scalar_bytes(uint32_t value) noexcept;

// Stage one scalar's canonical bytes, then publish the complete byte sequence.
// Success returns 1..4; it does not append a NUL. Scalar is passed by value, so
// no source-byte borrow/alias survives into the write. Only the actual write
// extent must be valid; unused trailing capacity is not accessed or validated.
// Nonscalar/null output -> invalid_region; then too-small capacity ->
// insufficient_bytes; unrepresentable write extent -> arithmetic_overflow.
// Every failure preserves all destination bytes. Whole-text consumers retain
// their own source/destination overlap and complete-output preflight contracts.
[[nodiscard]] expected<size_t,resource_errc> try_encode_utf8_scalar(
    uint32_t value,char* destination,size_t capacity) noexcept;

} // namespace ogi
