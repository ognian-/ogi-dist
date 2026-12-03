#include <ogi/io/read_fd.hpp>
#include <ogi/type_traits.hpp>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

using ogi::io::read_fd_some;
using ogi::io::fd_read_result;
static_assert(ogi::is_trivially_copyable_v<fd_read_result>);
static_assert(noexcept(read_fd_some(-1,{})));

namespace {
[[noreturn]] void failed(const char* expression,int line) {
  fprintf(stderr,"read_fd297:%d %s\n",line,expression);abort();
}
#define CHECK(x) do { if(!(x)) failed(#x,__LINE__); } while(false)
enum class action {bytes,eof,error,actual};
struct event {action kind;size_t request,offset,amount;int error;};
struct state {
  bool active{};int fd{-1};ogi::uint8_t* base{};
  const event* events{};size_t length{},used{};
} script;
void arm(int fd,ogi::uint8_t* base,const event* events,size_t count) {
  script={true,fd,base,events,count,0};
}
void stop(size_t used) { CHECK(script.used==used);script.active=false; }
struct file {
  char path[48]{"/tmp/ogi-read-fd297-XXXXXX"};int fd{mkstemp(path)};
  file() { CHECK(fd>=0);CHECK(!unlink(path)); }
  ~file() { if(fd>=0) CHECK(!close(fd)); }
  void set(const ogi::uint8_t* data,size_t size) {
    CHECK(!ftruncate(fd,0)&&lseek(fd,0,SEEK_SET)==0);
    if(size) CHECK(write(fd,data,size)==ssize_t(size));
    CHECK(lseek(fd,0,SEEK_SET)==0);
  }
};
constexpr ogi::uint8_t payload[]{'A',0,255,'D','E','F'};
void untouched(const ogi::uint8_t* bytes,size_t from,size_t count) {
  for(size_t i=from;i<count;++i) CHECK(bytes[i]==0xa5);
}
void result(fd_read_result r,size_t bytes,int error) {
  CHECK(r.bytes_read==bytes&&r.error_number==error);
}
}

extern "C" ssize_t __real_read(int,void*,size_t);
extern "C" ssize_t __wrap_read(int fd,void* data,size_t count) {
  if(!script.active||fd!=script.fd) return __real_read(fd,data,count);
  CHECK(script.used<script.length);
  const auto e=script.events[script.used++];
  CHECK(count==e.request&&data==script.base+e.offset);
  if(e.kind==action::error) { errno=e.error;return -1; }
  if(e.kind==action::actual) return __real_read(fd,data,count);
  if(e.kind==action::eof) { const auto n=__real_read(fd,data,count);CHECK(!n);return n; }
  CHECK(e.amount&&e.amount<=count);
  const auto n=__real_read(fd,data,e.amount);CHECK(n==ssize_t(e.amount));return n;
}

