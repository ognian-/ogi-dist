#pragma once
namespace ogi {

// ── unexpected ──────────────────────────────────────────────────────

template <class E>
class unexpected {
  E val_;

 public:
  constexpr explicit unexpected(const E& e) noexcept : val_{e} {}
  constexpr explicit unexpected(E&& e) noexcept : val_{static_cast<E&&>(e)} {}

  constexpr E& error() & noexcept { return val_; }
  constexpr const E& error() const& noexcept { return val_; }
  constexpr E&& error() && noexcept { return static_cast<E&&>(val_); }
  constexpr const E&& error() const&& noexcept {
    return static_cast<const E&&>(val_);
  }
};

template <class E>
unexpected(E) -> unexpected<E>;

// ── expected ────────────────────────────────────────────────────────

template <class T, class E>
class expected {
  union {
    T val_;
    E err_;
  };
  bool has_val_;

 public:
  using value_type = T;
  using error_type = E;
  using unexpected_type = unexpected<E>;

  // ── constructors ────────────────────────────────────────────────

  constexpr expected() noexcept : val_{}, has_val_{true} {}

  constexpr expected(const T& v) noexcept : val_{v}, has_val_{true} {}

  constexpr expected(T&& v) noexcept
      : val_{static_cast<T&&>(v)}, has_val_{true} {}

  constexpr expected(unexpected<E> u) noexcept
      : err_{static_cast<E&&>(u.error())}, has_val_{false} {}

  constexpr expected(const expected& o) noexcept : has_val_{o.has_val_} {
    if (has_val_)
      new (&val_) T{o.val_};
    else
      new (&err_) E{o.err_};
  }

  constexpr expected(expected&& o) noexcept : has_val_{o.has_val_} {
    if (has_val_)
      new (&val_) T{static_cast<T&&>(o.val_)};
    else
      new (&err_) E{static_cast<E&&>(o.err_)};
  }

  // ── assignment ──────────────────────────────────────────────────

  constexpr expected& operator=(const expected& o) noexcept {
    if (this != &o) {
      destroy();
      has_val_ = o.has_val_;
      if (has_val_)
        new (&val_) T{o.val_};
      else
        new (&err_) E{o.err_};
    }
    return *this;
  }

  constexpr expected& operator=(expected&& o) noexcept {
    if (this != &o) {
      destroy();
      has_val_ = o.has_val_;
      if (has_val_)
        new (&val_) T{static_cast<T&&>(o.val_)};
      else
        new (&err_) E{static_cast<E&&>(o.err_)};
    }
    return *this;
  }

  // ── destructor ──────────────────────────────────────────────────

  constexpr ~expected() { destroy(); }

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

  constexpr E& error() & noexcept { return err_; }
  constexpr const E& error() const& noexcept { return err_; }

 private:
  constexpr void destroy() noexcept {
    if (has_val_)
      val_.~T();
    else
      err_.~E();
  }
};

// ── expected<void, E> ──────────────────────────────────────────────

template <class E>
class expected<void, E> {
  E err_;
  bool has_val_;

 public:
  using value_type = void;
  using error_type = E;
  using unexpected_type = unexpected<E>;

  // ── constructors ────────────────────────────────────────────────

  constexpr expected() noexcept : has_val_{true} {}

  constexpr expected(unexpected<E> u) noexcept
      : err_{static_cast<E&&>(u.error())}, has_val_{false} {}

  constexpr expected(const expected& o) noexcept : has_val_{o.has_val_} {
    if (!has_val_) new (&err_) E{o.err_};
  }

  constexpr expected(expected&& o) noexcept : has_val_{o.has_val_} {
    if (!has_val_) new (&err_) E{static_cast<E&&>(o.err_)};
  }

  // ── assignment ──────────────────────────────────────────────────

  constexpr expected& operator=(const expected& o) noexcept {
    if (this != &o) {
      if (!has_val_) err_.~E();
      has_val_ = o.has_val_;
      if (!has_val_) new (&err_) E{o.err_};
    }
    return *this;
  }

  constexpr expected& operator=(expected&& o) noexcept {
    if (this != &o) {
      if (!has_val_) err_.~E();
      has_val_ = o.has_val_;
      if (!has_val_) new (&err_) E{static_cast<E&&>(o.err_)};
    }
    return *this;
  }

  // ── destructor ──────────────────────────────────────────────────

  constexpr ~expected() {
    if (!has_val_) err_.~E();
  }

  // ── observers ───────────────────────────────────────────────────

  constexpr bool has_value() const noexcept { return has_val_; }
  constexpr explicit operator bool() const noexcept { return has_val_; }

  constexpr E& error() & noexcept { return err_; }
  constexpr const E& error() const& noexcept { return err_; }
};

}  // namespace ogi
