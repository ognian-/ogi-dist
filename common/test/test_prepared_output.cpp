#include <ogi/io/prepared_output.hpp>
#include <ogi/type_traits.hpp>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using owner=ogi::io::prepared_output;
using operation=ogi::io::prepared_output_operation;
static_assert(!ogi::is_constructible_v<owner,const owner&>);
static_assert(!ogi::is_constructible_v<owner,owner&&>);
template<class T,class U> concept assignable=requires(T target,U&& source){target=static_cast<U&&>(source);};
static_assert(!assignable<owner&,const owner&> && !assignable<owner&,owner>);
static_assert(noexcept(owner{}) && noexcept(((owner*)nullptr)->open_exclusive(nullptr)) &&
  noexcept(((owner*)nullptr)->adopt(-1)) && noexcept(((owner*)nullptr)->create_temporary(nullptr,nullptr)) &&
  noexcept(((owner*)nullptr)->bind_buffer({})) && noexcept(((owner*)nullptr)->byte(0)) &&
  noexcept(((owner*)nullptr)->raw({})) && noexcept(((owner*)nullptr)->flush()) &&
  noexcept(((owner*)nullptr)->finish()) && noexcept(((owner*)nullptr)->cancel()) &&
  noexcept(((owner*)nullptr)->publish_no_replace()) &&
  noexcept(((owner*)nullptr)->copy_temporary(nullptr,nullptr,-1,0,{})) &&
  noexcept(((owner*)nullptr)->copy_adopted(-1,-1,0,{})));

extern "C" int __real_open(const char*,int,...);
extern "C" int __real_mkstemp(char*);
extern "C" ssize_t __real_read(int,void*,size_t);
extern "C" ssize_t __real_write(int,const void*,size_t);
extern "C" int __real_fstat(int,struct stat*);
extern "C" int __real_fcntl(int,int,...);
extern "C" int __real_lstat(const char*,struct stat*);
extern "C" int __real_fchmod(int,mode_t);
extern "C" int __real_close(int);
extern "C" int __real_link(const char*,const char*);
extern "C" int __real_unlink(const char*);

namespace {
int failures{},groups{};
void check(bool value,int line){if(!value){fprintf(stderr,"prepared output:%d\n",line);++failures;}}
#define CHECK(x) check(bool(x),__LINE__)
#define REQUIRE(x) do{if(!(x)){check(false,__LINE__);return;}}while(false)
constexpr uint8_t payload[]{'a',0,255,'d','e','f'};
constexpr uint8_t foreign[]{'u','s','e','r',0,'x'};
struct script {
  bool active{};int input{-1},output{-1},incoming_output{-1};const owner* observed{};
  const char* open_path{};const char* temporary_path{};
  unsigned opens{},creates{},reads{},writes{},modes{},input_closes{},output_closes{},other_closes{},links{},unlinks{},inspects{},protects{};
  unsigned open_flags{},open_mode{},mode_value{};
  unsigned read_eintr_at{},read_error_at{},write_eintr_at{},write_short_at{},write_error_at{},write_zero_at{};
  int read_error{EIO},write_error{EAGAIN},input_close_error{},output_close_error{};
  int inspect_error{},inspect_interrupts{},protect_error{},path_error{},link_error{},unlink_error{};
  unsigned unlink_failures{};size_t read_limit{},write_limit{2},read_sizes[32]{};
  int reuse_source{-1},reuse_result{-1};bool detached{true};
  char events[128]{};unsigned event_count{};
} io;
void event(char value){if(io.event_count+1<sizeof io.events){io.events[io.event_count++]=value;io.events[io.event_count]=0;}else CHECK(false);}
void arm(int input=-1,int output=-1,const char* temporary=nullptr){io={};io.active=true;io.input=input;io.output=output;io.temporary_path=temporary;}
void disarm(){io.active=false;}
bool path_matches(const char* path){return io.temporary_path&&path&&!strcmp(path,io.temporary_path);}
void observed(const owner& out,int error,operation where){
  CHECK(out.error_operation()==where);
  // Every caller checks the return value at its call site. Observation reads do not reset it.
  (void)error;const auto saved=out.error_operation();(void)out.metrics();(void)out.owns_descriptor();
  (void)out.temporary_path();(void)out.temporary_created();(void)out.published();(void)out.temporary_cleaned();
  CHECK(out.error_operation()==saved);
}
void metrics(const owner& out,uint64_t accepted,uint64_t written,uint64_t calls){
  CHECK(out.metrics().accepted_bytes==accepted&&out.metrics().bytes_written==written&&out.metrics().write_calls==calls);
}
void spine(const char* expected){char actual[128]{};unsigned count{};
  for(unsigned i=0;i<io.event_count;++i)if(strchr("RWMIOJ",io.events[i]))actual[count++]=io.events[i];
  CHECK(!strcmp(actual,expected));
}
bool exists(const char* path){struct stat state{};return !__real_lstat(path,&state);}
bool raw_write(int fd,const uint8_t* bytes,size_t size){size_t written{};
  while(written<size){const auto n=__real_write(fd,bytes+written,size-written);if(n<0&&errno==EINTR)continue;if(n<=0)return false;written+=size_t(n);}return true;
}
bool contents(const char* path,const uint8_t* bytes,size_t size){
  const int fd=__real_open(path,O_RDONLY|O_CLOEXEC);if(fd<0)return false;
  uint8_t actual[128]{};size_t used{};bool valid=true;
  while(used<sizeof actual){const auto n=__real_read(fd,actual+used,sizeof actual-used);if(n<0&&errno==EINTR)continue;if(n<0){valid=false;break;}if(!n)break;used+=size_t(n);}
  return !__real_close(fd)&&valid&&used==size&&(!size||!memcmp(actual,bytes,size));
}
bool make_file(const char* path,const uint8_t* bytes,size_t size){
  const int fd=__real_open(path,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);if(fd<0)return false;
  const bool okay=raw_write(fd,bytes,size);return !__real_close(fd)&&okay;
}
bool closed(int fd){return __real_fcntl(fd,F_GETFD)<0&&errno==EBADF;}
struct paths {
  char directory[64]{"/tmp/ogi-prepared-output-XXXXXX"};
  char destination[128]{},temporary[144]{},input[128]{},other[128]{},held[128]{};
  bool valid{mkdtemp(directory)!=nullptr};
  paths(){CHECK(valid);if(!valid)return;
    snprintf(destination,sizeof destination,"%s/final",directory);
    snprintf(temporary,sizeof temporary,"%s/final.tmp.XXXXXX",directory);
    snprintf(input,sizeof input,"%s/input",directory);
    snprintf(other,sizeof other,"%s/other",directory);
    snprintf(held,sizeof held,"%s/held",directory);
  }
  ~paths(){disarm();if(!valid)return;__real_unlink(destination);rmdir(destination);
    __real_unlink(temporary);__real_unlink(input);__real_unlink(other);__real_unlink(held);CHECK(!rmdir(directory));}
};
struct descriptor {
  int fd{-1};explicit descriptor(const char* path,bool seed=false){fd=__real_open(path,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);CHECK(fd>=0);
    if(fd>=0)CHECK(!__real_fchmod(fd,0600)); // Establish fixture mode independently of inherited umask.
    if(seed&&fd>=0){CHECK(raw_write(fd,payload,sizeof payload));CHECK(lseek(fd,0,SEEK_SET)==0);}}
  ~descriptor(){if(fd>=0)__real_close(fd);}int release(){const int value=fd;fd=-1;return value;}
};
struct scratch_page {
  size_t size{size_t(sysconf(_SC_PAGESIZE))};
  void* data{mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0)};
  scratch_page(){CHECK(data!=MAP_FAILED);}
  ~scratch_page(){if(data!=MAP_FAILED)CHECK(!munmap(data,size));}
  ogi::span<uint8_t> bytes(){return {static_cast<uint8_t*>(data),size};}
};
}

