#include <ogi/io/bounded_readonly_mapping.hpp>
#include <ogi/utility.hpp>
#include <errno.h>

namespace ogi::io {
bounded_readonly_mapping::charge_owner::~charge_owner() { release(); }
void bounded_readonly_mapping::charge_owner::release() noexcept {
  const auto retiring=binding;const auto count=bytes;
  binding={};bytes=0;
  if(retiring.release)retiring.release(retiring.context,count);
}
void bounded_readonly_mapping::charge_owner::swap(charge_owner& other) noexcept {
  ogi::swap(binding.context,other.binding.context);
  ogi::swap(binding.release,other.binding.release);ogi::swap(bytes,other.bytes);
}
bounded_readonly_mapping::bounded_readonly_mapping() noexcept = default;
bounded_readonly_mapping::~bounded_readonly_mapping() = default;
bounded_readonly_mapping::bounded_readonly_mapping(bounded_readonly_mapping&& other) noexcept {
  swap(other);
}
void bounded_readonly_mapping::swap(bounded_readonly_mapping& other) noexcept {
  charge_.swap(other.charge_);file_.swap(other.file_);
  ogi::swap(status_,other.status_);ogi::swap(failure_number_,other.failure_number_);
  ogi::swap(failure_,other.failure_);ogi::swap(checkpoint_,other.checkpoint_);
  ogi::swap(attempted_,other.attempted_);ogi::swap(inspected_,other.inspected_);
}
readonly_mapping_error bounded_readonly_mapping::reject(readonly_mapping_error code,int number,
    readonly_mapping_step checkpoint) noexcept {
  if(failure_==readonly_mapping_error::none){failure_=code;failure_number_=number;checkpoint_=checkpoint;}
  return failure_;
}
readonly_mapping_error bounded_readonly_mapping::file_failure() noexcept {
  return reject(file_.error_operation()==owned_readonly_file_operation::state?
      readonly_mapping_error::state:readonly_mapping_error::file,file_.error_number());
}
readonly_mapping_error bounded_readonly_mapping::open(const char* path,readonly_mapping_limits limits,
    readonly_mapping_request request,readonly_mapping_release release) noexcept {
  if(failure_!=readonly_mapping_error::none)return failure_;
  if(attempted_)return reject(readonly_mapping_error::state,EALREADY);
  attempted_=true;
  if(!request.charge||!release.release||!path||!*path||
     (request.observe_at!=readonly_mapping_observation::inspected&&
      request.observe_at!=readonly_mapping_observation::regular))
    return reject(readonly_mapping_error::state,EINVAL);
  if(request.progress&&!request.progress(request.context,readonly_mapping_step::open))
    return reject(readonly_mapping_error::progress,0,readonly_mapping_step::open);
  if(file_.open_readonly(path,true))return file_failure();
  if(request.progress&&!request.progress(request.context,readonly_mapping_step::inspect))
    return reject(readonly_mapping_error::progress,0,readonly_mapping_step::inspect);
  if(file_.inspect(status_))return file_failure();
  inspected_=true;
  if(request.observe&&request.observe_at==readonly_mapping_observation::inspected)
    request.observe(request.context,status_);
  if(!status_.regular||status_.negative_size)return reject(readonly_mapping_error::invalid_file);
  if(request.observe&&request.observe_at==readonly_mapping_observation::regular)
    request.observe(request.context,status_);
  if(status_.bytes>limits.maximum_bytes)return reject(readonly_mapping_error::byte_limit);
  if(status_.bytes>static_cast<magic::uint64_t>(static_cast<size_t>(-1)))
    return reject(readonly_mapping_error::address_space);
  if(status_.bytes<limits.minimum_bytes)return reject(readonly_mapping_error::truncated);
  const auto count=static_cast<size_t>(status_.bytes);
  if(!request.charge(request.context,count))return reject(readonly_mapping_error::charge);
  charge_.binding=release;charge_.bytes=count;
  if(request.progress&&!request.progress(request.context,readonly_mapping_step::map))
    return reject(readonly_mapping_error::progress,0,readonly_mapping_step::map);
  if(file_.map_readonly(count))return file_failure();
  return readonly_mapping_error::none;
}
readonly_mapping_error bounded_readonly_mapping::finish() noexcept {
  attempted_=true;
  if(file_.finish())(void)file_failure();
  else charge_.release();
  return failure_;
}
readonly_mapping_error bounded_readonly_mapping::reset() noexcept {
  if(file_.owns_descriptor()||file_.is_mapped())return reject(readonly_mapping_error::state,EBUSY);
  charge_.release();
  if(file_.reset())return file_failure();
  status_={};failure_number_=0;failure_=readonly_mapping_error::none;
  checkpoint_=readonly_mapping_step::open;attempted_=inspected_=false;
  return readonly_mapping_error::none;
}
span<const magic::uint8_t> bounded_readonly_mapping::view() const noexcept { return file_.view(); }
bool bounded_readonly_mapping::has_status() const noexcept { return inspected_; }
readonly_file_status bounded_readonly_mapping::status() const noexcept { return status_; }
readonly_mapping_failure bounded_readonly_mapping::failure() const noexcept {
  const auto operation=failure_==readonly_mapping_error::file?file_.error_operation():
      failure_==readonly_mapping_error::state?owned_readonly_file_operation::state:
      owned_readonly_file_operation::none;
  return {failure_,failure_number_,operation,checkpoint_};
}
bool bounded_readonly_mapping::is_mapped() const noexcept { return file_.is_mapped(); }
bool bounded_readonly_mapping::owns_descriptor() const noexcept { return file_.owns_descriptor(); }
bool bounded_readonly_mapping::has_charge() const noexcept { return charge_.binding.release!=nullptr; }
size_t bounded_readonly_mapping::charged_bytes() const noexcept { return charge_.bytes; }
}
