#pragma once

#include <ogi/io/buffered_fd_sink.hpp>

namespace ogi::io {

enum class owned_buffered_fd_operation { none,state,open,bind,write,close };

// Owns one output descriptor and BORROWS the existing sink's contiguous scratch.
// Scratch outlives this object. No allocation, formatting, retained path,
// publication, durability or implicit destructor flush is provided.
//
// One acquisition attempt per object; every operation returns zero or errno.
// The first error and its operation are sticky. Open/bind/write failures retain
// any acquired descriptor for destruction. Neither finish nor destruction
// retries close(), including EINTR: a descriptor number may already be reused.
// Without an earlier failure, repeated acquisition/finished finish returns
// EALREADY/state; negative adopt or an operation needing a missing descriptor
// returns EBADF/state. A repeated buffer binding returns EALREADY/bind.
class owned_buffered_fd_sink {
  friend class prepared_output;
  int descriptor_{-1};
  bool attempted_{},finished_{};
  int failure_{};
  owned_buffered_fd_operation operation_{owned_buffered_fd_operation::none};
  buffered_fd_sink sink_{};

  int reject(owned_buffered_fd_operation,int) noexcept;
  int close_once() noexcept;

 public:
  owned_buffered_fd_sink() noexcept = default;
  ~owned_buffered_fd_sink();
  owned_buffered_fd_sink(const owned_buffered_fd_sink&) = delete;
  owned_buffered_fd_sink& operator=(const owned_buffered_fd_sink&) = delete;
  owned_buffered_fd_sink(owned_buffered_fd_sink&&) = delete;
  owned_buffered_fd_sink& operator=(owned_buffered_fd_sink&&) = delete;

  // O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC; mode remains subject to the process umask.
  // Path is needed only for this call. Null/empty paths return EINVAL/state.
  [[nodiscard]] int open_exclusive(const char* path,unsigned mode=0666) noexcept;
  // Consumes a fresh, exclusively owned nonnegative descriptor even on failure.
  // A rejected incoming descriptor is closed once; the existing one is retained.
  // If its integer equals the currently owned descriptor, rejection leaves that
  // ownership intact instead of closing it as a separate incoming resource.
  [[nodiscard]] int adopt(int descriptor) noexcept;
  // Acquisition precedes binding, permitting ownership before scratch allocation.
  [[nodiscard]] int bind_buffer(span<uint8_t> scratch) noexcept;
  [[nodiscard]] int byte(uint8_t) noexcept;
  [[nodiscard]] int raw(span<const uint8_t>) noexcept;
  [[nodiscard]] int flush() noexcept;
  // Flush failure leaves the descriptor owned until destruction. After a
  // successful flush, retire ownership BEFORE one close, even if close fails.
  [[nodiscard]] int finish() noexcept;
  // Terminal, repeatable retirement without flushing. Preserve the first error
  // and retire ownership before one close, including a failed/EINTR close.
  [[nodiscard]] int cancel() noexcept;

  [[nodiscard]] bool owns_descriptor() const noexcept { return descriptor_>=0; }
  [[nodiscard]] int error_number() const noexcept { return failure_; }
  [[nodiscard]] owned_buffered_fd_operation error_operation() const noexcept {
    return operation_;
  }
  [[nodiscard]] const buffered_fd_metrics& metrics() const noexcept {
    return sink_.metrics();
  }
};

} // namespace ogi::io
