#pragma once

#include <ogi/string_view.hpp>

namespace ogi {

// ── string ─────────────────────────────────────────────────────────
//
// Fixed-capacity inline string.  No allocator, no heap allocation.
// Subsumes path_buf-style buffers and eliminates char[N] stack copies
// with manual strlen/memcpy.

template <size_t N>
struct string {
  static_assert(N <= static_cast<size_t>(~uint32_t{0}),
                "string capacity must fit its uint32_t length field");

  char buf_[N + 1];
  uint32_t len_{0};

  // ── constructors ────────────────────────────────────────────────

  constexpr string() noexcept : buf_{} {}

  constexpr string(string_view sv) noexcept : buf_{}, len_{0} {
    if (sv.size() > N) trap();
    size_t n = sv.size();
    if (n > 0) {
      if !consteval {
        __builtin_memcpy(buf_, sv.data(), n);
      } else {
        for (size_t i = 0; i < n; ++i) buf_[i] = sv[i];
      }
    }
    len_ = static_cast<uint32_t>(n);
    buf_[len_] = '\0';
  }

  constexpr string(char const* s) noexcept : string{string_view{s}} {}

  constexpr string(char const* s, size_t n) noexcept
      : string{string_view{s, n}} {}

  // ── observers ───────────────────────────────────────────────────

  constexpr char const* c_str() const noexcept { return buf_; }
  constexpr char const* data() const noexcept { return buf_; }
  constexpr char* data() noexcept { return buf_; }
  constexpr uint32_t size() const noexcept { return len_; }
  static constexpr size_t capacity() noexcept { return N; }
  constexpr bool empty() const noexcept { return len_ == 0; }

  // ── element access ──────────────────────────────────────────────

  constexpr char& operator[](size_t i) noexcept {
#ifndef NDEBUG
    if (i >= len_) trap();
#endif
    return buf_[i];
  }
  constexpr char operator[](size_t i) const noexcept {
#ifndef NDEBUG
    if (i >= len_) trap();
#endif
    return buf_[i];
  }

  constexpr char& front() noexcept {
    if (empty()) trap();
    return buf_[0];
  }
  constexpr char front() const noexcept {
    if (empty()) trap();
    return buf_[0];
  }
  constexpr char& back() noexcept {
    if (empty()) trap();
    return buf_[len_ - 1];
  }
  constexpr char back() const noexcept {
    if (empty()) trap();
    return buf_[len_ - 1];
  }

  // ── modifiers ───────────────────────────────────────────────────

  constexpr void push_back(char c) noexcept {
    if (len_ >= N) trap();
    buf_[len_++] = c;
    buf_[len_] = '\0';
  }

  constexpr void append(string_view sv) noexcept {
    if (sv.size() > N - len_) trap();
    if (sv.size() > 0) {
      if !consteval {
        __builtin_memcpy(buf_ + len_, sv.data(), sv.size());
      } else {
        for (size_t i = 0; i < sv.size(); ++i) buf_[len_ + i] = sv[i];
      }
    }
    len_ += static_cast<uint32_t>(sv.size());
    buf_[len_] = '\0';
  }

  constexpr void clear() noexcept {
    len_ = 0;
    buf_[0] = '\0';
  }

  // ── conversion ──────────────────────────────────────────────────

  constexpr operator string_view() const noexcept {
    return {buf_, len_};
  }

  constexpr string_view view() const noexcept {
    return {buf_, len_};
  }

  // ── comparison ──────────────────────────────────────────────────
  //
  // Content comparison via string_view.  Equality enables hash keys;
  // lexicographic ordering enables ordered flat_map/flat_set keys.

  friend constexpr bool operator==(string const& a,
                                   string const& b) noexcept {
    return a.view() == b.view();
  }

  friend constexpr bool operator!=(string const& a,
                                   string const& b) noexcept {
    return !(a == b);
  }

  friend constexpr bool operator<(string const& a,
                                  string const& b) noexcept {
    return a.view() < b.view();
  }

  // ── path operations ──────────────────────────────────────────────
  //
  // Append / remove path components.  These let string<PATH_MAX>
  // subsume the former path_buf class without a separate type.

  constexpr void push(string_view segment) noexcept {
    int need_sep = (len_ > 0 && buf_[len_ - 1] != '/') ? 1 : 0;
    auto prefix = static_cast<size_t>(len_) + static_cast<size_t>(need_sep);
    if (prefix > N || segment.size() > N - prefix) trap();
    auto new_len = prefix + segment.size();
    if (need_sep) buf_[len_] = '/';
    if !consteval {
      __builtin_memcpy(buf_ + len_ + need_sep, segment.data(),
                       segment.size());
    } else {
      for (size_t i = 0; i < segment.size(); ++i)
        buf_[len_ + need_sep + i] = segment[i];
    }
    buf_[new_len] = '\0';
    len_ = static_cast<uint32_t>(new_len);
  }

  constexpr void push(char const* segment) noexcept {
    push(string_view{segment});
  }

  constexpr void pop() noexcept {
    if (len_ == 0) return;
    if (len_ == 1 && buf_[0] == '/') return;
    int p = last_slash_();
    if (p < 0) {
      len_ = 0;
    } else if (p == 0) {
      len_ = 1;
    } else {
      len_ = static_cast<uint32_t>(p);
    }
    buf_[len_] = '\0';
  }

  constexpr char const* filename() const noexcept {
    if (len_ == 0) return buf_;
    int p = last_slash_();
    if (p < 0) return buf_;
    return buf_ + p + 1;
  }

  constexpr string parent() const noexcept {
    string copy{*this};
    copy.pop();
    return copy;
  }

  // ── iterators ───────────────────────────────────────────────────

  constexpr char const* begin() const noexcept { return buf_; }
  constexpr char const* end() const noexcept { return buf_ + len_; }
  constexpr char* begin() noexcept { return buf_; }
  constexpr char* end() noexcept { return buf_ + len_; }

 private:
  constexpr int last_slash_() const noexcept {
    for (int i = static_cast<int>(len_) - 1; i >= 0; --i) {
      if (buf_[i] == '/') return i;
    }
    return -1;
  }
};

}  // namespace ogi
