#pragma once

#include <ogi/type_traits.hpp>

namespace ogi::io::protobuf {

struct slice {
  const ogi::uint8_t* data = nullptr;
  ogi::size_t size = 0;
  ogi::size_t offset = 0;
};

enum class fault {
  none, truncated, varint_overflow, invalid_tag, invalid_wire_type,
  group_mismatch, depth_limit,
};

struct field {
  ogi::uint32_t number = 0;
  ogi::uint8_t type = 0;
  ogi::size_t offset = 0;
};

// Schema-free borrowed cursor. Nonempty input is readable and immutable;
// base+size fits size_t. Input outlives every reader copy and returned slice.
// No allocation, payload copy, ownership, budget, cancellation or I/O syscall.
// Faults keep the first non-none cause; failure can consume a prefix.
class reader {
 public:
  explicit reader(slice input) noexcept;
  reader(const ogi::uint8_t* data, ogi::size_t size,
         ogi::size_t base_offset = 0) noexcept;

  [[nodiscard]] bool good() const noexcept { return fault_ == fault::none; }
  [[nodiscard]] bool done() const noexcept { return good() && position_ == input_.size; }
  [[nodiscard]] fault problem() const noexcept { return fault_; }
  [[nodiscard]] ogi::size_t error_offset() const noexcept { return error_offset_; }
  [[nodiscard]] ogi::size_t offset() const noexcept { return input_.offset + position_; }
  [[nodiscard]] ogi::size_t remaining() const noexcept { return input_.size - position_; }

  // While good, store why/where verbatim; always return false, even for none.
  bool reject(fault why, ogi::size_t where) noexcept;
  // Accept noncanonical encodings. Overflow consumes the tenth byte before
  // rejecting; consumed position and earlier numeric payload bits are retained.
  bool varint(ogi::uint64_t& value) noexcept;
  bool next(field& result) noexcept;
  // A matching type returns true even after an earlier reader fault.
  bool expect(const field& item, unsigned type) noexcept;
  // Short fixed reads hold output/cursor. bytes consumes the length prefix
  // before checking payload size but holds slice output on error.
  bool fixed32(ogi::uint32_t& value) noexcept;
  bool fixed64(ogi::uint64_t& value) noexcept;
  bool bytes(slice& result) noexcept;
  // Matched groups are supported: 64 nested starts admitted, the 65th denied.
  bool skip(const field& item) noexcept;

 private:
  bool skip_impl(const field& item, unsigned depth) noexcept;

  slice input_;
  ogi::size_t position_ = 0;
  fault fault_ = fault::none;
  ogi::size_t error_offset_ = 0;
};

ogi::int32_t as_int32(ogi::uint64_t value) noexcept;
ogi::int64_t as_int64(ogi::uint64_t value) noexcept;
const char* describe(fault value) noexcept;

} // namespace ogi::io::protobuf
