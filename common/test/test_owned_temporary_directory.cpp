// Independent public lifecycle original. Only this target wraps POSIX calls.
#include <ogi/io/owned_temporary_directory.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace {
using directory=ogi::io::owned_temporary_directory;
using operation=ogi::io::owned_temporary_directory_operation;
enum call {make_call,open_call,fstat_call,close_call,lstat_call,rmdir_call,call_count};
struct trace {
  bool active{},fail[call_count]{},non_directory{},reuse_close{};
  int failure_errno[call_count]{},calls[call_count]{},events[32]{},event_count{},opened_fd{-1},guard_fd{-1};
};
trace record;
const char* phase="setup";
char root[256]="/tmp/ogi-independent-directory.XXXXXX";
unsigned groups{};
#define CHECK(x) do {if(!(x)){fprintf(stderr,"owned_directory:%d %s phase=%s errno=%d\n",__LINE__,#x,phase,errno);abort();}}while(false)
bool event(call c){
  if(!record.active)return false;
  CHECK(record.event_count<32);record.events[record.event_count++]=int(c);++record.calls[c];
  if(!record.fail[c])return false;record.fail[c]=false;errno=record.failure_errno[c];return true;
}
void reset(){record={};record.opened_fd=record.guard_fd=-1;}
void path(char (&out)[512],const char* name){CHECK(snprintf(out,sizeof out,"%s/%s.XXXXXX",root,name)>0);}
void child(char (&out)[640],const char* parent){CHECK(snprintf(out,sizeof out,"%s/foreign",parent)>0);}
bool exists(const char* p){struct stat s{};return lstat(p,&s)==0;}
void flags(directory const& d,bool created,bool identified,bool cleaned,bool retained){CHECK(d.directory_created()==created&&d.directory_identified()==identified&&d.directory_cleaned()==cleaned&&d.directory_retained()==retained);}
void none(directory const& d){CHECK(d.error_operation()==operation::none);}
}
extern "C" char* __real_mkdtemp(char*) noexcept;
extern "C" int __real_open(const char*,int,...) noexcept;
extern "C" int __real_fstat(int,struct stat*) noexcept;
extern "C" int __real_lstat(const char*,struct stat*) noexcept;
extern "C" int __real_close(int) noexcept;
extern "C" int __real_rmdir(const char*) noexcept;
extern "C" char* __wrap_mkdtemp(char* p) noexcept {if(event(make_call))return nullptr;return __real_mkdtemp(p);}
extern "C" int __wrap_open(const char* p,int flags,...) noexcept {
  mode_t mode{};if(flags&O_CREAT){va_list args;va_start(args,flags);mode=mode_t(va_arg(args,int));va_end(args);}
  if(event(open_call))return -1;const int fd=__real_open(p,flags,mode);if(record.active)record.opened_fd=fd;return fd;
}
extern "C" int __wrap_fstat(int fd,struct stat* out) noexcept {
  if(event(fstat_call))return -1;const int result=__real_fstat(fd,out);if(!result&&record.active&&record.non_directory)out->st_mode=(out->st_mode&~S_IFMT)|S_IFREG;return result;
}
extern "C" int __wrap_lstat(const char* p,struct stat* out) noexcept {if(event(lstat_call))return -1;return __real_lstat(p,out);}
extern "C" int __wrap_rmdir(const char* p) noexcept {if(event(rmdir_call))return -1;return __real_rmdir(p);}
extern "C" int __wrap_close(int fd) noexcept {
  if(!event(close_call))return __real_close(fd);
  const int error=errno;CHECK(__real_close(fd)==0);
  if(record.reuse_close){record.guard_fd=__real_open("/dev/null",O_RDONLY|O_CLOEXEC);CHECK(record.guard_fd==fd);}
  errno=error;return -1;
}

