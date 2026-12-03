#pragma once

#include <ogi/comparison.hpp>
#include <ogi/fnv1a.hpp>
#include <ogi/interval.hpp>
#include <ogi/string.hpp>
#include <ogi/string_view.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── hash trait ─────────────────────────────────────────────────────
//
// A `hash<T>` specialization provides a static `operator()(T)` that
// returns a `uint64_t`. `hash_map` finalizes hashes conservatively before
// extracting a bucket and fingerprint. A specialization that already provides
// full-width avalanche may opt out of that extra work by specializing
// `hash_is_avalanching<T>` to expose `value == true`.
//
// The primary template is intentionally undefined — users must
// supply a specialization (or rely on one of the built-ins below).
// Container templates gate on the `Hashable` concept so attempts to
// hash an unspecialized type are rejected at the container boundary
// instead of deep inside an instantiation.

template <class T>
struct hash;

// ── splitmix64 finalizer (shared implementation) ───────────────────
//
// Sebastiano Vigna's splitmix64 mix (Stafford's variant 13 of the
// Murmur3 finalizer).  A bijection on 64-bit integers with excellent
// avalanche.  Reused by every integer / pointer specialization below.

namespace detail {

constexpr uint64_t splitmix64(uint64_t k) noexcept {
  k ^= k >> 30;
  k *= 0xbf58476d1ce4e5b9ULL;
  k ^= k >> 27;
  k *= 0x94d049bb133111ebULL;
  k ^= k >> 31;
  return k;
}

// Integer-like types that delegate to splitmix64 after a sign-safe
// widening to uint64_t.  This picks up the standard aliases
// (uint8_t/…/uint64_t, int8_t/…/int64_t) and their underlying
// builtins (bool, char, short, int, long, long long, the wide-char
// types).  Floating-point types are intentionally excluded: nothing
// in-tree hashes them, and the +0.0/-0.0 and NaN story wants its
// own design pass.
template <class T>
concept HashableInt = is_integral_v<T>;

}  // namespace detail

// ── integer specialization ─────────────────────────────────────────

template <class T>
  requires detail::HashableInt<T>
struct hash<T> {
  static constexpr uint64_t operator()(T k) noexcept {
    // For signed T the cast sign-extends; splitmix64 is still a
    // bijection on the widened value, so distinct signed inputs
    // produce distinct hashes.
    return detail::splitmix64(static_cast<uint64_t>(k));
  }
};

// ── pointer specialization ─────────────────────────────────────────
//
// Hashes the pointer value (address), not the pointee.  Matching
// std::hash: `hash<char const*>{}(s)` hashes the address of `s`,
// *not* the characters it points at.  For content hashing of a C
// string, construct an `ogi::string_view` first.

template <class T>
struct hash<T*> {
  static constexpr uint64_t operator()(T* p) noexcept {
    return detail::splitmix64(
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)));
  }
};

// ── byte specialization ────────────────────────────────────────────
//
// `ogi::byte` is an `enum class`, so the integer partial above does
// not pick it up via `is_integral_v`.  Handle it explicitly so byte
// keys work in hash containers without a user-supplied specialization.

template <>
struct hash<byte> {
  static constexpr uint64_t operator()(byte b) noexcept {
    return detail::splitmix64(static_cast<uint64_t>(b));
  }
};

// ── string_view specialization ─────────────────────────────────────
//
// FNV-1a over the bytes.  Shared with the standalone `fnv1a(sv)` so
// a hand-computed hash of a string literal matches what the
// container stores.

template <>
struct hash<string_view> {
  static constexpr uint64_t operator()(string_view sv) noexcept {
    return fnv1a(sv);
  }
};

// ── string<N> specialization ───────────────────────────────────────
//
// Delegates to the string_view hash: a `hash<string<N>>{}(s)` and a
// `hash<string_view>{}(s.view())` produce the same value, so the
// same content compares equal across the two types.

template <size_t N>
struct hash<string<N>> {
  static constexpr uint64_t operator()(string<N> const& s) noexcept {
    return fnv1a(s.view());
  }
};

// ── span<const byte> specialization ────────────────────────────────
//
// FNV-1a over the raw bytes.  Only `span<const byte, Bits>` is
// specialized — writable spans should be const-promoted before hashing.

template <size_t Bits>
struct hash<span<const byte, Bits>> {
  static uint64_t operator()(span<const byte, Bits> s) noexcept {
    return fnv1a(s.data, s.count);
  }
};

// ── hash quality declaration ───────────────────────────────────────
//
// The default is conservative: user-defined and FNV-backed hashes receive the
// map-local portable scalar finalizer. Built-in integer, pointer, and byte
// hashes already use splitmix64 and declare that fact here. This trait changes
// only hash-container placement; it never changes the value returned by
// `hash<T>` itself.

template <class T>
struct hash_is_avalanching {
  static constexpr bool value = false;
};

template <detail::HashableInt T>
struct hash_is_avalanching<T> {
  static constexpr bool value = true;
};

template <class T>
struct hash_is_avalanching<T*> {
  static constexpr bool value = true;
};

template <>
struct hash_is_avalanching<byte> {
  static constexpr bool value = true;
};

// ── Hashable concept ───────────────────────────────────────────────

template <class T>
concept Hashable = EqualityComparable<T> && requires(const T& t) {
  { hash<T>{}(t) } -> SameAs<uint64_t>;
};

// ── hash_combine ───────────────────────────────────────────────────
//
// Boost-style combine: mix the next value into an accumulating hash
// without collapsing to zero on trivial inputs.  The golden-ratio
// constant and the shift-and-add pattern avoid the `0 ^ 0 = 0` trap
// of a plain XOR-mix.
//
// Usage for a composite key:
//
//   uint64_t h = hash<A>{}(a);
//   h = hash_combine(h, b);
//   h = hash_combine(h, c);
//
// `hash_combine` is order-dependent: `hash_combine(h, x)` then
// `hash_combine(_, y)` is not the same as combining `y` first.  Use
// a stable ordering of fields when hashing a composite value.

template <class T>
  requires Hashable<T>
constexpr uint64_t hash_combine(uint64_t h, T const& v) noexcept {
  return h ^ (hash<T>{}(v) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
}

}  // namespace ogi
