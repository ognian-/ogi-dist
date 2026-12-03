#include <ogi/io/stdio_row.hpp>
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

// Independently authored original. Only ROOT may install, compile or run it.
extern "C" int __real_fputc(int,FILE*);
extern "C" int __real_fflush(FILE*);
extern "C" int __real_fclose(FILE*);

namespace {
using row=ogi::io::stdio_row;
static_assert(!ogi::is_constructible_v<row,const row&>);
static_assert(!ogi::is_constructible_v<row,row&&>);
template<class T,class U> concept assignable=requires(T target,U&& source){target=static_cast<U&&>(source);};
static_assert(!assignable<row&,const row&>);
static_assert(!assignable<row&,row>);

int failures{};
void check(bool correct,int line){
  if(!correct){++failures;fprintf(stderr,"stdio row:%d\n",line);}
}
#define CHECK(value) check(bool(value),__LINE__)

struct calls {
  unsigned headers_or_fields{},newlines{},flushes{},closes{},unexpected{};
};
bool same(calls a,calls b){
  return a.headers_or_fields==b.headers_or_fields&&a.newlines==b.newlines&&
    a.flushes==b.flushes&&a.closes==b.closes&&a.unexpected==b.unexpected;
}
FILE* watched{};
bool armed{};
calls observed{};
unsigned fail_print{};
size_t partial_bytes{};
int injected_error{};
bool fail_newline{};
unsigned injection_errors{};

void begin_observation(FILE* stream){
  armed=true;watched=stream;observed={};fail_print=0;partial_bytes=0;
  injected_error=ENOSPC;fail_newline=false;injection_errors=0;
}
void end_observation(){armed=false;watched=nullptr;}
void expected_calls(unsigned prints,unsigned chars){
  CHECK(observed.headers_or_fields==prints&&observed.newlines==chars&&
    !observed.flushes&&!observed.closes&&!observed.unexpected&&!injection_errors);
}

struct file_fixture {
  FILE* stream{tmpfile()};
  int descriptor{stream?fileno(stream):-1};
  char buffer[512]{};
  bool valid{};
  file_fixture(){
    valid=stream&&descriptor>=0&&!setvbuf(stream,buffer,_IOFBF,sizeof buffer);
    CHECK(valid);
  }
  ~file_fixture(){
    if(armed&&watched==stream)end_observation();
    if(stream)CHECK(__real_fclose(stream)==0);
  }
  bool live() const{return descriptor>=0&&fcntl(descriptor,F_GETFD)>=0;}
  bool empty_on_descriptor() const{
    struct stat state{};return !fstat(descriptor,&state)&&!state.st_size;
  }
  bool exact(const char* bytes,size_t size){
    if(__real_fflush(stream)||lseek(descriptor,0,SEEK_SET)!=0)return false;
    char actual[1024]{};size_t used{};
    while(used<sizeof actual){
      const auto n=read(descriptor,actual+used,sizeof actual-used);
      if(n<0&&errno==EINTR)continue;
      if(n<0)return false;
      if(!n)break;
      used+=size_t(n);
    }
    return used==size&&(!size||!memcmp(bytes,actual,size))&&lseek(descriptor,0,SEEK_END)>=0;
  }
  template<size_t N> bool exact(const char (&bytes)[N]){return exact(bytes,N-1);}
};

void remains_failed(row& output,int saved_error){
  const auto before=observed;
  CHECK(!output.begin("forbidden","later"));
  CHECK(!output.u64("forbidden",7));
  CHECK(!output.finish());
  CHECK(same(before,observed)&&errno==saved_error);
}
}

