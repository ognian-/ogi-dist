#include <ogi/io/owned_temporary_file.hpp>
#include <ogi/io/buffered_fd_sink.hpp>
#include <ogi/type_traits.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" int __real_fstat(int,struct stat*);
extern "C" int __real_fcntl(int,int,...);
extern "C" int __real_lstat(const char*,struct stat*);
extern "C" int __real_link(const char*,const char*);
extern "C" int __real_unlink(const char*);
extern "C" int __real_close(int);
extern "C" ssize_t __real_write(int,const void*,size_t);

namespace {
using file=ogi::io::owned_temporary_file;
using operation=ogi::io::owned_temporary_operation;
static_assert(!ogi::is_constructible_v<file,const file&>);
static_assert(!ogi::is_constructible_v<file,file&&>);
template<class T,class U> concept assignable=requires(T target,U&& source){target=static_cast<U&&>(source);};
static_assert(!assignable<file&,const file&>);
static_assert(!assignable<file&,file>);
int failures{};
void check(bool passed,int line){
  if(!passed){fprintf(stderr,"owned temporary file:%d\n",line);++failures;}
}
#define CHECK(value) check(bool(value),__LINE__)

// Faults are confined to this binary. Fixture inspection uses the real calls.
int inspect_error{},inspect_interrupts{},inspect_calls{},protect_error{};
int created_descriptor{-1},watched_descriptor{-1},close_calls{};
int link_error{},unlink_error{},unlink_failures{},path_inspect_error{};
int write_descriptor{-1};
const char* fault_path{};
void reset_faults(){
  inspect_error=inspect_interrupts=inspect_calls=protect_error=0;
  created_descriptor=watched_descriptor=write_descriptor=-1;close_calls=0;
  link_error=unlink_error=unlink_failures=path_inspect_error=0;fault_path=nullptr;
}
bool fault_matches(const char* path){return fault_path&&!strcmp(path,fault_path);}
struct paths {
  char root[64]{"/tmp/ogi-owned-temporary-XXXXXX"};
  char destination[112]{},temporary[128]{},held[112]{},other[112]{};
  bool valid{mkdtemp(root)!=nullptr};
  paths(){
    CHECK(valid);if(!valid)return;
    snprintf(destination,sizeof destination,"%s/final",root);
    snprintf(temporary,sizeof temporary,"%s/final.tmp.XXXXXX",root);
    snprintf(held,sizeof held,"%s/retained-original",root);
    snprintf(other,sizeof other,"%s/user-file",root);
  }
  ~paths(){
    reset_faults();if(!valid)return;
    __real_unlink(destination);rmdir(destination);__real_unlink(temporary);
    __real_unlink(held);__real_unlink(other);CHECK(!rmdir(root));
  }
};
constexpr uint8_t payload[]{'o',0,255,'g','i','\n'};
constexpr uint8_t foreign[]{'u','s','e','r',0,'x'};
bool exists(const char* path){struct stat state{};return !__real_lstat(path,&state);}
bool same_inode(const char* first,const char* second){
  struct stat a{},b{};
  return !__real_lstat(first,&a)&&!__real_lstat(second,&b)&&a.st_dev==b.st_dev&&a.st_ino==b.st_ino;
}
bool raw_write(int descriptor,const uint8_t* bytes,size_t size){
  size_t total{};
  while(total<size){const auto count=__real_write(descriptor,bytes+total,size-total);
    if(count<0&&errno==EINTR)continue;
    if(count<=0)return false;
    total+=size_t(count);
  }
  return true;
}
bool make_file(const char* path,const uint8_t* bytes,size_t size){
  const int descriptor=open(path,O_WRONLY|O_CREAT|O_EXCL,0600);
  if(descriptor<0)return false;
  const bool written=raw_write(descriptor,bytes,size);return !__real_close(descriptor)&&written;
}
bool contents(const char* path,const uint8_t* expected,size_t size){
  const int descriptor=open(path,O_RDONLY);if(descriptor<0)return false;
  uint8_t bytes[32]{};size_t total{};bool valid=true;
  while(total<sizeof bytes){const auto count=read(descriptor,bytes+total,sizeof bytes-total);
    if(count<0&&errno==EINTR)continue;
    if(count<0){valid=false;break;}
    if(!count)break;
    total+=size_t(count);
  }
  return !__real_close(descriptor)&&valid&&total==size&&(!size||!memcmp(bytes,expected,size));
}
void finish(file& output){
  const auto descriptor=output.release_descriptor();CHECK(descriptor>=0);
  CHECK(raw_write(descriptor,payload,sizeof payload));CHECK(!close(descriptor));
}
}

