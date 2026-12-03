#pragma once

#include <ogi/interval.hpp>

namespace ogi::io {

struct fd_write_result {
  size_t bytes_written{};
  // Includes interrupted and failed write attempts.
  uint64_t write_calls{};
  int error_number{};
  // Distinguishes a zero return from a syscall reporting EIO.
  bool no_progress{};
};

// Synchronously write a BORROWED contiguous payload to a BORROWED descriptor.
// No allocation, buffering, descriptor ownership or durability policy. Empty
// input performs no syscall; nonempty null input returns EINVAL. Other spans
// must name valid storage. EINTR retries and every syscall consumes one attempt.
// Exhausting max_write_calls returns EOVERFLOW before the next syscall.
// A partial error reports the exact written prefix: callers must not replay the
// full payload. No errno assignment, polling, implicit close or sticky state.
[[nodiscard]] fd_write_result write_fd_all(
    int descriptor,span<const uint8_t> bytes,
    uint64_t max_write_calls=~uint64_t{0}) noexcept;

} // namespace ogi::io
