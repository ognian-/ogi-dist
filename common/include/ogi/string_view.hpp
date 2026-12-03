#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// ── string_view ────────────────────────────────────────────────────
//
// Non-owning view over contiguous character data.  Replaces the
// pervasive (char const*, size_t) pairs and __builtin_memcmp /
// __builtin_strlen patterns throughout the codebase.

struct string_view {
  static constexpr size_t npos = size_t(-1);

  char const* data_{nullptr};
  size_t size_{0};

  // ── constructors ────────────────────────────────────────────────

  constexpr string_view() noexcept = default;

  constexpr string_view(char const* s, size_t n) noexcept
      : data_{s}, size_{s ? n : 0} {}

  constexpr string_view(char const* s) noexcept
      : data_{s}, size_{s ? __builtin_strlen(s) : 0} {}

  // Non-constexpr: reinterpret_cast is not allowed in constant expressions.
  string_view(byte const* s, size_t n) noexcept
      : data_{reinterpret_cast<char const*>(s)}, size_{s ? n : 0} {}

  // ── observers ───────────────────────────────────────────────────

  constexpr char const* data() const noexcept { return data_; }
  constexpr size_t size() const noexcept { return size_; }
  constexpr bool empty() const noexcept { return size_ == 0; }

  // ── element access ──────────────────────────────────────────────

  constexpr char operator[](size_t i) const noexcept {
#ifndef NDEBUG
    if (i >= size_) trap();
#endif
    return data_[i];
  }

  // ── iterators ───────────────────────────────────────────────────

  constexpr char const* begin() const noexcept { return data_; }
  constexpr char const* end() const noexcept { return data_ + size_; }

  // ── subview ─────────────────────────────────────────────────────

  constexpr string_view substr(size_t pos) const noexcept {
    if (pos > size_) trap();
    return {data_ + pos, size_ - pos};
  }

  constexpr string_view substr(size_t pos, size_t n) const noexcept {
    if (pos > size_) trap();
    size_t rlen = n < size_ - pos ? n : size_ - pos;
    return {data_ + pos, rlen};
  }

  // ── search ──────────────────────────────────────────────────────

  constexpr size_t find(char c, size_t pos = 0) const noexcept {
    for (size_t i = pos; i < size_; ++i)
      if (data_[i] == c) return i;
    return npos;
  }

  constexpr size_t find(string_view needle, size_t pos = 0) const noexcept {
    if (needle.empty()) return pos <= size_ ? pos : npos;
    if (pos + needle.size_ > size_) return npos;
    for (size_t i = pos, last = size_ - needle.size_; i <= last; ++i) {
      if (string_view{data_ + i, needle.size_} == needle) return i;
    }
    return npos;
  }

  constexpr bool contains(char c) const noexcept { return find(c) != npos; }
  constexpr bool contains(string_view sv) const noexcept { return find(sv) != npos; }

  // ── prefix / suffix ─────────────────────────────────────────────

  constexpr bool starts_with(string_view prefix) const noexcept {
    if (prefix.size_ > size_) return false;
    if (prefix.size_ == 0) return true;
    if !consteval {
      return __builtin_memcmp(data_, prefix.data_, prefix.size_) == 0;
    }
    for (size_t i = 0; i < prefix.size_; ++i)
      if (data_[i] != prefix.data_[i]) return false;
    return true;
  }

  constexpr bool ends_with(string_view suffix) const noexcept {
    if (suffix.size_ > size_) return false;
    if (suffix.size_ == 0) return true;
    size_t off = size_ - suffix.size_;
    if !consteval {
      return __builtin_memcmp(data_ + off, suffix.data_, suffix.size_) == 0;
    }
    for (size_t i = 0; i < suffix.size_; ++i)
      if (data_[off + i] != suffix.data_[i]) return false;
    return true;
  }

  // ── comparison ──────────────────────────────────────────────────

  friend constexpr bool operator==(string_view a, string_view b) noexcept {
    if (a.size_ != b.size_) return false;
    if (a.size_ == 0) return true;
    if !consteval {
      return __builtin_memcmp(a.data_, b.data_, a.size_) == 0;
    }
    for (size_t i = 0; i < a.size_; ++i)
      if (a.data_[i] != b.data_[i]) return false;
    return true;
  }

  friend constexpr bool operator!=(string_view a, string_view b) noexcept {
    return !(a == b);
  }

  friend constexpr bool operator<(string_view a, string_view b) noexcept {
    size_t n = a.size_ < b.size_ ? a.size_ : b.size_;
    if (n == 0) return a.size_ < b.size_;
    if !consteval {
      int cmp = __builtin_memcmp(a.data_, b.data_, n);
      if (cmp != 0) return cmp < 0;
      return a.size_ < b.size_;
    }
    for (size_t i = 0; i < n; ++i) {
      auto ac = static_cast<unsigned char>(a.data_[i]);
      auto bc = static_cast<unsigned char>(b.data_[i]);
      if (ac < bc) return true;
      if (ac > bc) return false;
    }
    return a.size_ < b.size_;
  }

  friend constexpr bool operator<=(string_view a, string_view b) noexcept {
    return !(b < a);
  }

  friend constexpr bool operator>(string_view a, string_view b) noexcept {
    return b < a;
  }

  friend constexpr bool operator>=(string_view a, string_view b) noexcept {
    return !(a < b);
  }
};

}  // namespace ogi
