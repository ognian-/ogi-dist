#include <ogi/io/stdio_row.hpp>

namespace ogi::io {

bool stdio_row::reject() noexcept {
  state_=state::failed;
  return false;
}

bool stdio_row::begin(const char* tag,const char* subject) noexcept {
  if(state_!=state::ready||!output_||!tag||!subject)return reject();
  if(fprintf(output_,"%s %s",tag,subject)<0)return reject();
  state_=state::active;
  return true;
}

bool stdio_row::u64(const char* key,magic::uint64_t value) noexcept {
  if(state_!=state::active||!key)return reject();
  if(fprintf(output_," %s=%llu",key,static_cast<unsigned long long>(value))<0)return reject();
  return true;
}

bool stdio_row::finish() noexcept {
  if(state_!=state::active)return reject();
  state_=state::finished;
  return fputc('\n',output_)!=EOF||reject();
}

} // namespace ogi::io
