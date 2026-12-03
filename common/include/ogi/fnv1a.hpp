#pragma once

#include <ogi/string_view.hpp>

namespace ogi {

// ── fnv1a ──────────────────────────────────────────────────────────
//
// FNV-1a 64-bit hash.  Single canonical implementation for the whole
// codebase, replacing historical per-module copies.

// ── batch API ─────────────────────────────────────────────────────

constexpr uint64_t fnv1a(char const* data, size_t len) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; ++i) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(data[i]));
    h *= 1099511628211ULL;
  }
  return h;
}

constexpr uint64_t fnv1a(string_view sv) noexcept {
  return fnv1a(sv.data(), sv.size());
}

inline uint64_t fnv1a(byte const* data, size_t len) noexcept {
  return fnv1a(reinterpret_cast<char const*>(data), len);
}

// ── incremental API (constexpr, usable at compile time) ───────────

constexpr uint64_t fnv1a_init() noexcept {
  return 14695981039346656037ULL;
}

constexpr uint64_t fnv1a_fold(uint64_t h, uint8_t b) noexcept {
  return (h ^ b) * 1099511628211ULL;
}

constexpr uint64_t fnv1a_fold(uint64_t h, char const* s,
                              size_t len) noexcept {
  for (size_t i = 0; i < len; ++i)
    h = fnv1a_fold(h, static_cast<uint8_t>(s[i]));
  return h;
}

template <class T>
  requires is_same_v<T, uint64_t>
constexpr uint64_t fnv1a_fold(uint64_t h, T v) noexcept {
  for (int i = 0; i < 8; ++i)
    h = fnv1a_fold(h, static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
  return h;
}

template <class T>
  requires is_same_v<T, uint32_t>
constexpr uint64_t fnv1a_fold(uint64_t h, T v) noexcept {
  for (int i = 0; i < 4; ++i)
    h = fnv1a_fold(h, static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
  return h;
}

// ── word-at-a-time mix (single XOR-then-multiply) ─────────────────
//
// `fnv1a_word_fold` treats its argument as a single mixing input
// rather than folding it byte-by-byte.  Strictly speaking this is
// *not* canonical FNV-1a — it is the (h ^ word) * prime variant that
// several call sites in the project hand-rolled before this helper
// existed.  Those sites use it for in-memory fingerprints over
// machine-word inputs (token kinds, cell ids, prior fingerprints)
// where folding the full byte sequence would be wasted work and the
// hash is never persisted.
//
// Use the byte-wise `fnv1a_fold(h, uint64_t)` overload above when
// you want canonical FNV-1a over an integer's bytes.  Use these
// helpers when you want a single mixing step per word.

constexpr uint64_t fnv1a_word_fold(uint64_t h, uint64_t v) noexcept {
  return (h ^ v) * 1099511628211ULL;
}

constexpr uint64_t fnv1a_word_fold(uint64_t h, uint32_t v) noexcept {
  return (h ^ static_cast<uint64_t>(v)) * 1099511628211ULL;
}

}  // namespace ogi
