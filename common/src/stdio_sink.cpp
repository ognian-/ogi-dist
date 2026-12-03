#include <ogi/io/byte_sink.hpp>

#include <stdio.h>

namespace ogi::io {

byte_sink stdio_sink(void* stream) noexcept {
  if(!stream)return {};
  return {stream,[](void* context,ogi::string_view bytes) noexcept {
      if(!bytes.data())return false;
      return ::fwrite(bytes.data(),1,bytes.size(),static_cast<FILE*>(context))==bytes.size();
    },[](void* context) noexcept { return ::fflush(static_cast<FILE*>(context))==0; }};
}

} // namespace ogi::io
