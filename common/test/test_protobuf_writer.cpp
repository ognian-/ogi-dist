#include <ogi/io/protobuf_writer.hpp>

namespace {
using namespace ogi::io::protobuf;

struct output {
  ogi::uint8_t bytes[10]{};
  ogi::size_t end{};
  ogi::size_t capacity{sizeof(bytes)};

  constexpr bool operator()(ogi::uint8_t value) noexcept {
    if (end == capacity) return false;
    bytes[end++] = value;
    return true;
  }
};

constexpr bool known_wire_bytes() {
  output zero, multibyte, max_integer, max_field, refused;
  refused.capacity = 1;
  return write_varint(0, zero) && zero.end == 1 && zero.bytes[0] == 0 &&
         write_varint(300, multibyte) && multibyte.end == varint_size(300) &&
         multibyte.bytes[0] == 0xac && multibyte.bytes[1] == 2 &&
         write_varint(__UINT64_MAX__, max_integer) && max_integer.end == 10 &&
         max_integer.bytes[8] == 0xff && max_integer.bytes[9] == 1 &&
         write_tag(0x1fffffff, 5, max_field) && max_field.end == 5 &&
         max_field.bytes[0] == 0xfd && max_field.bytes[4] == 0xf &&
         !write_tag(0, 0, refused) && !write_tag(1, 6, refused) && !refused.end &&
         !write_varint(300, refused) && refused.end == 1 && refused.bytes[0] == 0xac;
}
static_assert(known_wire_bytes());
}

int main() { return known_wire_bytes() ? 0 : 1; }