// Linker interception is private to this test target. Successful calls still
// exercise real libc output. Scripted failures retain an exact real prefix.
extern "C" int __wrap_fprintf(FILE* stream,const char* format,...){
  va_list args;va_start(args,format);
  if(armed){
    if(stream==watched)++observed.headers_or_fields;else ++observed.unexpected;
  }
  if(!stream){va_end(args);errno=EBADF;return -1;}
  if(armed&&stream==watched&&fail_print&&observed.headers_or_fields==fail_print){
    char text[512]{};const int n=vsnprintf(text,sizeof text,format,args);va_end(args);
    if(n<0||size_t(n)>=sizeof text){++injection_errors;errno=EOVERFLOW;return -1;}
    const size_t count=partial_bytes<size_t(n)?partial_bytes:size_t(n);
    if(count&&fwrite(text,1,count,stream)!=count)++injection_errors;
    errno=injected_error;return -1;
  }
  const int result=vfprintf(stream,format,args);va_end(args);return result;
}
extern "C" int __wrap_fputc(int byte,FILE* stream){
  if(armed){if(stream==watched)++observed.newlines;else ++observed.unexpected;}
  if(!stream){errno=EBADF;return EOF;}
  if(armed&&stream==watched&&fail_newline){errno=injected_error;return EOF;}
  return __real_fputc(byte,stream);
}
extern "C" int __wrap_fflush(FILE* stream){
  if(armed){++observed.flushes;if(stream!=watched)++observed.unexpected;}
  return __real_fflush(stream);
}
extern "C" int __wrap_fclose(FILE* stream){
  if(armed){
    ++observed.closes;if(stream!=watched)++observed.unexpected;
    // Closing is forbidden by the public borrowed-FILE contract. Blocking a
    // detected violation keeps the fixture valid long enough to report it.
    errno=EBUSY;return EOF;
  }
  return __real_fclose(stream);
}