extern "C" int __wrap_open(const char* path,int flags,...){
  mode_t mode{};if(flags&O_CREAT){va_list args;va_start(args,flags);mode=mode_t(va_arg(args,int));va_end(args);}
  const bool target=io.active&&io.open_path&&path&&!strcmp(path,io.open_path);
  if(target){++io.opens;io.open_flags=unsigned(flags);io.open_mode=unsigned(mode);event('A');}
  const int fd=(flags&O_CREAT)?__real_open(path,flags,mode):__real_open(path,flags);
  if(target&&fd>=0)io.output=fd;return fd;
}
extern "C" int __wrap_mkstemp(char* path){
  if(io.active){++io.creates;event('C');}
  const int fd=__real_mkstemp(path);if(io.active&&fd>=0)io.output=fd;return fd;
}
extern "C" ssize_t __wrap_read(int fd,void* bytes,size_t size){
  if(!io.active||fd!=io.input)return __real_read(fd,bytes,size);
  const auto step=++io.reads;event('R');if(step<=32)io.read_sizes[step-1]=size;
  if(step==io.read_eintr_at){errno=EINTR;return -1;}
  if(step==io.read_error_at){errno=io.read_error;return -1;}
  if(io.read_limit&&size>io.read_limit)size=io.read_limit;
  return __real_read(fd,bytes,size);
}
extern "C" ssize_t __wrap_write(int fd,const void* bytes,size_t size){
  if(!io.active||fd!=io.output)return __real_write(fd,bytes,size);
  const auto step=++io.writes;event('W');
  if(step==io.write_eintr_at){errno=EINTR;return -1;}
  if(step==io.write_error_at){errno=io.write_error;return -1;}
  if(step==io.write_zero_at)return 0;
  if(step==io.write_short_at&&size>io.write_limit)size=io.write_limit;
  return __real_write(fd,bytes,size);
}
extern "C" int __wrap_fstat(int fd,struct stat* state){
  if(io.active&&fd==io.output){++io.inspects;event('S');if(io.inspect_interrupts){--io.inspect_interrupts;errno=EINTR;return -1;}
    if(io.inspect_error){errno=io.inspect_error;return -1;}}
  return __real_fstat(fd,state);
}
extern "C" int __wrap_fcntl(int fd,int command,...){
  if(command==F_SETFD){va_list args;va_start(args,command);const int value=va_arg(args,int);va_end(args);
    if(io.active&&fd==io.output){++io.protects;event('P');if(io.protect_error){errno=io.protect_error;return -1;}}
    return __real_fcntl(fd,command,value);}
  return __real_fcntl(fd,command);
}
extern "C" int __wrap_lstat(const char* path,struct stat* state){
  if(io.active&&path_matches(path)){event('T');if(io.path_error){errno=io.path_error;return -1;}}
  return __real_lstat(path,state);
}
extern "C" int __wrap_fchmod(int fd,mode_t mode){
  if(io.active&&fd==io.output){++io.modes;io.mode_value=unsigned(mode);event('M');
    if(io.protect_error){errno=io.protect_error;return -1;}}
  return __real_fchmod(fd,mode);
}
extern "C" int __wrap_close(int fd){
  if(!io.active||(fd!=io.input&&fd!=io.output&&fd!=io.incoming_output))return __real_close(fd);
  const bool input=fd==io.input,current=fd==io.output;
  if(input){++io.input_closes;event('I');}else if(current){++io.output_closes;event('O');}else {++io.other_closes;event('J');}
  if(current&&io.observed)io.detached&=!io.observed->owns_descriptor();
  const int result=__real_close(fd);const int error=input?io.input_close_error:io.output_close_error;
  if(error){if(current&&!result&&io.reuse_source>=0)io.reuse_result=dup2(io.reuse_source,fd);errno=error;return -1;}
  return result;
}
extern "C" int __wrap_link(const char* from,const char* to){
  if(io.active&&path_matches(from)){++io.links;event('L');if(io.link_error){errno=io.link_error;return -1;}}
  return __real_link(from,to);
}
extern "C" int __wrap_unlink(const char* path){
  if(io.active&&path_matches(path)){++io.unlinks;event('U');
    if(io.unlink_error&&io.unlink_failures){--io.unlink_failures;errno=io.unlink_error;return -1;}}
  return __real_unlink(path);
}

