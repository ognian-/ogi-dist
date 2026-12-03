#pragma once

#include <ogi/array.hpp>
#include <ogi/resource.hpp>
#include <ogi/string.hpp>
#include <ogi/string_view.hpp>

namespace ogi {

// ── concepts ────────────────────────────────────────────────────────

template <class Out>
concept FormatOutput = requires(Out& out, uint8_t v) { out.push_back(v); };

// ── hex wrapper (forward — used by detail::format_arg) ──────────────

template <class T>
struct hex_fmt {
  T value;
  uint8_t width;
};

namespace detail {

// ── helpers ─────────────────────────────────────────────────────────

inline void format_assert(bool cond) noexcept {
  if (!cond) trap();
}

template <FormatOutput Out>
void push_literal(Out& out, const char* s) {
  for (; *s; ++s) out.push_back(static_cast<uint8_t>(*s));
}

// ── format_arg ──────────────────────────────────────────────────────

template <FormatOutput Out>
void format_arg(Out& out, bool v) {
  push_literal(out, v ? "true" : "false");
}

template <FormatOutput Out>
void format_arg(Out& out, char v) {
  out.push_back(static_cast<uint8_t>(v));
}

template <FormatOutput Out>
void format_arg(Out& out, const char* v) {
  if (v) push_literal(out, v);
}

template <FormatOutput Out>
void format_arg(Out& out, string_view v) {
  for (size_t i = 0; i < v.size(); ++i)
    out.push_back(static_cast<uint8_t>(v[i]));
}

template <FormatOutput Out, class T>
  requires(is_integral_v<T> && is_unsigned_v<T> && !is_same_v<T, bool>)
void format_arg(Out& out, T v) {
  array<char, 20> buf;
  size_t pos{buf.size()};
  auto uv = static_cast<uint64_t>(v);
  if (uv == 0) {
    buf[--pos] = '0';
  } else {
    while (uv != 0) {
      buf[--pos] = static_cast<char>('0' + uv % 10);
      uv /= 10;
    }
  }
  for (size_t i{pos}; i < buf.size(); ++i)
    out.push_back(static_cast<uint8_t>(buf[i]));
}

template <FormatOutput Out, class T>
  requires(is_integral_v<T> && is_signed_v<T>)
void format_arg(Out& out, T v) {
  using U = make_unsigned_t<T>;
  if (v < 0) {
    out.push_back(static_cast<uint8_t>('-'));
    format_arg(out, static_cast<U>(U{0} - static_cast<U>(v)));
  } else {
    format_arg(out, static_cast<U>(v));
  }
}

// ── hex format_arg ──────────────────────────────────────────────────

template <FormatOutput Out, class T>
void format_arg(Out& out, hex_fmt<T> h) {
  constexpr char digits[] = "0123456789abcdef";
  array<char, 16> buf;
  size_t pos{buf.size()};
  auto uv = static_cast<uint64_t>(h.value);
  if (uv == 0) {
    buf[--pos] = '0';
  } else {
    while (uv != 0) {
      buf[--pos] = digits[uv & 0xf];
      uv >>= 4;
    }
  }
  size_t n = buf.size() - pos;
  while (n < h.width) { out.push_back('0'); ++n; }
  for (size_t i{pos}; i < buf.size(); ++i)
    out.push_back(static_cast<uint8_t>(buf[i]));
}

// ── format engine ───────────────────────────────────────────────────

template <FormatOutput Out>
void format_impl(Out& out, const char* fmt) {
  while (*fmt) {
    if (*fmt == '{') {
      ++fmt;
      format_assert(*fmt == '{');
      out.push_back(static_cast<uint8_t>('{'));
      ++fmt;
    } else if (*fmt == '}') {
      ++fmt;
      format_assert(*fmt == '}');
      out.push_back(static_cast<uint8_t>('}'));
      ++fmt;
    } else {
      out.push_back(static_cast<uint8_t>(*fmt));
      ++fmt;
    }
  }
}

template <FormatOutput Out, class T, class... Rest>
void format_impl(Out& out, const char* fmt, const T& arg, const Rest&... rest) {
  while (*fmt) {
    if (*fmt == '{') {
      ++fmt;
      if (*fmt == '{') {
        out.push_back(static_cast<uint8_t>('{'));
        ++fmt;
      } else {
        format_assert(*fmt == '}');
        ++fmt;
        format_arg(out, arg);
        format_impl(out, fmt, rest...);
        return;
      }
    } else if (*fmt == '}') {
      ++fmt;
      format_assert(*fmt == '}');
      out.push_back(static_cast<uint8_t>('}'));
      ++fmt;
    } else {
      out.push_back(static_cast<uint8_t>(*fmt));
      ++fmt;
    }
  }
  format_assert(false);
}

}  // namespace detail

// ── format ──────────────────────────────────────────────────────────

template <FormatOutput Out, class... Args>
void format(Out& out, const char* fmt, const Args&... args) {
  detail::format_impl(out, fmt, args...);
}

// Sized ASCII decimal bytes, without a terminator, in caller-owned storage.
// Null, claimed-extent overflow, staging failure, then insufficient capacity
// are rejected in that order, before every destination write. All failure
// returns preserve the entire destination; success changes only the returned
// 1..20 bytes. Extent checks do not validate arbitrary inaccessible pointers.
// No allocation, retained pointer, path policy or copy/budget charge is added.
[[nodiscard]] inline expected<size_t,resource_errc> try_format_decimal_u64(
    char* destination,size_t capacity,uint64_t value) noexcept {
  if(!destination)return unexpected{resource_errc::invalid_region};
  const auto first=reinterpret_cast<uintptr_t>(destination);
  if(capacity>~uintptr_t{0}-first)
    return unexpected{resource_errc::arithmetic_overflow};
  struct staging_sink {
    char bytes[20]{};
    size_t size{};
    bool complete{true};
    void push_back(uint8_t digit) noexcept {
      if(size==sizeof(bytes)){complete=false;return;}
      bytes[size++]=static_cast<char>(digit);
    }
  } staged{};
  ogi::format(staged,"{}",value);
  // The existing unsigned formatter emits exactly1..20 bytes for uint64_t.
  if(!staged.complete||!staged.size)
    return unexpected{resource_errc::arithmetic_overflow};
  if(capacity<staged.size)return unexpected{resource_errc::insufficient_bytes};
  __builtin_memcpy(destination,staged.bytes,staged.size);
  return staged.size;
}

// As above, with enough leading zeroes to reach at least width. No terminator.
[[nodiscard]] inline expected<size_t,resource_errc> try_format_decimal_u64_padded(
    char* destination,size_t capacity,uint64_t value,size_t width) noexcept {
  if(!destination)return unexpected{resource_errc::invalid_region};
  if(capacity>~uintptr_t{0}-reinterpret_cast<uintptr_t>(destination))
    return unexpected{resource_errc::arithmetic_overflow};
  char digits[20];
  const auto count=try_format_decimal_u64(digits,sizeof(digits),value);
  if(!count)return unexpected{count.error()};
  const auto length=width>*count?width:*count;
  if(length>capacity)return unexpected{resource_errc::insufficient_bytes};
  const auto zeros=length-*count;
  for(size_t i=0;i<zeros;++i)destination[i]='0';
  __builtin_memcpy(destination+zeros,digits,*count);
  return length;
}

// ── hex factory ─────────────────────────────────────────────────────

template <class T>
  requires(is_integral_v<T> && is_unsigned_v<T> && !is_same_v<T, bool>)
constexpr hex_fmt<T> hex(T v, uint8_t width = 0) noexcept {
  return {v, width};
}

template <class T>
  requires(is_integral_v<T> && is_signed_v<T>)
constexpr hex_fmt<make_unsigned_t<T>> hex(T v, uint8_t width = 0) noexcept {
  return {static_cast<make_unsigned_t<T>>(v), width};
}

// ── format_to ──────────────────────────────────────────────────────

template <size_t N, class... Args>
string<N> format_to(const char* fmt, const Args&... args) {
  string<N> result;
  detail::format_impl(result, fmt, args...);
  return result;
}

}  // namespace ogi
