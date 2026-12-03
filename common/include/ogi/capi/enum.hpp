#pragma once

#include <initializer_list>
#include <optional>
#include <string_view>
#include <ogi/optional.hpp>
#include <ogi/ranges.hpp>
#include <ogi/type_traits.hpp>

#include <ogi/capi/detail/pp_helpers.hpp>

#if __has_include(<meta>)
#include <meta>
#endif

namespace ogi::capi {

// ── CAPI_ENUM ───────────────────────────────────────────────────────

#define CAPI_ENUM(c_tag, CppName, underlying, ...)                         \
  enum class CppName : underlying {                                        \
    CAPI_DETAIL_FOR_EACH(CAPI_DETAIL_ENUM_MEMBER, __VA_ARGS__)             \
  };                                                                       \
  inline CppName to_cpp(c_tag val) noexcept {                              \
    switch (val) {                                                         \
      CAPI_DETAIL_FOR_EACH1(CAPI_DETAIL_TO_CPP_CASE, CppName, __VA_ARGS__) \
    }                                                                      \
    ::ogi::unreachable();                                                  \
  }                                                                        \
  inline c_tag to_c(CppName val) noexcept {                                \
    switch (val) {                                                         \
      CAPI_DETAIL_FOR_EACH2(CAPI_DETAIL_TO_C_CASE, c_tag, CppName,         \
                            __VA_ARGS__)                                   \
    }                                                                      \
    ::ogi::unreachable();                                                  \
  }                                                                        \
  inline underlying to_underlying(CppName val) noexcept {                  \
    return static_cast<underlying>(val);                                   \
  }

// ── CAPI_ENUM_ALIAS ─────────────────────────────────────────────────

#define CAPI_ENUM_ALIAS(c_tag, CppName, underlying, ...)                 \
  enum class CppName : underlying {                                      \
    CAPI_DETAIL_FOR_EACH(CAPI_DETAIL_ALIAS_MEMBER, __VA_ARGS__)          \
  };                                                                     \
  inline CppName to_cpp(c_tag val) noexcept {                            \
    switch (val) {                                                       \
      CAPI_DETAIL_FOR_EACH1(CAPI_DETAIL_ALIAS_TO_CPP_CASE, CppName,      \
                            __VA_ARGS__)                                 \
    }                                                                    \
    ::ogi::unreachable();                                                \
  }                                                                      \
  inline c_tag to_c(CppName val) noexcept {                              \
    switch (val) {                                                       \
      CAPI_DETAIL_FOR_EACH2(CAPI_DETAIL_ALIAS_TO_C_CASE, c_tag, CppName, \
                            __VA_ARGS__)                                 \
    }                                                                    \
    ::ogi::unreachable();                                                \
  }                                                                      \
  inline underlying to_underlying(CppName val) noexcept {                \
    return static_cast<underlying>(val);                                 \
  }

// ── auto_enum (P2996) ──────────────────────────────────────────────

#if __has_include(<meta>)

template <class E>
consteval std::string_view auto_enum_name(E val) {
  for (auto e : std::meta::enumerators_of(^^E)) {
    if (std::meta::extract<E>(e) == val) return std::meta::identifier_of(e);
  }
  return {};
}

template <class E>
consteval std::optional<E> auto_enum_cast(ogi::underlying_type_t<E> raw) {
  for (auto e : std::meta::enumerators_of(^^E)) {
    if (static_cast<ogi::underlying_type_t<E>>(std::meta::extract<E>(e)) == raw)
      return std::meta::extract<E>(e);
  }
  return std::nullopt;
}

#endif  // __has_include(<meta>)

// ── enum_set ────────────────────────────────────────────────────────

template <class E>
class enum_set {
  using underlying = ogi::underlying_type_t<E>;
  using unsigned_t = ogi::make_unsigned_t<underlying>;
  underlying bits_{0};

 public:
  constexpr enum_set() noexcept = default;

  constexpr enum_set(std::initializer_list<E> init) noexcept {
    for (auto e : init) bits_ |= static_cast<underlying>(e);
  }

  constexpr explicit enum_set(underlying raw) noexcept : bits_{raw} {}

  // ── element operations ──────────────────────────────────────────

  constexpr enum_set& set(E e) noexcept {
    bits_ |= static_cast<underlying>(e);
    return *this;
  }

  constexpr enum_set& clear(E e) noexcept {
    bits_ &= ~static_cast<underlying>(e);
    return *this;
  }

  constexpr bool test(E e) const noexcept {
    return (bits_ & static_cast<underlying>(e)) != 0;
  }

  constexpr bool contains(E e) const noexcept { return test(e); }

  // ── queries ─────────────────────────────────────────────────────

  constexpr bool empty() const noexcept { return bits_ == 0; }

  constexpr int popcount() const noexcept {
    return ogi::popcount(static_cast<unsigned_t>(bits_));
  }

  constexpr underlying raw() const noexcept { return bits_; }

  // ── set algebra ─────────────────────────────────────────────────

  constexpr enum_set operator|(enum_set other) const noexcept {
    return enum_set{static_cast<underlying>(bits_ | other.bits_)};
  }

  constexpr enum_set operator&(enum_set other) const noexcept {
    return enum_set{static_cast<underlying>(bits_ & other.bits_)};
  }

  constexpr enum_set operator^(enum_set other) const noexcept {
    return enum_set{static_cast<underlying>(bits_ ^ other.bits_)};
  }

  constexpr enum_set operator~() const noexcept {
    return enum_set{static_cast<underlying>(~bits_)};
  }

  constexpr enum_set& operator|=(enum_set other) noexcept {
    bits_ |= other.bits_;
    return *this;
  }

  constexpr enum_set& operator&=(enum_set other) noexcept {
    bits_ &= other.bits_;
    return *this;
  }

  constexpr enum_set& operator^=(enum_set other) noexcept {
    bits_ ^= other.bits_;
    return *this;
  }

  constexpr bool operator==(const enum_set&) const = default;

  // ── iteration ───────────────────────────────────────────────────

  struct iterator {
    using difference_type = ptrdiff_t;
    using value_type = E;

    unsigned_t remaining;

    constexpr E operator*() const noexcept {
      return static_cast<E>(
          static_cast<underlying>(unsigned_t{1} << countr_zero(remaining)));
    }

    constexpr iterator& operator++() noexcept {
      remaining &= remaining - 1;
      return *this;
    }

    constexpr iterator operator++(int) noexcept {
      auto tmp = *this;
      ++(*this);
      return tmp;
    }

    constexpr bool operator==(ogi::default_sentinel_t) const noexcept {
      return remaining == 0;
    }
  };

  constexpr iterator begin() const noexcept {
    return iterator{static_cast<unsigned_t>(bits_)};
  }

  constexpr ogi::default_sentinel_t end() const noexcept { return {}; }
};

// ── enum_traits ─────────────────────────────────────────────────────

template <class E>
struct enum_traits;

template <class E>
  requires requires { enum_traits<E>::enum_cast; }
ogi::optional<E> enum_cast(ogi::underlying_type_t<E> val) {
  return enum_traits<E>::enum_cast(val);
}

template <class E>
  requires requires { enum_traits<E>::enum_name; }
ogi::optional<std::string_view> enum_name(E val) {
  return enum_traits<E>::enum_name(val);
}

}  // namespace ogi::capi
