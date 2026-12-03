#include <ogi/io/byte_sink.hpp>
#include <ogi/io/write_fd.hpp>

#include <stdint.h>
#include <unistd.h>

namespace ogi::io {

byte_sink descriptor_sink(int fd) noexcept {
  return {reinterpret_cast<void*>(static_cast<intptr_t>(fd)),
    [](void* context,ogi::string_view bytes) noexcept {
      const auto descriptor=static_cast<int>(reinterpret_cast<intptr_t>(context));
      const auto written=write_fd_all(descriptor,
        {reinterpret_cast<const uint8_t*>(bytes.data()),bytes.size()});
      return !written.error_number&&written.bytes_written==bytes.size();
    },nullptr};
}

bool is_terminal(int descriptor) noexcept { return ::isatty(descriptor)==1; }

} // namespace ogi::io
