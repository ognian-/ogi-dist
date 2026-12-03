#pragma once

#include <coroutine>

#include <ogi/coro/detail/executor_concept.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// D1 shared-core ABI used by owning executor handles and lifetime-aware
// executor_ref. The table operates on a retained core pointer in either
// caller-borrowed or explicitly owned backing, never on a public wrapper
// object.
struct executor_core_vtable {
  void (*retain)(void*) noexcept;
  void (*release)(void*) noexcept;
  // same_executor compares (identity_domain, identity).  Shared-core vtables
  // that use globally unique core identity pointers may return nullptr for the
  // domain; legacy executor_ref adapters use per-wrapper-type domains.
  void const* (*identity)(void const*) noexcept;
  void const* (*identity_domain)(void const*) noexcept;
  bool (*try_post)(void*, std::coroutine_handle<>) noexcept;
  void (*post)(void*, std::coroutine_handle<>) noexcept;
  std::coroutine_handle<> (*dispatch)(void*, std::coroutine_handle<>) noexcept;
  bool (*running_in_this_thread)(void const*) noexcept;
  void (*enqueue_destroy)(void*, std::coroutine_handle<>) noexcept;
  void (*enqueue_destroy_from_final_suspend)(void*,
                                             std::coroutine_handle<>) noexcept;
  size_t (*drain_destroy)(void*, size_t) noexcept;
  void (*stop)(void*) noexcept;
};

// Public opt-in point.  Custom executors keep the legacy non-owning behavior
// unless they specialize this trait and set enabled=true.  This plan
// intentionally does not probe for ad-hoc executor_core() members.
template <class E>
struct executor_core_traits {
  static constexpr bool enabled = false;
};

namespace detail {

template <class E>
using executor_core_traits_t = executor_core_traits<remove_cv_t<E>>;

template <class E>
concept executor_core_traits_enabled = executor_core_traits_t<E>::enabled;

template <class E>
concept executor_core_traits_usable =
    executor_core_traits_enabled<E> && requires(remove_cv_t<E>& ex) {
      typename executor_core_traits_t<E>::core_type;
      {
        executor_core_traits_t<E>::core(ex)
      } -> SameAs<typename executor_core_traits_t<E>::core_type*>;
      {
        executor_core_traits_t<E>::vtable()
      } -> SameAs<executor_core_vtable const*>;
    };

template <class E>
using executor_core_type_t = typename executor_core_traits_t<E>::core_type;

template <class E>
  requires executor_core_traits_usable<E>
executor_core_type_t<E>* executor_core_ptr(E& ex) noexcept {
  return executor_core_traits_t<E>::core(const_cast<remove_cv_t<E>&>(ex));
}

template <class E>
  requires executor_core_traits_usable<E>
executor_core_vtable const* executor_core_traits_vtable() noexcept {
  return executor_core_traits_t<E>::vtable();
}

}  // namespace detail

template <class E>
concept SharedExecutorCore =
    Executor<E> && detail::executor_core_traits_usable<E>;

class executor_handle {
  friend struct executor_ref;

  void* core_;
  executor_core_vtable const* vt_;

  void retain() noexcept {
    if (core_) vt_->retain(core_);
  }

  void release() noexcept {
    if (core_) vt_->release(core_);
  }

  void require_core() const noexcept {
    if (!core_ || !vt_) trap();
  }

 public:
  executor_handle() noexcept : core_{nullptr}, vt_{nullptr} {}
  executor_handle(nullptr_t) noexcept : executor_handle{} {}

  template <class E>
    requires SharedExecutorCore<E>
  explicit executor_handle(E& ex) noexcept
      : core_{static_cast<void*>(detail::executor_core_ptr(ex))},
        vt_{detail::executor_core_traits_vtable<E>()} {
    require_core();
    retain();
  }

  executor_handle(executor_handle const& other) noexcept
      : core_{other.core_}, vt_{other.vt_} {
    retain();
  }

  executor_handle(executor_handle&& other) noexcept
      : core_{other.core_}, vt_{other.vt_} {
    other.core_ = nullptr;
    other.vt_ = nullptr;
  }

  executor_handle& operator=(executor_handle const& other) noexcept {
    if (this != &other) {
      if (other.core_) other.vt_->retain(other.core_);
      release();
      core_ = other.core_;
      vt_ = other.vt_;
    }
    return *this;
  }

  executor_handle& operator=(executor_handle&& other) noexcept {
    if (this != &other) {
      release();
      core_ = other.core_;
      vt_ = other.vt_;
      other.core_ = nullptr;
      other.vt_ = nullptr;
    }
    return *this;
  }

  executor_handle& operator=(nullptr_t) noexcept {
    reset();
    return *this;
  }

  ~executor_handle() noexcept { release(); }

  void reset() noexcept {
    release();
    core_ = nullptr;
    vt_ = nullptr;
  }

  bool try_post(std::coroutine_handle<> h) const noexcept {
    require_core();
    return vt_->try_post(core_, h);
  }

  void post(std::coroutine_handle<> h) const noexcept {
    require_core();
    vt_->post(core_, h);
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) const noexcept {
    require_core();
    return vt_->dispatch(core_, h);
  }

  bool running_in_this_thread() const noexcept {
    require_core();
    return vt_->running_in_this_thread(core_);
  }

  void enqueue_destroy(std::coroutine_handle<> h) const noexcept {
    require_core();
    vt_->enqueue_destroy(core_, h);
  }

  void enqueue_destroy_from_final_suspend(
      std::coroutine_handle<> h) const noexcept {
    require_core();
    vt_->enqueue_destroy_from_final_suspend(core_, h);
  }

  size_t drain_destroy(size_t n) const noexcept {
    require_core();
    return vt_->drain_destroy(core_, n);
  }

  void stop() const noexcept {
    require_core();
    vt_->stop(core_);
  }

  void const* identity_key() const noexcept {
    return core_ ? vt_->identity(core_) : nullptr;
  }

  void const* identity_domain() const noexcept {
    return core_ ? vt_->identity_domain(core_) : nullptr;
  }

  explicit operator bool() const noexcept { return core_ != nullptr; }
};

inline bool same_executor(executor_handle const& a,
                          executor_handle const& b) noexcept {
  auto const* ai = a.identity_key();
  auto const* bi = b.identity_key();
  return ai != nullptr && ai == bi &&
         a.identity_domain() == b.identity_domain();
}

static_assert(Executor<executor_handle>);

}  // namespace ogi
