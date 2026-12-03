#pragma once

#include <ogi/comparison.hpp>
#include <ogi/concepts.hpp>

namespace ogi {

// ── fundamental constants ───────────────────────────────────────────

inline constexpr size_t no_idx = ~size_t{0};
using no_idx_v = cw<no_idx>;

// ── detail helpers ───────────────────────────────────────────────────

namespace detail {

template <size_t Bits>
consteval auto uint_for_bits() {
  if constexpr (Bits <= 8)
    return uint8_t{};
  else if constexpr (Bits <= 16)
    return uint16_t{};
  else if constexpr (Bits <= 32)
    return uint32_t{};
  else
    return uint64_t{};
}

}  // namespace detail

// ── span ─────────────────────────────────────────────────────────────

template <class T, size_t Bits = sizeof(size_t) * 8>
struct span {
  static constexpr size_t bits = Bits;
  static constexpr size_t pointer_size = (Bits + 7) / 8;
  using index_t = decltype(detail::uint_for_bits<Bits>());

  T* data;
  index_t count;

  // ── element access ──────────────────────────────────────────────────

  constexpr T& operator[](index_t i) const noexcept { return data[i]; }
  constexpr T& front() const noexcept { return data[0]; }
  constexpr T& back() const noexcept { return data[count - 1]; }

  // ── observers ───────────────────────────────────────────────────────

  constexpr index_t size() const noexcept { return count; }
  constexpr index_t size_bytes() const noexcept {
    return count * static_cast<index_t>(sizeof(T));
  }
  constexpr bool empty() const noexcept { return count == 0; }

  // ── iterator support ────────────────────────────────────────────────

  constexpr T* begin() const noexcept { return data; }
  constexpr T* end() const noexcept { return data + count; }

  // ── subspan operations ──────────────────────────────────────────────

  constexpr span first(index_t n) const noexcept {
    if (n > count) trap();
    return {data, n};
  }
  constexpr span last(index_t n) const noexcept {
    if (n > count) trap();
    return {data + (count - n), n};
  }
  constexpr span subspan(index_t offset) const noexcept {
    if (offset > count) trap();
    return {data + offset, static_cast<index_t>(count - offset)};
  }
  constexpr span subspan(index_t offset, index_t len) const noexcept {
    if (offset + len > count) trap();
    return {data + offset, len};
  }

  // ── bulk operations ─────────────────────────────────────────────────

  template <class U, size_t B>
  void copy_from(span<U, B> src) const noexcept
      requires (!is_const_v<T>)
            && is_same_v<remove_cv_t<U>, remove_cv_t<T>>
            && is_trivially_copyable_v<remove_cv_t<T>> {
    if (src.count > count) trap();
    memmove(data, src.data, src.count * sizeof(T));
  }

  void fill(T value) const noexcept
      requires (!is_const_v<T>) {
    if constexpr (is_trivially_copyable_v<T> && sizeof(T) == 1) {
      memset(data, bit_cast<unsigned char>(value), count);
    } else {
      for (index_t i = 0; i < count; ++i) data[i] = value;
    }
  }

  // ── alignment ───────────────────────────────────────────────────────

  T* aligned(index_t alignment) const noexcept {
    if (!alignment || (alignment & (alignment - 1))) trap();
    auto addr = reinterpret_cast<uintptr_t>(data);
    auto mask = static_cast<uintptr_t>(alignment) - 1;
    return reinterpret_cast<T*>((addr + mask) & ~mask);
  }

  // ── const promotion ─────────────────────────────────────────────────

  constexpr operator span<const T, Bits>() const noexcept
      requires (!is_const_v<T>) {
    return {data, count};
  }

  // ── equality ─────────────────────────────────────────────────────────

  friend constexpr bool operator==(span a, span b) noexcept
      requires EqualityComparable<T> {
    if (a.count != b.count) return false;
    if constexpr (is_trivially_copyable_v<T>) {
      return a.count == 0 ||
             __builtin_memcmp(a.data, b.data, a.count * sizeof(T)) == 0;
    } else {
      for (index_t i = 0; i < a.count; ++i) {
        if (!(a.data[i] == b.data[i])) return false;
      }
      return true;
    }
  }
};

// ── as_bytes / as_writable_bytes ────────────────────────────────────

template <class T, size_t Bits>
span<const byte, Bits> as_bytes(span<T, Bits> s) noexcept {
  return {reinterpret_cast<const byte*>(s.data),
          static_cast<typename span<const byte, Bits>::index_t>(
              s.count * sizeof(T))};
}

template <class T, size_t Bits>
span<byte, Bits> as_writable_bytes(span<T, Bits> s) noexcept
    requires (!is_const_v<T>) {
  return {reinterpret_cast<byte*>(s.data),
          static_cast<typename span<byte, Bits>::index_t>(
              s.count * sizeof(T))};
}

// ── memory aliases ───────────────────────────────────────────────────

template <size_t Bits>
using readable_memory = span<const byte, Bits>;

template <size_t Bits>
using writable_memory = span<byte, Bits>;

// ── concepts ─────────────────────────────────────────────────────────

template <class I>
concept Iterator = requires(I i) {
  *i;
  { ++i } -> SameAs<I&>;
};

template <class S, class I>
concept SentinelFor = requires(S s, I i) {
  { i == s } -> SameAs<bool>;
};

template <class R>
concept Range = requires(R& r) {
  requires Iterator<decltype(r.begin())>;
  requires SentinelFor<decltype(r.end()), decltype(r.begin())>;
};

template <class R>
concept SizedRange = Range<R> && requires(R& r) {
  { r.end() - r.begin() };
};

// ── range ────────────────────────────────────────────────────────────

template <Iterator I, SentinelFor<I> S = I>
struct range {
  I first;
  S last;

  I begin() const { return first; }
  S end() const { return last; }
};

template <class I, class S>
range(I, S) -> range<I, S>;

}  // namespace ogi
