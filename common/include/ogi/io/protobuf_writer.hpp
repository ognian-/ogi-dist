#pragma once

#include <ogi/type_traits.hpp>

namespace ogi::io::protobuf {

constexpr ogi::size_t varint_size(ogi::uint64_t value) noexcept {
  ogi::size_t size = 1;
  while (value >= 128) {
    value >>= 7;
    ++size;
  }
  return size;
}

// The sink consumes one byte and returns whether it accepted that byte.
// A refusal stops immediately. The sink owns any previously accepted prefix.
template<class Sink>
constexpr bool write_varint(ogi::uint64_t value, Sink&& sink) noexcept {
  while (value >= 128) {
    if (!sink(ogi::uint8_t(value) | 128)) return false;
    value >>= 7;
  }
  return sink(ogi::uint8_t(value));
}

template<class Sink>
constexpr bool write_tag(ogi::uint32_t field, unsigned wire_type, Sink&& sink) noexcept {
  if (!field || field > 0x1fffffff || wire_type > 5) return false;
  return write_varint((ogi::uint64_t(field) << 3) | wire_type, sink);
}

} // namespace ogi::io::protobuf
