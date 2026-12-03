#include <ogi/io/prepared_output.hpp>
#include <ogi/io/read_fd.hpp>
#include <ogi/io/write_fd.hpp>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>

namespace ogi::io {
namespace {
prepared_output_operation fd_operation(owned_buffered_fd_operation operation) noexcept {
  switch(operation){
    case owned_buffered_fd_operation::none:return prepared_output_operation::none;
    case owned_buffered_fd_operation::state:return prepared_output_operation::state;
    case owned_buffered_fd_operation::open:return prepared_output_operation::open;
    case owned_buffered_fd_operation::bind:return prepared_output_operation::bind;
    case owned_buffered_fd_operation::write:return prepared_output_operation::write;
    case owned_buffered_fd_operation::close:return prepared_output_operation::close;
  }
  return prepared_output_operation::state;
}
prepared_output_operation path_operation(owned_temporary_operation operation) noexcept {
  switch(operation){
    case owned_temporary_operation::none:return prepared_output_operation::none;
    case owned_temporary_operation::state:return prepared_output_operation::state;
    case owned_temporary_operation::create:return prepared_output_operation::create;
    case owned_temporary_operation::inspect:return prepared_output_operation::inspect;
    case owned_temporary_operation::protect:return prepared_output_operation::protect;
    case owned_temporary_operation::publish:return prepared_output_operation::publish;
  }
  return prepared_output_operation::state;
}
void discard_descriptor(int descriptor) noexcept {
  if(descriptor<0)return;
  owned_buffered_fd_sink incoming{};
  (void)incoming.adopt(descriptor);(void)incoming.cancel();
}
}

prepared_output::~prepared_output(){(void)cancel();}

int prepared_output::observe(prepared_output_operation operation,int code) noexcept {
  operation_=code?operation:prepared_output_operation::none;return code;
}
int prepared_output::stored_failure() noexcept {return observe(failure_operation_,failure_);}
int prepared_output::reject(prepared_output_operation operation,int code) noexcept {
  if(!failure_){failure_=code?code:EIO;failure_operation_=operation;}
  phase_=phase::failed;return stored_failure();
}
int prepared_output::begin() noexcept {
  if(attempted_)return failure_?stored_failure():observe(prepared_output_operation::state,EALREADY);
  attempted_=true;phase_=phase::acquired;return 0;
}
int prepared_output::data_ready() noexcept {
  if(failure_)return stored_failure();
  if(phase_==phase::finished||phase_==phase::cancelled)
    return observe(prepared_output_operation::state,EALREADY);
  return phase_==phase::bound?0:observe(prepared_output_operation::state,EBADF);
}
void prepared_output::dispose_incoming(int input,int output) noexcept {
  const auto retained=sink_.owns_descriptor()?sink_.descriptor_:-1;
  if(input>=0&&input!=retained)discard_descriptor(input);
  if(output>=0&&output!=input&&output!=retained)discard_descriptor(output);
}

int prepared_output::open_exclusive(const char* path,unsigned mode) noexcept {
  if(const auto problem=begin())return problem;
  const auto problem=sink_.open_exclusive(path,mode);
  if(problem)return reject(fd_operation(sink_.error_operation()),problem);
  descriptor_=sink_.descriptor_;return observe(prepared_output_operation::none,0);
}
int prepared_output::adopt(int descriptor) noexcept {
  if(attempted_){dispose_incoming(descriptor);return begin();}
  (void)begin();
  const auto problem=sink_.adopt(descriptor);
  if(problem)return reject(fd_operation(sink_.error_operation()),problem);
  descriptor_=descriptor;return observe(prepared_output_operation::none,0);
}
int prepared_output::acquire_temporary(const char* destination,char* temporary_template) noexcept {
  temporary_mode_=true;
  const auto problem=temporary_.create(destination,temporary_template);
  const auto cause=path_operation(temporary_.error_operation());
  const auto descriptor=temporary_.release_descriptor();
  int adopted{};
  if(descriptor>=0){adopted=sink_.adopt(descriptor);descriptor_=sink_.descriptor_;}
  if(problem)return reject(cause,problem);
  if(adopted)return reject(fd_operation(sink_.error_operation()),adopted);
  if(descriptor<0)return reject(prepared_output_operation::state,EBADF);
  return observe(prepared_output_operation::none,0);
}
int prepared_output::create_temporary(const char* destination,char* temporary_template) noexcept {
  if(const auto problem=begin())return problem;
  return acquire_temporary(destination,temporary_template);
}
int prepared_output::bind_buffer(span<uint8_t> scratch) noexcept {
  if(failure_)return stored_failure();
  if(phase_==phase::bound)return observe(prepared_output_operation::bind,EALREADY);
  if(phase_==phase::finished||phase_==phase::cancelled)
    return observe(prepared_output_operation::state,EALREADY);
  if(phase_!=phase::acquired)return observe(prepared_output_operation::state,EBADF);
  const auto problem=sink_.bind_buffer(scratch);
  if(problem)return reject(fd_operation(sink_.error_operation()),problem);
  phase_=phase::bound;return observe(prepared_output_operation::none,0);
}
int prepared_output::byte(uint8_t value) noexcept {
  if(const auto problem=data_ready())return problem;
  const auto problem=sink_.byte(value);
  return problem?reject(fd_operation(sink_.error_operation()),problem):observe(prepared_output_operation::none,0);
}
int prepared_output::raw(span<const uint8_t> value) noexcept {
  if(const auto problem=data_ready())return problem;
  const auto problem=sink_.raw(value);
  return problem?reject(fd_operation(sink_.error_operation()),problem):observe(prepared_output_operation::none,0);
}
int prepared_output::flush() noexcept {
  if(const auto problem=data_ready())return problem;
  const auto problem=sink_.flush();
  return problem?reject(fd_operation(sink_.error_operation()),problem):observe(prepared_output_operation::none,0);
}
int prepared_output::finish() noexcept {
  if(failure_)return cancel();
  if(const auto problem=data_ready())return problem;
  const auto problem=sink_.finish();
  if(problem){(void)reject(fd_operation(sink_.error_operation()),problem);return cancel();}
  descriptor_=-1;phase_=phase::finished;return observe(prepared_output_operation::none,0);
}
int prepared_output::cancel() noexcept {
  attempted_=true;
  const auto problem=sink_.cancel();descriptor_=-1;
  if(problem&&!failure_)(void)reject(fd_operation(sink_.error_operation()),problem);
  temporary_.cleanup_temporary();phase_=phase::cancelled;
  return failure_?stored_failure():observe(prepared_output_operation::none,0);
}
int prepared_output::publish_no_replace() noexcept {
  if(temporary_.published())return observe(prepared_output_operation::state,EALREADY);
  if(!temporary_mode_||phase_!=phase::finished||failure_)
    return observe(prepared_output_operation::state,EBUSY);
  const auto problem=temporary_.publish_no_replace();
  return observe(path_operation(temporary_.error_operation()),problem);
}

int prepared_output::copy_preflight(int input,int output,span<uint8_t> scratch,bool adopted) noexcept {
  if(attempted_){dispose_incoming(input,output);return begin();}
  (void)begin();copy_mode_=true;
  if(adopted&&input>=0&&input==output)return reject(prepared_output_operation::state,EINVAL);
  if(input<0||(adopted&&output<0)){
    dispose_incoming(input,output);return reject(prepared_output_operation::state,EBADF);
  }
  if(!scratch.data||!scratch.count){
    dispose_incoming(input,output);return reject(prepared_output_operation::bind,EINVAL);
  }
  if(scratch.count>size_t(SSIZE_MAX)){
    dispose_incoming(input,output);return reject(prepared_output_operation::bind,EOVERFLOW);
  }
  return 0;
}
int prepared_output::copy_and_finish(owned_buffered_fd_sink& input_owner,int input,uint64_t bytes,
    span<uint8_t> scratch,unsigned final_mode) noexcept {
  uint64_t remaining=bytes;int problem{};
  auto operation=prepared_output_operation::none;
  while(remaining){
    if(copied_.write_calls==__UINT64_MAX__){problem=EOVERFLOW;operation=prepared_output_operation::write;break;}
    const auto count=remaining<uint64_t(scratch.count)?size_t(remaining):scratch.count;
    const auto got=read_fd_some(input,{scratch.data,count});
    if(got.error_number||!got.bytes_read){problem=got.error_number?got.error_number:EIO;operation=prepared_output_operation::read;break;}
    copied_.accepted_bytes+=uint64_t(got.bytes_read);
    const auto put=write_fd_all(descriptor_,{scratch.data,got.bytes_read},__UINT64_MAX__-copied_.write_calls);
    copied_.bytes_written+=uint64_t(put.bytes_written);copied_.write_calls+=put.write_calls;
    if(put.error_number){problem=put.error_number;operation=prepared_output_operation::write;break;}
    remaining-=uint64_t(got.bytes_read);
  }
  if(!problem){
    const auto extra=read_fd_some(input,{scratch.data,1});
    if(extra.error_number||extra.bytes_read){problem=extra.error_number?extra.error_number:EIO;operation=prepared_output_operation::read;}
  }
  if(!problem&&final_mode&&fchmod(descriptor_,final_mode)<0){problem=errno?errno:EIO;operation=prepared_output_operation::mode;}
  const auto input_close=input_owner.cancel();
  const auto output_close=sink_.cancel();descriptor_=-1;
  if(!problem&&input_close){problem=input_close;operation=prepared_output_operation::input_close;}
  if(!problem&&output_close){problem=output_close;operation=prepared_output_operation::close;}
  if(problem){(void)reject(operation,problem);temporary_.cleanup_temporary();return stored_failure();}
  phase_=phase::finished;return observe(prepared_output_operation::none,0);
}
int prepared_output::copy_temporary(const char* destination,char* temporary_template,int input,
    uint64_t bytes,span<uint8_t> scratch,unsigned final_mode) noexcept {
  if(const auto problem=copy_preflight(input,-1,scratch,false))return problem;
  owned_buffered_fd_sink input_owner{};(void)input_owner.adopt(input);
  if(const auto problem=acquire_temporary(destination,temporary_template)){
    (void)input_owner.cancel();(void)cancel();return problem;
  }
  return copy_and_finish(input_owner,input,bytes,scratch,final_mode);
}
int prepared_output::copy_temporary_from_path(const char* destination,char* temporary_template,
    const char* input,uint64_t bytes,span<uint8_t> scratch,unsigned final_mode) noexcept {
  if(attempted_)return begin();
  if(!input||!*input){(void)begin();return reject(prepared_output_operation::state,EINVAL);}
  const auto descriptor=::open(input,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
  if(descriptor<0){
    const auto problem=errno;
    (void)begin();
    return reject(prepared_output_operation::open,problem);
  }
  struct stat status{};
  const auto inspected=::fstat(descriptor,&status);
  if(inspected||!S_ISREG(status.st_mode)){
    const auto problem=inspected?errno:EINVAL;
    dispose_incoming(descriptor);
    (void)begin();
    return reject(prepared_output_operation::inspect,problem);
  }
  return copy_temporary(destination,temporary_template,descriptor,bytes,scratch,final_mode);
}
int prepared_output::copy_adopted(int output,int input,uint64_t bytes,
    span<uint8_t> scratch,unsigned final_mode) noexcept {
  if(const auto problem=copy_preflight(input,output,scratch,true))return problem;
  owned_buffered_fd_sink input_owner{};(void)input_owner.adopt(input);
  if(const auto problem=sink_.adopt(output)){
    (void)reject(fd_operation(sink_.error_operation()),problem);
    (void)input_owner.cancel();(void)cancel();return stored_failure();
  }
  descriptor_=output;
  return copy_and_finish(input_owner,input,bytes,scratch,final_mode);
}

} // namespace ogi::io