namespace {
void default_and_once(){
  phase="G1_default_one_attempt_and_exact_success";++groups;char p[512]{};path(p,"success");reset();
  {
    directory d;flags(d,false,false,true,false);none(d);CHECK(d.descriptor()==-1);
    record.active=true;CHECK(d.finish()==0&&!record.event_count);none(d);CHECK(d.create(p)==0);record.active=false;
    flags(d,true,true,false,false);none(d);const int fd=d.descriptor();CHECK(fd>=0&&(fcntl(fd,F_GETFD)&FD_CLOEXEC));struct stat by_fd{},by_path{};CHECK(fstat(fd,&by_fd)==0&&lstat(p,&by_path)==0&&S_ISDIR(by_fd.st_mode)&&(by_fd.st_mode&0777)==0700&&by_fd.st_dev==by_path.st_dev&&by_fd.st_ino==by_path.st_ino);
    CHECK(record.event_count==3&&record.events[0]==make_call&&record.events[1]==open_call&&record.events[2]==fstat_call);
    const int before=record.event_count;record.active=true;CHECK(d.create(p)==EALREADY&&d.error_operation()==operation::state&&record.event_count==before&&d.descriptor()==fd);CHECK(d.finish()==0);record.active=false;
    flags(d,true,true,true,false);none(d);CHECK(d.descriptor()==-1&&!exists(p));CHECK(record.calls[close_call]==1&&record.calls[lstat_call]==1&&record.calls[rmdir_call]==1);
    const int after=record.event_count;record.active=true;CHECK(d.finish()==0&&record.event_count==after);none(d);
  }
  record.active=false;CHECK(record.calls[close_call]==1&&!exists(p));
  for(unsigned invalid=0;invalid<2;++invalid){directory d;char empty[]="";reset();record.active=true;CHECK(d.create(invalid?empty:nullptr)==EINVAL&&d.error_operation()==operation::state&&!record.event_count);CHECK(d.create(p)==EALREADY&&!record.event_count);flags(d,false,false,true,false);CHECK(d.finish()==0&&!record.event_count);record.active=false;}
  char bad[512]{};CHECK(snprintf(bad,sizeof bad,"%s/not-a-template",root)>0);directory d;CHECK(d.create(bad)==EINVAL&&d.error_operation()==operation::create);flags(d,false,false,true,false);CHECK(d.finish()==0);none(d);
}

void nonempty_retry_and_destructor(){
  phase="G2_nonempty_retry_and_destructor_cleanup";++groups;char p[512]{};path(p,"nonempty");char c[640]{};
  {
    directory d;CHECK(d.create(p)==0);child(c,p);const int fd=open(c,O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600);CHECK(fd>=0&&write(fd,"foreign",7)==7&&close(fd)==0);
    reset();record.active=true;const int result=d.finish();record.active=false;CHECK((result==ENOTEMPTY||result==EEXIST)&&d.error_operation()==operation::remove&&d.descriptor()==-1&&exists(c));flags(d,true,true,false,false);CHECK(record.calls[close_call]==1&&record.calls[rmdir_call]==1);
    CHECK(unlink(c)==0);record.active=true;CHECK(d.finish()==0);record.active=false;CHECK(record.calls[close_call]==1&&record.calls[rmdir_call]==2);flags(d,true,true,true,false);none(d);
  }
  CHECK(!exists(p));path(p,"destructor");reset();{directory d;CHECK(d.create(p)==0);record.active=true;}record.active=false;CHECK(!exists(p)&&record.calls[close_call]==1&&record.calls[lstat_call]==1&&record.calls[rmdir_call]==1);
}

void replacement_and_symlink(){
  phase="G3_real_rename_replacement_symlink_and_identity_retry";++groups;
  for(unsigned symlink_case=0;symlink_case<2;++symlink_case){char p[512]{};path(p,symlink_case?"symlink":"replacement");char saved[640]{};
    directory d;CHECK(d.create(p)==0);CHECK(snprintf(saved,sizeof saved,"%s.saved",p)>0&&rename(p,saved)==0);
    if(symlink_case)CHECK(symlink(saved,p)==0);else CHECK(mkdir(p,0700)==0);
    reset();record.active=true;CHECK(d.finish()==EBUSY&&d.error_operation()==operation::identity);record.active=false;flags(d,true,true,false,false);CHECK(exists(p)&&exists(saved)&&record.calls[close_call]==1&&!record.calls[rmdir_call]);
    if(symlink_case)CHECK(unlink(p)==0);else CHECK(rmdir(p)==0);CHECK(rename(saved,p)==0);record.active=true;CHECK(d.finish()==0);record.active=false;none(d);CHECK(!exists(p)&&record.calls[close_call]==1&&record.calls[rmdir_call]==1);
  }
}

void retain_lifetime(){
  phase="G4_retain_no_syscall_hidden_fd_close_once";++groups;char p[512]{};path(p,"retain");int borrowed=-1;reset();
  {
    directory d;CHECK(d.create(p)==0);borrowed=d.descriptor();CHECK(borrowed>=0);record.active=true;const int before=record.event_count;d.retain();CHECK(record.event_count==before&&d.descriptor()==-1&&fcntl(borrowed,F_GETFD)>=0);flags(d,true,true,false,true);none(d);
    CHECK(d.finish()==0);CHECK(record.calls[close_call]==1&&!record.calls[lstat_call]&&!record.calls[rmdir_call]);none(d);CHECK(d.finish()==0&&record.calls[close_call]==1);record.active=false;CHECK(exists(p));
  }
  CHECK(record.calls[close_call]==1&&fcntl(borrowed,F_GETFD)==-1&&errno==EBADF&&rmdir(p)==0);
  // Retain on a default or already cleaned owner does not create historical retention.
  directory d;d.retain();flags(d,false,false,true,false);path(p,"alreadyclean");CHECK(d.create(p)==0&&d.finish()==0);d.retain();flags(d,true,true,true,false);
}

void create_failures(){
  phase="G5_create_open_inspect_partial_states_and_zero_errno";++groups;
  const call stages[]{make_call,open_call,fstat_call};const operation expected[]{operation::create,operation::open,operation::inspect};
  for(unsigned i=0;i<3;++i)for(unsigned zero=0;zero<2;++zero){char p[512]{};path(p,"createfailure");reset();record.fail[stages[i]]=true;record.failure_errno[stages[i]]=zero?0:EACCES;int opened=-1;
    {
      directory d;record.active=true;CHECK(d.create(p)==(zero?EIO:EACCES)&&d.error_operation()==expected[i]);record.active=false;opened=record.opened_fd;CHECK(d.descriptor()==-1);
      flags(d,i!=0,false,i==0,false);CHECK(record.calls[make_call]==1&&record.calls[open_call]==(i>=1?1:0)&&record.calls[fstat_call]==(i==2?1:0));
      record.active=true;CHECK(d.finish()==(i?EBUSY:0));CHECK(d.error_operation()==(i?operation::identity:operation::none));CHECK(record.calls[close_call]==(i==2?1:0)&&!record.calls[lstat_call]&&!record.calls[rmdir_call]);const int old_events=record.event_count;CHECK(d.create(p)==EALREADY&&record.event_count==old_events);record.active=false;
    }
    CHECK(record.calls[close_call]==(i==2?1:0));if(opened>=0)CHECK(fcntl(opened,F_GETFD)==-1&&errno==EBADF);if(i)CHECK(exists(p)&&rmdir(p)==0);else CHECK(!exists(p));
  }
  char p[512]{};path(p,"nondirectory");reset();{directory d;record.non_directory=true;record.active=true;CHECK(d.create(p)==ENOTDIR&&d.error_operation()==operation::inspect&&d.descriptor()==-1);CHECK(d.finish()==EBUSY&&d.error_operation()==operation::identity);record.active=false;flags(d,true,false,false,false);}CHECK(record.calls[close_call]==1&&rmdir(p)==0);
}

void finish_failures_and_close_guard(){
  phase="G6_finish_retry_first_error_and_reused_fd";++groups;
  const call stages[]{lstat_call,rmdir_call};const operation expected[]{operation::inspect,operation::remove};
  for(unsigned i=0;i<2;++i)for(unsigned zero=0;zero<2;++zero){char p[512]{};path(p,"finishfailure");reset();directory d;CHECK(d.create(p)==0);record.fail[stages[i]]=true;record.failure_errno[stages[i]]=zero?0:EACCES;record.active=true;CHECK(d.finish()==(zero?EIO:EACCES)&&d.error_operation()==expected[i]);flags(d,true,true,false,false);CHECK(d.descriptor()==-1&&record.calls[close_call]==1);CHECK(d.finish()==0);record.active=false;none(d);flags(d,true,true,true,false);CHECK(record.calls[close_call]==1&&!exists(p));}
  for(unsigned remove_also_fails=0;remove_also_fails<2;++remove_also_fails){char p[512]{};path(p,"closeguard");reset();int guard=-1;
    {
      directory d;CHECK(d.create(p)==0);const int owned=d.descriptor();record.fail[close_call]=true;record.failure_errno[close_call]=EINTR;record.reuse_close=true;if(remove_also_fails){record.fail[rmdir_call]=true;record.failure_errno[rmdir_call]=EACCES;}
      record.active=true;CHECK(d.finish()==EINTR&&d.error_operation()==operation::close);guard=record.guard_fd;CHECK(guard==owned&&fcntl(guard,F_GETFD)>=0&&record.calls[close_call]==1&&record.calls[lstat_call]==1&&record.calls[rmdir_call]==1);flags(d,true,true,!remove_also_fails,false);
      CHECK(d.finish()==0);none(d);CHECK(record.calls[close_call]==1&&fcntl(guard,F_GETFD)>=0);record.active=false;CHECK(!exists(p));record.active=true;
    }
    record.active=false;CHECK(record.calls[close_call]==1&&fcntl(guard,F_GETFD)>=0&&__real_close(guard)==0);
  }
  // A successful rmdir after close failure is remembered even with errno0/EIO.
  char p[512]{};path(p,"closezero");reset();{directory d;CHECK(d.create(p)==0);record.fail[close_call]=true;record.failure_errno[close_call]=0;record.active=true;CHECK(d.finish()==EIO&&d.error_operation()==operation::close&&d.directory_cleaned());const int events=record.event_count;CHECK(d.finish()==0&&record.event_count==events);record.active=false;}CHECK(!exists(p));
  // Destructor is one ordinary fallback for path failure; it never closes twice.
  path(p,"fallback");reset();{directory d;CHECK(d.create(p)==0);record.fail[lstat_call]=true;record.failure_errno[lstat_call]=EINTR;record.active=true;CHECK(d.finish()==EINTR&&d.error_operation()==operation::inspect);}record.active=false;CHECK(record.calls[close_call]==1&&record.calls[lstat_call]==2&&record.calls[rmdir_call]==1&&!exists(p));
}
}
int main(){
  static_assert(int(operation::none)==0&&int(operation::state)==1&&int(operation::create)==2&&int(operation::open)==3&&int(operation::inspect)==4&&int(operation::close)==5&&int(operation::identity)==6&&int(operation::remove)==7);
  CHECK(__real_mkdtemp(root));default_and_once();nonempty_retry_and_destructor();replacement_and_symlink();retain_lifetime();create_failures();finish_failures_and_close_guard();CHECK(groups==6&&rmdir(root)==0);printf("owned_temporary_directory groups=%u actual0700/CLOEXEC/onecreate/pinnedidentity/foreign-retention/partialfailure/errno0/retry/closeEINTR-reusedfd/destructor=checked\n",groups);
}