namespace {
void state_observations_preserve_stream(){++groups;paths p;REQUIRE(p.valid);descriptor output(p.destination),incoming(p.other);
  const int fd=output.release(),other=incoming.release();uint8_t scratch[8]{};arm(-1,fd);
  {owner out;
    CHECK(!out.owns_descriptor()&&!out.temporary_created()&&!out.published()&&out.temporary_cleaned());
    CHECK(!out.temporary_path());observed(out,0,operation::none);metrics(out,0,0,0);
    CHECK(out.bind_buffer({scratch,sizeof scratch})==EBADF);observed(out,EBADF,operation::state);
    CHECK(out.byte('x')==EBADF&&out.raw({payload,sizeof payload})==EBADF&&out.flush()==EBADF&&out.finish()==EBADF);
    CHECK(out.publish_no_replace()==EBUSY);observed(out,EBUSY,operation::state);
    CHECK(!out.adopt(fd)&&out.owns_descriptor());observed(out,0,operation::none);
    CHECK(out.byte('x')==EBADF&&out.raw({payload,sizeof payload})==EBADF&&out.flush()==EBADF&&out.finish()==EBADF);
    observed(out,EBADF,operation::state);CHECK(!io.writes&&!io.output_closes);
    CHECK(out.adopt(fd)==EALREADY&&out.owns_descriptor()&&!io.output_closes);
    CHECK(out.adopt(other)==EALREADY&&closed(other)&&out.owns_descriptor());
    CHECK(!out.bind_buffer({scratch,sizeof scratch}));CHECK(out.bind_buffer({nullptr,0})==EALREADY);observed(out,EALREADY,operation::bind);
    CHECK(!out.raw({payload,sizeof payload}));CHECK(out.publish_no_replace()==EBUSY);observed(out,EBUSY,operation::state);
    io.observed=&out;CHECK(!out.finish()&&!out.owns_descriptor());metrics(out,6,6,1);CHECK(io.detached);
    CHECK(out.bind_buffer({})==EALREADY&&out.byte(0)==EALREADY&&out.raw({})==EALREADY&&out.flush()==EALREADY&&out.finish()==EALREADY);
    observed(out,EALREADY,operation::state);CHECK(io.writes==1&&io.output_closes==1);
  }CHECK(io.output_closes==1);disarm();CHECK(contents(p.destination,payload,sizeof payload));
}
void exclusive_and_one_attempt(){++groups;paths p;REQUIRE(p.valid);uint8_t scratch[8]{};arm();io.open_path=p.destination;
  {owner out;CHECK(!out.open_exclusive(p.destination,0640));CHECK(io.opens==1&&io.open_flags==unsigned(O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC)&&io.open_mode==0640);
    CHECK(__real_fcntl(io.output,F_GETFD)&FD_CLOEXEC);CHECK(!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload})&&!out.finish());}
  CHECK(io.output_closes==1);disarm();CHECK(contents(p.destination,payload,sizeof payload));
  arm();io.open_path=p.destination;{owner out;CHECK(out.open_exclusive(p.destination)==EEXIST);observed(out,EEXIST,operation::open);
    CHECK(out.open_exclusive(p.other)==EEXIST&&out.finish()==EEXIST&&out.cancel()==EEXIST);CHECK(!out.owns_descriptor());}
  CHECK(io.opens==1&&!io.output_closes);disarm();CHECK(!exists(p.other));
  for(unsigned variant=0;variant<3;++variant){owner out;int error=variant==2?EBADF:EINVAL;
    CHECK((variant==2?out.adopt(-1):out.open_exclusive(variant?"":nullptr))==error);observed(out,error,operation::state);
    CHECK(out.open_exclusive(p.other)==error&&out.cancel()==error);}
  CHECK(!exists(p.other));
}
void cancellation_never_flushes(){++groups;paths p;REQUIRE(p.valid);uint8_t scratch[8]{};
  arm();{owner out;CHECK(!out.cancel()&&!out.cancel());CHECK(out.open_exclusive(p.destination)==EALREADY&&out.adopt(-1)==EALREADY);
    CHECK(out.byte(0)==EALREADY&&out.raw({})==EALREADY&&out.flush()==EALREADY&&out.finish()==EALREADY);observed(out,EALREADY,operation::state);}
  CHECK(!io.writes&&!io.output_closes);disarm();
  {descriptor file(p.destination);const int fd=file.release();arm(-1,fd);
    {owner out;io.observed=&out;CHECK(!out.adopt(fd)&&!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload}));
      CHECK(!out.cancel()&&!out.owns_descriptor()&&!out.cancel());metrics(out,6,0,0);
      CHECK(out.byte('z')==EALREADY&&out.finish()==EALREADY&&out.publish_no_replace()==EBUSY);CHECK(io.detached);}
    CHECK(io.output_closes==1&&!io.writes&&closed(fd));disarm();CHECK(contents(p.destination,nullptr,0));}
  {descriptor file(p.other);const int fd=file.release();arm(-1,fd);
    {owner out;CHECK(!out.adopt(fd)&&!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload}));}
    CHECK(io.output_closes==1&&!io.writes&&closed(fd));disarm();CHECK(contents(p.other,nullptr,0));}
}
void invalid_binding_and_payload(){++groups;
  for(unsigned variant=0;variant<3;++variant){paths p;REQUIRE(p.valid);descriptor file(p.destination);const int fd=file.release();uint8_t scratch[8]{};arm(-1,fd);
    {owner out;CHECK(!out.adopt(fd));
      const ogi::span<uint8_t> buffer=variant==0?ogi::span<uint8_t>{nullptr,1}:variant==1?ogi::span<uint8_t>{scratch,0}:ogi::span<uint8_t>{scratch,sizeof scratch};
      const int error=EINVAL;operation op=variant==2?operation::write:operation::bind;
      if(variant==2){CHECK(!out.bind_buffer(buffer));CHECK(out.raw({nullptr,1})==error);}else CHECK(out.bind_buffer(buffer)==error);
      observed(out,error,op);CHECK(out.owns_descriptor());CHECK(out.byte('x')==error&&out.flush()==error);observed(out,error,op);
      CHECK(out.publish_no_replace()==EBUSY);observed(out,EBUSY,operation::state);
      io.output_close_error=EIO;CHECK(out.cancel()==error&&!out.owns_descriptor());observed(out,error,op);
      CHECK(out.cancel()==error&&out.finish()==error);metrics(out,0,0,0);CHECK(io.output_closes==1&&!io.writes);
    }disarm();CHECK(closed(fd)&&contents(p.destination,nullptr,0));
  }
}
void write_progress_and_failure_retirement(){++groups;
  for(unsigned variant=0;variant<3;++variant){paths p;REQUIRE(p.valid);uint8_t scratch[10]{0xa5,0,0,0,0,0,0,0,0,0x5a};arm(-1,-1,p.temporary);
    {owner out;CHECK(!out.create_temporary(p.destination,p.temporary)&&!out.bind_buffer({scratch+1,8})&&!out.raw({payload,sizeof payload}));io.observed=&out;
      if(!variant){io.write_eintr_at=1;io.write_short_at=2;io.write_limit=2;
        CHECK(!out.finish());observed(out,0,operation::none);metrics(out,6,6,3);CHECK(io.writes==3&&!out.owns_descriptor()&&!out.published()&&!out.temporary_cleaned());
        CHECK(!out.publish_no_replace()&&out.published()&&out.temporary_cleaned());
      }else {io.write_short_at=1;io.write_limit=2;io.write_error_at=2;io.write_error=variant==1?EAGAIN:ENOSPC;io.output_close_error=EINTR;
        CHECK(out.finish()==io.write_error);observed(out,io.write_error,operation::write);metrics(out,6,2,2);
        CHECK(!out.owns_descriptor()&&out.temporary_cleaned()&&!out.published());
        CHECK(out.byte(0)==io.write_error&&out.raw({payload,1})==io.write_error&&out.flush()==io.write_error&&out.finish()==io.write_error&&out.cancel()==io.write_error);
        observed(out,io.write_error,operation::write);CHECK(io.writes==2&&!exists(p.destination)&&!exists(p.temporary));}
      CHECK(io.output_closes==1&&io.detached&&scratch[0]==0xa5&&scratch[9]==0x5a);
    }CHECK(io.output_closes==1);disarm();if(!variant)CHECK(contents(p.destination,payload,sizeof payload));
  }
}
void close_once_reused_number(){++groups;
  for(unsigned variant=0;variant<4;++variant){paths p;REQUIRE(p.valid);descriptor output(p.destination),other(p.other);
    CHECK(raw_write(other.fd,foreign,sizeof foreign));const int fd=output.release();uint8_t scratch[8]{};arm(-1,fd);
    io.output_close_error=variant&1?EINTR:EIO;io.reuse_source=other.fd;
    {owner out;io.observed=&out;CHECK(!out.adopt(fd)&&!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload}));
      CHECK((variant<2?out.finish():out.cancel())==io.output_close_error);observed(out,io.output_close_error,operation::close);
      CHECK(!out.owns_descriptor()&&io.detached&&io.reuse_result==fd&&io.output_closes==1);
      CHECK(out.cancel()==io.output_close_error&&out.finish()==io.output_close_error&&out.byte(0)==io.output_close_error);
      metrics(out,6,variant<2?6:0,variant<2?1:0);}
    CHECK(io.output_closes==1&&__real_fcntl(fd,F_GETFD)>=0);disarm();CHECK(!__real_close(fd));
    CHECK(contents(p.other,foreign,sizeof foreign));CHECK(contents(p.destination,variant<2?payload:nullptr,variant<2?sizeof payload:0));
  }
}
void scratch_retirement_and_delayed_publication(){++groups;
  for(unsigned variant=0;variant<2;++variant){paths p;REQUIRE(p.valid);scratch_page page;REQUIRE(page.data!=MAP_FAILED);arm(-1,-1,p.temporary);
    {owner out;CHECK(!out.create_temporary(p.destination,p.temporary));const int flags=__real_fcntl(io.output,F_GETFD);CHECK(io.output>=0&&flags>=0&&(flags&FD_CLOEXEC));CHECK(out.temporary_path()==p.temporary&&out.temporary_created()&&!out.temporary_cleaned()&&!out.published());
      CHECK(!out.bind_buffer(page.bytes())&&!out.raw({payload,sizeof payload}));CHECK(!(variant?out.cancel():out.finish()));
      CHECK(!out.owns_descriptor());CHECK(!mprotect(page.data,page.size,PROT_NONE));
      if(!variant){CHECK(!exists(p.destination)&&contents(p.temporary,payload,sizeof payload));
        CHECK(out.bind_buffer({})==EALREADY&&out.flush()==EALREADY&&out.finish()==EALREADY);CHECK(!out.publish_no_replace());
        CHECK(out.published()&&out.temporary_cleaned());metrics(out,6,6,1);
      }else {CHECK(out.publish_no_replace()==EBUSY&&!out.published()&&out.temporary_cleaned());CHECK(!out.cancel());metrics(out,6,0,0);}
    }CHECK(io.output_closes==1);disarm();CHECK(!mprotect(page.data,page.size,PROT_READ|PROT_WRITE));
    if(!variant)CHECK(contents(p.destination,payload,sizeof payload));else CHECK(!exists(p.destination)&&!exists(p.temporary));
  }
}
void temporary_creation_faults(){++groups;
  for(unsigned variant=0;variant<4;++variant){paths p;REQUIRE(p.valid);uint8_t scratch[8]{};arm(-1,-1,p.temporary);
    if(variant==0)io.inspect_interrupts=1;else if(variant==1)io.inspect_error=EIO;else if(variant==2)io.protect_error=EACCES;
    {owner out;const int result=out.create_temporary(p.destination,variant==3?nullptr:p.temporary);
      if(!variant){CHECK(!result&&io.inspects==2);observed(out,0,operation::none);CHECK(!out.bind_buffer({scratch,sizeof scratch})&&!out.finish()&&!out.cancel());CHECK(out.temporary_cleaned());}
      else {const int expected=variant==1?EIO:variant==2?EACCES:EINVAL;const operation op=variant==1?operation::inspect:variant==2?operation::protect:operation::state;
        CHECK(result==expected);observed(out,expected,op);CHECK(out.temporary_created()==(variant!=3));
        CHECK(out.cancel()==expected);observed(out,expected,op);CHECK(!out.owns_descriptor()&&!out.published());
        if(variant==1)CHECK(!out.temporary_cleaned()&&exists(p.temporary));else CHECK(out.temporary_cleaned());
      }
    }CHECK(io.output_closes==(variant==3?0u:1u)&&!io.writes&&!io.links);disarm();CHECK(!exists(p.destination));
  }
}
void publication_failure_retry_and_commit(){++groups;
  for(unsigned variant=0;variant<3;++variant){paths p;REQUIRE(p.valid);uint8_t scratch[8]{};arm(-1,-1,p.temporary);
    {owner out;CHECK(!out.create_temporary(p.destination,p.temporary)&&!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload})&&!out.finish());
      if(variant==0){io.link_error=EXDEV;CHECK(out.publish_no_replace()==EXDEV);observed(out,EXDEV,operation::publish);
        CHECK(!out.published()&&!out.temporary_cleaned()&&contents(p.temporary,payload,sizeof payload));io.link_error=0;CHECK(!out.publish_no_replace());}
      else {io.unlink_error=EACCES;io.unlink_failures=1;CHECK(!out.publish_no_replace());observed(out,0,operation::none);
        CHECK(out.published()&&!out.temporary_cleaned()&&contents(p.destination,payload,sizeof payload)&&contents(p.temporary,payload,sizeof payload));
        CHECK(out.publish_no_replace()==EALREADY);observed(out,EALREADY,operation::state);
        if(variant==1){CHECK(!out.cancel());CHECK(out.published()&&out.temporary_cleaned());}}
      CHECK(out.publish_no_replace()==EALREADY&&out.published());
    }CHECK(io.output_closes==1&&!exists(p.temporary));disarm();CHECK(contents(p.destination,payload,sizeof payload));
  }
}
void existing_destination_and_identity(){++groups;
  for(unsigned variant=0;variant<5;++variant){paths p;REQUIRE(p.valid);uint8_t scratch[8]{};
    if(variant==0)CHECK(make_file(p.destination,foreign,sizeof foreign));
    if(variant==1)CHECK(!mkdir(p.destination,0700));
    if(variant==2)CHECK(make_file(p.other,foreign,sizeof foreign)&&!symlink(p.other,p.destination));
    struct stat before{},after{};if(variant<3)CHECK(!__real_lstat(p.destination,&before));arm(-1,-1,p.temporary);
    {owner out;CHECK(!out.create_temporary(p.destination,p.temporary)&&!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload})&&!out.finish());
      if(variant<3){CHECK(out.publish_no_replace()==EEXIST);observed(out,EEXIST,operation::publish);CHECK(!out.published()&&!out.temporary_cleaned());
        CHECK(!out.cancel()&&out.temporary_cleaned());}
      else {CHECK(!rename(p.temporary,p.held));if(variant==3)CHECK(make_file(p.temporary,foreign,sizeof foreign));
        else CHECK(make_file(p.other,foreign,sizeof foreign)&&!symlink(p.other,p.temporary));
        CHECK(!__real_lstat(p.temporary,&before));CHECK(variant==3?S_ISREG(before.st_mode):S_ISLNK(before.st_mode));
        CHECK(out.publish_no_replace()==EBUSY);observed(out,EBUSY,operation::state);CHECK(!out.published());CHECK(!out.cancel());
        CHECK(contents(p.held,payload,sizeof payload));if(variant==3)CHECK(contents(p.temporary,foreign,sizeof foreign));else CHECK(contents(p.other,foreign,sizeof foreign));}
    }disarm();if(variant<3){CHECK(!__real_lstat(p.destination,&after));CHECK(before.st_dev==after.st_dev&&before.st_ino==after.st_ino);
      if(variant==0)CHECK(contents(p.destination,foreign,sizeof foreign));if(variant==2)CHECK(S_ISLNK(after.st_mode)&&contents(p.other,foreign,sizeof foreign));}
    else {CHECK(!exists(p.destination)&&!__real_lstat(p.temporary,&after));
      CHECK(before.st_dev==after.st_dev&&before.st_ino==after.st_ino);CHECK(variant==3?S_ISREG(after.st_mode):S_ISLNK(after.st_mode));}
  }
}
void cleanup_zero_does_not_claim_removal(){++groups;
  for(unsigned variant=0;variant<2;++variant){paths p;REQUIRE(p.valid);uint8_t scratch[8]{};arm(-1,-1,p.temporary);
    {owner out;CHECK(!out.create_temporary(p.destination,p.temporary)&&!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload}));
      if(variant==0){io.unlink_error=EACCES;io.unlink_failures=1;}else io.path_error=EACCES;
      CHECK(!out.cancel());observed(out,0,operation::none);CHECK(!out.owns_descriptor()&&!out.published()&&!out.temporary_cleaned());
      CHECK(exists(p.temporary)&&!exists(p.destination)&&!io.writes&&io.output_closes==1);
      io.path_error=0;CHECK(!out.cancel()&&out.temporary_cleaned());CHECK(!exists(p.temporary)&&io.output_closes==1&&!io.writes);
    }disarm();
  }
}
void exact_copy_success(){++groups;
  for(unsigned variant=0;variant<5;++variant){paths p;REQUIRE(p.valid);descriptor input(p.input,variant!=3),output(p.destination);
    const int in=input.release(),outfd=output.release();uint8_t scratch[5]{0xa5,0,0,0,0x5a};arm(in,outfd);
    const uint64_t expected=variant==3?0:sizeof payload;const unsigned final_mode=variant==4?0:0751;
    if(variant==1)io.read_limit=2;
    if(variant==2){io.read_eintr_at=1;io.write_eintr_at=1;io.write_short_at=2;io.write_limit=1;}
    {owner out;io.observed=&out;CHECK(!out.copy_adopted(outfd,in,expected,{scratch+1,3},final_mode));observed(out,0,operation::none);
      CHECK(!out.owns_descriptor()&&!out.temporary_created()&&!out.published()&&out.temporary_cleaned());
      metrics(out,expected,expected,variant==1?3:variant==2?4:variant==3?0:2);
      CHECK(io.reads==(variant==1?4u:variant==2?4u:variant==3?1u:3u));CHECK(io.read_sizes[io.reads-1]==1);
      CHECK(io.input_closes==1&&io.output_closes==1&&io.detached&&io.modes==(final_mode?1u:0u));
      CHECK(scratch[0]==0xa5&&scratch[4]==0x5a);
      if(variant==0)spine("RWRWRMIO");if(variant==1)spine("RWRWRWRMIO");
      if(variant==2)spine("RRWWWRWRMIO");if(variant==3)spine("RMIO");if(variant==4)spine("RWRWRIO");
      CHECK(out.finish()==EALREADY&&out.byte(0)==EALREADY);observed(out,EALREADY,operation::state);
    }CHECK(io.input_closes==1&&io.output_closes==1);disarm();CHECK(closed(in)&&closed(outfd));
    CHECK(contents(p.destination,expected?payload:nullptr,size_t(expected)));struct stat state{};CHECK(!__real_lstat(p.destination,&state));
    CHECK((state.st_mode&0777)==(final_mode?0751:0600));
  }
}
void exact_copy_size_errors(){++groups;
  for(unsigned variant=0;variant<3;++variant){paths p;REQUIRE(p.valid);descriptor input(p.input,true),output(p.destination);
    const int in=input.release(),outfd=output.release();uint8_t scratch[4]{};arm(in,outfd);io.input_close_error=EINTR;io.output_close_error=ENOSPC;
    const uint64_t expected=variant==0?7:variant==1?5:0;const uint64_t accepted=variant==0?6:expected;
    {owner out;io.observed=&out;CHECK(out.copy_adopted(outfd,in,expected,{scratch,sizeof scratch},0700)==EIO);observed(out,EIO,operation::read);
      metrics(out,accepted,accepted,variant==2?0:2);CHECK(!out.owns_descriptor()&&!io.modes&&io.input_closes==1&&io.output_closes==1&&io.detached);
      CHECK(io.reads==(variant==2?1u:3u));CHECK(io.read_sizes[io.reads-1]==1);CHECK(out.cancel()==EIO&&out.finish()==EIO);
      observed(out,EIO,operation::read);CHECK(io.input_closes==1&&io.output_closes==1);
    }disarm();CHECK(closed(in)&&closed(outfd));CHECK(contents(p.destination,accepted?payload:nullptr,size_t(accepted)));
  }
}
void exact_copy_io_and_priority(){++groups;
  for(unsigned variant=0;variant<8;++variant){paths p;REQUIRE(p.valid);descriptor input(p.input,true),output(p.destination);
    const int in=input.release(),outfd=output.release();uint8_t scratch[4]{};arm(in,outfd);
    io.input_close_error=EINTR;io.output_close_error=ENOSPC;
    int expected=EIO;operation op=operation::read;uint64_t accepted{},written{},calls{};
    if(variant==0){io.read_error_at=1;io.read_error=EACCES;expected=EACCES;}
    if(variant==1){io.read_error_at=2;io.read_error=0;accepted=written=4;calls=1;}
    if(variant==2){io.write_short_at=1;io.write_limit=2;io.write_error_at=2;expected=EAGAIN;op=operation::write;accepted=4;written=2;calls=2;}
    if(variant==3){io.write_zero_at=1;op=operation::write;accepted=4;calls=1;}
    if(variant==4){io.write_error_at=1;io.write_error=0;op=operation::write;accepted=4;calls=1;}
    if(variant>=5){accepted=written=6;calls=2;
      if(variant==5){io.protect_error=EPERM;expected=EPERM;op=operation::mode;}
      if(variant==6){expected=EINTR;op=operation::input_close;}
      if(variant==7){io.input_close_error=0;expected=ENOSPC;op=operation::close;}}
    {owner out;io.observed=&out;CHECK(out.copy_adopted(outfd,in,sizeof payload,{scratch,sizeof scratch},0710)==expected);
      observed(out,expected,op);metrics(out,accepted,written,calls);CHECK(!out.owns_descriptor()&&io.input_closes==1&&io.output_closes==1&&io.detached);
      CHECK(io.modes==(variant>=5?1u:0u));if(variant==0)spine("RIO");if(variant==1)spine("RWRIO");
      if(variant==2)spine("RWWIO");if(variant==3||variant==4)spine("RWIO");if(variant>=5)spine("RWRWRMIO");
      CHECK(out.cancel()==expected&&out.finish()==expected&&out.flush()==expected&&out.byte('z')==expected);observed(out,expected,op);
      CHECK(io.reads==(variant==0?1u:variant==1?2u:variant<5?1u:3u));
    }CHECK(io.input_closes==1&&io.output_closes==1);disarm();CHECK(closed(in)&&closed(outfd));
    CHECK(contents(p.destination,written?payload:nullptr,size_t(written)));
  }
}
void adopted_copy_preflight(){++groups;
  for(unsigned variant=0;variant<7;++variant){paths p;REQUIRE(p.valid);descriptor input(p.input,true),output(p.destination);uint8_t scratch[4]{};
    int in=input.fd,outfd=output.fd;int expected=EINVAL;operation op=operation::bind;
    ogi::span<uint8_t> buffer{scratch,sizeof scratch};
    if(variant==0){outfd=in;expected=EINVAL;op=operation::state;}
    else {if(variant==1){in=-1;expected=EBADF;op=operation::state;}if(variant==2){outfd=-1;expected=EBADF;op=operation::state;}
      if(variant==3)buffer={nullptr,4};if(variant==4)buffer={scratch,0};if(variant==5){buffer={scratch,size_t(SSIZE_MAX)+size_t{1}};expected=EOVERFLOW;}
      if(variant==6){in=-1;outfd=-1;expected=EBADF;op=operation::state;}}
    if(variant!=0){if(in>=0)(void)input.release();if(outfd>=0)(void)output.release();}arm(in,outfd);io.input_close_error=EINTR;io.output_close_error=EIO;
    {owner out;CHECK(out.copy_adopted(outfd,in,UINT64_MAX,buffer,0777)==expected);observed(out,expected,op);metrics(out,0,0,0);
      CHECK(!out.owns_descriptor()&&!io.reads&&!io.writes&&!io.modes&&!io.creates);
      CHECK(out.open_exclusive(p.other)==expected&&out.cancel()==expected);observed(out,expected,op);
      if(variant==0){CHECK(!io.input_closes&&!io.output_closes&&__real_fcntl(in,F_GETFD)>=0);}
      else {CHECK(io.input_closes==(in>=0?1u:0u)&&io.output_closes==(outfd>=0?1u:0u));
        if(in>=0)CHECK(closed(in));if(outfd>=0)CHECK(closed(outfd));
        if(in>=0&&outfd>=0)spine("IO");else if(in>=0)spine("I");else if(outfd>=0)spine("O");else spine("");}
    }disarm();CHECK(contents(p.destination,nullptr,0));
  }
}
void temporary_copy_preflight_and_creation(){++groups;
  for(unsigned variant=0;variant<8;++variant){paths p;REQUIRE(p.valid);descriptor input(p.input,true);uint8_t scratch[4]{};
    const int in=variant==0?-1:input.release();ogi::span<uint8_t> buffer{scratch,sizeof scratch};
    int expected=variant==0?EBADF:variant==3?EOVERFLOW:variant==4?ENOENT:variant==5?EIO:variant==6?EACCES:EINVAL;
    operation op=variant==0?operation::state:variant<=3?operation::bind:variant==4?operation::create:variant==5?operation::inspect:variant==6?operation::protect:operation::state;
    if(variant==1)buffer={nullptr,4};if(variant==2)buffer={scratch,0};if(variant==3)buffer={scratch,size_t(SSIZE_MAX)+size_t{1}};
    char missing[160]{};snprintf(missing,sizeof missing,"%s/missing/file.tmp.XXXXXX",p.directory);
    char* temporary=variant==4?missing:p.temporary;arm(in,-1,temporary);io.input_close_error=EINTR;io.output_close_error=ENOSPC;
    if(variant==5)io.inspect_error=EIO;if(variant==6)io.protect_error=EACCES;
    {owner out;io.observed=&out;CHECK(out.copy_temporary(variant==7?nullptr:p.destination,temporary,in,UINT64_MAX,buffer,0777)==expected);
      observed(out,expected,op);metrics(out,0,0,0);CHECK(!out.owns_descriptor()&&!io.reads&&!io.writes&&!io.modes&&!io.links);
      CHECK(io.input_closes==(in>=0?1u:0u));CHECK(io.output_closes==((variant==5||variant==6)?1u:0u));
      CHECK(io.creates==((variant>=4&&variant<=6)?1u:0u));
      if(variant==5||variant==6)spine("IO");else if(in>=0)spine("I");else spine("");
      CHECK(out.temporary_created()==(variant==5||variant==6));
      if(variant==5)CHECK(!out.temporary_cleaned()&&exists(p.temporary));else CHECK(out.temporary_cleaned());
      CHECK(out.cancel()==expected);observed(out,expected,op);
    }disarm();if(in>=0)CHECK(closed(in));CHECK(!exists(p.destination));
  }
}
void temporary_copy_seal_then_publish(){++groups;
  for(unsigned variant=0;variant<4;++variant){paths p;REQUIRE(p.valid);descriptor input(p.input,true);const int in=input.release();scratch_page page;REQUIRE(page.data!=MAP_FAILED);
    arm(in,-1,p.temporary);if(variant==2){io.write_short_at=1;io.write_limit=2;io.write_error_at=2;io.write_error=ENOSPC;}
    {owner out;io.observed=&out;CHECK(out.copy_temporary(p.destination,p.temporary,in,sizeof payload,page.bytes(),variant==3?0:0750)==(variant==2?ENOSPC:0));
      CHECK(!out.owns_descriptor()&&io.input_closes==1&&io.output_closes==1&&io.detached&&out.temporary_created());
      CHECK(!mprotect(page.data,page.size,PROT_NONE));
      if(variant==2){observed(out,ENOSPC,operation::write);metrics(out,6,2,2);CHECK(out.temporary_cleaned()&&!out.published()&&!exists(p.temporary)&&!exists(p.destination));
        CHECK(out.cancel()==ENOSPC);}
      else {observed(out,0,operation::none);metrics(out,6,6,1);CHECK(!out.temporary_cleaned()&&!out.published()&&!exists(p.destination)&&contents(p.temporary,payload,sizeof payload));
        CHECK(io.modes==(variant==3?0u:1u));
        if(variant==1){CHECK(make_file(p.destination,foreign,sizeof foreign));CHECK(out.publish_no_replace()==EEXIST);observed(out,EEXIST,operation::publish);
          CHECK(!out.published()&&!out.temporary_cleaned()&&contents(p.destination,foreign,sizeof foreign));
          CHECK(!__real_unlink(p.destination));}
        CHECK(!out.publish_no_replace());observed(out,0,operation::none);CHECK(out.published()&&out.temporary_cleaned());
        CHECK(out.finish()==EALREADY&&out.publish_no_replace()==EALREADY);observed(out,EALREADY,operation::state);}
    }CHECK(io.input_closes==1&&io.output_closes==1);disarm();CHECK(!mprotect(page.data,page.size,PROT_READ|PROT_WRITE));
    CHECK(closed(in));if(variant!=2)CHECK(contents(p.destination,payload,sizeof payload));
  }
}
void rejected_copy_preserves_existing_owner(){++groups;
  for(unsigned variant=0;variant<6;++variant){paths p;REQUIRE(p.valid);descriptor current(p.destination),input(p.input,true),other(p.other);
    const int owned=current.release();int in=input.fd,outfd=other.fd;uint8_t scratch[8]{};
    if(variant==1)outfd=owned;if(variant==2)in=owned;if(variant==3)outfd=in;
    if(in==input.fd)(void)input.release();if(variant!=5&&outfd==other.fd)(void)other.release();
    arm(in==owned?-1:in,owned);io.incoming_output=variant==5?-1:outfd;
    {owner out;CHECK(!out.adopt(owned));
      const int expected=variant==4?EINVAL:EALREADY;const operation op=variant==4?operation::bind:operation::state;
      if(variant==4)CHECK(out.bind_buffer({nullptr,1})==EINVAL);
      if(variant==5)CHECK(out.copy_temporary(p.other,p.temporary,in,sizeof payload,{scratch,sizeof scratch})==expected);
      else CHECK(out.copy_adopted(outfd,in,sizeof payload,{scratch,sizeof scratch})==expected);
      observed(out,expected,op);CHECK(out.owns_descriptor()&&__real_fcntl(owned,F_GETFD)>=0&&!io.output_closes&&!io.reads&&!io.writes&&!io.modes&&!io.creates);
      if(in!=owned)CHECK(closed(in));if(variant!=5&&outfd!=owned)CHECK(closed(outfd));
      CHECK(io.input_closes==(in!=owned?1u:0u));
      CHECK(io.other_closes==((variant!=5&&outfd!=owned&&outfd!=in)?1u:0u));
      if(in!=owned&&variant!=5&&outfd!=owned&&outfd!=in)spine("IJ");
      else if(in!=owned)spine("I");else spine("J");
      if(variant==4){CHECK(out.cancel()==EINVAL);observed(out,EINVAL,operation::bind);}
      else {CHECK(!out.bind_buffer({scratch,sizeof scratch})&&!out.raw({payload,sizeof payload})&&!out.finish());metrics(out,6,6,1);}
      CHECK(!out.owns_descriptor());
    }CHECK(io.output_closes==1);disarm();CHECK(closed(owned));CHECK(contents(p.destination,variant==4?nullptr:payload,variant==4?0:sizeof payload));
  }
}
void lower_cancel_public_contract(){++groups;
  for(unsigned variant=0;variant<3;++variant){paths p;REQUIRE(p.valid);descriptor file(p.destination);const int fd=file.release();uint8_t scratch[8]{};arm(-1,fd);
    {ogi::io::owned_buffered_fd_sink out;CHECK(!out.adopt(fd)&&!out.bind_buffer({scratch,sizeof scratch}));
      int expected{};if(variant==2){io.write_error_at=1;io.write_error=EAGAIN;CHECK(!out.raw({payload,sizeof payload}));CHECK(out.flush()==EAGAIN);expected=EAGAIN;}
      else {CHECK(!out.raw({payload,sizeof payload}));if(variant==1){io.output_close_error=EINTR;expected=EINTR;}}
      CHECK(out.cancel()==expected&&!out.owns_descriptor());CHECK(out.cancel()==expected);CHECK(io.output_closes==1&&io.writes==(variant==2?1u:0u));
      CHECK(out.metrics().accepted_bytes==6&&!out.metrics().bytes_written&&out.metrics().write_calls==(variant==2?1u:0u));
      CHECK(out.error_number()==expected);if(expected)CHECK(out.error_operation()==(variant==2?ogi::io::owned_buffered_fd_operation::write:ogi::io::owned_buffered_fd_operation::close));
    }CHECK(io.output_closes==1);disarm();CHECK(closed(fd)&&contents(p.destination,nullptr,0));
  }
}
}

int main(){
  state_observations_preserve_stream();exclusive_and_one_attempt();cancellation_never_flushes();invalid_binding_and_payload();
  write_progress_and_failure_retirement();close_once_reused_number();scratch_retirement_and_delayed_publication();temporary_creation_faults();
  publication_failure_retry_and_commit();existing_destination_and_identity();cleanup_zero_does_not_claim_removal();
  exact_copy_success();exact_copy_size_errors();exact_copy_io_and_priority();adopted_copy_preflight();temporary_copy_preflight_and_creation();
  temporary_copy_seal_then_publish();rejected_copy_preserves_existing_owner();lower_cancel_public_contract();
  printf("prepared_output public state bytes=%zu; groups=%d; failures=%d\n",sizeof(owner),groups,failures);
  return failures?1:0;
}
