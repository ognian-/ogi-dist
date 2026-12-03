#include <ogi/io/owned_readonly_file.hpp>
#include <ogi/utility.hpp>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ogi::io {

owned_readonly_file::~owned_readonly_file() {
  if(mapped_)(void)::munmap(const_cast<magic::uint8_t*>(data_),size_);
  if(descriptor_>=0){const auto closing=descriptor_;descriptor_=-1;(void)::close(closing);}
}

owned_readonly_file::owned_readonly_file(owned_readonly_file&& other) noexcept {
  swap(other);
}

void owned_readonly_file::swap(owned_readonly_file& other) noexcept {
  ogi::swap(descriptor_,other.descriptor_);
  ogi::swap(data_,other.data_);
  ogi::swap(size_,other.size_);
  ogi::swap(attempted_,other.attempted_);
  ogi::swap(mapping_attempted_,other.mapping_attempted_);
  ogi::swap(mapped_,other.mapped_);
  ogi::swap(finished_,other.finished_);
  ogi::swap(failure_,other.failure_);
  ogi::swap(operation_,other.operation_);
}

int owned_readonly_file::reject(owned_readonly_file_operation operation,int code) noexcept {
  if(!failure_){failure_=code?code:EIO;operation_=operation;}
  return failure_;
}

int owned_readonly_file::open_readonly(const char* path,bool nonblocking) noexcept {
  if(failure_)return failure_;
  if(attempted_||finished_)return reject(owned_readonly_file_operation::state,EALREADY);
  attempted_=true;
  if(!path||!*path)return reject(owned_readonly_file_operation::state,EINVAL);
  descriptor_=::open(path,O_RDONLY|O_CLOEXEC|(nonblocking?O_NONBLOCK:0));
  return descriptor_>=0?0:reject(owned_readonly_file_operation::open,errno);
}

int owned_readonly_file::adopt(int descriptor) noexcept {
  if(failure_||attempted_||finished_){
    if(descriptor>=0&&descriptor!=descriptor_)(void)::close(descriptor);
    return reject(owned_readonly_file_operation::state,EALREADY);
  }
  attempted_=true;
  if(descriptor<0)return reject(owned_readonly_file_operation::state,EBADF);
  descriptor_=descriptor;return 0;
}

int owned_readonly_file::adopt_duplicate(int descriptor) noexcept {
  if(failure_)return failure_;
  if(attempted_||finished_)return reject(owned_readonly_file_operation::state,EALREADY);
  attempted_=true;
  if(descriptor<0)return reject(owned_readonly_file_operation::state,EBADF);
  descriptor_=::fcntl(descriptor,F_DUPFD_CLOEXEC,0);
  return descriptor_>=0?0:reject(owned_readonly_file_operation::duplicate,errno);
}

int owned_readonly_file::open_anonymous_spool() noexcept {
  if(failure_)return failure_;
  if(attempted_||finished_)return reject(owned_readonly_file_operation::state,EALREADY);
  attempted_=true;
#ifdef O_TMPFILE
  descriptor_=::open("/tmp",O_RDWR|O_CLOEXEC|O_TMPFILE,0600);
  if(descriptor_>=0)return 0;
#endif
  char path[]{"/tmp/ogi-io-spool-XXXXXX"};
  const auto fd=::mkostemp(path,O_CLOEXEC);
  if(fd<0)return reject(owned_readonly_file_operation::open,errno);
  int problem{};
  if(::unlink(path))problem=errno?errno:EIO;
  if(problem){
    (void)::close(fd);
    return reject(owned_readonly_file_operation::open,problem);
  }
  descriptor_=fd;
  return 0;
}

int owned_readonly_file::inspect(readonly_file_status& out) noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(owned_readonly_file_operation::state,EBADF);
  struct stat status{};
  if(::fstat(descriptor_,&status))return reject(owned_readonly_file_operation::inspect,errno);
  out={S_ISREG(status.st_mode),status.st_size<0,
       status.st_size<0?magic::uint64_t{}:static_cast<magic::uint64_t>(status.st_size)};
  return 0;
}

int owned_readonly_file::map_readonly(size_t bytes) noexcept {
  if(failure_)return failure_;
  if(descriptor_<0)return reject(owned_readonly_file_operation::state,EBADF);
  if(mapping_attempted_)return reject(owned_readonly_file_operation::map,EALREADY);
  mapping_attempted_=true;
  if(!bytes)return 0;
  auto* mapping=::mmap(nullptr,bytes,PROT_READ,MAP_PRIVATE,descriptor_,0);
  if(mapping==MAP_FAILED)return reject(owned_readonly_file_operation::map,errno);
  data_=static_cast<const magic::uint8_t*>(mapping);size_=bytes;mapped_=true;
  return 0;
}

void owned_readonly_file::advise_sequential() const noexcept {
  if(mapped_)(void)::madvise(const_cast<magic::uint8_t*>(data_),size_,MADV_SEQUENTIAL);
}

int owned_readonly_file::finish() noexcept {
  if(finished_)return failure_?failure_:reject(owned_readonly_file_operation::state,EALREADY);
  finished_=true;
  if(mapped_){
    if(::munmap(const_cast<magic::uint8_t*>(data_),size_))
      (void)reject(owned_readonly_file_operation::unmap,errno);
    else{mapped_=false;data_=nullptr;size_=0;}
  }
  const auto closing=descriptor_;descriptor_=-1;
  if(closing>=0&&::close(closing))
    (void)reject(owned_readonly_file_operation::close,errno);
  return failure_;
}

int owned_readonly_file::reset() noexcept {
  if(descriptor_>=0||mapped_)return reject(owned_readonly_file_operation::state,EBUSY);
  data_=nullptr;size_=0;attempted_=mapping_attempted_=finished_=false;
  failure_=0;operation_=owned_readonly_file_operation::none;return 0;
}

} // namespace ogi::io
