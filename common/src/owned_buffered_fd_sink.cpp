#include <ogi/io/owned_buffered_fd_sink.hpp>

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

namespace ogi::io {

owned_buffered_fd_sink::~owned_buffered_fd_sink() {
  (void)close_once();
}

int owned_buffered_fd_sink::reject(owned_buffered_fd_operation operation,int code) noexcept {
  if(!failure_){failure_=code?code:EIO;operation_=operation;}
  return failure_;
}

int owned_buffered_fd_sink::close_once() noexcept {
  if(descriptor_<0)return 0;
  const auto descriptor=descriptor_;descriptor_=-1;
  return close(descriptor)==0?0:reject(owned_buffered_fd_operation::close,errno);
}

int owned_buffered_fd_sink::open_exclusive(const char* path,unsigned mode) noexcept {
  if(failure_)return failure_;
  if(attempted_)return reject(owned_buffered_fd_operation::state,EALREADY);
  attempted_=true;
  if(!path||!*path)return reject(owned_buffered_fd_operation::state,EINVAL);
  descriptor_=::open(path,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,mode);
  return descriptor_>=0?0:reject(owned_buffered_fd_operation::open,errno);
}

int owned_buffered_fd_sink::adopt(int descriptor) noexcept {
  if(failure_||attempted_){
    if(descriptor>=0&&descriptor!=descriptor_)(void)close(descriptor);
    return reject(owned_buffered_fd_operation::state,EALREADY);
  }
  attempted_=true;
  if(descriptor<0)return reject(owned_buffered_fd_operation::state,EBADF);
  descriptor_=descriptor;return 0;
}

int owned_buffered_fd_sink::bind_buffer(span<uint8_t> scratch) noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(owned_buffered_fd_operation::state,EBADF);
  const auto problem=sink_.bind(descriptor_,scratch);
  return problem?reject(owned_buffered_fd_operation::bind,problem):0;
}

int owned_buffered_fd_sink::byte(uint8_t value) noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(owned_buffered_fd_operation::state,EBADF);
  const auto problem=sink_.byte(value);
  return problem?reject(owned_buffered_fd_operation::write,problem):0;
}

int owned_buffered_fd_sink::raw(span<const uint8_t> value) noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(owned_buffered_fd_operation::state,EBADF);
  const auto problem=sink_.raw(value);
  return problem?reject(owned_buffered_fd_operation::write,problem):0;
}

int owned_buffered_fd_sink::flush() noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(owned_buffered_fd_operation::state,EBADF);
  const auto problem=sink_.flush();
  return problem?reject(owned_buffered_fd_operation::write,problem):0;
}

int owned_buffered_fd_sink::finish() noexcept {
  if(failure_)return failure_;
  if(finished_)return reject(owned_buffered_fd_operation::state,EALREADY);
  if(const auto problem=flush())return problem;
  finished_=true;return close_once();
}

int owned_buffered_fd_sink::cancel() noexcept {
  attempted_=finished_=true;
  (void)close_once();return failure_;
}

} // namespace ogi::io
