#include <ogi/io/buffered_fd_sink.hpp>
#include <ogi/io/write_fd.hpp>

#include <errno.h>
#include <string.h>

namespace ogi::io {

int buffered_fd_sink::reject(int code) noexcept {
  if(!failure_)failure_=code;
  return failure_;
}

int buffered_fd_sink::bind(int descriptor,span<uint8_t> scratch) noexcept {
  if(failure_)return failure_;
  if(descriptor_>=0)return EALREADY;
  if(descriptor<0)return EBADF;
  if(!scratch.data||!scratch.count)return EINVAL;
  descriptor_=descriptor;data_=scratch.data;capacity_=scratch.count;
  return 0;
}

int buffered_fd_sink::flush() noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(EBADF);
  const auto result=write_fd_all(descriptor_,{data_,used_},
                               __UINT64_MAX__-metrics_.write_calls);
  metrics_.write_calls+=result.write_calls;
  metrics_.bytes_written+=uint64_t(result.bytes_written);
  if(result.error_number)return reject(result.error_number);
  used_=0;return 0;
}

int buffered_fd_sink::byte(uint8_t value) noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(EBADF);
  if(metrics_.accepted_bytes==__UINT64_MAX__)return reject(EOVERFLOW);
  if(used_==capacity_){const auto problem=flush();if(problem)return problem;}
  data_[used_++]=value;++metrics_.accepted_bytes;return 0;
}

int buffered_fd_sink::raw(span<const uint8_t> value) noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(EBADF);
  if(value.count&&!value.data)return reject(EINVAL);
  if(value.count){
    const auto source=reinterpret_cast<uintptr_t>(value.data);
    const auto scratch=reinterpret_cast<uintptr_t>(data_);
    if(source<=scratch? scratch-source<value.count : source-scratch<capacity_)
      return reject(EINVAL);
  }
  if(value.count>__UINT64_MAX__-metrics_.accepted_bytes)return reject(EOVERFLOW);
  size_t offset{};
  while(offset<value.count){
    if(used_==capacity_){const auto problem=flush();if(problem)return problem;}
    const auto available=capacity_-used_,remaining=value.count-offset;
    const auto count=remaining<available?remaining:available;
    memcpy(data_+used_,value.data+offset,count);
    used_+=count;offset+=count;metrics_.accepted_bytes+=count;
  }
  return 0;
}

} // namespace ogi::io
