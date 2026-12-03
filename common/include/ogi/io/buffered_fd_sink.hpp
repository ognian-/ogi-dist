#pragma once

#include <ogi/interval.hpp>

namespace ogi::io {

struct buffered_fd_metrics {
  uint64_t accepted_bytes{};
  uint64_t bytes_written{};
  // Includes interrupted and failed write attempts.
  uint64_t write_calls{};
};

// Synchronous output using a BORROWED descriptor and BORROWED contiguous
// scratch. Both outlive the sink. There is no allocation, open, close,
// publication, implicit destructor flush or file-durability policy here.
// Operations return zero or an errno value. A stream error is sticky: no
// subsequent operation can replay an already written prefix.
class buffered_fd_sink {
  int descriptor_{-1};
  uint8_t* data_{};
  size_t capacity_{},used_{};
  int failure_{};
  buffered_fd_metrics metrics_{};

  int reject(int) noexcept;

 public:
  buffered_fd_sink() noexcept = default;
  buffered_fd_sink(const buffered_fd_sink&) = delete;
  buffered_fd_sink& operator=(const buffered_fd_sink&) = delete;
  buffered_fd_sink(buffered_fd_sink&&) = delete;
  buffered_fd_sink& operator=(buffered_fd_sink&&) = delete;

  // One successful binding per instance. Rejected bindings change no state.
  [[nodiscard]] int bind(int descriptor,span<uint8_t> scratch) noexcept;
  [[nodiscard]] int byte(uint8_t) noexcept;
  // Payload must be a valid contiguous range; overlap with scratch is rejected.
  [[nodiscard]] int raw(span<const uint8_t>) noexcept;
  [[nodiscard]] int flush() noexcept;

  [[nodiscard]] int error_number() const noexcept { return failure_; }
  [[nodiscard]] const buffered_fd_metrics& metrics() const noexcept {
    return metrics_;
  }
};

} // namespace ogi::io
