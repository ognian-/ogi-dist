#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// ── function_ref<Sig> ──────────────────────────────────────────────
//
// Non-owning, type-erased view of an invocable matching the
// signature `Sig`.  Holds two pointer-sized fields: a `void*` to the
// bound callable and a function pointer to a small trampoline that
// invokes it.  Trivially copyable, sized like `2 * sizeof(void*)`,
// cheap to pass by value.
//
// Use cases:
//   - parameter type for a callback that does not need ownership of
//     the callable (the most common case);
//   - dropping a template parameter from a function that takes a
//     callable, when the callable does not need to outlive the call.
//
// Lifetime: the bound callable must outlive every invocation of the
// `function_ref`.  Passing a temporary callable as a function
// argument is fine — the temporary lives to the end of the full
// expression — but storing a `function_ref` in a longer-lived
// object risks a dangling reference.  For owning callable storage,
// use `capi::c_callback`.
//
// `Sig` is either a plain free function type `Ret(Args...)` or its
// `noexcept` form `Ret(Args...) noexcept`.  The noexcept variant
// constrains its constructor to callables whose call expression is
// non-throwing (via `is_nothrow_invocable_r_v`) and propagates the
// `noexcept` through the trampoline and `operator()`, so a
// `function_ref<Ret(Args...) noexcept>` can be invoked inside a
// `noexcept` function without compiler warnings.
//
// Both class callables (lambdas, functors) and free functions
// (passed as function names or function-pointer lvalues) are
// accepted; the trampoline handles the indirection difference.

template <class Sig>
class function_ref;

template <class Ret, class... Args>
class function_ref<Ret(Args...)> {
  using trampoline_t = Ret (*)(void*, Args...);

  void* obj_{nullptr};
  trampoline_t trampoline_{nullptr};

  template <class F>
  static Ret invoke(void* obj, Args... args) {
    return (*reinterpret_cast<F*>(obj))(static_cast<Args&&>(args)...);
  }

 public:
  function_ref() noexcept = default;
  function_ref(function_ref const&) noexcept = default;
  function_ref& operator=(function_ref const&) noexcept = default;

  // Bind to any callable matching `Ret(Args...)`.  Accepts both
  // lvalues and rvalues; the address of the callable is captured
  // and so the bound object must remain alive for as long as the
  // `function_ref` is invoked.
  template <class F>
    requires(!is_same_v<remove_cvref_t<F>, function_ref> &&
             is_invocable_r_v<Ret, F&, Args...>)
  function_ref(F&& f) noexcept
      : obj_{const_cast<void*>(reinterpret_cast<void const*>(&f))},
        trampoline_{&invoke<remove_reference_t<F>>} {}

  Ret operator()(Args... args) const {
    return trampoline_(obj_, static_cast<Args&&>(args)...);
  }

  explicit operator bool() const noexcept { return trampoline_ != nullptr; }
};

// ── function_ref<Ret(Args...) noexcept> ────────────────────────────
//
// Noexcept-form partial specialization.  Mirrors the plain form but
// with `noexcept` baked into the trampoline signature, the `invoke`
// helper, and `operator()`, so invoking a
// `function_ref<Ret(Args...) noexcept>` inside another `noexcept`
// function does not trip "call to non-noexcept function" warnings.
//
// The constructor constraint uses `is_nothrow_invocable_r_v` instead
// of `is_invocable_r_v`, rejecting callables whose call expression
// is not `noexcept` at compile time.  This is the strictness
// required for the trampoline's `noexcept` annotation to be
// truthful: if a bound callable could throw, `function_ref`'s
// terminate-on-throw promise would be a lie.
//
// Note that a noexcept-lambda is a different type from its plain
// cousin — `[]() noexcept {}` produces a closure whose `operator()`
// is `noexcept`, and `is_nothrow_invocable_r_v` picks up on that.

template <class Ret, class... Args>
class function_ref<Ret(Args...) noexcept> {
  using trampoline_t = Ret (*)(void*, Args...) noexcept;

  void* obj_{nullptr};
  trampoline_t trampoline_{nullptr};

  template <class F>
  static Ret invoke(void* obj, Args... args) noexcept {
    return (*reinterpret_cast<F*>(obj))(static_cast<Args&&>(args)...);
  }

 public:
  function_ref() noexcept = default;
  function_ref(function_ref const&) noexcept = default;
  function_ref& operator=(function_ref const&) noexcept = default;

  template <class F>
    requires(!is_same_v<remove_cvref_t<F>, function_ref> &&
             is_nothrow_invocable_r_v<Ret, F&, Args...>)
  function_ref(F&& f) noexcept
      : obj_{const_cast<void*>(reinterpret_cast<void const*>(&f))},
        trampoline_{&invoke<remove_reference_t<F>>} {}

  Ret operator()(Args... args) const noexcept {
    return trampoline_(obj_, static_cast<Args&&>(args)...);
  }

  explicit operator bool() const noexcept { return trampoline_ != nullptr; }
};

}  // namespace ogi
