#ifndef OGI_MAGIC_ATOMIC_HPP
#define OGI_MAGIC_ATOMIC_HPP

#include <ogi/magic/cstddef.hpp>

namespace ogi::magic {

enum class memory_order : int {
  relaxed = __ATOMIC_RELAXED,
  consume = __ATOMIC_CONSUME,
  acquire = __ATOMIC_ACQUIRE,
  release = __ATOMIC_RELEASE,
  acq_rel = __ATOMIC_ACQ_REL,
  seq_cst = __ATOMIC_SEQ_CST,
};

template <class T>
concept always_lock_free_atomic =
    __atomic_always_lock_free(sizeof(T), static_cast<const void*>(nullptr));

template <always_lock_free_atomic T>
inline T atomic_load(const T* ptr, memory_order order) noexcept {
  return __atomic_load_n(ptr, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline void atomic_store(T* ptr, T val, memory_order order) noexcept {
  __atomic_store_n(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_exchange(T* ptr, T val, memory_order order) noexcept {
  return __atomic_exchange_n(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline bool atomic_compare_exchange_strong(T* ptr, T* expected, T desired,
                                           memory_order success,
                                           memory_order failure) noexcept {
  return __atomic_compare_exchange_n(ptr, expected, desired, false,
                                     static_cast<int>(success),
                                     static_cast<int>(failure));
}

template <always_lock_free_atomic T>
inline bool atomic_compare_exchange_weak(T* ptr, T* expected, T desired,
                                         memory_order success,
                                         memory_order failure) noexcept {
  return __atomic_compare_exchange_n(ptr, expected, desired, true,
                                     static_cast<int>(success),
                                     static_cast<int>(failure));
}

template <always_lock_free_atomic T>
inline T atomic_fetch_add(T* ptr, T val, memory_order order) noexcept {
  return __atomic_fetch_add(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_fetch_sub(T* ptr, T val, memory_order order) noexcept {
  return __atomic_fetch_sub(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_fetch_and(T* ptr, T val, memory_order order) noexcept {
  return __atomic_fetch_and(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_fetch_or(T* ptr, T val, memory_order order) noexcept {
  return __atomic_fetch_or(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_fetch_xor(T* ptr, T val, memory_order order) noexcept {
  return __atomic_fetch_xor(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_add_fetch(T* ptr, T val, memory_order order) noexcept {
  return __atomic_add_fetch(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_sub_fetch(T* ptr, T val, memory_order order) noexcept {
  return __atomic_sub_fetch(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_and_fetch(T* ptr, T val, memory_order order) noexcept {
  return __atomic_and_fetch(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_or_fetch(T* ptr, T val, memory_order order) noexcept {
  return __atomic_or_fetch(ptr, val, static_cast<int>(order));
}

template <always_lock_free_atomic T>
inline T atomic_xor_fetch(T* ptr, T val, memory_order order) noexcept {
  return __atomic_xor_fetch(ptr, val, static_cast<int>(order));
}

inline void atomic_thread_fence(memory_order order) noexcept {
  __atomic_thread_fence(static_cast<int>(order));
}

inline void atomic_signal_fence(memory_order order) noexcept {
  __atomic_signal_fence(static_cast<int>(order));
}

inline bool atomic_test_and_set(volatile void* ptr,
                                memory_order order) noexcept {
  return __atomic_test_and_set(ptr, static_cast<int>(order));
}

inline void atomic_clear(volatile void* ptr, memory_order order) noexcept {
  __atomic_clear(ptr, static_cast<int>(order));
}

inline constexpr bool atomic_is_lock_free(
    size_t size, const volatile void* ptr) noexcept {
  (void)ptr;
  switch (size) {
    case 1:
      return __atomic_always_lock_free(1, nullptr);
    case 2:
      return __atomic_always_lock_free(2, nullptr);
    case 4:
      return __atomic_always_lock_free(4, nullptr);
    case 8:
      return __atomic_always_lock_free(8, nullptr);
    case 16:
      return __atomic_always_lock_free(16, nullptr);
    default:
      return false;
  }
}

inline constexpr bool atomic_always_lock_free(
    size_t size, const volatile void* ptr) noexcept {
  return __atomic_always_lock_free(size, ptr);
}

}  // namespace ogi::magic

#endif  // OGI_MAGIC_ATOMIC_HPP
