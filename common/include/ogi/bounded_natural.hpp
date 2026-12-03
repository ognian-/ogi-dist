#pragma once

#include <ogi/expected.hpp>
#include <ogi/interval.hpp>

namespace ogi {

enum class natural_errc { invalid_argument, insufficient_scratch, result_limit, interrupted };
enum class natural_step { arithmetic, product, zero, normalization };
struct natural_control {
  void* context{};
  bool (*step)(void*,natural_step) noexcept{};
};

// Length-only workspace planning; no pointers, cap, allocation or callbacks.
// These counts do not validate actual spans or their normalization/byte extent.
// For normalized operands, minimum_result_limbs is only a lower width bound;
// a scratch carry word can normalize away. Size arithmetic overflow returns
// invalid_argument without touching caller storage. Zero MUL is planned before
// sum arithmetic; one-zero ADD still needs its nonzero carry-word workspace.
struct natural_size_plan {
  size_t scratch_limbs{};
  size_t minimum_result_limbs{};
};
[[nodiscard]] expected<natural_size_plan,natural_errc> natural_add_size_plan(
    size_t a_limbs,size_t b_limbs) noexcept;
[[nodiscard]] expected<natural_size_plan,natural_errc> natural_multiply_size_plan(
    size_t a_limbs,size_t b_limbs) noexcept;

// Normalized, nonnegative base-2^32 numbers, least-significant limb first.
// Empty is zero; a nonempty input must have a nonzero final limb. The caller
// keeps every span alive and unchanged throughout callbacks. Inputs may overlap
// each other; the complete scratch span must be disjoint from both inputs.
// Pointer checks reject extent overflow, not arbitrary inaccessible addresses.
//
// Success returns the used normalized scratch length. Each result is bounded
// by max_result_limbs; an extra scratch carry word can normalize away. ADD needs
// max(a.size,b.size)+1 scratch words for nonzero input; nonzero MUL needs a+b.
// Zero cases need no scratch. Malformed metadata/alias/insufficient scratch are
// rejected before writes; result-limit/interruption may leave modified scratch.
// No length/result is returned on failure: this is unpublished arithmetic
// workspace, not an owning or transactional destination.
//
// A callback is invoked before each arithmetic/carry, limb-product, clearing or
// normalization step. False stops before that step. A null callback opts out.
// Each kernel initializes every scratch word it reads. MUL with a one-word
// factor writes directly; otherwise it clears its used span.
// General MUL skips zero outer-word products but retains every row carry step;
// product callback counts depend on operand contents and orientation.
// Caller allocation, initialization and copy work are separate. No allocation,
// budget, copy charge, exception, decimal format or application/scientific policy
// is provided here.
[[nodiscard]] expected<size_t,natural_errc> natural_add(
    span<const uint32_t> a,span<const uint32_t> b,span<uint32_t> scratch,
    size_t max_result_limbs,natural_control = {}) noexcept;
[[nodiscard]] expected<size_t,natural_errc> natural_multiply(
    span<const uint32_t> a,span<const uint32_t> b,span<uint32_t> scratch,
    size_t max_result_limbs,natural_control = {}) noexcept;

} // namespace ogi