extern "C" int __wrap_fstat(int descriptor,struct stat* state){
  ++inspect_calls;
  if(inspect_interrupts){--inspect_interrupts;errno=EINTR;return -1;}
  if(inspect_error){errno=inspect_error;return -1;}
  return __real_fstat(descriptor,state);
}
extern "C" int __wrap_fcntl(int descriptor,int command,...){
  if(command==F_SETFD){
    va_list args;va_start(args,command);const auto flags=va_arg(args,int);va_end(args);
    created_descriptor=descriptor;
    if(protect_error){errno=protect_error;return -1;}
    return __real_fcntl(descriptor,command,flags);
  }
  return __real_fcntl(descriptor,command);
}
extern "C" int __wrap_lstat(const char* path,struct stat* state){
  if(path_inspect_error&&fault_matches(path)){errno=path_inspect_error;return -1;}
  return __real_lstat(path,state);
}
extern "C" int __wrap_link(const char* from,const char* to){
  if(link_error&&fault_matches(from)){errno=link_error;return -1;}
  return __real_link(from,to);
}
extern "C" int __wrap_unlink(const char* path){
  if(unlink_error&&unlink_failures&&fault_matches(path)){
    --unlink_failures;errno=unlink_error;return -1;
  }
  return __real_unlink(path);
}
extern "C" int __wrap_close(int descriptor){
  if(descriptor==watched_descriptor)++close_calls;
  return __real_close(descriptor);
}
extern "C" ssize_t __wrap_write(int descriptor,const void* bytes,size_t size){
  if(descriptor==write_descriptor){errno=ENOSPC;return -1;}
  return __real_write(descriptor,bytes,size);
}

