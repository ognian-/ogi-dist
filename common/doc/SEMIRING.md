# Semiring: Algebraic Weight System

**Header:** `<ogi/semiring.hpp>`

A **semiring** is a set W equipped with two binary operations
(direct sum `+` and tensor product `*`) with identities (`zero()` and
`one()`) satisfying: (W, +, 0) is a commutative monoid; (W, *, 1) is a
monoid; multiplication distributes over addition; and 0 annihilates
multiplication (a * 0 = 0 * a = 0).  Semirings parameterize weighted
choice, dynamic-programming accumulation, scoring, and sparse matrix algebra.

---

## Semiring Concept

```cpp
template <typename W>
concept Semiring = requires(W a, W b) {
  { a + b } -> SameAs<W>;            // direct sum
  { a * b } -> SameAs<W>;            // tensor product
  { W::zero() } -> SameAs<W>;        // additive identity
  { W::one() } -> SameAs<W>;         // multiplicative identity
  { a == b } -> ConvertibleTo<bool>;  // equality
  { a <= b } -> ConvertibleTo<bool>;  // ordering for bounds
};
```

All concrete semirings below satisfy `Semiring`, verified by
`static_assert` at the end of the header.

---

## Standard Instances

| Type | Formal Name | Carrier | + (direct sum) | * (tensor) | zero | one | Domain |
|------|-------------|---------|----------------|------------|------|-----|--------|
| `tropical_semiring` | Tropical semiring (min-plus algebra) | N union {inf} | min | + | inf (`UINT32_MAX`) | 0 | Parsimony scoring, shortest-path |
| `boolean_semiring` | Two-element Boolean algebra | bool | or | and | false | true | Reachability, recognition |
| `probabilistic_semiring` | Probabilistic semiring | R>=0 | + | x | 0.0 | 1.0 | Likelihood, Inside algorithm |
| `integer_semiring` | Integer semiring | Z | + | x | 0 | 1 | Counting, signed weights |
| `product_semiring<W1, W2>` | Product semiring | W1 x W2 | componentwise | componentwise | (zero, zero) | (one, one) | Multi-objective optimization |

---

## Data Structures

### `tropical_semiring`

```cpp
struct tropical_semiring {
    uint32_t val;  //  4 B — weight value (UINT32_MAX = infinity)
};
```

Direct sum keeps minimum weight; tensor product accumulates costs.
Overflow-safe: if either operand is `UINT32_MAX` or addition wraps,
returns `zero()`.

### `boolean_semiring`

```cpp
struct boolean_semiring {
    bool val;  //  1 B — truth value
};
```

Direct sum = any valid derivation exists; tensor product = all must
be valid.

### `probabilistic_semiring`

```cpp
struct probabilistic_semiring {
    double val;  //  8 B — probability value
};
```

Direct sum marginalizes (sums probabilities); tensor product composes
(multiplies probabilities).

### `integer_semiring`

```cpp
struct integer_semiring {
    int32_t val;  //  4 B — signed integer weight
};
```

Standard integer arithmetic as a semiring.

### `product_semiring<W1, W2>`

```cpp
template <Semiring W1, Semiring W2>
struct product_semiring {
    ogi::pair<W1, W2> val;  //  sizeof(W1) + sizeof(W2)
};
```

Componentwise operations on pairs.  Used for multi-objective
optimization (e.g., parsimony + likelihood).

---

## Common Interface

Every instance provides:

| Method | Signature | Description |
|--------|-----------|-------------|
| `zero()` | `static constexpr W zero() noexcept` | Additive identity |
| `one()` | `static constexpr W one() noexcept` | Multiplicative identity |
| `operator+` | `constexpr W operator+(W rhs) const noexcept` | Direct sum |
| `operator*` | `constexpr W operator*(W rhs) const noexcept` | Tensor product |
| `operator==` | `constexpr bool operator==(const W&) const` | Equality (defaulted) |
| `operator<=>` | `constexpr auto operator<=>(const W&) const` | Three-way comparison (defaulted) |

All operations are `constexpr` and `noexcept`.

---

## Semiring Axiom Tests

When testing a semiring instance, verify:

1. **Associativity of +:** (a + b) + c = a + (b + c)
2. **Commutativity of +:** a + b = b + a
3. **Associativity of *:** (a * b) * c = a * (b * c)
4. **Distributivity:** a * (b + c) = (a * b) + (a * c) and (a + b) * c = (a * c) + (b * c)
5. **Identity elements:** a + zero() = a, a * one() = a, one() * a = a
6. **Annihilation:** a * zero() = zero(), zero() * a = zero()

---

## Usage in `common`

- `sparse_matrix::from_triplets` merges duplicate entries via semiring addition.
- `sparse_matrix::spmv` and `sparse_matrix::spmm` use semiring operations for
  matrix algebra.
- The standard instances are useful for shortest-path, reachability,
  likelihood, counting, and multi-objective optimization workloads.
