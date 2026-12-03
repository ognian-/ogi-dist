#pragma once

namespace ogi {

// Lexical lock ownership without a dependency on a particular mutex backend.
template <class Mutex>
class lock_guard {
  Mutex& mtx_;

 public:
  explicit lock_guard(Mutex& m) noexcept : mtx_{m} { mtx_.lock(); }

  ~lock_guard() noexcept { mtx_.unlock(); }

  lock_guard(const lock_guard&) = delete;
  lock_guard& operator=(const lock_guard&) = delete;
  lock_guard(lock_guard&&) = delete;
  lock_guard& operator=(lock_guard&&) = delete;
};

}  // namespace ogi
