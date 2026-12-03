#include <ogi/io/json_writer.hpp>
#include <ogi/sha256.hpp>

namespace {

using ogi::size_t;
using ogi::uint8_t;

template<size_t N>
constexpr bool known_digest(const char (&input)[N],const char (&expected)[65]) {
  uint8_t bytes[N]{};
  for(size_t i=0;i<N-1;++i)bytes[i]=static_cast<uint8_t>(input[i]);
  ogi::sha256_digest hash{};
  if(!ogi::sha256({bytes,N-1},hash))return false;
  constexpr char hex[]{"0123456789abcdef"};
  for(size_t i=0;i<32;++i){
    if(hex[hash.bytes[i]>>4]!=expected[i*2]||hex[hash.bytes[i]&15]!=expected[i*2+1])return false;
  }
  return true;
}

static_assert(known_digest("", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
static_assert(known_digest("abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
static_assert(known_digest("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));

struct output {
  char bytes[256]{};
  size_t size{},flushes{},limit{sizeof(bytes)};

  ogi::io::byte_sink sink() noexcept {
    return {this,[](void* context,ogi::string_view text) noexcept {
      auto& self=*static_cast<output*>(context);
      if(text.size()>self.limit-self.size)return false;
      for(auto c:text)self.bytes[self.size++]=c;
      return true;
    },[](void* context) noexcept {
      ++static_cast<output*>(context)->flushes;
      return true;
    }};
  }

  ogi::string_view text() const noexcept {return {bytes,size};}
};

} // namespace

int main() {
  output captured{};
  ogi::io::json_writer json{captured.sink()};
  const char mixed[]{'"','\\','\n','\0',static_cast<char>(0xc3),static_cast<char>(0xa9)};
  json.object().key("array").array().string({mixed,sizeof(mixed)}).boolean(true).null().end()
      .field("max",ogi::uint64_t(-1)).end();
  if(!json.finish_line()||captured.flushes!=1||captured.text()!=
      "{\"array\":[\"\\\"\\\\\\u000a\\u0000\xc3\xa9\",true,null],\"max\":18446744073709551615}\n")return 1;

  output invalid{};
  ogi::io::json_writer unicode{invalid.sink()};
  unicode.string("\xc0\xaf");
  if(unicode.finish_line()||invalid.size||invalid.flushes)return 2;

  output malformed{};
  ogi::io::json_writer mismatch{malformed.sink()};
  mismatch.object().key("unclosed").end();
  if(mismatch.finish_line()||malformed.flushes)return 3;

  output short_write{};
  short_write.limit=4;
  ogi::io::json_writer limited{short_write.sink()};
  limited.object().field("long-key",11u).end();
  if(limited.finish_line()||short_write.flushes||short_write.size>short_write.limit)return 4;

  char padded[]{'s','s','s','s','s','s','s'};
  const auto small=ogi::try_format_decimal_u64_padded(padded,5,12,6);
  if(small||ogi::string_view{padded,sizeof(padded)}!="sssssss")return 5;
  const auto exact=ogi::try_format_decimal_u64_padded(padded,6,12,6);
  if(!exact||*exact!=6||ogi::string_view{padded,sizeof(padded)}!="000012s")return 6;
  return 0;
}
