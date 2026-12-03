#pragma once

#include <ogi/fnv1a.hpp>
#include <ogi/sort.hpp>

namespace ogi {

// ── canonical boundary-key hashing ─────────────────────────────────
//
// Small deterministic helpers for semantic identity derived from a
// feature fingerprint plus a tuple of boundary signatures.  The main
// helper includes rank/mode/count markers so that generic users do not
// accidentally collide rank- or order-semantics.  Legacy tuple helpers
// are provided for migrations that must preserve an existing public hash
// byte-for-byte while centralizing the implementation.

enum class boundary_order_mode : uint8_t {
  ordered = 0,
  unordered = 1,
  oriented = 2,
};

struct canonical_key_parts {
  uint8_t rank;
  uint64_t feature;
  uint64_t* boundary_signatures;
  size_t count;
  boundary_order_mode mode;
};

inline void sort_boundary_signatures(uint64_t* first,
                                     size_t count) noexcept {
  sort(first, first + count);
}

inline uint64_t canonical_boundary_hash(uint8_t rank, uint64_t feature_hash,
                                        uint64_t* boundary_signatures,
                                        size_t count,
                                        boundary_order_mode mode) noexcept {
  if (mode == boundary_order_mode::unordered)
    sort_boundary_signatures(boundary_signatures, count);

  uint64_t h = fnv1a_init();
  h = fnv1a_fold(h, rank);
  h = fnv1a_fold(h, static_cast<uint8_t>(mode));
  h = fnv1a_fold(h, static_cast<uint64_t>(count));
  h = fnv1a_fold(h, feature_hash);

  for (size_t i = 0; i < count; ++i) {
    if (mode == boundary_order_mode::oriented)
      h = fnv1a_fold(h, static_cast<uint64_t>(i));
    h = fnv1a_fold(h, boundary_signatures[i]);
  }
  return h;
}

inline uint64_t canonical_boundary_hash(
    const canonical_key_parts& parts) noexcept {
  return canonical_boundary_hash(parts.rank, parts.feature,
                                 parts.boundary_signatures, parts.count,
                                 parts.mode);
}

inline uint64_t canonical_signature_tuple_hash(
    uint64_t* boundary_signatures, size_t count,
    boundary_order_mode mode) noexcept {
  if (mode == boundary_order_mode::unordered)
    sort_boundary_signatures(boundary_signatures, count);

  uint64_t h = fnv1a_init();
  for (size_t i = 0; i < count; ++i)
    h = fnv1a_fold(h, boundary_signatures[i]);
  return h;
}

inline uint64_t canonical_legacy_boundary_hash(
    uint64_t feature_hash, uint64_t* boundary_signatures, size_t count,
    boundary_order_mode mode) noexcept {
  if (mode == boundary_order_mode::unordered)
    sort_boundary_signatures(boundary_signatures, count);

  uint64_t h = fnv1a_init();
  h = fnv1a_fold(h, feature_hash);
  h = fnv1a_fold(h, static_cast<uint8_t>(0xFF));
  for (size_t i = 0; i < count; ++i) {
    if (i > 0) h = fnv1a_fold(h, static_cast<uint8_t>(0xFE));
    h = fnv1a_fold(h, boundary_signatures[i]);
  }
  return h;
}

struct canonical_legacy_boundary_builder {
  uint64_t h;
  bool first_boundary;

  explicit canonical_legacy_boundary_builder(uint64_t feature_hash) noexcept
      : h{fnv1a_fold(fnv1a_fold(fnv1a_init(), feature_hash),
                     static_cast<uint8_t>(0xFF))},
        first_boundary{true} {}

  void begin_boundary() noexcept {
    if (first_boundary) {
      first_boundary = false;
      return;
    }
    h = fnv1a_fold(h, static_cast<uint8_t>(0xFE));
  }

  void fold(uint32_t value) noexcept { h = fnv1a_fold(h, value); }
  void fold(uint64_t value) noexcept { h = fnv1a_fold(h, value); }
  uint64_t value() const noexcept { return h; }
};

}  // namespace ogi
