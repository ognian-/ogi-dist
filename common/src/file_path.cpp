#include <ogi/io/file_path.hpp>
#include <ogi/io/read_fd.hpp>
#include <ogi/magic/cstddef.hpp>
#include <ogi/storage_geometry.hpp>
#include <ogi/string_view.hpp>

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ogi::io {
namespace {
int syscall_error() noexcept { return errno?errno:EIO; }

int read_exact(int descriptor,span<uint8_t> bytes) noexcept {
  while(bytes.size()){
    const auto read=read_fd_some(descriptor,bytes);
    if(read.error_number)return read.error_number;
    if(!read.bytes_read)return EIO;
    bytes={bytes.data+read.bytes_read,bytes.size()-read.bytes_read};
  }
  return 0;
}

int verify_eof(int descriptor) noexcept {
  uint8_t probe{};
  const auto read=read_fd_some(descriptor,{&probe,1});
  return read.error_number?read.error_number:read.bytes_read?EIO:0;
}
} // namespace

int create_directory_exclusive(const char* path,unsigned mode) noexcept {
  if(!path||!*path)return EINVAL;
  return ::mkdir(path,static_cast<mode_t>(mode))?syscall_error():0;
}

int canonical_path(const char* path,span<char> buffer) noexcept {
  if(!path||!*path||!buffer.data)return EINVAL;
  if(!buffer.size())return ENAMETOOLONG;
  char resolved[PATH_MAX];
  if(!::realpath(path,resolved))return syscall_error();
  const auto bytes=ogi::string_view{resolved}.size()+1;
  if(bytes>buffer.size())return ENAMETOOLONG;
  ogi::magic::memcpy(buffer.data,resolved,bytes);
  return 0;
}

int inspect_path(const char* path,readonly_file_status& out) noexcept {
  if(!path||!*path)return EINVAL;
  struct stat status{};
  if(::stat(path,&status))return syscall_error();
  out={S_ISREG(status.st_mode),status.st_size<0,
       status.st_size<0?uint64_t{}:static_cast<uint64_t>(status.st_size)};
  return 0;
}

int remove_file(const char* path) noexcept {
  if(!path||!*path)return EINVAL;
  return ::unlink(path)?syscall_error():0;
}

int remove_child(int directory,const char* name) noexcept {
  if(directory<0)return EBADF;
  if(!name||!*name)return EINVAL;
  const ogi::string_view filename{name};
  if(filename=="."||filename==".."||filename.find('/')!=ogi::string_view::npos)return EINVAL;
  return ::unlinkat(directory,name,0)?syscall_error():0;
}

int compare_regular_files(const char* left,const char* right,
    span<uint8_t> first,span<uint8_t> second,uint64_t max_bytes,bool& identical) noexcept {
  address_range a_range{},b_range{};
  if(!first.size()||!second.size()||
     !checked_storage_range(first.data,first.size(),1,1,a_range)||
     !checked_storage_range(second.data,second.size(),1,1,b_range)||
     address_ranges_overlap(a_range,b_range))return EINVAL;
  owned_readonly_file a,b;
  readonly_file_status a_status{},b_status{};
  int failure=a.open_readonly(left,true);
  if(!failure)failure=b.open_readonly(right,true);
  if(!failure)failure=a.inspect(a_status);
  if(!failure)failure=b.inspect(b_status);
  if(failure)return failure;
  if(!a_status.regular||!b_status.regular||a_status.negative_size||b_status.negative_size)return EINVAL;
  if(a_status.bytes>max_bytes||b_status.bytes>max_bytes)return EFBIG;
  bool same=a_status.bytes==b_status.bytes;
  const auto capacity=first.size()<second.size()?first.size():second.size();
  for(auto remaining=a_status.bytes;same&&remaining;){
    const auto bytes=remaining<capacity?static_cast<size_t>(remaining):capacity;
    failure=read_exact(a.descriptor(),{first.data,bytes});
    if(!failure)failure=read_exact(b.descriptor(),{second.data,bytes});
    if(failure)return failure;
    same=ogi::magic::memcmp(first.data,second.data,bytes)==0;
    remaining-=bytes;
  }
  if(same){
    failure=verify_eof(a.descriptor());
    if(!failure)failure=verify_eof(b.descriptor());
    if(failure)return failure;
  }
  failure=a.finish();
  const auto right_close=b.finish();
  if(failure||right_close)return failure?failure:right_close;
  identical=same;
  return 0;
}

} // namespace ogi::io
