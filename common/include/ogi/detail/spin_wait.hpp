#pragma once

#include <ogi/magic/cstddef.hpp>

namespace ogi::detail {

// Architecture-specific short spin hint.  This is deliberately tiny and
// noexcept so it can be used from destructors and other failure-sensitive paths.
inline void cpu_relax() noexcept {
#if (defined(__i386__) || defined(__x86_64__)) && \
    (defined(__GNUC__) || defined(__clang__))
  __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
  __asm__ __volatile__("yield" ::: "memory");
#elif defined(__arm__) && defined(__ARM_ARCH) && (__ARM_ARCH >= 6) && \
    (defined(__GNUC__) || defined(__clang__))
  __asm__ __volatile__("yield" ::: "memory");
#elif defined(__GNUC__) || defined(__clang__)
  __asm__ __volatile__("" ::: "memory");
#else
  // Empty fallback for compilers where we do not know a barrier intrinsic.
#endif
}

// Default bound for waits that should never spin forever.  Keep this large
// enough for scheduler hiccups on sanitizer/debug builds, but finite so a wedged
// protocol fails with a trap instead of burning CPU indefinitely.
inline constexpr magic::size_t default_bounded_spin_iterations =
    magic::size_t{1} << 30;

class bounded_spinner {
  magic::size_t remaining_;

 public:
  explicit bounded_spinner(magic::size_t limit =
                               default_bounded_spin_iterations) noexcept
      : remaining_{limit} {}

  void relax_or_trap() noexcept {
    if (remaining_ == 0) magic::trap();
    --remaining_;
    cpu_relax();
  }

  magic::size_t remaining() const noexcept { return remaining_; }
};

template <class Pred>
inline void bounded_spin_until(
    Pred&& pred,
    magic::size_t limit = default_bounded_spin_iterations) noexcept {
  bounded_spinner spin{limit};
  while (!pred()) spin.relax_or_trap();
}

}  // namespace ogi::detail
