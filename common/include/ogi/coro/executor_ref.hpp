#pragma once

#include <coroutine>

#include <ogi/coro/detail/executor_concept.hpp>
#include <ogi/coro/executor_handle.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── executor_ref ─────────────────────────────────────────────────
//
// Type-erased executor reference.  The storage stays at two pointers: one
// implementation pointer plus one function table pointer.  Legacy/custom
// executors that do not opt in through executor_core_traits remain non-owning:
// retain/release are no-ops and the implementation pointer is the wrapper
// address.  Opted-in executors and executor_handle targets store the stable
// shared core pointer and retain/release it while the ref is copied into task
// promises, continuation targets, io_env, callbacks, or combinator state.
//
// Direct wrapper construction still does not make raw object destruction races
// safe unless the executor has opted in to the shared-core ABI.  For opted-in
// executors, calls through a copied executor_ref operate on the retained core;
// for legacy executors, the old external-lifetime precondition remains.

struct executor_ref {
 private:
  template <Executor E>
  static inline uint8_t legacy_identity_domain_for = 0;

  template <Executor E>
  static constexpr executor_core_vtable legacy_vtable_for{
      [](void*) noexcept {},
      [](void*) noexcept {},
      [](void const* p) noexcept -> void const* { return p; },
      [](void const*) noexcept -> void const* {
        return &legacy_identity_domain_for<E>;
      },
      [](void* p, std::coroutine_handle<> h) noexcept -> bool {
        auto& ex = *static_cast<E*>(p);
        if constexpr (requires {
                        { ex.try_post(h) } -> SameAs<bool>;
                      }) {
          return ex.try_post(h);
        } else {
          ex.post(h);
          return true;
        }
      },
      [](void* p, std::coroutine_handle<> h) noexcept {
        static_cast<E*>(p)->post(h);
      },
      [](void* p,
         std::coroutine_handle<> h) noexcept -> std::coroutine_handle<> {
        return static_cast<E*>(p)->dispatch(h);
      },
      [](void const* p) noexcept -> bool {
        return const_cast<E*>(static_cast<E const*>(p))
            ->running_in_this_thread();
      },
      [](void* p, std::coroutine_handle<> h) noexcept {
        static_cast<E*>(p)->enqueue_destroy(h);
      },
      [](void* p, std::coroutine_handle<> h) noexcept {
        auto& ex = *static_cast<E*>(p);
        if constexpr (requires { ex.enqueue_destroy_from_final_suspend(h); })
          ex.enqueue_destroy_from_final_suspend(h);
        else
          ex.enqueue_destroy(h);
      },
      [](void* p, size_t n) noexcept -> size_t {
        return static_cast<E*>(p)->drain_destroy(n);
      },
      [](void* p) noexcept {
        auto& ex = *static_cast<E*>(p);
        if constexpr (requires { ex.stop(); })
          ex.stop();
        else
          trap();
      },
  };

  void* impl_;
  executor_core_vtable const* vt_;

  void retain() noexcept {
    if (impl_) vt_->retain(impl_);
  }

  void release() noexcept {
    if (impl_) vt_->release(impl_);
  }

  void require_impl() const noexcept {
    if (!impl_ || !vt_) trap();
  }

 public:
  executor_ref() noexcept : impl_{nullptr}, vt_{nullptr} {}
  executor_ref(nullptr_t) noexcept : executor_ref{} {}

  executor_ref(executor_handle const& h) noexcept : impl_{h.core_}, vt_{h.vt_} {
    if (impl_ && !vt_) trap();
    retain();
  }

  template <class E>
    requires(Executor<E> && Executor<remove_cv_t<E>> &&
             !SameAs<remove_cv_t<E>, executor_ref> &&
             !SameAs<remove_cv_t<E>, executor_handle>)
  executor_ref(E& ex) noexcept {
    using normalized_executor = remove_cv_t<E>;
    if constexpr (SharedExecutorCore<E>) {
      impl_ = static_cast<void*>(detail::executor_core_ptr(ex));
      vt_ = detail::executor_core_traits_vtable<E>();
      require_impl();
      retain();
    } else {
      impl_ = static_cast<void*>(const_cast<normalized_executor*>(&ex));
      vt_ = &legacy_vtable_for<normalized_executor>;
    }
  }

  executor_ref(executor_ref const& other) noexcept
      : impl_{other.impl_}, vt_{other.vt_} {
    retain();
  }

  executor_ref(executor_ref&& other) noexcept
      : impl_{other.impl_}, vt_{other.vt_} {
    other.impl_ = nullptr;
    other.vt_ = nullptr;
  }

  executor_ref& operator=(executor_ref const& other) noexcept {
    if (this != &other) {
      if (other.impl_) other.vt_->retain(other.impl_);
      release();
      impl_ = other.impl_;
      vt_ = other.vt_;
    }
    return *this;
  }

  executor_ref& operator=(executor_ref&& other) noexcept {
    if (this != &other) {
      release();
      impl_ = other.impl_;
      vt_ = other.vt_;
      other.impl_ = nullptr;
      other.vt_ = nullptr;
    }
    return *this;
  }

  executor_ref& operator=(nullptr_t) noexcept {
    reset();
    return *this;
  }

  ~executor_ref() noexcept { release(); }

  void reset() noexcept {
    release();
    impl_ = nullptr;
    vt_ = nullptr;
  }

  void post(std::coroutine_handle<> h) const {
    require_impl();
    vt_->post(impl_, h);
  }