namespace {
void preflight() {
  file f;ogi::uint8_t canary{0xa5};
  const size_t oversized=size_t(SSIZE_MAX)+size_t{1};
  errno=ECHILD;arm(-1,nullptr,nullptr,0);
  result(read_fd_some(-1,{nullptr,0}),0,0);CHECK(errno==ECHILD);stop(0);
  errno=ERANGE;arm(f.fd,&canary,nullptr,0);
  result(read_fd_some(f.fd,{&canary,0}),0,0);CHECK(errno==ERANGE&&canary==0xa5);stop(0);
  errno=ECHILD;arm(-1,nullptr,nullptr,0);
  result(read_fd_some(-1,{nullptr,1}),0,EINVAL);CHECK(errno==ECHILD);stop(0);
  errno=ERANGE;arm(-1,nullptr,nullptr,0);
  result(read_fd_some(-1,{nullptr,oversized}),0,EINVAL);CHECK(errno==ERANGE);stop(0);
  // A real canary backs the pointer. The oversized shape must never reach read.
  errno=ECHILD;arm(f.fd,&canary,nullptr,0);
  result(read_fd_some(f.fd,{&canary,oversized}),0,EOVERFLOW);
  CHECK(errno==ECHILD&&canary==0xa5);stop(0);
  CHECK(fcntl(f.fd,F_GETFD)>=0);
}
void short_then_explicit_resume() {
  file f;f.set(payload,sizeof payload);ogi::uint8_t bytes[10];memset(bytes,0xa5,sizeof bytes);
  const auto flags=fcntl(f.fd,F_GETFD);CHECK(flags>=0);
  const event first[]{{action::bytes,6,0,2,0},{action::error,6,0,0,EIO}};
  errno=ERANGE;arm(f.fd,bytes+1,first,2);
  result(read_fd_some(f.fd,{bytes+1,6}),2,0);CHECK(errno==ERANGE);stop(1);
  CHECK(bytes[0]==0xa5&&!memcmp(bytes+1,payload,2));untouched(bytes,3,sizeof bytes);
  CHECK(lseek(f.fd,0,SEEK_CUR)==2&&fcntl(f.fd,F_GETFD)==flags);
  const event rest[]{{action::bytes,4,2,4,0}};
  arm(f.fd,bytes+1,rest,1);result(read_fd_some(f.fd,{bytes+3,4}),4,0);stop(1);
  CHECK(bytes[0]==0xa5&&!memcmp(bytes+1,payload,6));untouched(bytes,7,sizeof bytes);
  const event end[]{{action::eof,1,6,0,0}};
  errno=EIO;arm(f.fd,bytes+1,end,1);result(read_fd_some(f.fd,{bytes+7,1}),0,0);
  CHECK(errno==EIO);stop(1);untouched(bytes,7,sizeof bytes);
  CHECK(fcntl(f.fd,F_GETFD)==flags);
}
void interrupted_terminals() {
  file f;ogi::uint8_t bytes[9];
  f.set(payload,sizeof payload);memset(bytes,0xa5,sizeof bytes);
  const event partial[]{{action::error,6,0,0,EINTR},{action::error,6,0,0,EINTR},
    {action::bytes,6,0,3,0},{action::error,6,0,0,EIO}};
  arm(f.fd,bytes+1,partial,4);result(read_fd_some(f.fd,{bytes+1,6}),3,0);
  CHECK(errno==EINTR);stop(3);
  CHECK(bytes[0]==0xa5&&!memcmp(bytes+1,payload,3));untouched(bytes,4,sizeof bytes);
  CHECK(lseek(f.fd,0,SEEK_CUR)==3);
  f.set(nullptr,0);memset(bytes,0xa5,sizeof bytes);
  const event empty[]{{action::error,6,0,0,EINTR},{action::eof,6,0,0,0}};
  arm(f.fd,bytes+1,empty,2);result(read_fd_some(f.fd,{bytes+1,6}),0,0);
  CHECK(errno==EINTR);stop(2);untouched(bytes,0,sizeof bytes);
  const event blocked[]{{action::error,6,0,0,EINTR},{action::error,6,0,0,EAGAIN},
    {action::bytes,6,0,1,0}};
  arm(f.fd,bytes+1,blocked,3);result(read_fd_some(f.fd,{bytes+1,6}),0,EAGAIN);
  CHECK(errno==EAGAIN);stop(2);untouched(bytes,0,sizeof bytes);
  CHECK(fcntl(f.fd,F_GETFD)>=0);
}
void errors_and_real_pipe() {
  file f;ogi::uint8_t bytes[8];memset(bytes,0xa5,sizeof bytes);
  constexpr int codes[]{EIO,0};
  for(int code:codes) {
    const event negative[]{{action::error,4,0,0,code}};
    arm(f.fd,bytes+1,negative,1);result(read_fd_some(f.fd,{bytes+1,4}),0,EIO);
    CHECK(errno==code);stop(1);untouched(bytes,0,sizeof bytes);
  }
  const event bad[]{{action::actual,4,0,0,0}};
  arm(-1,bytes+1,bad,1);result(read_fd_some(-1,{bytes+1,4}),0,EBADF);
  CHECK(errno==EBADF);stop(1);untouched(bytes,0,sizeof bytes);
  int ends[2]{};CHECK(!pipe(ends));
  CHECK(write(ends[1],payload,sizeof payload)==ssize_t(sizeof payload)&&!close(ends[1]));
  const auto flags=fcntl(ends[0],F_GETFD);CHECK(flags>=0);
  result(read_fd_some(ends[0],{bytes+1,6}),6,0);
  CHECK(bytes[0]==0xa5&&bytes[7]==0xa5&&!memcmp(bytes+1,payload,6));
  errno=ERANGE;result(read_fd_some(ends[0],{bytes+1,6}),0,0);CHECK(errno==ERANGE);
  CHECK(fcntl(ends[0],F_GETFD)==flags&&!close(ends[0]));
}
}
int main() {
  preflight();short_then_explicit_resume();interrupted_terminals();errors_and_real_pipe();
  puts("PASS U297 read_fd: ordered shape/errno, binary partial/EOF, exact EINTR requests, terminal errors and borrowed real descriptors");
}
