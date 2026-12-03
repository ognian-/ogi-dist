#include <ogi/io/owned_readonly_file.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using owner=ogi::io::owned_readonly_file;
using operation=ogi::io::owned_readonly_file_operation;
using status=ogi::io::readonly_file_status;
template<class T> concept move_assignable=requires(T& a,T&& b){a=static_cast<T&&>(b);};
static_assert(!__is_constructible(owner,const owner&));
static_assert(__is_constructible(owner,owner&&)&&!move_assignable<owner>);
static_assert(noexcept(owner{})&&noexcept(owner(static_cast<owner&&>(*static_cast<owner*>(nullptr)))));
static_assert(noexcept(((owner*)nullptr)->open_readonly(nullptr))&&noexcept(((owner*)nullptr)->adopt(-1))&&
  noexcept(((owner*)nullptr)->inspect(*((status*)nullptr)))&&noexcept(((owner*)nullptr)->map_readonly(1))&&
  noexcept(((owner*)nullptr)->finish())&&noexcept(((owner*)nullptr)->reset())&&noexcept(((owner*)nullptr)->swap(*((owner*)nullptr))));
namespace {
#define CHECK(x) do{if(!(x)){fprintf(stderr,"owned readonly:%d %s\n",__LINE__,#x);abort();}}while(false)
constexpr uint8_t payload[]{'A',0,255,'D'};
struct file {
  char path[64]{"/tmp/ogi-owned-readonly-XXXXXX"};int fd{mkstemp(path)};
  explicit file(bool empty=false){CHECK(fd>=0);if(!empty)CHECK(write(fd,payload,sizeof payload)==ssize_t(sizeof payload));}
  ~file(){if(fd>=0)CHECK(!close(fd));CHECK(!unlink(path));}
  int release(){const int r=fd;fd=-1;return r;}
};
struct trace {
  bool active{},fake_zero{},mapping_live{},negative_size{},detached{true};
  int fd{-1},other{-1},open_error{},stat_error{},map_error{},close_error{},reuse_from{-1},reused{-1};
  bool fail_open{},fail_stat{},fail_map{};unsigned unmap_failures{};int unmap_error{EBUSY};
  unsigned opens{},stats{},maps{},unmaps{},closes{},other_closes{},allocations{},flags{};
  void* mapping{};size_t extent{};const owner* finishing{};char order[16]{};unsigned order_size{};
} io;
void arm(int fd=-1){io={};io.active=true;io.fd=fd;}
void stop(){CHECK(!io.allocations);io.active=false;}
void mark(char c){CHECK(io.order_size<sizeof io.order);io.order[io.order_size++]=c;}
void order(const char* s){CHECK(io.order_size==strlen(s)&&!memcmp(io.order,s,io.order_size));}
void error_is(const owner& x,int n,operation op){CHECK(x.error_number()==n&&x.error_operation()==op);}
void empty(const owner& x){CHECK(!x.owns_descriptor()&&x.descriptor()==-1&&!x.is_mapped()&&!x.view().data&&!x.view().size());}
void binary(const owner& x){CHECK(x.is_mapped()&&x.view().size()==sizeof payload&&!::memcmp(x.view().data,payload,sizeof payload));}
}
extern "C" int __real_open(const char*,int,...);
extern "C" int __real_fstat(int,struct stat*);
extern "C" void* __real_mmap(void*,size_t,int,int,int,off_t);
extern "C" int __real_munmap(void*,size_t);
extern "C" int __real_close(int);
extern "C" void* __real_malloc(size_t);
extern "C" void* __wrap_malloc(size_t n){if(io.active)++io.allocations;return __real_malloc(n);}
extern "C" int __wrap_open(const char* path,int flags,...){
  mode_t mode{};if(flags&O_CREAT){va_list a;va_start(a,flags);mode=mode_t(va_arg(a,int));va_end(a);}
  if(io.active){++io.opens;io.flags=unsigned(flags);if(io.fail_open){errno=io.open_error;return -1;}}
  const int r=(flags&O_CREAT)?__real_open(path,flags,mode):__real_open(path,flags);
  if(io.active&&r>=0)io.fd=r;return r;
}
extern "C" int __wrap_fstat(int fd,struct stat* s){
  if(!io.active||fd!=io.fd)return __real_fstat(fd,s);++io.stats;
  if(io.fail_stat){errno=io.stat_error;return -1;}
  const int r=__real_fstat(fd,s);if(!r&&io.negative_size)s->st_size=-1;return r;
}
extern "C" void* __wrap_mmap(void* at,size_t n,int prot,int flags,int fd,off_t offset){
  if(!io.active||fd!=io.fd)return __real_mmap(at,n,prot,flags,fd,offset);++io.maps;
  CHECK(!at&&n&&prot==PROT_READ&&flags==MAP_PRIVATE&&!offset);io.extent=n;
  if(io.fail_map){errno=io.map_error;return MAP_FAILED;}
  io.mapping=io.fake_zero?nullptr:__real_mmap(at,n,prot,flags,fd,offset);
  io.mapping_live=io.mapping!=MAP_FAILED;return io.mapping;
}
extern "C" int __wrap_munmap(void* p,size_t n){
  if(!io.active||!io.mapping_live||p!=io.mapping)return __real_munmap(p,n);
  ++io.unmaps;mark('U');CHECK(n==io.extent);
  if(io.unmap_failures){--io.unmap_failures;errno=io.unmap_error;return -1;}
  const int r=io.fake_zero?0:__real_munmap(p,n);if(!r)io.mapping_live=false;return r;
}
extern "C" int __wrap_close(int fd){
  if(!io.active||(fd!=io.fd&&fd!=io.other))return __real_close(fd);
  const bool primary=fd==io.fd;if(primary){++io.closes;mark('C');if(io.finishing)io.detached&=!io.finishing->owns_descriptor();}else ++io.other_closes;
  const int r=__real_close(fd);if(primary&&io.close_error){CHECK(!r);if(io.reuse_from>=0)io.reused=dup2(io.reuse_from,fd);errno=io.close_error;return -1;}return r;
}
namespace {
void empty_epochs_and_preflight(){
  file f;arm();{
    owner x;empty(x);error_is(x,0,operation::none);CHECK(!x.finish());empty(x);
    CHECK(x.open_readonly(f.path)==EALREADY);error_is(x,EALREADY,operation::state);CHECK(!io.opens);
    CHECK(x.finish()==EALREADY&&!x.reset());CHECK(x.open_readonly(nullptr)==EINVAL);error_is(x,EINVAL,operation::state);
    CHECK(x.open_readonly(f.path)==EINVAL&&!io.opens&&x.finish()==EINVAL&&!x.reset());
    CHECK(x.open_readonly("")==EINVAL&&!io.opens&&x.finish()==EINVAL&&!x.reset());
    CHECK(x.adopt(-1)==EBADF);error_is(x,EBADF,operation::state);CHECK(x.finish()==EBADF&&!x.reset());
    status s{true,true,123};unsigned char saved[sizeof s];::memcpy(saved,&s,sizeof s);
    CHECK(x.inspect(s)==EBADF&&!::memcmp(saved,&s,sizeof s));error_is(x,EBADF,operation::state);CHECK(x.finish()==EBADF);
    CHECK(!x.reset()&&x.map_readonly(0)==EBADF);error_is(x,EBADF,operation::state);
  }CHECK(!io.stats&&!io.maps&&!io.unmaps&&!io.closes);stop();
}
void regular_empty_and_nonregular(){
  file f;char path[64]{};::memcpy(path,f.path,::strlen(f.path)+1);arm();{
    owner x;errno=ERANGE;CHECK(!x.open_readonly(path,true));CHECK(io.opens==1&&(io.flags&O_ACCMODE)==O_RDONLY&&(io.flags&O_CLOEXEC)&&(io.flags&O_NONBLOCK));
    memset(path,'?',strlen(path));status s{};CHECK(!x.inspect(s)&&s.regular&&!s.negative_size&&s.bytes==sizeof payload&&io.stats==1);
    CHECK(!x.map_readonly(sizeof payload)&&io.maps==1&&io.stats==1);binary(x);CHECK(x.descriptor()==io.fd);
    CHECK(!x.inspect(s)&&io.stats==2);io.finishing=&x;CHECK(!x.finish()&&io.detached);empty(x);order("UC");
    CHECK(x.finish()==EALREADY&&!x.reset());CHECK(!x.open_readonly(f.path)&&io.opens==2&&!(io.flags&O_NONBLOCK));CHECK(!x.finish());
  }CHECK(io.closes==2&&io.unmaps==1);stop();
  file zero{true};arm(zero.release());{
    owner x;CHECK(!x.adopt(io.fd)&&(fcntl(x.descriptor(),F_GETFL)&O_ACCMODE)==O_RDWR);status s{};CHECK(!x.inspect(s)&&s.regular&&!s.bytes&&!s.negative_size);
    CHECK(!x.map_readonly(0)&&!x.is_mapped()&&!x.view().data&&!x.view().size()&&x.owns_descriptor()&&!io.maps);
    CHECK(x.map_readonly(0)==EALREADY);error_is(x,EALREADY,operation::map);CHECK(x.finish()==EALREADY);
  }CHECK(io.closes==1&&!io.unmaps);stop();
  int ends[2]{};CHECK(!pipe(ends));CHECK(!close(ends[1]));arm(ends[0]);{
    owner x;CHECK(!x.adopt(ends[0]));status s{true,true,999};CHECK(!x.inspect(s)&&!s.regular&&!s.negative_size&&!s.bytes);CHECK(!x.finish());
  }CHECK(io.stats==1&&io.closes==1&&!io.maps);stop();
  arm(f.fd);{
    owner x;CHECK(!x.adopt(f.release()));io.negative_size=true;status s{false,false,999};CHECK(!x.inspect(s)&&s.regular&&s.negative_size&&!s.bytes);CHECK(!x.finish());
  }stop();
}
void syscall_errors_and_reset(){
  file f;constexpr int failures[]{EINTR,0};
  for(int injected:failures)for(unsigned phase=0;phase<3;++phase){
    arm();{
      owner x;const int wanted=injected?injected:EIO;
      if(!phase){io.fail_open=true;io.open_error=injected;CHECK(x.open_readonly(f.path)==wanted);error_is(x,wanted,operation::open);CHECK(io.opens==1);empty(x);}
      else {CHECK(!x.open_readonly(f.path));
        if(phase==1){io.fail_stat=true;io.stat_error=injected;status s{true,true,333};unsigned char before[sizeof s];::memcpy(before,&s,sizeof s);CHECK(x.inspect(s)==wanted&&!::memcmp(before,&s,sizeof s));error_is(x,wanted,operation::inspect);CHECK(io.stats==1);}
        else {io.fail_map=true;io.map_error=injected;CHECK(x.map_readonly(sizeof payload)==wanted&&!x.is_mapped()&&!x.view().size()&&!x.view().data);error_is(x,wanted,operation::map);CHECK(io.maps==1&&!io.stats);}
        CHECK(x.reset()==wanted&&x.owns_descriptor());
      }
      const auto opens=io.opens,stats=io.stats,maps=io.maps;status s{};
      CHECK(x.inspect(s)==wanted&&x.map_readonly(1)==wanted&&x.open_readonly(f.path)==wanted&&io.opens==opens&&io.stats==stats&&io.maps==maps);
      CHECK(x.finish()==wanted&&!x.owns_descriptor());CHECK(x.finish()==wanted);CHECK(!x.reset());
      io.fail_open=io.fail_stat=io.fail_map=false;CHECK(!x.open_readonly(f.path)&&!x.finish());
    }CHECK(io.closes==(phase?2u:1u));stop();
  }
}
void aliases_moves_and_swap(){
  file a,b,c;const int first=a.release(),second=b.release(),third=c.release();arm(first);io.other=second;{
    owner x;CHECK(!x.adopt(first)&&!x.map_readonly(sizeof payload));binary(x);
    const auto* borrow=x.view().data;CHECK(x.adopt(first)==EALREADY&&!io.closes&&fcntl(first,F_GETFD)>=0);
    CHECK(x.adopt(second)==EALREADY&&io.other_closes==1&&fcntl(second,F_GETFD)<0);error_is(x,EALREADY,operation::state);
    io.other=third;const auto calls=io.opens+io.stats+io.maps+io.unmaps+io.closes+io.other_closes;
    owner moved{static_cast<owner&&>(x)};empty(x);binary(moved);CHECK(moved.view().data==borrow);error_is(moved,EALREADY,operation::state);
    owner target;CHECK(!target.adopt(third));target.swap(moved);CHECK(moved.owns_descriptor()&&moved.descriptor()==third&&!moved.is_mapped());error_is(moved,0,operation::none);
    binary(target);CHECK(target.descriptor()==first&&target.view().data==borrow);target.swap(target);
    CHECK(calls==io.opens+io.stats+io.maps+io.unmaps+io.closes+io.other_closes);
    io.finishing=&target;CHECK(target.finish()==EALREADY&&io.detached);empty(target);
    CHECK(!moved.finish()&&!moved.reset());CHECK(!x.open_readonly(a.path)&&!x.finish());
  }CHECK(io.closes==2&&io.unmaps==1&&io.other_closes==2);stop();
  file d,e;arm(d.release());io.fail_stat=true;io.stat_error=ESTALE;{
    owner x;CHECK(!x.adopt(io.fd));status s{};CHECK(x.inspect(s)==ESTALE);const int incoming=e.release();io.other=incoming;CHECK(x.adopt(incoming)==ESTALE&&io.other_closes==1);error_is(x,ESTALE,operation::inspect);
  }CHECK(io.closes==1);stop();
}
void zero_address_and_cleanup_priority(){
  file f;arm(f.release());io.fake_zero=true;{
    owner x;CHECK(!x.adopt(io.fd)&&!x.map_readonly(sizeof payload));CHECK(x.is_mapped()&&!x.view().data&&x.view().size()==sizeof payload&&io.maps==1);
    CHECK(!x.finish());empty(x);order("UC");
  }CHECK(io.unmaps==1&&io.closes==1);stop();
  for(unsigned earlier=0;earlier<2;++earlier){file a,foreign;const int fd=a.release();arm(fd);io.unmap_failures=1;io.close_error=EINTR;io.reuse_from=foreign.fd;{
    owner x;CHECK(!x.adopt(fd)&&!x.map_readonly(sizeof payload));binary(x);
    if(earlier){io.fail_stat=true;io.stat_error=ESTALE;status s{};CHECK(x.inspect(s)==ESTALE);}
    io.finishing=&x;const int wanted=earlier?ESTALE:EBUSY;CHECK(x.finish()==wanted&&!x.owns_descriptor()&&x.is_mapped());binary(x);
    error_is(x,wanted,earlier?operation::inspect:operation::unmap);CHECK(io.detached&&io.reused==fd&&io.unmaps==1&&io.closes==1);order("UC");
    CHECK(x.finish()==wanted&&x.reset()==wanted&&io.unmaps==1&&io.closes==1);
  }CHECK(io.unmaps==2&&io.closes==1);order("UCU");CHECK(fcntl(fd,F_GETFD)>=0);stop();CHECK(!close(fd));}
  file a;arm(a.release());{
    owner x;CHECK(!x.adopt(io.fd)&&!x.map_readonly(sizeof payload));CHECK(x.reset()==EBUSY);error_is(x,EBUSY,operation::state);binary(x);
    io.finishing=&x;CHECK(x.finish()==EBUSY&&io.detached);empty(x);CHECK(!x.reset());
  }order("UC");stop();
  file b;arm(b.release());io.close_error=EINTR;{
    owner x;CHECK(!x.adopt(io.fd));io.finishing=&x;CHECK(x.finish()==EINTR&&!x.owns_descriptor()&&io.detached);error_is(x,EINTR,operation::close);CHECK(x.finish()==EINTR&&!x.reset());
  }CHECK(io.closes==1&&!io.unmaps);stop();
  file c;arm(c.release());{owner x;CHECK(!x.adopt(io.fd)&&!x.map_readonly(sizeof payload));binary(x);}
  CHECK(io.unmaps==1&&io.closes==1);order("UC");stop();
}
}
int main(){empty_epochs_and_preflight();regular_empty_and_nonregular();syscall_errors_and_reset();aliases_moves_and_swap();zero_address_and_cleanup_priority();puts("PASS owned readonly lifecycle: state/reset, exact binary/empty/nonregular, staged status, no hidden stat, alias/move/swap, mapped-zero, first errors, fallback and consumed EINTR close");}
