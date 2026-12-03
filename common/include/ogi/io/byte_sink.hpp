#pragma once

#include <ogi/string_view.hpp>

namespace ogi::io {

inline constexpr int standard_input=0, standard_output=1, standard_error=2;

// Synchronous, borrowed output. A callback reports true only if it accepted
// the whole view. Callers must not replay a failed write: it can have written
// a prefix. A default sink is an optional, disabled consumer.
struct byte_sink {
  void* context{};
  bool (*append)(void*,ogi::string_view) noexcept{};
  bool (*finish_record)(void*) noexcept{};

  explicit operator bool() const noexcept { return append!=nullptr; }
  [[nodiscard]] bool write(ogi::string_view bytes) const noexcept {
    return !append||!bytes.size()||append(context,bytes);
  }
  [[nodiscard]] bool flush() const noexcept { return !finish_record||finish_record(context); }
};

// Does not own, buffer or close fd. A negative fd produces a sink whose
// nonempty writes fail, rather than silently dropping required output.
[[nodiscard]] byte_sink descriptor_sink(int fd) noexcept;
[[nodiscard]] bool is_terminal(int descriptor) noexcept;

// Bridge for existing callers borrowing a valid C stream. The stream
// remains owned by the caller. A null stream is a disabled consumer.
[[nodiscard]] byte_sink stdio_sink(void* stream) noexcept;

} // namespace ogi::io
