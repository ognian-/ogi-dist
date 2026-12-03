#pragma once

#include <limits.h>

namespace ogi::platform {

// Stack-owned mask for Linux current-thread affinity. The backend accepts
// kernel masks wider than the libc cpu_set_t up to this explicit CPU limit.
class cpu_mask {
 public:
  static constexpr unsigned cpu_limit = 8192;

  [[nodiscard]] bool set(unsigned cpu) noexcept;
  [[nodiscard]] bool contains(unsigned cpu) const noexcept;
  [[nodiscard]] bool operator==(const cpu_mask&) const noexcept = default;

 private:
  static constexpr unsigned bits_per_word = sizeof(unsigned long) * CHAR_BIT;
  unsigned long words_[cpu_limit / bits_per_word]{};

  friend int read_current_affinity(cpu_mask&) noexcept;
  friend int set_current_affinity(const cpu_mask&) noexcept;
};

struct cpu_topology {
  int package{};
  int core{};
};

// Return zero or a positive errno. Failed reads leave the output unchanged.
// The setter verifies the exact mask and attempts to restore the prior mask
// if the kernel applied only part of the request.
[[nodiscard]] int read_current_affinity(cpu_mask&) noexcept;
[[nodiscard]] int set_current_affinity(const cpu_mask&) noexcept;
[[nodiscard]] int read_cpu_topology(unsigned cpu, cpu_topology&) noexcept;

// Bind and restore on the same thread. An explicit restore reports a failure
// and retains the saved mask for retry. If a failed acquisition could not
// confirm rollback, the lease retains the saved mask for the same cleanup.
// Destruction attempts one restore.
class current_affinity_lease {
  cpu_mask saved_{};
  const void* owner_{};

 public:
  current_affinity_lease() noexcept = default;
  ~current_affinity_lease();
  current_affinity_lease(const current_affinity_lease&) = delete;
  current_affinity_lease& operator=(const current_affinity_lease&) = delete;

  [[nodiscard]] int acquire(const cpu_mask&) noexcept;
  [[nodiscard]] int acquire_cpu(unsigned cpu) noexcept;
  [[nodiscard]] int restore() noexcept;
};

} // namespace ogi::platform
