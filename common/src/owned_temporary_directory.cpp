#include <ogi/io/owned_temporary_directory.hpp>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ogi::io {

owned_temporary_directory::owned_temporary_directory() noexcept = default;

owned_temporary_directory::~owned_temporary_directory() {
  (void)finish();
}

int owned_temporary_directory::reject(owned_temporary_directory_operation operation,int code) noexcept {
  operation_=operation;
  return code?code:EIO;
}

int owned_temporary_directory::create(char* temporary_template) noexcept {
  operation_=owned_temporary_directory_operation::none;
  if(attempted_)return reject(owned_temporary_directory_operation::state,EALREADY);
  attempted_=true;
  if(!temporary_template||!*temporary_template)
    return reject(owned_temporary_directory_operation::state,EINVAL);
  path_=temporary_template;
  if(!::mkdtemp(path_))return reject(owned_temporary_directory_operation::create,errno);
  created_=true;cleaned_=false;
  descriptor_=::open(path_,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
  if(descriptor_<0)return reject(owned_temporary_directory_operation::open,errno);
  struct stat status{};
  if(::fstat(descriptor_,&status)<0)
    return reject(owned_temporary_directory_operation::inspect,errno);
  if(!S_ISDIR(status.st_mode))return reject(owned_temporary_directory_operation::inspect,ENOTDIR);
  device_=magic::uint64_t(status.st_dev);inode_=magic::uint64_t(status.st_ino);identified_=true;
  return 0;
}

int owned_temporary_directory::descriptor() const noexcept {
  return identified_&&!retained_?descriptor_:-1;
}

void owned_temporary_directory::retain() noexcept {
  if(created_&&!cleaned_)retained_=true;
}

int owned_temporary_directory::finish() noexcept {
  operation_=owned_temporary_directory_operation::none;
  int failure{};
  const auto record=[&](owned_temporary_directory_operation operation,int code) noexcept {
    if(!failure){failure=code?code:EIO;operation_=operation;}
  };
  const auto closing=descriptor_;descriptor_=-1;
  if(closing>=0&&::close(closing)<0)record(owned_temporary_directory_operation::close,errno);
  if(!created_||cleaned_||retained_)return failure;
  if(!identified_){record(owned_temporary_directory_operation::identity,EBUSY);return failure;}
  struct stat status{};
  if(::lstat(path_,&status)<0){record(owned_temporary_directory_operation::inspect,errno);return failure;}
  if(!S_ISDIR(status.st_mode)||magic::uint64_t(status.st_dev)!=device_||magic::uint64_t(status.st_ino)!=inode_){
    record(owned_temporary_directory_operation::identity,EBUSY);return failure;
  }
  if(::rmdir(path_)<0)record(owned_temporary_directory_operation::remove,errno);
  else cleaned_=true;
  return failure;
}

owned_temporary_directory_operation owned_temporary_directory::error_operation() const noexcept {
  return operation_;
}

bool owned_temporary_directory::directory_created() const noexcept { return created_; }
bool owned_temporary_directory::directory_identified() const noexcept { return identified_; }
bool owned_temporary_directory::directory_cleaned() const noexcept { return cleaned_; }
bool owned_temporary_directory::directory_retained() const noexcept { return retained_; }

} // namespace ogi::io
