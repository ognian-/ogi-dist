#pragma once

#include <ogi/new.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi::capi {

// ── context_pos / context_qual ──────────────────────────────────────

enum class context_pos { first, last };
enum class context_qual { non_const, const_qualified };

// ── c_callback (owning, SBO) ───────────────────────────────────────

template <class Sig, context_pos Pos = context_pos::first,
          context_qual Qual = context_qual::non_const>
class c_callback;

template <class Ret, class... Args, context_pos Pos, context_qual Qual>
class c_callback<Ret(Args...), Pos, Qual> {
  // ── SBO storage ─────────────────────────────────────────────────

  static constexpr size_t buf_size = 3 * sizeof(void*);
  static constexpr size_t buf_align = alignof(void*);

  alignas(buf_align) char buf_[buf_size]{};

  using invoke_fn_t = Ret (*)(void*, Args...);
  using destroy_fn_t = void (*)(void*) noexcept;
  using move_fn_t = void (*)(void*, void*) noexcept;

  invoke_fn_t invoke_{nullptr};
  destroy_fn_t destroy_{nullptr};
  move_fn_t move_{nullptr};

  template <class F>
  static Ret invoke_impl(void* p, Args... args) {
    return (*static_cast<F*>(p))(args...);
  }

  template <class F>
  static void destroy_impl(void* p) noexcept {
    static_cast<F*>(p)->~F();
  }

  template <class F>
  static void move_impl(void* dst, void* src) noexcept {
    new (dst) F(ogi::move(*static_cast<F*>(src)));
    static_cast<F*>(src)->~F();
  }

  // ── Trampoline types ────────────────────────────────────────────

  using context_ptr_t =
      ogi::conditional_t<Qual == context_qual::const_qualified, const void*,
                         void*>;

  using trampoline_first_t = Ret (*)(context_ptr_t, Args...);
  using trampoline_last_t = Ret (*)(Args..., context_ptr_t);

  static Ret trampoline_first(context_ptr_t ctx, Args... args) {
    auto* self = static_cast<c_callback*>(const_cast<void*>(ctx));
    return self->invoke_(self->buf_, args...);
  }

  static Ret trampoline_last(Args... args, context_ptr_t ctx) {
    auto* self = static_cast<c_callback*>(const_cast<void*>(ctx));
    return self->invoke_(self->buf_, args...);
  }

 public:
  using trampoline_t =
      ogi::conditional_t<Pos == context_pos::first, trampoline_first_t,
                         trampoline_last_t>;

  c_callback() noexcept = default;

  template <class F>
    requires(ogi::is_invocable_r_v<Ret, F, Args...> &&
             !ogi::is_same_v<ogi::remove_cvref_t<F>, c_callback>)
  explicit c_callback(F f) noexcept {
    static_assert(sizeof(F) <= buf_size, "callable too large for SBO buffer");
    static_assert(alignof(F) <= buf_align,
                  "callable alignment exceeds SBO buffer");
    new (buf_) F(ogi::move(f));
    invoke_ = &invoke_impl<F>;
    destroy_ = &destroy_impl<F>;
    move_ = &move_impl<F>;
  }

  ~c_callback() noexcept {
    if (destroy_) destroy_(buf_);
  }

  c_callback(c_callback&& other) noexcept
      : invoke_{other.invoke_}, destroy_{other.destroy_}, move_{other.move_} {
    if (move_) {
      move_(buf_, other.buf_);
      other.invoke_ = nullptr;
      other.destroy_ = nullptr;
      other.move_ = nullptr;
    }
  }

  c_callback& operator=(c_callback&& other) noexcept {
    if (this != &other) {
      if (destroy_) destroy_(buf_);
      invoke_ = other.invoke_;
      destroy_ = other.destroy_;
      move_ = other.move_;
      if (move_) {
        move_(buf_, other.buf_);
        other.invoke_ = nullptr;
        other.destroy_ = nullptr;
        other.move_ = nullptr;
      }
    }
    return *this;
  }

  c_callback(const c_callback&) = delete;
  c_callback& operator=(const c_callback&) = delete;

  [[nodiscard]] trampoline_t fn_ptr() const noexcept {
    if constexpr (Pos == context_pos::first)
      return &trampoline_first;
    else
      return &trampoline_last;
  }

  [[nodiscard]] context_ptr_t context() const noexcept {
    return const_cast<void*>(static_cast<const void*>(this));
  }

  template <class RegFn>
  void register_with(RegFn&& reg_fn) {
    reg_fn(fn_ptr(), context());
  }

  explicit operator bool() const noexcept { return invoke_ != nullptr; }
};

// ── c_callback_ref (non-owning) ────────────────────────────────────

template <class Sig, context_pos Pos = context_pos::first,
          context_qual Qual = context_qual::non_const>
class c_callback_ref;

template <class Ret, class... Args, context_pos Pos, context_qual Qual>
class c_callback_ref<Ret(Args...), Pos, Qual> {
  using context_ptr_t =
      ogi::conditional_t<Qual == context_qual::const_qualified, const void*,
                         void*>;

  using trampoline_first_t = Ret (*)(context_ptr_t, Args...);
  using trampoline_last_t = Ret (*)(Args..., context_ptr_t);

 public:
  using trampoline_t =
      ogi::conditional_t<Pos == context_pos::first, trampoline_first_t,
                         trampoline_last_t>;

 private:
  context_ptr_t ctx_{nullptr};
  trampoline_t trampoline_{nullptr};

  template <class F>
  static Ret make_trampoline_first(context_ptr_t ctx, Args... args) {
    if constexpr (Qual == context_qual::const_qualified)
      return (*static_cast<F*>(const_cast<void*>(ctx)))(args...);
    else
      return (*static_cast<F*>(ctx))(args...);
  }

  template <class F>
  static Ret make_trampoline_last(Args... args, context_ptr_t ctx) {
    if constexpr (Qual == context_qual::const_qualified)
      return (*static_cast<F*>(const_cast<void*>(ctx)))(args...);
    else
      return (*static_cast<F*>(ctx))(args...);
  }

 public:
  c_callback_ref() noexcept = default;

  template <class F>
    requires(ogi::is_invocable_r_v<Ret, F, Args...> &&
             !ogi::is_same_v<ogi::remove_cvref_t<F>, c_callback_ref>)
  explicit c_callback_ref(F& f) noexcept
      : ctx_{const_cast<void*>(static_cast<const void*>(&f))} {
    if constexpr (Pos == context_pos::first)
      trampoline_ = &make_trampoline_first<F>;
    else
      trampoline_ = &make_trampoline_last<F>;
  }

  [[nodiscard]] trampoline_t fn_ptr() const noexcept { return trampoline_; }

  [[nodiscard]] context_ptr_t context() const noexcept { return ctx_; }

  template <class RegFn>
  void register_with(RegFn&& reg_fn) {
    reg_fn(fn_ptr(), context());
  }

  explicit operator bool() const noexcept { return trampoline_ != nullptr; }
};

}  // namespace ogi::capi
