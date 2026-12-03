#include <ogi/io/binary_cursor.hpp>
#include <ogi/fnv1a.hpp>
#include <ogi/load_le_u64.hpp>

namespace ogi::io {
namespace {
bool valid_slice(binary_slice input) noexcept {
  return (!input.size||input.data)&&input.size<=~uint64_t{0}-input.offset;
}
}

binary_cursor::binary_cursor(binary_slice input,uint64_t byte_limit) noexcept
  :mode_{binary_cursor_mode::read},input_{input},limit_{byte_limit},hash_{fnv1a_init()} {
  if(!valid_slice(input))terminal_=binary_cursor_error::invalid_arguments;
}
binary_cursor::binary_cursor(binary_cursor_mode mode,uint64_t byte_limit,binary_sink sink) noexcept
  :mode_{mode},sink_{sink},limit_{byte_limit},hash_{fnv1a_init()} {
  if((mode==binary_cursor_mode::write&&!sink.write)||
     (mode==binary_cursor_mode::measure&&(sink.context||sink.write))||
     (mode!=binary_cursor_mode::write&&mode!=binary_cursor_mode::measure))
    terminal_=binary_cursor_error::invalid_arguments;
}
binary_cursor::~binary_cursor() noexcept = default;

binary_cursor_error binary_cursor::preflight(uint64_t count) const noexcept {
  if(terminal_!=binary_cursor_error::none)return terminal_;
  if(count>~uint64_t{0}-position_||position_>limit_||count>limit_-position_)
    return binary_cursor_error::limit;
  if(mode_==binary_cursor_mode::read&&count>input_.size-position_)
    return binary_cursor_error::truncated;
  return binary_cursor_error::none;
}
binary_cursor_error binary_cursor::raw(binary_slice& bytes) noexcept {
  if(const auto error=preflight(bytes.size);error!=binary_cursor_error::none)return error;
  if(mode_==binary_cursor_mode::read) {
    bytes={input_.data?input_.data+size_t(position_):nullptr,bytes.size,input_.offset+position_};
  } else if(mode_==binary_cursor_mode::write) {
    if(bytes.size&&!bytes.data)return binary_cursor_error::unavailable;
    hash_=fnv1a_fold(hash_,reinterpret_cast<const char*>(bytes.data),bytes.size);
    if(!sink_.write(sink_.context,{bytes.data,bytes.size})) {
      terminal_=binary_cursor_error::sink;return terminal_;
    }
  }
  position_+=bytes.size;
  return binary_cursor_error::none;
}
binary_cursor_error binary_cursor::fixed16(uint16_t& value) noexcept {
  uint8_t encoded[2]{};
  if(mode_==binary_cursor_mode::write)
    for(unsigned i=0;i<2;++i)encoded[i]=uint8_t(value>>(8*i));
  binary_slice bytes{encoded,2};
  if(const auto error=raw(bytes);error!=binary_cursor_error::none)return error;
  if(mode_==binary_cursor_mode::read)value=uint16_t(uint16_t(bytes.data[0])|uint16_t(uint16_t(bytes.data[1])<<8));
  return binary_cursor_error::none;
}
binary_cursor_error binary_cursor::fixed64(uint64_t& value) noexcept {
  uint8_t encoded[8]{};
  if(mode_==binary_cursor_mode::write)
    for(unsigned i=0;i<8;++i)encoded[i]=uint8_t(value>>(8*i));
  binary_slice bytes{encoded,8};
  if(const auto error=raw(bytes);error!=binary_cursor_error::none)return error;
  if(mode_==binary_cursor_mode::read)value=load_le_u64(bytes.data);
  return binary_cursor_error::none;
}
binary_cursor_error binary_cursor::skip(uint64_t count,binary_slice& output) noexcept {
  if(terminal_!=binary_cursor_error::none)return terminal_;
  if(mode_!=binary_cursor_mode::read)return binary_cursor_error::invalid_arguments;
  if(const auto error=preflight(count);error!=binary_cursor_error::none)return error;
  const binary_slice result{input_.data?input_.data+size_t(position_):nullptr,size_t(count),input_.offset+position_};
  position_+=count;output=result;
  return binary_cursor_error::none;
}
binary_cursor_error binary_cursor::complete() const noexcept {
  if(terminal_!=binary_cursor_error::none)return terminal_;
  return mode_==binary_cursor_mode::read&&position_!=input_.size?
    binary_cursor_error::trailing:binary_cursor_error::none;
}
binary_cursor_mode binary_cursor::mode() const noexcept {return mode_;}
binary_cursor_error binary_cursor::terminal_error() const noexcept {return terminal_;}
uint64_t binary_cursor::position() const noexcept {return position_;}
uint64_t binary_cursor::offset() const noexcept {return mode_==binary_cursor_mode::read?input_.offset+position_:position_;}
uint64_t binary_cursor::remaining() const noexcept {return mode_==binary_cursor_mode::read?input_.size-position_:limit_-position_;}
uint64_t binary_cursor::hash() const noexcept {return hash_;}

binary_cursor_error make_binary_trailer(uint64_t body_bytes,uint64_t body_hash,
    span<const uint8_t> marker,binary_trailer& output) noexcept {
  if(marker.count!=binary_marker_size||!marker.data)return binary_cursor_error::invalid_arguments;
  binary_trailer staged{};const uint64_t values[]{body_bytes,body_hash};
  for(unsigned n=0;n<2;++n)
    for(unsigned i=0;i<8;++i)staged.bytes[n*8+i]=uint8_t(values[n]>>(8*i));
  for(size_t i=0;i<binary_marker_size;++i)staged.bytes[16+i]=marker.data[i];
  output=staged;return binary_cursor_error::none;
}
binary_cursor_error inspect_binary_trailer(binary_slice archive,span<const uint8_t> marker,
    binary_frame& output) noexcept {
  if(!valid_slice(archive)||marker.count!=binary_marker_size||!marker.data)
    return binary_cursor_error::invalid_arguments;
  if(archive.size<binary_trailer_size)return binary_cursor_error::truncated;
  const auto body=archive.size-binary_trailer_size;const auto* trailer=archive.data+body;
  if(load_le_u64(trailer)!=body)return binary_cursor_error::trailer;
  for(size_t i=0;i<binary_marker_size;++i)
    if(trailer[16+i]!=marker.data[i])return binary_cursor_error::trailer;
  output={{archive.data,body,archive.offset},load_le_u64(trailer+8)};
  return binary_cursor_error::none;
}

} // namespace ogi::io
