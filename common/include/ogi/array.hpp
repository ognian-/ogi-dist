#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// ── reverse pointer iterator (for rbegin/rend) ─────────────────────

namespace detail {

template <class T>
struct reverse_ptr_iter {
  T* ptr_;

  constexpr explicit reverse_ptr_iter(T* p) noexcept : ptr_(p) {}

  constexpr T& operator*() const noexcept {
    T* tmp = ptr_;
    return *--tmp;
  }
  constexpr T* operator->() const noexcept { return ptr_ - 1; }

  constexpr reverse_ptr_iter& operator++() noexcept {
    --ptr_;
    return *this;
  }
  constexpr reverse_ptr_iter operator++(int) noexcept {
    auto t = *this;
    --ptr_;
    return t;
  }
  constexpr reverse_ptr_iter& operator--() noexcept {
    ++ptr_;
    return *this;
  }
  constexpr reverse_ptr_iter operator--(int) noexcept {
    auto t = *this;
    ++ptr_;
    return t;
  }

  friend constexpr bool operator==(reverse_ptr_iter a,
                                    reverse_ptr_iter b) noexcept {
    return a.ptr_ == b.ptr_;
  }
  friend constexpr bool operator!=(reverse_ptr_iter a,
                                    reverse_ptr_iter b) noexcept {
    return a.ptr_ != b.ptr_;
  }
};

}  // namespace detail

// ── array ───────────────────────────────────────────────────────────

template <class T, size_t N>
struct array {
  using value_type = T;
  using size_type = size_t;
  using difference_type = ptrdiff_t;
  using reference = T&;
  using const_reference = T const&;
  using iterator = T*;
  using const_iterator = T const*;
  using reverse_iterator = detail::reverse_ptr_iter<T>;
  using const_reverse_iterator = detail::reverse_ptr_iter<T const>;

  T elems_[N];

  static constexpr size_t size() noexcept { return N; }
  static constexpr bool empty() noexcept { return N == 0; }

  constexpr T* data() noexcept { return elems_; }
  constexpr T const* data() const noexcept { return elems_; }

  constexpr T& operator[](size_t i) noexcept {
#ifndef NDEBUG
    if (i >= N) trap();
#endif
    return elems_[i];
  }
  constexpr T const& operator[](size_t i) const noexcept {
#ifndef NDEBUG
    if (i >= N) trap();
#endif
    return elems_[i];
  }

  constexpr T& at(size_t i) noexcept {
    if (i >= N) trap();
    return elems_[i];
  }
  constexpr T const& at(size_t i) const noexcept {
    if (i >= N) trap();
    return elems_[i];
  }

  constexpr T* begin() noexcept { return elems_; }
  constexpr T const* begin() const noexcept { return elems_; }
  constexpr T* end() noexcept { return elems_ + N; }
  constexpr T const* end() const noexcept { return elems_ + N; }

  constexpr T const* cbegin() const noexcept { return elems_; }
  constexpr T const* cend() const noexcept { return elems_ + N; }

  constexpr reverse_iterator rbegin() noexcept {
    return reverse_iterator(elems_ + N);
  }
  constexpr const_reverse_iterator rbegin() const noexcept {
    return const_reverse_iterator(elems_ + N);
  }
  constexpr reverse_iterator rend() noexcept {
    return reverse_iterator(elems_);
  }
  constexpr const_reverse_iterator rend() const noexcept {
    return const_reverse_iterator(elems_);
  }

  constexpr const_reverse_iterator crbegin() const noexcept {
    return const_reverse_iterator(elems_ + N);
  }
  constexpr const_reverse_iterator crend() const noexcept {
    return const_reverse_iterator(elems_);
  }

  constexpr T& front() noexcept { return elems_[0]; }
  constexpr T const& front() const noexcept { return elems_[0]; }
  constexpr T& back() noexcept { return elems_[N - 1]; }
  constexpr T const& back() const noexcept { return elems_[N - 1]; }

  constexpr void fill(T const& val) noexcept {
    if constexpr (is_trivially_copyable_v<T> && sizeof(T) == 1) {
      if !consteval {
        memset(elems_, bit_cast<unsigned char>(val), N);
        return;
      }
    }
    for (size_t i = 0; i < N; ++i) elems_[i] = val;
  }

