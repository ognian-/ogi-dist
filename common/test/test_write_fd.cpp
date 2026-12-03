#include <ogi/io/write_fd.hpp>
#include <ogi/io/buffered_fd_sink.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

using ogi::io::write_fd_all;
using ogi::io::fd_write_result;
static_assert(ogi::is_trivially_copyable_v<fd_write_result>);
static_assert(noexcept(write_fd_all(-1,{})));
namespace {
int failures{};
void check(bool value,int line){if(!value){fprintf(stderr,"write_fd:%d\n",line);++failures;}}
#define CHECK(x) check(bool(x),__LINE__)
struct temporary {
  char path[48]{"/tmp/ogi-write-fd-XXXXXX"};int fd{mkstemp(path)};
  ~temporary(){if(fd>=0)close(fd);unlink(path);}
};
enum class mode {plain,interrupted_short,partial_error,negative_eio,negative_no_errno,zero,interrupted_once,short_once};
struct script_state {bool active{};int fd{-1};mode action{};unsigned step{};size_t short_bytes{3};ogi::uint64_t calls{};} script;
void arm(int fd,mode action,size_t short_bytes=3){script={true,fd,action,0,short_bytes,0};}
void disarm(){script.active=false;}
bool content(int fd,const ogi::uint8_t* bytes,size_t count){
  ogi::uint8_t actual[64]{};const auto got=pread(fd,actual,sizeof actual,0);
  return got>=0&&size_t(got)==count&&(!count||!memcmp(actual,bytes,count));
}
void reset(temporary& file){CHECK(!ftruncate(file.fd,0)&&lseek(file.fd,0,SEEK_SET)==0);}
void result(fd_write_result r,size_t bytes,ogi::uint64_t calls,int error,bool zero=false){
  CHECK(r.bytes_written==bytes&&r.write_calls==calls&&r.error_number==error&&r.no_progress==zero);
  CHECK(script.calls==calls);
}
}
extern "C" ssize_t __real_write(int,const void*,size_t);
extern "C" ssize_t __wrap_write(int fd,const void* bytes,size_t count){
  if(!script.active||fd!=script.fd)return __real_write(fd,bytes,count);
  ++script.calls;const auto step=script.step++;
  if((script.action==mode::interrupted_short||script.action==mode::interrupted_once)&&!step){errno=EINTR;return -1;}
  if(script.action==mode::negative_eio){errno=EIO;return -1;}
  if(script.action==mode::negative_no_errno){errno=0;return -1;}
  if(script.action==mode::zero)return 0;
  if(script.action==mode::partial_error&&step){errno=EAGAIN;return -1;}
  if((script.action==mode::interrupted_short&&step==1)||(script.action==mode::short_once&&!step)||script.action==mode::partial_error){
    if(count>script.short_bytes)count=script.short_bytes;
  }
  return __real_write(fd,bytes,count);
}
namespace {
void basic_and_short(){
  temporary file;CHECK(file.fd>=0);if(file.fd<0)return;
  ogi::uint8_t bytes[]{'a',0,255,'d','e','f'};constexpr ogi::uint8_t held[]{'a',0,255,'d','e','f'};
  arm(file.fd,mode::plain);result(write_fd_all(file.fd,{bytes,sizeof bytes}),6,1,0);disarm();
  CHECK(content(file.fd,held,6)&&!memcmp(bytes,held,6)&&fcntl(file.fd,F_GETFD)>=0);
  reset(file);arm(file.fd,mode::interrupted_short,2);result(write_fd_all(file.fd,{bytes,6}),6,3,0);disarm();
  CHECK(content(file.fd,held,6)&&!memcmp(bytes,held,6)&&fcntl(file.fd,F_GETFD)>=0);
}
void partial_and_terminal(){
  temporary file;CHECK(file.fd>=0);if(file.fd<0)return;
  constexpr ogi::uint8_t bytes[]{'a',0,255,'d','e','f'};
  arm(file.fd,mode::partial_error);result(write_fd_all(file.fd,{bytes,6}),3,2,EAGAIN);CHECK(errno==EAGAIN);disarm();
  CHECK(content(file.fd,bytes,3)&&fcntl(file.fd,F_GETFD)>=0);
  // Stateless leaf: the caller explicitly resumes the remaining suffix.
  arm(file.fd,mode::plain);result(write_fd_all(file.fd,{bytes+3,3}),3,1,0);disarm();CHECK(content(file.fd,bytes,6));
  reset(file);arm(file.fd,mode::negative_eio);result(write_fd_all(file.fd,{bytes,6}),0,1,EIO);CHECK(errno==EIO);disarm();CHECK(content(file.fd,nullptr,0));
  arm(file.fd,mode::negative_no_errno);result(write_fd_all(file.fd,{bytes,6}),0,1,EIO);CHECK(!errno);disarm();CHECK(content(file.fd,nullptr,0));
  errno=ERANGE;arm(file.fd,mode::zero);result(write_fd_all(file.fd,{bytes,6}),0,1,EIO,true);CHECK(errno==ERANGE);disarm();
  CHECK(content(file.fd,nullptr,0)&&fcntl(file.fd,F_GETFD)>=0);
}
void validation_and_attempt_budget(){
  temporary file;CHECK(file.fd>=0);if(file.fd<0)return;constexpr ogi::uint8_t bytes[]{'a',0,255,'d','e','f'};
  errno=ECHILD;arm(-1,mode::plain);result(write_fd_all(-1,{nullptr,0},0),0,0,0);CHECK(errno==ECHILD);disarm();
  errno=ECHILD;arm(file.fd,mode::plain);result(write_fd_all(file.fd,{nullptr,1},0),0,0,EINVAL);CHECK(errno==ECHILD);disarm();
  arm(-1,mode::plain);result(write_fd_all(-1,{bytes,6}),0,1,EBADF);CHECK(errno==EBADF);disarm();
  errno=ECHILD;arm(file.fd,mode::plain);result(write_fd_all(file.fd,{bytes,6},0),0,0,EOVERFLOW);CHECK(errno==ECHILD);disarm();CHECK(content(file.fd,nullptr,0));
  arm(file.fd,mode::interrupted_once);result(write_fd_all(file.fd,{bytes,6},1),0,1,EOVERFLOW);CHECK(errno==EINTR);disarm();CHECK(content(file.fd,nullptr,0));
  arm(file.fd,mode::short_once);result(write_fd_all(file.fd,{bytes,6},1),3,1,EOVERFLOW);disarm();CHECK(content(file.fd,bytes,3));
  reset(file);arm(file.fd,mode::plain);result(write_fd_all(file.fd,{bytes,6},1),6,1,0);disarm();CHECK(content(file.fd,bytes,6));
  reset(file);arm(file.fd,mode::interrupted_once);result(write_fd_all(file.fd,{bytes,6},2),6,2,0);disarm();CHECK(content(file.fd,bytes,6)&&fcntl(file.fd,F_GETFD)>=0);
}
void sink_cumulative_progress(){
  temporary file;CHECK(file.fd>=0);if(file.fd<0)return;
  ogi::uint8_t scratch[8]{};constexpr ogi::uint8_t first[]{'a',0,255,'d','e','f'},tail[]{'g','h','i'},expected[]{'a',0,255,'d','e','f','g'};
  {ogi::io::buffered_fd_sink out;CHECK(!out.bind(file.fd,{scratch,sizeof scratch})&&!out.raw({first,6}));
    arm(file.fd,mode::interrupted_once);CHECK(!out.flush());disarm();
    CHECK(out.metrics().accepted_bytes==6&&out.metrics().bytes_written==6&&out.metrics().write_calls==2);
    CHECK(!out.raw({tail,3}));arm(file.fd,mode::partial_error,1);CHECK(out.flush()==EAGAIN);disarm();
    CHECK(out.metrics().accepted_bytes==9&&out.metrics().bytes_written==7&&out.metrics().write_calls==4);
    arm(file.fd,mode::plain);CHECK(out.flush()==EAGAIN&&out.byte('z')==EAGAIN&&!script.calls);disarm();
    CHECK(out.metrics().accepted_bytes==9&&out.metrics().bytes_written==7&&out.metrics().write_calls==4);}
  CHECK(content(file.fd,expected,7)&&fcntl(file.fd,F_GETFD)>=0);
}
}
int main(){
  basic_and_short();partial_and_terminal();validation_and_attempt_budget();sink_cumulative_progress();
  if(!failures)puts("PASS: compiled write_fd exact progress/attempts/errno/quota and sink cumulative sticky failure");
  return failures?1:0;
}
