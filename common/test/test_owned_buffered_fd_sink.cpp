#include <ogi/io/owned_buffered_fd_sink.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

using owner=ogi::io::owned_buffered_fd_sink;
using operation=ogi::io::owned_buffered_fd_operation;
static_assert(!ogi::is_constructible_v<owner,const owner&>);
static_assert(!ogi::is_constructible_v<owner,owner&&>);
static_assert(noexcept(((owner*)nullptr)->open_exclusive(nullptr))&&
              noexcept(((owner*)nullptr)->adopt(-1))&&
              noexcept(((owner*)nullptr)->bind_buffer({}))&&
              noexcept(((owner*)nullptr)->byte(0))&&
              noexcept(((owner*)nullptr)->raw({}))&&
              noexcept(((owner*)nullptr)->flush())&&noexcept(((owner*)nullptr)->finish()));

namespace {
int failures{};
void check(bool value,int line){if(!value){fprintf(stderr,"owned buffered fd:%d\n",line);++failures;}}
#define CHECK(x) check(bool(x),__LINE__)
#define REQUIRE(x) do{if(!(x)){check(false,__LINE__);return;}}while(false)
struct file {
  char path[256]{};int fd{-1};
  file(const char* directory,const char* name,bool create=true){
    const auto n=snprintf(path,sizeof path,"%s/%s",directory,name);
    CHECK(n>0&&size_t(n)<sizeof path);
    if(create)fd=open(path,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
  }
  ~file(){if(fd>=0)close(fd);if(path[0])unlink(path);}
  int release(){const int value=fd;fd=-1;return value;}
};
struct call_state {
  bool active{},partial{},detached{true};const char* path{};
  int fd{-1},other{-1},close_error{},reuse_source{-1},reuse_result{-1};
  const owner* finishing{};
  unsigned opens{},writes{},closes{},other_closes{},written{},flags{},mode{};
} io;
void arm(int fd,const char* path=nullptr){io={};io.active=true;io.fd=fd;io.path=path;}
void disarm(){io.active=false;}
void error_is(const owner& out,int number,operation where){
  CHECK(out.error_number()==number&&out.error_operation()==where);
}
void metrics(const owner& out,unsigned accepted,unsigned written,unsigned calls){
  CHECK(out.metrics().accepted_bytes==accepted&&out.metrics().bytes_written==written&&
        out.metrics().write_calls==calls);
}
bool content(const char* path,const uint8_t* expected,size_t count){
  const int fd=open(path,O_RDONLY|O_CLOEXEC);if(fd<0)return false;
  uint8_t bytes[64]{};const auto size=pread(fd,bytes,sizeof bytes,0);
  const bool equal=size>=0&&size_t(size)==count&&(!count||!::memcmp(bytes,expected,count));
  return !close(fd)&&equal;
}
}

extern "C" int __real_open(const char*,int,...);
extern "C" ssize_t __real_write(int,const void*,size_t);
extern "C" int __real_close(int);
extern "C" int __wrap_open(const char* path,int flags,...){
  mode_t mode{};if(flags&O_CREAT){va_list args;va_start(args,flags);mode=mode_t(va_arg(args,int));va_end(args);}
  const bool target=io.active&&io.path&&path&&!::strcmp(path,io.path);
  if(target){++io.opens;io.flags=unsigned(flags);io.mode=unsigned(mode);}
  const int fd=(flags&O_CREAT)?__real_open(path,flags,mode):__real_open(path,flags);
  if(target&&fd>=0)io.fd=fd;
  return fd;
}
extern "C" ssize_t __wrap_write(int fd,const void* bytes,size_t count){
  if(!io.active||fd!=io.fd)return __real_write(fd,bytes,count);
  const auto step=io.writes++;
  if(io.partial&&step){errno=EAGAIN;return -1;}
  if(io.partial&&count>3)count=3;
  const auto done=__real_write(fd,bytes,count);if(done>0)io.written+=unsigned(done);return done;
}
extern "C" int __wrap_close(int fd){
  if(!io.active||(fd!=io.fd&&fd!=io.other))return __real_close(fd);
  const bool current=fd==io.fd;
  if(current){++io.closes;if(io.finishing)io.detached&=!io.finishing->owns_descriptor();}
  else ++io.other_closes;
  const auto result=__real_close(fd);
  if(current&&io.close_error){
    if(!result&&io.reuse_source>=0)io.reuse_result=dup2(io.reuse_source,fd);
    errno=io.close_error;return -1;
  }
  return result;
}

namespace {
void exclusive_binary_finish(const char* directory){
  file output{directory,"binary",false};char borrowed[256]{};
  ::memcpy(borrowed,output.path,::strlen(output.path)+1);
  uint8_t scratch[7]{0xa5,0,0,0,0,0,0x5a};
  constexpr uint8_t first[]{0,1,2,255,4,5,6,7,8},expected[]{0,1,2,255,4,5,6,7,8,9,10};
  arm(-1,borrowed);
  {
    owner out;CHECK(!out.owns_descriptor());error_is(out,0,operation::none);metrics(out,0,0,0);
    CHECK(!out.open_exclusive(borrowed)&&out.owns_descriptor());
    CHECK(io.opens==1&&io.flags==(O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC)&&io.mode==0666);
    CHECK(io.fd>=0&&(fcntl(io.fd,F_GETFD)&FD_CLOEXEC));
    borrowed[0]=0; // Only the open call borrows this pathname.
    CHECK(!out.bind_buffer({scratch+1,5})&&!out.raw({first,sizeof first})&&!out.byte(9)&&!out.byte(10));
    CHECK(!out.finish()&&!out.owns_descriptor());error_is(out,0,operation::none);metrics(out,11,11,3);
    CHECK(io.writes==3&&io.written==11&&io.closes==1&&scratch[0]==0xa5&&scratch[6]==0x5a);
    CHECK(out.finish()==EALREADY);error_is(out,EALREADY,operation::state);
    CHECK(io.writes==3&&io.closes==1);
  }
  CHECK(io.closes==1);disarm();CHECK(content(output.path,expected,sizeof expected));
  arm(-1,output.path);
  {owner blocked;CHECK(blocked.open_exclusive(output.path)==EEXIST&&!blocked.owns_descriptor());
    error_is(blocked,EEXIST,operation::open);CHECK(blocked.finish()==EEXIST&&!io.writes&&!io.closes);}
  CHECK(io.opens==1&&!io.closes);disarm();CHECK(content(output.path,expected,sizeof expected));
}

void state_and_binding(const char* directory){
  file absent{directory,"not-created",false};uint8_t scratch[4]{};
  arm(-1,absent.path);
  {owner out;CHECK(out.flush()==EBADF);error_is(out,EBADF,operation::state);
    CHECK(out.open_exclusive(absent.path)==EBADF&&out.finish()==EBADF&&!out.owns_descriptor());
    metrics(out,0,0,0);CHECK(!io.opens&&!io.writes&&!io.closes);}
  {owner out;CHECK(out.adopt(-1)==EBADF);error_is(out,EBADF,operation::state);CHECK(!out.owns_descriptor());}
  {owner out;CHECK(out.open_exclusive(nullptr)==EINVAL);error_is(out,EINVAL,operation::state);}
  {owner out;CHECK(out.open_exclusive("")==EINVAL);error_is(out,EINVAL,operation::state);}
  CHECK(!io.opens&&!io.writes&&!io.closes);disarm();CHECK(access(absent.path,F_OK)<0&&errno==ENOENT);
  for(unsigned repeat=0;repeat<2;++repeat){
    file adopted{directory,repeat?"bind-twice":"bad-bind"};REQUIRE(adopted.fd>=0);const int fd=adopted.release();arm(fd);
    {owner out;CHECK(!out.adopt(fd)&&out.owns_descriptor());
      if(repeat){CHECK(!out.bind_buffer({scratch,sizeof scratch}));CHECK(out.bind_buffer({scratch,sizeof scratch})==EALREADY);}
      else CHECK(out.bind_buffer({nullptr,4})==EINVAL);
      const auto failure=repeat?EALREADY:EINVAL;error_is(out,failure,operation::bind);
      CHECK(out.byte('x')==failure&&out.finish()==failure&&out.owns_descriptor());
      CHECK(fcntl(fd,F_GETFD)>=0&&!io.writes&&!io.closes);metrics(out,0,0,0);}
    CHECK(io.closes==1&&!io.writes);disarm();CHECK(fcntl(fd,F_GETFD)<0&&errno==EBADF);
  }
}

void acquisition_aliases(const char* directory){
  file first{directory,"owned"},second{directory,"rejected"};REQUIRE(first.fd>=0&&second.fd>=0);
  const int fd=first.release(),other=second.release();arm(fd);io.other=other;
  {owner out;CHECK(!out.adopt(fd)&&out.owns_descriptor());
    CHECK(out.adopt(fd)==EALREADY);error_is(out,EALREADY,operation::state);
    CHECK(!io.closes&&fcntl(fd,F_GETFD)>=0&&out.owns_descriptor());
    CHECK(out.adopt(other)==EALREADY);error_is(out,EALREADY,operation::state);
    CHECK(io.other_closes==1&&!io.closes&&fcntl(other,F_GETFD)<0&&errno==EBADF);
    CHECK(fcntl(fd,F_GETFD)>=0&&out.finish()==EALREADY&&out.owns_descriptor());metrics(out,0,0,0);}
  CHECK(io.closes==1&&io.other_closes==1&&!io.writes);disarm();CHECK(fcntl(fd,F_GETFD)<0&&errno==EBADF);
}

void partial_flush_retains_owner(const char* directory){
  file output{directory,"partial"};REQUIRE(output.fd>=0);const int fd=output.release();
  uint8_t scratch[10]{0xa5,0,0,0,0,0,0,0,0,0x5a};
  constexpr uint8_t payload[]{'a',0,255,'d','e','f'};arm(fd);io.partial=true;
  {owner out;CHECK(!out.adopt(fd)&&!out.bind_buffer({scratch+1,8})&&!out.raw({payload,sizeof payload}));
    CHECK(!io.writes&&out.finish()==EAGAIN&&out.owns_descriptor());error_is(out,EAGAIN,operation::write);metrics(out,6,3,2);
    CHECK(out.flush()==EAGAIN&&out.byte('z')==EAGAIN&&out.raw({payload,1})==EAGAIN&&out.finish()==EAGAIN);
    CHECK(out.bind_buffer({nullptr,1})==EAGAIN);error_is(out,EAGAIN,operation::write);
    CHECK(io.writes==2&&io.written==3&&!io.closes&&fcntl(fd,F_GETFD)>=0);metrics(out,6,3,2);
    io.close_error=EINTR; // Destruction must not retry this consumed descriptor.
  }
  CHECK(io.closes==1&&io.writes==2&&scratch[0]==0xa5&&scratch[9]==0x5a);disarm();
  CHECK(content(output.path,payload,3)&&fcntl(fd,F_GETFD)<0&&errno==EBADF);
}

void close_failure_and_reused_number(const char* directory){
  constexpr int errors[]{EIO,EINTR};
  for(int failure:errors){
    file output{directory,failure==EIO?"close-eio":"close-eintr"};
    file foreign{directory,failure==EIO?"foreign-eio":"foreign-eintr"};REQUIRE(output.fd>=0&&foreign.fd>=0);
    constexpr uint8_t marker[]{'s','a','f','e'},payload[]{'c',0,255,'d','e','f'};
    REQUIRE(write(foreign.fd,marker,sizeof marker)==ssize_t(sizeof marker));
    const int fd=output.release();uint8_t scratch[8]{};arm(fd);io.close_error=failure;io.reuse_source=foreign.fd;
    {owner out;io.finishing=&out;
      CHECK(!out.adopt(fd)&&!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload}));
      CHECK(out.finish()==failure&&!out.owns_descriptor());error_is(out,failure,operation::close);metrics(out,6,6,1);
      CHECK(io.detached&&io.reuse_result==fd&&io.closes==1&&io.writes==1);
      CHECK(out.finish()==failure&&out.byte('z')==failure);error_is(out,failure,operation::close);
      CHECK(io.closes==1&&io.writes==1);}
    CHECK(io.closes==1&&io.writes==1);disarm();uint8_t actual[4]{};
    CHECK(fcntl(fd,F_GETFD)>=0&&pread(fd,actual,sizeof actual,0)==4&&!::memcmp(actual,marker,4));
    CHECK(!close(fd)&&content(output.path,payload,sizeof payload)&&content(foreign.path,marker,sizeof marker));
  }
}

