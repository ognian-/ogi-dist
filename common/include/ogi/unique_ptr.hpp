#pragma once

#include <ogi/magic/runtime_mode.hpp>
#include <ogi/utility.hpp>

#include <stdlib.h>

namespace ogi {

// ── default_delete ─────────────────────────────────────────────────

template <class T>
struct default_delete;

#if OGI_HOSTED_CXX_RUNTIME
template <class T>
struct default_delete {
  constexpr default_delete() noexcept = default;

  template <class U>
  constexpr default_delete(default_delete<U> const&) noexcept
      requires(is_convertible_v<U*, T*>) {}

  void operator()(T* p) const noexcept {
    static_assert(sizeof(T) > 0, "cannot delete incomplete type");
    delete p;
  }
};

template <class T>
struct default_delete<T[]> {
  constexpr default_delete() noexcept = default;

  template <class U>
  constexpr default_delete(default_delete<U[]> const&) noexcept
      requires(is_convertible_v<U(*)[], T(*)[]>) {}

  void operator()(T* p) const noexcept {
    static_assert(sizeof(T) > 0, "cannot delete incomplete type");
    delete[] p;
  }
};
#endif

// ── malloc_delete ──────────────────────────────────────────────────
// Calls ::free() without invoking destructors. Safe for trivial types
// (byte, int, PODs). Do not use with non-trivially-destructible types.

struct malloc_delete {
  void operator()(void* p) const noexcept { ::free(p); }
};

// ── unique_ptr (single object) ────────────────────────────────────

template <class T, class D = default_delete<T>>
class unique_ptr {
  T* ptr_{};
  [[no_unique_address]] D deleter_{};

 public:
  using pointer      = T*;
  using element_type = T;
  using deleter_type = D;

  constexpr unique_ptr() noexcept = default;
  constexpr unique_ptr(decltype(nullptr)) noexcept {}

  explicit unique_ptr(T* p) noexcept : ptr_{p} {}

  // Non-reference deleter: copy or move
  unique_ptr(T* p, const D& d) noexcept requires(!is_reference_v<D>)
      : ptr_{p}, deleter_{d} {}
  unique_ptr(T* p, D&& d) noexcept requires(!is_reference_v<D>)
      : ptr_{p}, deleter_{ogi::move(d)} {}

  // Reference deleter: bind to lvalue only
  unique_ptr(T* p, D d) noexcept requires(is_lvalue_reference_v<D>)
      : ptr_{p}, deleter_{d} {}
  unique_ptr(T* p, remove_reference_t<D>&&) noexcept
      requires(is_lvalue_reference_v<D>) = delete;

  ~unique_ptr() noexcept {
    if (ptr_) deleter_(ptr_);
  }

  unique_ptr(unique_ptr&& o) noexcept
      : ptr_{o.release()}, deleter_{ogi::forward<D>(o.deleter_)} {}

  template <class U, class E>
  unique_ptr(unique_ptr<U, E>&& o) noexcept
      requires(is_convertible_v<U*, T*> && !is_array_v<U> &&
               ((is_reference_v<D> && is_same_v<E, D>) ||
                (!is_reference_v<D> && is_convertible_v<E, D>)))
      : ptr_{o.release()}, deleter_{ogi::forward<E>(o.get_deleter())} {}

  unique_ptr& operator=(unique_ptr&& o) noexcept {
    reset(o.release());
    deleter_ = ogi::forward<D>(o.deleter_);
    return *this;
  }

  template <class U, class E>
  unique_ptr& operator=(unique_ptr<U, E>&& o) noexcept
      requires(is_convertible_v<U*, T*> && !is_array_v<U> &&
               ((is_reference_v<D> && is_same_v<E, D>) ||
                (!is_reference_v<D> && is_convertible_v<E, D>))) {
    reset(o.release());
    deleter_ = ogi::forward<E>(o.get_deleter());
    return *this;
  }

  unique_ptr& operator=(decltype(nullptr)) noexcept {
    reset();
    return *this;
  }

  unique_ptr(unique_ptr const&) = delete;
  unique_ptr& operator=(unique_ptr const&) = delete;

  T* get() const noexcept { return ptr_; }
  D& get_deleter() noexcept { return deleter_; }
  D const& get_deleter() const noexcept { return deleter_; }

  T* release() noexcept { return ogi::exchange(ptr_, nullptr); }

  void reset(T* p = nullptr) noexcept {
    T* old = ogi::exchange(ptr_, p);
    if (old) deleter_(old);
  }

  T& operator*() const noexcept { return *ptr_; }
  T* operator->() const noexcept { return ptr_; }

  explicit operator bool() const noexcept { return ptr_ != nullptr; }

  void swap(unique_ptr& o) noexcept {
    ogi::swap(ptr_, o.ptr_);
    ogi::swap(deleter_, o.deleter_);
  }