namespace {
void initial_and_invalid_states(){
  reset_faults();file empty;
  CHECK(!empty.path()&&!empty.temporary_created()&&!empty.published()&&empty.temporary_cleaned());
  CHECK(empty.error_operation()==operation::none&&empty.release_descriptor()==-1);
  CHECK(empty.publish_no_replace()==EBUSY&&empty.error_operation()==operation::state);
  for(unsigned variant=0;variant<4;++variant){
    paths p;if(!p.valid)return;file output;char blank[]="";
    const char* destination=variant==0?nullptr:variant==1?"":p.destination;
    char* temporary=variant==2?nullptr:variant==3?blank:p.temporary;
    CHECK(output.create(destination,temporary)==EINVAL&&output.error_operation()==operation::state);
    CHECK(!output.temporary_created()&&output.temporary_cleaned()&&output.release_descriptor()==-1);
    CHECK(output.create(p.destination,p.temporary)==EALREADY&&output.error_operation()==operation::state);
    CHECK(!exists(p.destination));
  }
}
void borrowed_paths_exact_bytes_and_publication(){
  reset_faults();paths p;if(!p.valid)return;
  char destination_before[sizeof p.destination]{};memcpy(destination_before,p.destination,sizeof p.destination);
  {file output;CHECK(!output.create(p.destination,p.temporary));
    CHECK(output.path()==p.temporary&&output.temporary_created()&&!output.published()&&!output.temporary_cleaned());
    CHECK(!memcmp(destination_before,p.destination,sizeof p.destination));
    CHECK(output.publish_no_replace()==EBUSY&&output.error_operation()==operation::state&&!exists(p.destination));
    const auto descriptor=output.release_descriptor();CHECK(descriptor>=0&&output.release_descriptor()==-1);
    CHECK((__real_fcntl(descriptor,F_GETFD)&FD_CLOEXEC)!=0);
    CHECK(raw_write(descriptor,payload,sizeof payload)&&!close(descriptor));
    CHECK(!output.publish_no_replace()&&output.error_operation()==operation::none);
    CHECK(output.published()&&output.temporary_cleaned()&&!exists(p.temporary));
    CHECK(contents(p.destination,payload,sizeof payload));
    CHECK(output.publish_no_replace()==EALREADY&&output.error_operation()==operation::state&&output.published());
  }
  CHECK(contents(p.destination,payload,sizeof payload));
}
void abandoned_owned_descriptor_is_closed(){
  reset_faults();paths p;if(!p.valid)return;
  {file output;CHECK(!output.create(p.destination,p.temporary));
    watched_descriptor=created_descriptor;CHECK(watched_descriptor>=0);
    CHECK(raw_write(watched_descriptor,payload,sizeof payload));
  }
  CHECK(close_calls==1&&__real_fcntl(watched_descriptor,F_GETFD)==-1&&errno==EBADF);
  CHECK(!exists(p.temporary)&&!exists(p.destination));
}
void transferred_descriptor_survives_owner(){
  reset_faults();paths p;if(!p.valid)return;int descriptor{-1};
  {file output;CHECK(!output.create(p.destination,p.temporary));descriptor=output.release_descriptor();
    watched_descriptor=descriptor;CHECK(descriptor>=0&&output.release_descriptor()==-1);
    CHECK(raw_write(descriptor,payload,sizeof payload));
  }
  CHECK(!close_calls&&__real_fcntl(descriptor,F_GETFD)>=0&&!exists(p.temporary)&&!exists(p.destination));
  CHECK(lseek(descriptor,0,SEEK_SET)==0);uint8_t bytes[sizeof payload]{};
  CHECK(read(descriptor,bytes,sizeof bytes)==ssize_t(sizeof bytes)&&!memcmp(bytes,payload,sizeof bytes));
  CHECK(!close(descriptor)&&close_calls==1);
}
void failed_writer_abandons_temporary(){
  reset_faults();paths p;if(!p.valid)return;
  {file output;CHECK(!output.create(p.destination,p.temporary));
    const auto descriptor=output.release_descriptor();CHECK(descriptor>=0);
    uint8_t scratch[16]{};ogi::io::buffered_fd_sink writer;
    CHECK(!writer.bind(descriptor,{scratch,sizeof scratch})&&!writer.raw({payload,sizeof payload}));
    write_descriptor=descriptor;CHECK(writer.flush()==ENOSPC);write_descriptor=-1;
    CHECK(!close(descriptor)&&!output.published()&&!exists(p.destination));
  }
  CHECK(!exists(p.temporary)&&!exists(p.destination));
}
void existing_regular_destination(){
  reset_faults();paths p;if(!p.valid)return;
  CHECK(make_file(p.destination,foreign,sizeof foreign));struct stat before{},after{};
  CHECK(!__real_lstat(p.destination,&before));
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);
    CHECK(output.publish_no_replace()==EEXIST&&output.error_operation()==operation::publish);
    CHECK(!output.published()&&!output.temporary_cleaned()&&contents(p.temporary,payload,sizeof payload));
    CHECK(contents(p.destination,foreign,sizeof foreign));
  }
  CHECK(!exists(p.temporary)&&!__real_lstat(p.destination,&after));
  CHECK(before.st_dev==after.st_dev&&before.st_ino==after.st_ino&&contents(p.destination,foreign,sizeof foreign));
}
void existing_directory_destination(){
  reset_faults();paths p;if(!p.valid)return;CHECK(!mkdir(p.destination,0700));
  struct stat before{},after{};CHECK(!__real_lstat(p.destination,&before));
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);
    CHECK(output.publish_no_replace()==EEXIST&&output.error_operation()==operation::publish&&!output.published());
  }
  CHECK(!exists(p.temporary)&&!__real_lstat(p.destination,&after)&&S_ISDIR(after.st_mode));
  CHECK(before.st_dev==after.st_dev&&before.st_ino==after.st_ino);
}
void existing_symlink_destination(){
  reset_faults();paths p;if(!p.valid)return;
  CHECK(make_file(p.other,foreign,sizeof foreign)&&!symlink(p.other,p.destination));
  struct stat before{},after{};CHECK(!__real_lstat(p.destination,&before));
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);
    CHECK(output.publish_no_replace()==EEXIST&&output.error_operation()==operation::publish&&!output.published());
  }
  CHECK(!exists(p.temporary)&&!__real_lstat(p.destination,&after)&&S_ISLNK(after.st_mode));
  CHECK(before.st_dev==after.st_dev&&before.st_ino==after.st_ino&&contents(p.other,foreign,sizeof foreign));
}
void replaced_regular_temporary_is_preserved(){
  reset_faults();paths p;if(!p.valid)return;
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);
    CHECK(!rename(p.temporary,p.held)&&make_file(p.temporary,foreign,sizeof foreign));
    CHECK(output.publish_no_replace()==EBUSY&&output.error_operation()==operation::state&&!output.published());
  }
  CHECK(!exists(p.destination)&&contents(p.temporary,foreign,sizeof foreign)&&contents(p.held,payload,sizeof payload));
}
void replaced_symlink_temporary_is_preserved(){
  reset_faults();paths p;if(!p.valid)return;
  CHECK(make_file(p.other,foreign,sizeof foreign));struct stat before{},after{};
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);
    CHECK(!rename(p.temporary,p.held)&&!symlink(p.other,p.temporary)&&!__real_lstat(p.temporary,&before));
    CHECK(output.publish_no_replace()==EBUSY&&output.error_operation()==operation::state&&!output.published());
  }
  CHECK(!exists(p.destination)&&!__real_lstat(p.temporary,&after)&&S_ISLNK(after.st_mode));
  CHECK(before.st_dev==after.st_dev&&before.st_ino==after.st_ino);
  CHECK(contents(p.other,foreign,sizeof foreign)&&contents(p.held,payload,sizeof payload));
}
void missing_temporary_is_not_published(){
  reset_faults();paths p;if(!p.valid)return;
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);CHECK(!__real_unlink(p.temporary));
    CHECK(output.publish_no_replace()==EBUSY&&output.error_operation()==operation::state&&!output.published());
  }
  CHECK(!exists(p.temporary)&&!exists(p.destination));
}
void creation_failure_is_reported(){
  reset_faults();paths p;if(!p.valid)return;
  char missing[160]{};snprintf(missing,sizeof missing,"%s/missing/final.tmp.XXXXXX",p.root);
  file output;CHECK(output.create(p.destination,missing)==ENOENT&&output.error_operation()==operation::create);
  CHECK(!output.temporary_created()&&output.temporary_cleaned()&&output.release_descriptor()==-1);
  CHECK(output.create(p.destination,p.temporary)==EALREADY);
  char invalid[160]{};snprintf(invalid,sizeof invalid,"%s/no-template",p.root);file malformed;
  CHECK(malformed.create(p.destination,invalid)==EINVAL&&malformed.error_operation()==operation::create);
  CHECK(!malformed.temporary_created()&&malformed.temporary_cleaned()&&!exists(invalid));
}
void interrupted_descriptor_inspection_retries(){
  reset_faults();paths p;if(!p.valid)return;inspect_interrupts=1;
  {file output;CHECK(!output.create(p.destination,p.temporary)&&inspect_calls==2);
    CHECK(output.error_operation()==operation::none);finish(output);CHECK(!output.publish_no_replace());
  }
  CHECK(contents(p.destination,payload,sizeof payload)&&!exists(p.temporary));
}
void unknown_descriptor_identity_is_conservative(){
  reset_faults();paths p;if(!p.valid)return;inspect_error=EIO;int descriptor{-1};
  {file output;CHECK(output.create(p.destination,p.temporary)==EIO&&output.error_operation()==operation::inspect);
    CHECK(inspect_calls==1&&output.temporary_created()&&!output.temporary_cleaned()&&!output.published());
    descriptor=output.release_descriptor();watched_descriptor=descriptor;CHECK(descriptor>=0);
    CHECK(output.publish_no_replace()==EBUSY&&output.error_operation()==operation::state);
    CHECK(!close(descriptor));
  }
  CHECK(close_calls==1&&exists(p.temporary)&&!exists(p.destination));
  inspect_error=0;CHECK(!__real_unlink(p.temporary));
}
void descriptor_protection_failure_cleans_up(){
  reset_faults();paths p;if(!p.valid)return;protect_error=EACCES;
  {file output;CHECK(output.create(p.destination,p.temporary)==EACCES&&output.error_operation()==operation::protect);
    CHECK(output.temporary_created()&&!output.temporary_cleaned()&&!output.published());
    watched_descriptor=created_descriptor;CHECK(watched_descriptor>=0&&__real_fcntl(watched_descriptor,F_GETFD)>=0);
  }
  CHECK(close_calls==1&&__real_fcntl(watched_descriptor,F_GETFD)==-1&&errno==EBADF);
  CHECK(!exists(p.temporary)&&!exists(p.destination));
}
void failed_link_can_be_retried(){
  reset_faults();paths p;if(!p.valid)return;
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);fault_path=p.temporary;link_error=EXDEV;
    CHECK(output.publish_no_replace()==EXDEV&&output.error_operation()==operation::publish);
    CHECK(!output.published()&&!output.temporary_cleaned()&&!exists(p.destination)&&contents(p.temporary,payload,sizeof payload));
    link_error=0;CHECK(!output.publish_no_replace()&&output.error_operation()==operation::none&&output.published()&&output.temporary_cleaned());
  }
  CHECK(contents(p.destination,payload,sizeof payload)&&!exists(p.temporary));
}
void committed_link_survives_cleanup_failure(){
  reset_faults();paths p;if(!p.valid)return;
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);
    fault_path=p.temporary;unlink_error=EACCES;unlink_failures=1;
    CHECK(!output.publish_no_replace()&&output.error_operation()==operation::none);
    CHECK(output.published()&&!output.temporary_cleaned()&&same_inode(p.destination,p.temporary));
    CHECK(contents(p.destination,payload,sizeof payload)&&contents(p.temporary,payload,sizeof payload));
    CHECK(output.publish_no_replace()==EALREADY&&output.published()&&!output.temporary_cleaned());
  }
  CHECK(!unlink_failures&&!exists(p.temporary)&&contents(p.destination,payload,sizeof payload));
}
void failed_abandon_cleanup_leaves_owned_path(){
  reset_faults();paths p;if(!p.valid)return;
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);
    fault_path=p.temporary;unlink_error=EACCES;unlink_failures=1;
  }
  CHECK(!unlink_failures&&!exists(p.destination)&&contents(p.temporary,payload,sizeof payload));
  CHECK(!__real_unlink(p.temporary));
}
void inaccessible_path_is_not_published(){
  reset_faults();paths p;if(!p.valid)return;
  {file output;CHECK(!output.create(p.destination,p.temporary));finish(output);
    fault_path=p.temporary;path_inspect_error=EACCES;
    CHECK(output.publish_no_replace()==EBUSY&&output.error_operation()==operation::state&&!output.published());
    CHECK(!exists(p.destination)&&contents(p.temporary,payload,sizeof payload));path_inspect_error=0;
  }
  CHECK(!exists(p.temporary)&&!exists(p.destination));
}
}

int main(){
  initial_and_invalid_states();borrowed_paths_exact_bytes_and_publication();
  abandoned_owned_descriptor_is_closed();transferred_descriptor_survives_owner();failed_writer_abandons_temporary();
  existing_regular_destination();existing_directory_destination();existing_symlink_destination();
  replaced_regular_temporary_is_preserved();replaced_symlink_temporary_is_preserved();missing_temporary_is_not_published();
  creation_failure_is_reported();interrupted_descriptor_inspection_retries();unknown_descriptor_identity_is_conservative();
  descriptor_protection_failure_cleans_up();failed_link_can_be_retried();committed_link_survives_cleanup_failure();
  failed_abandon_cleanup_leaves_owned_path();inaccessible_path_is_not_published();
  if(!failures)puts("PASS: 19 owned temporary lifecycle groups, exact bytes, ownership, existing/foreign entries and syscall failures");
  return failures?1:0;
}
