#pragma once

#include <ogi/io/text_output.hpp>
#include <ogi/storage_geometry.hpp>
#include <ogi/utf8_scalar.hpp>

namespace ogi::io {

// Non-ASCII validation uses the UTF-8 scalar decoder in ogi::memory.
[[nodiscard]] inline bool valid_utf8_string(ogi::string_view value) noexcept {
  ogi::address_range extent{};
  if(!ogi::checked_storage_range(value.data(),value.size(),1,1,extent))return false;
  const ogi::span<const char> bytes{value.data(),value.size()};
  for(size_t offset=0;offset<value.size();){
    if(static_cast<unsigned char>(value[offset])<0x80){++offset;continue;}
    ogi::utf8_scalar scalar{};
    if(ogi::decode_utf8_scalar(bytes,{},offset,scalar)!=ogi::utf8_status::matched)return false;
    offset=scalar.end;
  }
  return true;
}

// Borrow a byte sink for one JSON value. All errors are sticky. A caller that
// needs all-or-nothing publication should supply a temporary or staged sink.
// Strings require strict UTF-8. Control bytes, quotes, and backslashes escape
// without changing the represented string, including embedded NUL.
class json_writer {
  struct frame {bool object{},nonempty{},pending{};};
  static constexpr size_t maximum_depth=16;
  byte_sink sink_;
  frame frames_[maximum_depth]{};
  size_t depth_{};
  bool root_{},okay_{true},finished_{};

  void raw(ogi::string_view value) noexcept {if(okay_)okay_=sink_.write(value);}

  bool start_value() noexcept {
    if(!okay_||finished_)return okay_=false;
    if(!depth_){if(root_)return okay_=false;root_=true;return true;}
    auto& top=frames_[depth_-1];
    if(top.object){if(!top.pending)return okay_=false;top.pending=false;return true;}
    if(top.nonempty)raw(",");
    top.nonempty=true;
    return okay_;
  }

  void quote(ogi::string_view value) noexcept {
    constexpr char hex[]{"0123456789abcdef"};
    raw("\"");
    size_t start{};
    for(size_t i=0;okay_&&i<value.size();++i){
      const auto c=static_cast<unsigned char>(value[i]);
      if(c>=32&&c!='"'&&c!='\\')continue;
      if(i!=start)raw({value.data()+start,i-start});
      if(c=='"'||c=='\\'){
        const char escaped[]{'\\',static_cast<char>(c)};
        raw({escaped,sizeof(escaped)});
      }else{
        const char escaped[]{'\\','u','0','0',hex[c>>4],hex[c&15]};
        raw({escaped,sizeof(escaped)});
      }
      start=i+1;
    }
    if(start<value.size())raw({value.data()+start,value.size()-start});
    raw("\"");
  }

  json_writer& enter(bool object) noexcept {
    if(depth_==maximum_depth){okay_=false;return *this;}
    if(start_value()){
      raw(object?"{":"[");
      frames_[depth_++]={.object=object};
    }
    return *this;
  }

 public:
  explicit json_writer(byte_sink sink) noexcept:sink_{sink}{}
  json_writer(const json_writer&)=delete;
  json_writer& operator=(const json_writer&)=delete;

  json_writer& object() noexcept {return enter(true);}
  json_writer& array() noexcept {return enter(false);}
  json_writer& end() noexcept {
    if(!okay_||!depth_||frames_[depth_-1].pending){okay_=false;return *this;}
    raw(frames_[--depth_].object?"}":"]");
    return *this;
  }
  json_writer& key(ogi::string_view name) noexcept {
    if(!okay_||!depth_||!frames_[depth_-1].object||frames_[depth_-1].pending||
        !valid_utf8_string(name)){
      okay_=false;
      return *this;
    }
    auto& top=frames_[depth_-1];
    if(top.nonempty)raw(",");
    quote(name);
    raw(":");
    top.nonempty=true;
    top.pending=true;
    return *this;
  }
  json_writer& string(ogi::string_view value) noexcept {
    if(okay_&&!valid_utf8_string(value))okay_=false;
    if(start_value())quote(value);
    return *this;
  }
  json_writer& number(uint64_t value) noexcept {
    if(start_value())okay_=decimal_u64(sink_,value);
    return *this;
  }
  json_writer& boolean(bool value) noexcept {
    if(start_value())raw(value?"true":"false");
    return *this;
  }
  json_writer& null() noexcept {
    if(start_value())raw("null");
    return *this;
  }
  json_writer& field(ogi::string_view name,ogi::string_view value) noexcept {return key(name).string(value);}
  json_writer& field(ogi::string_view name,const char* value) noexcept {return field(name,ogi::string_view{value});}
  json_writer& field(ogi::string_view name,bool value) noexcept {return key(name).boolean(value);}
  template<class T> requires(ogi::is_unsigned_v<T>&&ogi::is_integral_v<T>&&!ogi::is_same_v<T,bool>)
  json_writer& field(ogi::string_view name,T value) noexcept {return key(name).number(value);}

  // Only a complete value is terminated. Flushing also observes a buffered
  // sink's error before the caller advertises publication or progress.
  [[nodiscard]] bool finish_line(bool flush=true) noexcept {
    if(!okay_||depth_||!root_||finished_)return okay_=false;
    finished_=true;
    raw("\n");
    return okay_=okay_&&(!flush||sink_.flush());
  }
};

} // namespace ogi::io
