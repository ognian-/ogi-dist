#include <ogi/io/buffered_fd_sink.hpp>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using sink=ogi::io::buffered_fd_sink;
static_assert(!ogi::is_constructible_v<sink,const sink&>);
static_assert(!ogi::is_constructible_v<sink,sink&&>);
int failures{};
void check(bool passed,int line){if(!passed){fprintf(stderr,"buffered fd sink:%d\n",line);++failures;}}
#define CHECK(value) check(bool(value),__LINE__)
struct temporary_file {
  char path[48]{"/tmp/ogi-buffered-fd-XXXXXX"};int descriptor{mkstemp(path)};
  ~temporary_file(){if(descriptor>=0)close(descriptor);unlink(path);}
};
bool contents(temporary_file& file,const uint8_t* expected,size_t size){
  if(lseek(file.descriptor,0,SEEK_SET)!=0)return false;
  uint8_t bytes[64]{};size_t total{};
  while(total<sizeof bytes){const auto count=read(file.descriptor,bytes+total,sizeof bytes-total);
    if(count<0&&errno==EINTR)continue;
    if(count<0)return false;
    if(!count)break;
    total+=size_t(count);
  }
  return total==size&&(!size||!memcmp(bytes,expected,size));
}
enum class write_script {none,interrupted_short,partial_error,zero_progress};
write_script script{};int script_descriptor{-1};unsigned script_calls{};
void set_script(write_script value,int descriptor){script=value;script_descriptor=descriptor;script_calls=0;}
}
// Only this test redirects write(); no production callback/hook API is added.
extern "C" ssize_t __real_write(int,const void*,size_t);
extern "C" ssize_t __wrap_write(int descriptor,const void* data,size_t size){
  if(descriptor==script_descriptor&&script!=write_script::none){const auto step=script_calls++;
    if(script==write_script::interrupted_short){
      if(!step){errno=EINTR;return -1;}
      if(step==1)return __real_write(descriptor,data,size<2?size:2);
    }else if(script==write_script::partial_error){
      if(!step)return __real_write(descriptor,data,size?1:0);
      errno=EAGAIN;return -1;
    }else if(script==write_script::zero_progress)return 0;
  }
  return __real_write(descriptor,data,size);
}
namespace {
void borrowed_storage_and_exact_bytes(){
  temporary_file file;CHECK(file.descriptor>=0);if(file.descriptor<0)return;
  uint8_t scratch[5]{};constexpr uint8_t first[]{0,1,2,255,4,5,6,7,8};
  constexpr uint8_t expected[]{0,1,2,255,4,5,6,7,8,9,10};
  {sink out;CHECK(!out.bind(file.descriptor,{scratch,sizeof scratch}));
    CHECK(!out.raw({first,sizeof first})&&!out.byte(9)&&!out.byte(10));
    CHECK(!out.flush()&&!out.flush());const auto actual=out.metrics();
    CHECK(actual.accepted_bytes==sizeof expected&&actual.bytes_written==sizeof expected&&actual.write_calls==3);
  }
  CHECK(fcntl(file.descriptor,F_GETFD)>=0&&contents(file,expected,sizeof expected));
  temporary_file unflushed;CHECK(unflushed.descriptor>=0);if(unflushed.descriptor<0)return;
  {sink out;CHECK(!out.bind(unflushed.descriptor,{scratch,sizeof scratch})&&!out.byte('x'));}
  struct stat state{};CHECK(!fstat(unflushed.descriptor,&state)&&!state.st_size);
  CHECK(fcntl(unflushed.descriptor,F_GETFD)>=0&&scratch[0]=='x');
}
void checked_binding_and_input(){
  temporary_file file;CHECK(file.descriptor>=0);if(file.descriptor<0)return;
  uint8_t scratch[4]{};sink out;
  CHECK(out.bind(-1,{scratch,sizeof scratch})==EBADF);
  CHECK(out.bind(file.descriptor,{nullptr,4})==EINVAL&&out.bind(file.descriptor,{scratch,0})==EINVAL);
  CHECK(!out.error_number()&&!out.bind(file.descriptor,{scratch,sizeof scratch}));
  CHECK(out.bind(file.descriptor,{scratch,sizeof scratch})==EALREADY);
  CHECK(!out.raw({nullptr,0})&&out.raw({nullptr,1})==EINVAL);
  CHECK(out.byte('a')==EINVAL&&out.flush()==EINVAL&&!out.metrics().write_calls);
  sink overlap;CHECK(!overlap.bind(file.descriptor,{scratch,sizeof scratch}));
  CHECK(overlap.raw({scratch+1,2})==EINVAL&&!overlap.metrics().accepted_bytes&&!overlap.metrics().write_calls);
  sink unbound;CHECK(unbound.flush()==EBADF&&unbound.bind(file.descriptor,{scratch,sizeof scratch})==EBADF);
  CHECK(contents(file,nullptr,0));
}
void interrupted_and_short_writes(){
  temporary_file file;CHECK(file.descriptor>=0);if(file.descriptor<0)return;
  uint8_t scratch[8]{};constexpr uint8_t expected[]{0,2,4,6,8,255};sink out;
  CHECK(!out.bind(file.descriptor,{scratch,sizeof scratch})&&!out.raw({expected,sizeof expected}));
  set_script(write_script::interrupted_short,file.descriptor);
  CHECK(!out.flush()&&!out.error_number()&&script_calls==3);
  CHECK(out.metrics().accepted_bytes==6&&out.metrics().bytes_written==6&&out.metrics().write_calls==3);
  set_script(write_script::none,-1);CHECK(contents(file,expected,sizeof expected));
}
void sticky_partial_failure_and_zero_progress(){
  temporary_file file;CHECK(file.descriptor>=0);if(file.descriptor<0)return;
  uint8_t scratch[4]{};constexpr uint8_t input[]{'a','b','c','d'};sink out;
  CHECK(!out.bind(file.descriptor,{scratch,sizeof scratch})&&!out.raw({input,sizeof input}));
  set_script(write_script::partial_error,file.descriptor);
  CHECK(out.flush()==EAGAIN&&script_calls==2);
  CHECK(out.metrics().accepted_bytes==4&&out.metrics().bytes_written==1&&out.metrics().write_calls==2);
  set_script(write_script::none,-1);
  CHECK(out.flush()==EAGAIN&&out.byte('e')==EAGAIN&&out.raw({input,1})==EAGAIN);
  CHECK(out.bind(file.descriptor,{scratch,sizeof scratch})==EAGAIN&&out.metrics().write_calls==2);
  CHECK(contents(file,input,1));
  temporary_file zero;CHECK(zero.descriptor>=0);if(zero.descriptor<0)return;
  sink stalled;CHECK(!stalled.bind(zero.descriptor,{scratch,sizeof scratch})&&!stalled.byte('z'));
  set_script(write_script::zero_progress,zero.descriptor);
  CHECK(stalled.flush()==EIO&&script_calls==1&&stalled.flush()==EIO&&script_calls==1);
  CHECK(stalled.metrics().accepted_bytes==1&&!stalled.metrics().bytes_written&&stalled.metrics().write_calls==1);
  set_script(write_script::none,-1);CHECK(contents(zero,nullptr,0));
}
void real_partial_write_failure(){
  temporary_file file;CHECK(file.descriptor>=0);if(file.descriptor<0)return;
  struct rlimit before{},after{};struct sigaction signal_before{},signal_after{};
  CHECK(!getrlimit(RLIMIT_FSIZE,&before)&&!sigaction(SIGXFSZ,nullptr,&signal_before));
  const auto child=fork();CHECK(child>=0);if(child<0)return;
  if(!child){auto restricted=before;restricted.rlim_cur=1;
    if(setrlimit(RLIMIT_FSIZE,&restricted)||signal(SIGXFSZ,SIG_IGN)==SIG_ERR)_exit(10);
    uint8_t scratch[4]{};constexpr uint8_t bytes[]{'r','e','a','l'};sink out;
    if(out.bind(file.descriptor,{scratch,sizeof scratch})||out.raw({bytes,sizeof bytes}))_exit(11);
    const auto error=out.flush();const auto attempts=out.metrics().write_calls;
    const bool correct=error==EFBIG&&out.metrics().accepted_bytes==4&&out.metrics().bytes_written==1&&attempts>=2&&
      out.flush()==EFBIG&&out.metrics().write_calls==attempts&&fcntl(file.descriptor,F_GETFD)>=0;
    _exit(correct?0:12);
  }
  int status{};pid_t joined{};do{joined=waitpid(child,&status,0);}while(joined<0&&errno==EINTR);
  CHECK(joined==child&&WIFEXITED(status)&&WEXITSTATUS(status)==0);
  constexpr uint8_t first[]{'r'};CHECK(contents(file,first,sizeof first));
  CHECK(!getrlimit(RLIMIT_FSIZE,&after)&&before.rlim_cur==after.rlim_cur&&before.rlim_max==after.rlim_max);
  CHECK(!sigaction(SIGXFSZ,nullptr,&signal_after)&&signal_before.sa_handler==signal_after.sa_handler);
}
}
int main(){
  borrowed_storage_and_exact_bytes();checked_binding_and_input();interrupted_and_short_writes();
  sticky_partial_failure_and_zero_progress();real_partial_write_failure();
  if(!failures)puts("PASS: borrowed buffered fd sink, exact bytes/counters, EINTR/short/sticky failures and real partial writes");
  return failures?1:0;
}
