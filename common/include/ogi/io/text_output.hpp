#pragma once

#include <ogi/format.hpp>
#include <ogi/io/byte_sink.hpp>

namespace ogi::io {

[[nodiscard]] inline bool decimal_u64(byte_sink sink,uint64_t value) noexcept {
  char digits[20];
  const auto size=ogi::try_format_decimal_u64(digits,sizeof(digits),value);
  return size&&sink.write({digits,*size});
}

// Borrow a buffered byte owner, such as owned_buffered_fd_sink or
// prepared_output, for a synchronous text writer. The adapter flushes the
// owner's buffer without retiring its descriptor or publishing a file.
template<class Writer>
[[nodiscard]] byte_sink buffered_writer_sink(Writer& writer) noexcept {
  return {&writer,[](void* context,ogi::string_view text) noexcept {
    return static_cast<Writer*>(context)->raw({reinterpret_cast<const uint8_t*>(text.data()),text.size()})==0;
  },[](void* context) noexcept {
    return static_cast<Writer*>(context)->flush()==0;
  }};
}

} // namespace ogi::io
