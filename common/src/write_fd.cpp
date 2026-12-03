#include <ogi/io/write_fd.hpp>

#include <errno.h>
#include <unistd.h>

namespace ogi::io {

fd_write_result write_fd_all(int descriptor,span<const uint8_t> bytes,
                             uint64_t max_write_calls) noexcept {
  fd_write_result out{};
  if(bytes.count&&!bytes.data){out.error_number=EINVAL;return out;}
  while(out.bytes_written<bytes.count){
    if(out.write_calls==max_write_calls){out.error_number=EOVERFLOW;return out;}
    ++out.write_calls;
    const auto count=::write(descriptor,bytes.data+out.bytes_written,
                            bytes.count-out.bytes_written);
    if(count<0){
      const int code=errno;
      if(code==EINTR)continue;
      out.error_number=code?code:EIO;return out;
    }
    if(!count){out.error_number=EIO;out.no_progress=true;return out;}
    out.bytes_written+=size_t(count);
  }
  return out;
}

} // namespace ogi::io
