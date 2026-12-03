#include <ogi/io/protobuf_reader.hpp>
#include <ogi/load_le_u64.hpp>

namespace ogi::io::protobuf {

reader::reader(slice input) noexcept : input_(input) {}
reader::reader(const ogi::uint8_t* data, ogi::size_t size,
               ogi::size_t base_offset) noexcept : input_{data, size, base_offset} {}

bool reader::reject(fault why, ogi::size_t where) noexcept {
  if (good()) {
    fault_ = why;
    error_offset_ = where;
  }
  return false;
}

bool reader::varint(ogi::uint64_t& value) noexcept {
  if (!good()) return false;
  value = 0;
  const auto start = offset();
  for (unsigned byte_index = 0; byte_index != 10; ++byte_index) {
    if (position_ == input_.size) return reject(fault::truncated, offset());
    const ogi::uint8_t byte = input_.data[position_++];
    if (byte_index == 9 && byte > 1)
      return reject(fault::varint_overflow, start);
    value |= ogi::uint64_t(byte & 0x7f) << (byte_index * 7);
    if ((byte & 0x80) == 0) return true;
  }
  return reject(fault::varint_overflow, start);
}

bool reader::next(field& result) noexcept {
  if (!good() || done()) return false;
  result.offset = offset();
  ogi::uint64_t tag;
  if (!varint(tag)) return false;
  const auto number = tag >> 3;
  if (number == 0 || number > 0x1fffffff)
    return reject(fault::invalid_tag, result.offset);
  result.number = static_cast<ogi::uint32_t>(number);
  result.type = static_cast<ogi::uint8_t>(tag & 7);
  if (result.type > 5) return reject(fault::invalid_wire_type, result.offset);
  return true;
}

bool reader::expect(const field& item, unsigned type) noexcept {
  return item.type == type || reject(fault::invalid_wire_type, item.offset);
}

bool reader::fixed32(ogi::uint32_t& value) noexcept {
  if (!good()) return false;
  if (remaining() < 4) return reject(fault::truncated, offset());
  value = 0;
  for (unsigned i = 0; i != 4; ++i)
    value |= ogi::uint32_t(input_.data[position_++]) << (i * 8);
  return true;
}

bool reader::fixed64(ogi::uint64_t& value) noexcept {
  if (!good()) return false;
  if (remaining() < 8) return reject(fault::truncated, offset());
  value = ogi::load_le_u64(input_.data + position_);
  position_ += 8;
  return true;
}

bool reader::bytes(slice& result) noexcept {
  ogi::uint64_t length;
  if (!varint(length)) return false;
  if (length > remaining()) return reject(fault::truncated, offset());
  result = {input_.data ? input_.data + position_ : nullptr,
            static_cast<ogi::size_t>(length), offset()};
  position_ += static_cast<ogi::size_t>(length);
  return true;
}

bool reader::skip(const field& item) noexcept { return skip_impl(item, 0); }

bool reader::skip_impl(const field& item, unsigned depth) noexcept {
  ogi::uint64_t value64;
  ogi::uint32_t value32;
  slice payload;
  switch (item.type) {
    case 0: return varint(value64);
    case 1: return fixed64(value64);
    case 2: return bytes(payload);
    case 3: {
      if (depth == 64) return reject(fault::depth_limit, item.offset);
      field nested;
      while (next(nested)) {
        if (nested.type == 4) {
          if (nested.number == item.number) return true;
          return reject(fault::group_mismatch, nested.offset);
        }
        if (!skip_impl(nested, depth + 1)) return false;
      }
      return reject(fault::truncated, offset());
    }
    case 4: return reject(fault::group_mismatch, item.offset);
    case 5: return fixed32(value32);
    default: return reject(fault::invalid_wire_type, item.offset);
  }
}

ogi::int32_t as_int32(ogi::uint64_t value) noexcept {
  return ogi::bit_cast<ogi::int32_t>(static_cast<ogi::uint32_t>(value));
}

ogi::int64_t as_int64(ogi::uint64_t value) noexcept {
  return ogi::bit_cast<ogi::int64_t>(value);
}

const char* describe(fault value) noexcept {
  switch (value) {
    case fault::none: return "no wire error";
    case fault::truncated: return "truncated protobuf field";
    case fault::varint_overflow: return "protobuf varint exceeds 64 bits";
    case fault::invalid_tag: return "invalid protobuf field number";
    case fault::invalid_wire_type: return "invalid protobuf wire type";
    case fault::group_mismatch: return "unmatched protobuf group";
    case fault::depth_limit: return "protobuf group nesting exceeds 64";
  }
  return "unknown wire error";
}

} // namespace ogi::io::protobuf