  friend constexpr bool operator==(array const& a, array const& b) noexcept {
    for (size_t i = 0; i < N; ++i)
      if (!(a.data()[i] == b.data()[i])) return false;
    return true;
  }
  friend constexpr bool operator!=(array const& a, array const& b) noexcept {
    return !(a == b);
  }
  friend constexpr bool operator<(array const& a, array const& b) noexcept {
    for (size_t i = 0; i < N; ++i) {
      if (a.data()[i] < b.data()[i]) return true;
      if (b.data()[i] < a.data()[i]) return false;
    }
    return false;
  }
  friend constexpr bool operator<=(array const& a, array const& b) noexcept {
    return !(b < a);
  }
  friend constexpr bool operator>(array const& a, array const& b) noexcept {
    return b < a;
  }
  friend constexpr bool operator>=(array const& a, array const& b) noexcept {
    return !(a < b);
  }
};

// ── array<T, 0> specialization ──────────────────────────────────────

template <class T>
struct array<T, 0> {
  using value_type = T;
  using size_type = size_t;
  using difference_type = ptrdiff_t;
  using reference = T&;
  using const_reference = T const&;
  using iterator = T*;
  using const_iterator = T const*;
  using reverse_iterator = detail::reverse_ptr_iter<T>;
  using const_reverse_iterator = detail::reverse_ptr_iter<T const>;

  static constexpr size_t size() noexcept { return 0; }
  static constexpr bool empty() noexcept { return true; }

  constexpr T* data() noexcept { return nullptr; }
  constexpr T const* data() const noexcept { return nullptr; }

  constexpr T& operator[](size_t) noexcept { trap(); }
  constexpr T const& operator[](size_t) const noexcept { trap(); }

  constexpr T& at(size_t) noexcept { trap(); }
  constexpr T const& at(size_t) const noexcept { trap(); }

  constexpr T* begin() noexcept { return nullptr; }
  constexpr T const* begin() const noexcept { return nullptr; }
  constexpr T* end() noexcept { return nullptr; }
  constexpr T const* end() const noexcept { return nullptr; }

  constexpr T const* cbegin() const noexcept { return nullptr; }
  constexpr T const* cend() const noexcept { return nullptr; }

  constexpr reverse_iterator rbegin() noexcept {
    return reverse_iterator(nullptr);
  }
  constexpr const_reverse_iterator rbegin() const noexcept {
    return const_reverse_iterator(nullptr);
  }
  constexpr reverse_iterator rend() noexcept {
    return reverse_iterator(nullptr);
  }
  constexpr const_reverse_iterator rend() const noexcept {
    return const_reverse_iterator(nullptr);
  }

  constexpr const_reverse_iterator crbegin() const noexcept {
    return const_reverse_iterator(nullptr);
  }
  constexpr const_reverse_iterator crend() const noexcept {
    return const_reverse_iterator(nullptr);
  }

  constexpr T& front() noexcept { trap(); }
  constexpr T const& front() const noexcept { trap(); }
  constexpr T& back() noexcept { trap(); }
  constexpr T const& back() const noexcept { trap(); }

  constexpr void fill(T const&) noexcept {}

  friend constexpr bool operator==(array const&, array const&) noexcept {
    return true;
  }
  friend constexpr bool operator!=(array const&, array const&) noexcept {
    return false;
  }
  friend constexpr bool operator<(array const&, array const&) noexcept {
    return false;
  }
  friend constexpr bool operator<=(array const&, array const&) noexcept {
    return true;
  }
  friend constexpr bool operator>(array const&, array const&) noexcept {
    return false;
  }
  friend constexpr bool operator>=(array const&, array const&) noexcept {
    return true;
  }
};

// ── structured binding support (get) ────────────────────────────────

template <size_t I, class T, size_t N>
constexpr T& get(array<T, N>& a) noexcept {
  static_assert(I < N, "array index out of bounds");
  return a.elems_[I];
}

template <size_t I, class T, size_t N>
constexpr T const& get(array<T, N> const& a) noexcept {
  static_assert(I < N, "array index out of bounds");
  return a.elems_[I];
}

template <size_t I, class T, size_t N>
constexpr T&& get(array<T, N>&& a) noexcept {
  static_assert(I < N, "array index out of bounds");
  return static_cast<T&&>(a.elems_[I]);
}

// ── deduction guide ─────────────────────────────────────────────────

template <class T, class... U>
array(T, U...) -> array<T, 1 + sizeof...(U)>;

}  // namespace ogi

// ── std tuple protocol (structured binding) ─────────────────────────

namespace std {

template <class>
struct tuple_size;
template <decltype(sizeof(int)), class>
struct tuple_element;

template <class T, decltype(sizeof(int)) N>
struct tuple_size<ogi::array<T, N>> {
  static constexpr decltype(sizeof(int)) value = N;
};

template <decltype(sizeof(int)) I, class T, decltype(sizeof(int)) N>
struct tuple_element<I, ogi::array<T, N>> {
  using type = T;
};

}  // namespace std
