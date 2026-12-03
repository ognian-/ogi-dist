#pragma once

#include <ogi/utility.hpp>

namespace ogi {

// ── nullopt ────────────────────────────────────────────────────────

struct nullopt_t {
  constexpr explicit nullopt_t(int) noexcept {}
};

inline constexpr nullopt_t nullopt{0};

// ── optional ───────────────────────────────────────────────────────

template <class T>
class optional {
  union {
    T val_;
  };
  bool has_val_;

 public:
  using value_type = T;

  // ── constructors ────────────────────────────────────────────────

  constexpr optional() noexcept : has_val_{false} {}

  constexpr optional(nullopt_t) noexcept : has_val_{false} {}

  constexpr optional(const T& v) noexcept : val_{v}, has_val_{true} {}

  constexpr optional(T&& v) noexcept
      : val_{static_cast<T&&>(v)}, has_val_{true} {}

  constexpr optional(const optional& o) noexcept : has_val_{o.has_val_} {
    if (has_val_) new (&val_) T{o.val_};
  }

  constexpr optional(optional&& o) noexcept : has_val_{o.has_val_} {
    if (has_val_) new (&val_) T{static_cast<T&&>(o.val_)};
  }

  // ── assignment ──────────────────────────────────────────────────

  constexpr optional& operator=(nullopt_t) noexcept {
    reset();
    return *this;
  }

  constexpr optional& operator=(const optional& o) noexcept {
    if (this != &o) {
      if (has_val_ && o.has_val_) {
        val_ = o.val_;
      } else {
        reset();
        if (o.has_val_) {
          new (&val_) T{o.val_};
          has_val_ = true;
        }
      }
    }
    return *this;
  }

  constexpr optional& operator=(optional&& o) noexcept {
    if (this != &o) {
      if (has_val_ && o.has_val_) {
        val_ = static_cast<T&&>(o.val_);
      } else {
        reset();
        if (o.has_val_) {
          new (&val_) T{static_cast<T&&>(o.val_)};
          has_val_ = true;
        }
      }
    }
    return *this;
  }

  // ── destructor ──────────────────────────────────────────────────

  constexpr ~optional() { reset(); }

  // ── observers ───────────────────────────────────────────────────

  constexpr bool has_value() const noexcept { return has_val_; }
  constexpr explicit operator bool() const noexcept { return has_val_; }

  constexpr T& operator*() & noexcept { return val_; }
  constexpr const T& operator*() const& noexcept { return val_; }
  constexpr T&& operator*() && noexcept { return static_cast<T&&>(val_); }

  constexpr T* operator->() noexcept { return &val_; }
  constexpr const T* operator->() const noexcept { return &val_; }

  constexpr T& value() & noexcept { return val_; }
  constexpr const T& value() const& noexcept { return val_; }
  constexpr T&& value() && noexcept { return static_cast<T&&>(val_); }

  template <class U>
  constexpr T value_or(U&& dflt) const& noexcept {
    return has_val_ ? val_ : T(static_cast<U&&>(dflt));
  }

  template <class U>
  constexpr T value_or(U&& dflt) && noexcept {
    return has_val_ ? static_cast<T&&>(val_) : T(static_cast<U&&>(dflt));
  }

  // ── modifiers ───────────────────────────────────────────────────

  constexpr void reset() noexcept {
    if (has_val_) {
      val_.~T();
      has_val_ = false;
    }
  }

  template <class... Args>
  constexpr T& emplace(Args&&... args) noexcept {
    reset();
    new (&val_) T{static_cast<Args&&>(args)...};
    has_val_ = true;
    return val_;
  }
};

}  // namespace ogi
