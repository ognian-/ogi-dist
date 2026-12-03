#pragma once

#include <pthread.h>
#include <stdlib.h>

#include <ogi/capi/error.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── thread_key ─────────────────────────────────────────────────────

template <class T>
class thread_key {
  pthread_key_t key_;

  static void default_dtor(void* p) noexcept {
    static_cast<T*>(p)->~T();
    ::free(p);
  }

 public:
  thread_key() noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_key_create"}, ::pthread_key_create, &key_,
        &default_dtor);
  }

  explicit thread_key(void (*dtor)(void*)) noexcept {
    capi::wrap_call<capi::trap_policy>(capi::retcode_zero,
                                       {"pthread_key_create"},
                                       ::pthread_key_create, &key_, dtor);
  }

  struct no_destroy_t {};
  static constexpr no_destroy_t no_destroy{};

  explicit thread_key(no_destroy_t) noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_key_create"}, ::pthread_key_create, &key_,
        static_cast<void (*)(void*)>(nullptr));
  }

  ~thread_key() noexcept { ::pthread_key_delete(key_); }

  thread_key(const thread_key&) = delete;
  thread_key& operator=(const thread_key&) = delete;
  thread_key(thread_key&&) = delete;
  thread_key& operator=(thread_key&&) = delete;

  T* get() const noexcept {
    return static_cast<T*>(::pthread_getspecific(key_));
  }

  template <class Policy = capi::trap_policy>
  auto
  set(T* val, capi::detail::call_site cs = {"pthread_setspecific"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_setspecific, key_,
                                   static_cast<const void*>(val));
  }

  pthread_key_t native() const noexcept { return key_; }
};

// Process-wide runtime services need one stable key for the lifetime of the
// process. Registering an ordinary thread_key as an inline static object would
// schedule pthread_key_delete through __cxa_atexit. This deliberately
// non-owning form has a trivial destructor; the OS reclaims the key at process
// exit, while values remain borrowed and have no per-thread destructor.
template <class T>
class process_thread_key {
  pthread_key_t key_;

 public:
  process_thread_key() noexcept {
    capi::wrap_call<capi::trap_policy>(
        capi::retcode_zero, {"pthread_key_create"}, ::pthread_key_create, &key_,
        static_cast<void (*)(void*)>(nullptr));
  }

  ~process_thread_key() = default;

  process_thread_key(const process_thread_key&) = delete;
  process_thread_key& operator=(const process_thread_key&) = delete;
  process_thread_key(process_thread_key&&) = delete;
  process_thread_key& operator=(process_thread_key&&) = delete;

  T* get() const noexcept {
    return static_cast<T*>(::pthread_getspecific(key_));
  }

  template <class Policy = capi::trap_policy>
  auto
  set(T* val, capi::detail::call_site cs = {"pthread_setspecific"}) noexcept(
      !ogi::is_same_v<Policy, capi::throw_policy>) {
    return capi::wrap_call<Policy>(capi::retcode_zero, cs,
                                   ::pthread_setspecific, key_,
                                   static_cast<const void*>(val));
  }

  pthread_key_t native() const noexcept { return key_; }
};

static_assert(is_trivially_destructible_v<process_thread_key<int>>);

}  // namespace ogi
