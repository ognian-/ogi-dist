#pragma once

#include <ogi/coro/stop_token.hpp>
#include <ogi/pthread/mutex.hpp>
#include <ogi/time.hpp>

namespace ogi {

// Interrupt-safe relative sleep. A malformed or unrepresentable duration
// fails without calling the host timer.
[[nodiscard]] int sleep_for(timespec duration) noexcept;

// Owns a watchdog for an absolute monotonic deadline. This owner can be
// started once and joins the watchdog when destroyed. An unsuccessful start
// releases its partial host resources and can be retried. Borrowers and
// their stop callbacks must retire before this owner is destroyed.
class deadline_stop {
  mutex lock_{};
  pthread_cond_t cv_{};
  pthread_t watcher_{};
  timespec until_{};
  stop_source stop_{};
  bool started_{};
  bool finished_{};

  static void* watch(void*) noexcept;

 public:
  deadline_stop() noexcept = default;
  ~deadline_stop();
  deadline_stop(const deadline_stop&) = delete;
  deadline_stop& operator=(const deadline_stop&) = delete;

  [[nodiscard]] int start(timespec absolute_monotonic,
                          size_t stack_bytes = 256 * 1024) noexcept;
  stop_token token() noexcept { return stop_.get_token(); }
};

} // namespace ogi
