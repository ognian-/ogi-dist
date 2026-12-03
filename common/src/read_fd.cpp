#include <ogi/io/read_fd.hpp>

#include <errno.h>
#include <limits.h>
#include <unistd.h>

namespace ogi::io {

fd_read_result read_fd_some(int descriptor,span<uint8_t> bytes) noexcept {
  fd_read_result out{};
  if(!bytes.count)return out;
  if(!bytes.data){out.error_number=EINVAL;return out;}
  if(bytes.count>size_t(SSIZE_MAX)){out.error_number=EOVERFLOW;return out;}
  for(;;){
    const auto count=::read(descriptor,bytes.data,bytes.count);
    if(count<0){
      const int code=errno;
      if(code==EINTR)continue;
      out.error_number=code?code:EIO;return out;
    }
    out.bytes_read=size_t(count);return out;
  }
}

} // namespace ogi::io