  [[nodiscard]] bool try_post(std::coroutine_handle<> h) const noexcept {
    require_impl();
    return vt_->try_post(impl_, h);
  }

  // See ogi::Executor concept: forwards to the concrete executor's
  // dispatch.  Never calls h.resume() itself.  Caller receives h
  // (for symmetric transfer) or std::noop_coroutine().
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) const {
    require_impl();
    return vt_->dispatch(impl_, h);
  }

  bool running_in_this_thread() const noexcept {
    require_impl();
    return vt_->running_in_this_thread(impl_);
  }

  void enqueue_destroy(std::coroutine_handle<> h) const {
    require_impl();
    vt_->enqueue_destroy(impl_, h);
  }

  // Internal final-suspend path.  Concrete executors may keep this accepting
  // during a documented drain-stop window even after public enqueue_destroy()
  // starts rejecting synchronized after-stop calls.
  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) const {
    require_impl();
    vt_->enqueue_destroy_from_final_suspend(impl_, h);
  }

  size_t drain_destroy(size_t n) const {
    require_impl();
    return vt_->drain_destroy(impl_, n);
  }

  void const* identity_key() const noexcept {
    return impl_ ? vt_->identity(impl_) : nullptr;
  }

  void const* identity_domain() const noexcept {
    return impl_ ? vt_->identity_domain(impl_) : nullptr;
  }

  template <Executor E>
  bool refers_to(E const& ex) const noexcept;

  explicit operator bool() const noexcept { return impl_ != nullptr; }
};

inline bool same_executor(executor_ref const& a,
                          executor_ref const& b) noexcept {
  auto const* ai = a.identity_key();
  auto const* bi = b.identity_key();
  return ai != nullptr && ai == bi &&
         a.identity_domain() == b.identity_domain();
}

inline bool same_executor(executor_ref const& a,
                          executor_handle const& b) noexcept {
  auto const* ai = a.identity_key();
  auto const* bi = b.identity_key();
  return ai != nullptr && ai == bi &&
         a.identity_domain() == b.identity_domain();
}

inline bool same_executor(executor_handle const& a,
                          executor_ref const& b) noexcept {
  return same_executor(b, a);
}

template <Executor E>
  requires(!SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
inline bool same_executor(executor_ref const& a, E const& b) noexcept {
  auto& mutable_b = const_cast<remove_cv_t<E>&>(b);
  executor_ref rb{mutable_b};
  return same_executor(a, rb);
}

template <Executor E>
  requires(!SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
inline bool same_executor(E const& a, executor_ref const& b) noexcept {
  return same_executor(b, a);
}

template <Executor E>
  requires(!SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
inline bool same_executor(executor_handle const& a, E const& b) noexcept {
  auto& mutable_b = const_cast<remove_cv_t<E>&>(b);
  executor_ref rb{mutable_b};
  return same_executor(rb, a);
}

template <Executor E>
  requires(!SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle>)
inline bool same_executor(E const& a, executor_handle const& b) noexcept {
  return same_executor(b, a);
}

template <Executor E, Executor F>
  requires(!SameAs<remove_cv_t<E>, executor_ref> &&
           !SameAs<remove_cv_t<E>, executor_handle> &&
           !SameAs<remove_cv_t<F>, executor_ref> &&
           !SameAs<remove_cv_t<F>, executor_handle>)
inline bool same_executor(E const& a, F const& b) noexcept {
  auto& mutable_a = const_cast<remove_cv_t<E>&>(a);
  auto& mutable_b = const_cast<remove_cv_t<F>&>(b);
  executor_ref ra{mutable_a};
  executor_ref rb{mutable_b};
  return same_executor(ra, rb);
}

template <Executor E>
inline bool executor_ref::refers_to(E const& ex) const noexcept {
  return same_executor(*this, ex);
}

static_assert(sizeof(executor_ref) == 2 * sizeof(void*));
static_assert(Executor<executor_ref>);

// ── resume_via_post_ref ──────────────────────────────────────────
//
// Stop callback that posts a coroutine handle through a type-erased
// executor_ref.  Never resumes inline.

struct resume_via_post_ref {
  executor_ref ex;
  std::coroutine_handle<> h;

  // operator() is part of the stop-callback no-block contract: publish only a
  // queued resume.  It never resumes inline, waits for queued work, calls a
  // wait_* backpressure API, or stops an executor.  It calls
  // executor_ref::post(); for legacy/custom refs that
  // dispatches to E::post(), so this relies on the Executor post contract being
  // enqueue-only/non-blocking and no-inline-resume.  post() remains fail-fast
  // here because a rejected resume has no callback-local error path and
  // indicates a shutdown/lifetime contract violation.
  void operator()() const noexcept { ex.post(h); }
};

// ── resume_inline_or_post_ref ────────────────────────────────────
//
// Final wake publication helper for synchronisation primitives.  A null
// executor preserves the legacy behaviour: resume the waiter inline on the
// signalling thread.  A non-null executor posts the wakeup to that executor
// using normal post() semantics only; sync primitives must not hide blocking
// wait_* posting in their wake helpers.  Callers may pass either a
// primitive-wide bound executor or a waiter-specific target selected by the
// sync wake-target helper.

inline void resume_inline_or_post_ref(executor_ref ex,
                                      std::coroutine_handle<> h) noexcept {
  if (ex) {
    ex.post(h);
  } else {
    h.resume();
  }
}

}  // namespace ogi
