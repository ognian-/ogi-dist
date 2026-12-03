#include <ogi/io/owned_temporary_file.hpp>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ogi::io {

owned_temporary_file::~owned_temporary_file() {
  if(descriptor_>=0)close(descriptor_);
  cleanup();
}

int owned_temporary_file::reject(owned_temporary_operation operation,int code) noexcept {
  error_operation_=operation;
  return code?code:EIO;
}

bool owned_temporary_file::matches_owned() const noexcept {
  struct stat value{};
  return owned_&&lstat(temporary_,&value)==0&&S_ISREG(value.st_mode)&&
    magic::uint64_t(value.st_dev)==device_&&magic::uint64_t(value.st_ino)==inode_;
}

void owned_temporary_file::cleanup() noexcept {
  if(!owned_)return;
  struct stat value{};
  if(lstat(temporary_,&value)<0){
    if(errno==ENOENT){owned_=false;cleaned_=true;}
    return;
  }
  if(magic::uint64_t(value.st_dev)!=device_||magic::uint64_t(value.st_ino)!=inode_){
    owned_=false;cleaned_=true;return;
  }
  if(unlink(temporary_)==0){owned_=false;cleaned_=true;}
}

int owned_temporary_file::create(const char* destination,char* temporary_template) noexcept {
  error_operation_=owned_temporary_operation::none;
  if(attempted_)return reject(owned_temporary_operation::state,EALREADY);
  attempted_=true;
  if(!destination||!*destination||!temporary_template||!*temporary_template)
    return reject(owned_temporary_operation::state,EINVAL);
  destination_=destination;temporary_=temporary_template;
  descriptor_=mkstemp(temporary_);
  if(descriptor_<0)return reject(owned_temporary_operation::create,errno);
  created_=true;cleaned_=false;
  struct stat value{};
  int inspected{};
  do{inspected=fstat(descriptor_,&value);}while(inspected<0&&errno==EINTR);
  if(inspected<0){
    // Without descriptor identity, leave cleanup explicitly incomplete rather
    // than risk unlinking a pathname replaced after creation.
    return reject(owned_temporary_operation::inspect,errno);
  }
  device_=magic::uint64_t(value.st_dev);inode_=magic::uint64_t(value.st_ino);owned_=true;
  if(fcntl(descriptor_,F_SETFD,FD_CLOEXEC)<0)
    return reject(owned_temporary_operation::protect,errno);
  return 0;
}

int owned_temporary_file::release_descriptor() noexcept {
  const auto result=descriptor_;descriptor_=-1;return result;
}

int owned_temporary_file::publish_no_replace() noexcept {
  error_operation_=owned_temporary_operation::none;
  if(published_)return reject(owned_temporary_operation::state,EALREADY);
  if(descriptor_>=0||!matches_owned())return reject(owned_temporary_operation::state,EBUSY);
  if(link(temporary_,destination_)<0)return reject(owned_temporary_operation::publish,errno);
  published_=true;cleanup();return 0;
}

} // namespace ogi::io
