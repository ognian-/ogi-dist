#pragma once

#include <compare>

#include <ogi/concepts.hpp>
#include <ogi/pair.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── semiring concept ────────────────────────────────────────────────

template <typename W>
concept Semiring = requires(W a, W b) {
  { a + b } -> SameAs<W>;             // ⊕ direct-sum
  { a* b } -> SameAs<W>;              // ⊗ tensor
  { W::zero() } -> SameAs<W>;         // additive identity
  { W::one() } -> SameAs<W>;          // multiplicative identity
  { a == b } -> ConvertibleTo<bool>;  // equality
  { a <= b } -> ConvertibleTo<bool>;  // ordering for bounds
};

// ── tropical semiring (ℕ ∪ {∞}, min, +, ∞, 0) ─────────────────────

struct tropical_semiring {
  uint32_t val;

  static constexpr tropical_semiring zero() noexcept { return {UINT32_MAX}; }
  static constexpr tropical_semiring one() noexcept { return {0}; }

  constexpr tropical_semiring operator+(tropical_semiring rhs) const noexcept {
    return {val < rhs.val ? val : rhs.val};
  }

  constexpr tropical_semiring operator*(tropical_semiring rhs) const noexcept {
    if (val == UINT32_MAX || rhs.val == UINT32_MAX) return zero();
    uint32_t sum = val + rhs.val;
    return {sum < val ? UINT32_MAX : sum};
  }

  constexpr bool operator==(const tropical_semiring&) const = default;
  constexpr auto operator<=>(const tropical_semiring&) const = default;
};

// ── boolean semiring (𝔹, ∨, ∧, false, true) ────────────────────────

struct boolean_semiring {
  bool val;

  static constexpr boolean_semiring zero() noexcept { return {false}; }
  static constexpr boolean_semiring one() noexcept { return {true}; }

  constexpr boolean_semiring operator+(boolean_semiring rhs) const noexcept {
    return {val || rhs.val};
  }

  constexpr boolean_semiring operator*(boolean_semiring rhs) const noexcept {
    return {val && rhs.val};
  }

  constexpr bool operator==(const boolean_semiring&) const = default;
  constexpr auto operator<=>(const boolean_semiring&) const = default;
};

// ── probabilistic semiring (ℝ≥0, +, ×, 0, 1) ──────────────────────

struct probabilistic_semiring {
  double val;

  static constexpr probabilistic_semiring zero() noexcept { return {0.0}; }
  static constexpr probabilistic_semiring one() noexcept { return {1.0}; }

  constexpr probabilistic_semiring operator+(
      probabilistic_semiring rhs) const noexcept {
    return {val + rhs.val};
  }

  constexpr probabilistic_semiring operator*(
      probabilistic_semiring rhs) const noexcept {
    return {val * rhs.val};
  }

  constexpr bool operator==(const probabilistic_semiring&) const = default;
  constexpr auto operator<=>(const probabilistic_semiring&) const = default;
};

// ── integer semiring (ℤ, +, ×, 0, 1) ──────────────────────────────

struct integer_semiring {
  int32_t val;

  static constexpr integer_semiring zero() noexcept { return {0}; }
  static constexpr integer_semiring one() noexcept { return {1}; }

  constexpr integer_semiring operator+(integer_semiring rhs) const noexcept {
    return {val + rhs.val};
  }

  constexpr integer_semiring operator*(integer_semiring rhs) const noexcept {
    return {val * rhs.val};
  }

  constexpr bool operator==(const integer_semiring&) const = default;
  constexpr auto operator<=>(const integer_semiring&) const = default;
};

// ── product semiring (componentwise) ────────────────────────────────

template <Semiring W1, Semiring W2>
struct product_semiring {
  ogi::pair<W1, W2> val;

  static constexpr product_semiring zero() noexcept {
    return {{W1::zero(), W2::zero()}};
  }
  static constexpr product_semiring one() noexcept {
    return {{W1::one(), W2::one()}};
  }

  constexpr product_semiring operator+(product_semiring rhs) const noexcept {
    return {{val.first + rhs.val.first, val.second + rhs.val.second}};
  }

  constexpr product_semiring operator*(product_semiring rhs) const noexcept {
    return {{val.first * rhs.val.first, val.second * rhs.val.second}};
  }

  constexpr bool operator==(const product_semiring&) const = default;
  constexpr auto operator<=>(const product_semiring&) const = default;
};

// ── concept satisfaction checks ─────────────────────────────────────

static_assert(Semiring<tropical_semiring>);
static_assert(Semiring<boolean_semiring>);
static_assert(Semiring<probabilistic_semiring>);
static_assert(Semiring<integer_semiring>);
static_assert(Semiring<product_semiring<tropical_semiring, boolean_semiring>>);

}  // namespace ogi