void destructor_never_flushes(const char* directory){
  file output{directory,"unflushed"};REQUIRE(output.fd>=0);const int fd=output.release();
  uint8_t scratch[5]{0xa5,0,0,0,0x5a};arm(fd);
  {owner out;CHECK(!out.adopt(fd)&&!out.bind_buffer({scratch+1,3})&&!out.byte('x'));
    CHECK(out.owns_descriptor()&&!io.writes&&!io.closes);metrics(out,1,0,0);}
  CHECK(io.closes==1&&!io.writes&&scratch[1]=='x'&&scratch[0]==0xa5&&scratch[4]==0x5a);disarm();
  CHECK(content(output.path,nullptr,0)&&fcntl(fd,F_GETFD)<0&&errno==EBADF);
}
}

int main(){
  char directory[]{"/tmp/ogi-owned-buffered-XXXXXX"};if(!mkdtemp(directory))return 1;
  exclusive_binary_finish(directory);state_and_binding(directory);acquisition_aliases(directory);
  partial_flush_retains_owner(directory);close_failure_and_reused_number(directory);destructor_never_flushes(directory);
  CHECK(!rmdir(directory));
  if(!failures)puts("PASS: owned buffered FD lifecycle, sticky first errors, alias/reuse safety, exact progress and close-only destruction");
  return failures?1:0;
}
