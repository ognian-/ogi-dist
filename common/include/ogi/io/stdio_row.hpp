#pragma once

#include <ogi/magic/cstdint.hpp>
#include <stdio.h>

namespace ogi::io {

// Borrows one live FILE; never buffers, flushes, closes or writes on destruction.
// begin emits exactly "%s %s", u64 exactly " %s=%llu", and finish one newline.
// Strings are borrowed NUL-terminated bytes for the duration of their call.
// Empty strings and duplicate keys are passed through; field meaning is local.
// Null arguments, wrong order/repeated calls, or a stdio failure are sticky:
// return false and perform no further I/O. No rollback of an emitted prefix.
class stdio_row {
  enum class state : unsigned char { ready,active,finished,failed };
  FILE* output_{};
  state state_{state::ready};
  bool reject() noexcept;

 public:
  stdio_row() noexcept = default;
  explicit stdio_row(FILE* output) noexcept : output_{output} {}
  stdio_row(const stdio_row&) = delete;
  stdio_row& operator=(const stdio_row&) = delete;
  stdio_row(stdio_row&&) = delete;
  stdio_row& operator=(stdio_row&&) = delete;

  [[nodiscard]] bool begin(const char* tag,const char* subject) noexcept;
  [[nodiscard]] bool u64(const char* key,magic::uint64_t value) noexcept;
  [[nodiscard]] bool finish() noexcept;
};

} // namespace ogi::io