namespace {
void literal_bytes_and_uint64_limits(){
  file_fixture file;if(!file.valid)return;begin_observation(file.stream);
  {
    row output{file.stream};expected_calls(0,0);
    CHECK(output.begin("sample","subject"));
    CHECK(output.u64("zero",0));
    CHECK(output.u64("maximum",~uint64_t{0}));
    CHECK(output.u64("ordinary",17));
    CHECK(output.finish());expected_calls(4,1);
  }
  expected_calls(4,1);CHECK(file.live());
  CHECK(file.exact("sample subject zero=0 maximum=18446744073709551615 ordinary=17\n"));
  end_observation();
}

void byte_passthrough_and_separate_rows(){
  file_fixture file;if(!file.valid)return;begin_observation(file.stream);
  {
    row first{file.stream};CHECK(first.begin("",""));CHECK(first.finish());
    row second{file.stream};
    const char tag[]{'p','%','u',char(0x80),0};
    const char subject[]{'s',char(0xff),0,'x'};
    const char key[]{'k',0,'x'};
    CHECK(second.begin(tag,subject));CHECK(second.u64("",0));
    CHECK(second.u64(key,1));CHECK(second.u64(key,2));CHECK(second.finish());
  }
  expected_calls(5,2);CHECK(file.live());
  const char expected[]{' ','\n','p','%','u',char(0x80),' ','s',char(0xff),
    ' ','=','0',' ','k','=','1',' ','k','=','2','\n'};
  CHECK(file.exact(expected,sizeof expected));end_observation();
}

void unbound_and_wrong_order_are_silent_and_sticky(){
  begin_observation(nullptr);
  {
    row unbound;errno=EILSEQ;CHECK(!unbound.begin("tag","subject"));
    remains_failed(unbound,EILSEQ);expected_calls(0,0);
    row null_file{nullptr};errno=EILSEQ;CHECK(!null_file.finish());
    remains_failed(null_file,EILSEQ);expected_calls(0,0);
  }
  expected_calls(0,0);end_observation();
  for(unsigned operation=0;operation<2;++operation){
    file_fixture file;if(!file.valid)continue;begin_observation(file.stream);
    {
      row output{file.stream};errno=EILSEQ;
      CHECK(operation?!output.finish():!output.u64("before",1));
      remains_failed(output,EILSEQ);expected_calls(0,0);
    }
    expected_calls(0,0);CHECK(file.live()&&file.exact(""));end_observation();
  }
}

void null_strings_and_repeated_begin_preserve_prefix(){
  for(unsigned operation=0;operation<4;++operation){
    file_fixture file;if(!file.valid)continue;begin_observation(file.stream);
    {
      row output{file.stream};
      if(operation>=2)CHECK(output.begin("kept","prefix"));
      errno=EILSEQ;
      if(operation==0)CHECK(!output.begin(nullptr,"subject"));
      if(operation==1)CHECK(!output.begin("tag",nullptr));
      if(operation==2)CHECK(!output.u64(nullptr,1));
      if(operation==3)CHECK(!output.begin("second","forbidden"));
      remains_failed(output,EILSEQ);expected_calls(operation>=2?1:0,0);
    }
    expected_calls(operation>=2?1:0,0);CHECK(file.live());
    CHECK(operation>=2?file.exact("kept prefix"):file.exact(""));end_observation();
  }
}

void finish_once_and_active_destruction_does_not_complete_a_row(){
  file_fixture complete;if(!complete.valid)return;begin_observation(complete.stream);
  {
    row output{complete.stream};CHECK(output.begin("one","row"));CHECK(output.finish());
    errno=EILSEQ;CHECK(!output.finish());remains_failed(output,EILSEQ);expected_calls(1,1);
  }
  expected_calls(1,1);CHECK(complete.live()&&complete.exact("one row\n"));end_observation();
  file_fixture unfinished;if(!unfinished.valid)return;begin_observation(unfinished.stream);
  {
    row output{unfinished.stream};CHECK(output.begin("unfinished","prefix"));
    CHECK(output.u64("value",3));expected_calls(2,0);
  }
  expected_calls(2,0);CHECK(unfinished.live()&&unfinished.exact("unfinished prefix value=3"));end_observation();
}

void no_flush_or_close_and_owner_retains_buffered_file(){
  file_fixture file;if(!file.valid)return;begin_observation(file.stream);
  {
    row output{file.stream};CHECK(output.begin("buffered","owner"));
    CHECK(output.u64("value",9));CHECK(output.finish());expected_calls(2,1);
    CHECK(file.live()&&file.empty_on_descriptor());
  }
  expected_calls(2,1);CHECK(file.live()&&file.empty_on_descriptor());
  CHECK(file.exact("buffered owner value=9\n"));expected_calls(2,1);
  CHECK(fwrite("caller",1,6,file.stream)==6);
  CHECK(file.exact("buffered owner value=9\ncaller"));expected_calls(2,1);end_observation();
}

void first_header_or_field_failure_keeps_exact_prefix(){
  struct scenario{unsigned call;size_t partial;const char* expected;};
  const scenario cases[]{
    {1,0,""},{1,3,"mod"},{2,0,"mode point"},
    {3,0,"mode point a=1"},{3,2,"mode point a=1 b"}
  };
  for(const auto& test:cases){
    file_fixture file;if(!file.valid)continue;begin_observation(file.stream);
    fail_print=test.call;partial_bytes=test.partial;injected_error=ENOSPC;
    {
      row output{file.stream};bool good=output.begin("mode","point");
      if(test.call>1){CHECK(good);good=output.u64("a",1);}
      if(test.call>2){CHECK(good);good=output.u64("b",2);}
      CHECK(!good&&errno==ENOSPC);remains_failed(output,ENOSPC);
      expected_calls(test.call,0);
    }
    expected_calls(test.call,0);CHECK(file.live());
    CHECK(file.exact(test.expected,strlen(test.expected)));end_observation();
  }
}

void newline_failure_has_no_retry_or_destructor_suffix(){
  file_fixture file;if(!file.valid)return;begin_observation(file.stream);
  fail_newline=true;injected_error=EIO;
  {
    row output{file.stream};CHECK(output.begin("mode","point"));
    CHECK(output.u64("a",1));CHECK(output.u64("b",2));
    CHECK(!output.finish()&&errno==EIO);remains_failed(output,EIO);expected_calls(3,1);
  }
  expected_calls(3,1);CHECK(file.live()&&file.exact("mode point a=1 b=2"));end_observation();
}
}

int main(){
  literal_bytes_and_uint64_limits();byte_passthrough_and_separate_rows();
  unbound_and_wrong_order_are_silent_and_sticky();null_strings_and_repeated_begin_preserve_prefix();
  finish_once_and_active_destruction_does_not_complete_a_row();no_flush_or_close_and_owner_retains_buffered_file();
  first_header_or_field_failure_keeps_exact_prefix();newline_failure_has_no_retry_or_destructor_suffix();
  end_observation();
  if(!failures)puts("PASS: stdio row literal bytes, zero/MAX and byte passthrough; explicit finish, sticky faults/state and caller FILE ownership");
  return failures?1:0;
}