  // ── hidden-friend comparisons (ADL-only) ──────────────────────
  friend bool operator==(unique_ptr const& a, unique_ptr const& b) noexcept {
    return a.ptr_ == b.ptr_;
  }
  friend bool operator!=(unique_ptr const& a, unique_ptr const& b) noexcept {
    return a.ptr_ != b.ptr_;
  }
  template <class U, class E>
  friend bool operator==(unique_ptr const& a,
                          unique_ptr<U, E> const& b) noexcept {
    return a.ptr_ == b.get();
  }
  template <class U, class E>
  friend bool operator!=(unique_ptr const& a,
                          unique_ptr<U, E> const& b) noexcept {
    return a.ptr_ != b.get();
  }
  friend bool operator==(unique_ptr const& p, decltype(nullptr)) noexcept {
    return !p.ptr_;
  }
  friend bool operator==(decltype(nullptr), unique_ptr const& p) noexcept {
    return !p.ptr_;
  }
  friend bool operator!=(unique_ptr const& p, decltype(nullptr)) noexcept {
    return p.ptr_;
  }
  friend bool operator!=(decltype(nullptr), unique_ptr const& p) noexcept {
    return p.ptr_;
  }
};

// ── unique_ptr (array) ────────────────────────────────────────────

template <class T, class D>
class unique_ptr<T[], D> {
  T* ptr_{};
  [[no_unique_address]] D deleter_{};

 public:
  using pointer      = T*;
  using element_type = T;
  using deleter_type = D;

  constexpr unique_ptr() noexcept = default;
  constexpr unique_ptr(decltype(nullptr)) noexcept {}

  template <class U>
  explicit unique_ptr(U* p) noexcept requires(is_same_v<U, T>)
      : ptr_{p} {}

  // Non-reference deleter: copy or move
  unique_ptr(T* p, const D& d) noexcept requires(!is_reference_v<D>)
      : ptr_{p}, deleter_{d} {}
  unique_ptr(T* p, D&& d) noexcept requires(!is_reference_v<D>)
      : ptr_{p}, deleter_{ogi::move(d)} {}

  // Reference deleter: bind to lvalue only
  unique_ptr(T* p, D d) noexcept requires(is_lvalue_reference_v<D>)
      : ptr_{p}, deleter_{d} {}
  unique_ptr(T* p, remove_reference_t<D>&&) noexcept
      requires(is_lvalue_reference_v<D>) = delete;

  ~unique_ptr() noexcept {
    if (ptr_) deleter_(ptr_);
  }

  unique_ptr(unique_ptr&& o) noexcept
      : ptr_{o.release()}, deleter_{ogi::forward<D>(o.deleter_)} {}

  unique_ptr& operator=(unique_ptr&& o) noexcept {
    reset(o.release());
    deleter_ = ogi::forward<D>(o.deleter_);
    return *this;
  }

  unique_ptr& operator=(decltype(nullptr)) noexcept {
    reset();
    return *this;
  }

  unique_ptr(unique_ptr const&) = delete;
  unique_ptr& operator=(unique_ptr const&) = delete;

  T* get() const noexcept { return ptr_; }
  D& get_deleter() noexcept { return deleter_; }
  D const& get_deleter() const noexcept { return deleter_; }

  T* release() noexcept { return ogi::exchange(ptr_, nullptr); }

  void reset(T* p = nullptr) noexcept {
    T* old = ogi::exchange(ptr_, p);
    if (old) deleter_(old);
  }

  T& operator[](size_t i) const noexcept { return ptr_[i]; }

  explicit operator bool() const noexcept { return ptr_ != nullptr; }

  void swap(unique_ptr& o) noexcept {
    ogi::swap(ptr_, o.ptr_);
    ogi::swap(deleter_, o.deleter_);
  }

  // ── hidden-friend comparisons (ADL-only) ──────────────────────
  friend bool operator==(unique_ptr const& a, unique_ptr const& b) noexcept {
    return a.ptr_ == b.ptr_;
  }
  friend bool operator!=(unique_ptr const& a, unique_ptr const& b) noexcept {
    return a.ptr_ != b.ptr_;
  }
  friend bool operator==(unique_ptr const& p, decltype(nullptr)) noexcept {
    return !p.ptr_;
  }
  friend bool operator==(decltype(nullptr), unique_ptr const& p) noexcept {
    return !p.ptr_;
  }
  friend bool operator!=(unique_ptr const& p, decltype(nullptr)) noexcept {
    return p.ptr_;
  }
  friend bool operator!=(decltype(nullptr), unique_ptr const& p) noexcept {
    return p.ptr_;
  }
};

// ── make_unique ───────────────────────────────────────────────────

#if OGI_HOSTED_CXX_RUNTIME
template <class T, class... Args>
unique_ptr<T> make_unique(Args&&... args) requires(!is_array_v<T>) {
  return unique_ptr<T>(new T(ogi::forward<Args>(args)...));
}

template <class T>
unique_ptr<T> make_unique(size_t n) requires(is_unbounded_array_v<T>) {
  return unique_ptr<T>(new remove_extent_t<T>[n]());
}

template <class T>
unique_ptr<T> make_unique_for_overwrite() requires(!is_array_v<T>) {
  return unique_ptr<T>(new T);
}

template <class T>
unique_ptr<T> make_unique_for_overwrite(size_t n)
    requires(is_unbounded_array_v<T>) {
  return unique_ptr<T>(new remove_extent_t<T>[n]);
}
#endif

}  // namespace ogi
