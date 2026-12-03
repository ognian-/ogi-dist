#pragma once

#include <ogi/interval.hpp>

namespace ogi::io {

struct fd_read_result {
  size_t bytes_read{};
  int error_number{};
};

// Synchronously read into BORROWED contiguous storage from a BORROWED fd.
// Empty storage returns without a syscall; nonempty null storage returns
// EINVAL, then counts above SSIZE_MAX return EOVERFLOW. Other spans must name
// writable storage. Retry only EINTR; return the first partial read, EOF or
// terminal error. A nonempty zero-byte read is successful EOF, not EIO.
// Errors capture errno; a negative read with errno zero reports EIO.
// No allocation, buffering, close, polling, errno assignment or retained state.
// Success may leave stale errno; inspect error_number instead.
[[nodiscard]] fd_read_result read_fd_some(
    int descriptor,span<uint8_t> bytes) noexcept;

} // namespace ogi::io
