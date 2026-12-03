#include <ogi/io/gzip_reader.hpp>
#include <ogi/new.hpp>

namespace ogi::io {
namespace {

constexpr unsigned window_size = 1u << 15;
constexpr unsigned quick_bits = 9;
constexpr unsigned quick_size = 1u << quick_bits;

struct crc_table {
  uint32_t entries[256]{};
  constexpr crc_table() noexcept {
    for (unsigned index = 0; index < 256; ++index) {
      auto crc = uint32_t(index);
      for (unsigned bit = 0; bit < 8; ++bit)
        crc = (crc >> 1) ^ ((crc & 1u) ? 0xedb88320u : 0u);
      entries[index] = crc;
    }
  }
};
constexpr crc_table checksum_table{};

constexpr uint32_t crc_byte(uint32_t crc, unsigned byte) noexcept {
  return checksum_table.entries[(crc ^ byte) & 255] ^ (crc >> 8);
}

// Bytes enter the low end of the bit reservoir. Keeping any lookahead here
// preserves bytes belonging to the trailer or the next member.
struct bit_reader {
  const gzip_stream& stream;
  const gzip_limits& limits;
  span<uint8_t> buffer;
  span<const uint8_t> available;
  uint64_t fetched{};
  size_t cursor{};
  uint32_t reservoir{};
  unsigned held{};
  gzip_error problem{};

  bool reject(gzip_error reason) noexcept {
    if (problem == gzip_error::none) problem = reason;
    return false;
  }

  bool check_cancel() noexcept {
    if (stream.cancelled && stream.cancelled(stream.context))
      return reject(gzip_error::cancelled);
    return true;
  }

  bool refill() noexcept {
    if (!check_cancel()) return false;
    size_t count{};
    const uint64_t remaining = limits.max_compressed_bytes - fetched;
    const auto request = remaining < buffer.size() ? size_t(remaining) + 1 : buffer.size();
    if (!stream.read(stream.context, {buffer.data, request}, count) || count > request)
      return reject(gzip_error::input_failed);
    if (count > remaining) return reject(gzip_error::input_limit);
    fetched += count;
    available = {buffer.data, count};
    cursor = 0;
    return count != 0;
  }

  bool has_byte() noexcept { return held >= 8 || cursor != available.size() || refill(); }

  bool need(unsigned width) noexcept {
    while (held < width) {
      if (cursor == available.size() && !refill()) return reject(gzip_error::truncated);
      reservoir |= uint32_t(available[cursor++]) << held;
      held += 8;
    }
    return true;
  }

  void drop(unsigned width) noexcept {
    reservoir >>= width;
    held -= width;
  }

  bool get(unsigned width, unsigned& value) noexcept {
    if (!need(width)) return false;
    value = reservoir & ((1u << width) - 1);
    drop(width);
    return true;
  }

  void align_byte() noexcept { drop(held % 8); }

  uint64_t consumed() const noexcept {
    return fetched - (available.size() - cursor) - held / 8;
  }
};

struct codebook {
  uint16_t count[16];
  uint16_t first[16];
  uint16_t start[16];
  uint16_t ordered[288];
  uint16_t quick[quick_size];
  unsigned longest;

  constexpr bool build(const uint8_t* lengths, unsigned size,
                       bool allow_single, bool allow_empty = false) noexcept {
    for (auto& n : count) n = 0;
    for (auto& entry : quick) entry = 0;
    longest = 0;
    for (unsigned symbol = 0; symbol < size; ++symbol) {
      const auto length = lengths[symbol];
      if (!length) continue;
      if (length > longest) longest = length;
      ++count[length];
    }
    if (!longest) return allow_empty;

    int free_codes = 1;
    unsigned next[16]{};
    unsigned code{};
    unsigned offset{};
    for (unsigned length = 1; length <= longest; ++length) {
      free_codes = 2 * free_codes - count[length];
      if (free_codes < 0) return false;
      code = (code + count[length - 1]) << 1;
      first[length] = uint16_t(code);
      start[length] = uint16_t(offset);
      next[length] = offset;
      offset += count[length];
    }
    if (free_codes && (!allow_single || longest != 1)) return false;

    for (unsigned symbol = 0; symbol < size; ++symbol) {
      const auto length = lengths[symbol];
      if (!length) continue;
      const auto canonical = first[length] + next[length] - start[length];
      ordered[next[length]++] = uint16_t(symbol);
      if (length > quick_bits) continue;
      unsigned reverse{};
      for (unsigned i = 0; i < length; ++i)
        reverse = (reverse << 1) | ((canonical >> i) & 1);
      const auto entry = uint16_t((length << 9) | symbol);
      for (auto i = reverse; i < quick_size; i += 1u << length) quick[i] = entry;
    }
    return true;
  }

  bool take(bit_reader& reader, unsigned& symbol) const noexcept {
    if (!longest) return reader.reject(gzip_error::malformed);
    if (!reader.need(quick_bits)) return false;
    const unsigned entry = quick[reader.reservoir & (quick_size - 1)];
    if (entry) {
      symbol = entry & 511;
      reader.drop(entry >> 9);
      return true;
    }

    unsigned code{};
    for (unsigned length = 1; length <= longest; ++length) {
      unsigned next{};
      if (!reader.get(1, next)) return false;
      code = (code << 1) | next;
      const unsigned index = code - first[length];
      if (index < count[length]) {
        symbol = ordered[start[length] + index];
        return true;
      }
    }
    return reader.reject(gzip_error::malformed);
  }
};

struct fixed_trees {
  codebook literal{};
  codebook distance{};
  constexpr fixed_trees() noexcept {
    uint8_t literals[288]{};
    for (unsigned i = 0; i < 144; ++i) literals[i] = 8;
    for (unsigned i = 144; i < 256; ++i) literals[i] = 9;
    for (unsigned i = 256; i < 280; ++i) literals[i] = 7;
    for (unsigned i = 280; i < 288; ++i) literals[i] = 8;
    uint8_t distances[32]{};
    for (auto& length : distances) length = 5;
    (void)literal.build(literals, 288, false);
    (void)distance.build(distances, 32, false);
  }
};
constexpr fixed_trees fixed{};

struct decoder_tables {
  codebook literal;
  codebook distance;
  codebook length;
  uint8_t history[window_size];
};
static_assert(sizeof(decoder_tables) <= sizeof(gzip_workspace));
static_assert(alignof(decoder_tables) <= alignof(gzip_workspace));

bool read_header(bit_reader& reader) noexcept {
  uint32_t crc = ~uint32_t{0};
  const auto next = [&](unsigned& byte) noexcept {
    if (!reader.get(8, byte)) return false;
    crc = crc_byte(crc, byte);
    return true;
  };
  unsigned byte{}, flags{};
  if (!next(byte)) return false;
  if (byte != 31) return reader.reject(gzip_error::malformed);
  if (!next(byte)) return false;
  if (byte != 139) return reader.reject(gzip_error::malformed);
  if (!next(byte) || !next(flags)) return false;
  if (byte != 8 || (flags & 0xe0)) return reader.reject(gzip_error::malformed);
  for (unsigned i = 0; i < 6; ++i) if (!next(byte)) return false;

  if (flags & 4) {
    unsigned low{}, high{};
    if (!next(low) || !next(high)) return false;
    const auto length = low | (high << 8);
    for (unsigned i = 0; i < length; ++i) if (!next(byte)) return false;
  }
  constexpr unsigned text_fields[]{8, 16};
  for (unsigned field : text_fields) {
    if (!(flags & field)) continue;
    do { if (!next(byte)) return false; } while (byte);
  }
  if (flags & 2) {
    unsigned stored{};
    if (!reader.get(16, stored)) return false;
    if (stored != ((~crc) & 0xffff)) return reader.reject(gzip_error::malformed);
  }
  return true;
}

bool read_trees(bit_reader& reader, decoder_tables& tables) noexcept {
  unsigned literal_count{}, distance_count{}, length_count{};
  if (!reader.get(5, literal_count) || !reader.get(5, distance_count) ||
      !reader.get(4, length_count)) return false;
  literal_count += 257;
  distance_count += 1;
  length_count += 4;
  if (literal_count > 286 || distance_count > 30)
    return reader.reject(gzip_error::malformed);

  constexpr uint8_t order[]{16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
  uint8_t code_lengths[19]{};
  for (unsigned i = 0; i < length_count; ++i) {
    unsigned length{};
    if (!reader.get(3, length)) return false;
    code_lengths[order[i]] = uint8_t(length);
  }
  if (!tables.length.build(code_lengths, 19, false)) return reader.reject(gzip_error::malformed);

  uint8_t lengths[286 + 30];
  const unsigned total = literal_count + distance_count;
  for (unsigned used = 0; used < total;) {
    unsigned code{};
    if (!tables.length.take(reader, code)) return false;
    if (code < 16) {
      lengths[used++] = uint8_t(code);
      continue;
    }
    if (code == 16 && !used) return reader.reject(gzip_error::malformed);
    unsigned repeat{};
    if (!reader.get(code == 16 ? 2u : code == 17 ? 3u : 7u, repeat)) return false;
    repeat += code == 18 ? 11 : 3;
    if (repeat > total - used) return reader.reject(gzip_error::malformed);
    const auto value = code == 16 ? lengths[used - 1] : uint8_t{0};
    for (unsigned i = 0; i < repeat; ++i) lengths[used++] = value;
  }
  if (!lengths[256] || !tables.literal.build(lengths, literal_count, true) ||
      !tables.distance.build(lengths + literal_count, distance_count, true, true))
    return reader.reject(gzip_error::malformed);
  return true;
}

struct member_output {
  bit_reader& reader;
  decoder_tables& tables;
  span<uint8_t> buffer;
  gzip_metrics& metrics;
  uint64_t decoded{};
  size_t used{};
  size_t capacity{};
  uint32_t crc = ~uint32_t{0};

  void update_capacity() noexcept {
    const auto remaining = reader.limits.max_decoded_bytes - metrics.written_bytes;
    capacity = remaining < buffer.size() ? size_t(remaining) : buffer.size();
  }

  bool flush() noexcept {
    if (!reader.check_cancel()) return false;
    if (used && !reader.stream.write(reader.stream.context, {buffer.data, used}))
      return reader.reject(gzip_error::output_failed);
    metrics.written_bytes += used;
    used = 0;
    update_capacity();
    return true;
  }

  bool put(uint8_t byte) noexcept {
    if (used == capacity && (!flush() || !capacity)) return reader.reject(gzip_error::output_limit);
    tables.history[decoded & (window_size - 1)] = byte;
    ++decoded;
    buffer[used++] = byte;
    crc = crc_byte(crc, byte);
    return true;
  }
};

bool stored_block(bit_reader& reader, member_output& output) noexcept {
  reader.align_byte();
  unsigned length{}, inverse{};
  if (!reader.get(16, length) || !reader.get(16, inverse)) return false;
  if ((length ^ inverse) != 0xffff) return reader.reject(gzip_error::malformed);
  for (unsigned i = 0; i < length; ++i) {
    unsigned byte{};
    if (!reader.get(8, byte) || !output.put(uint8_t(byte))) return false;
  }
  return true;
}

bool coded_block(bit_reader& reader, member_output& output,
                 const codebook& literals, const codebook& distances) noexcept {
  constexpr uint16_t lengths[]{3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,
    35,43,51,59,67,83,99,115,131,163,195,227,258};
  for (;;) {
    unsigned code{};
    if (!literals.take(reader, code)) return false;
    if (code < 256) {
      if (!output.put(uint8_t(code))) return false;
      continue;
    }
    if (code == 256) return true;
    if (code > 285) return reader.reject(gzip_error::malformed);
    const unsigned index = code - 257;
    const unsigned width = index < 8 || index == 28 ? 0u : (index - 4) / 4;
    unsigned extra{};
    if (!reader.get(width, extra)) return false;
    const unsigned length = lengths[index] + extra;

    if (!distances.take(reader, code)) return false;
    if (code > 29) return reader.reject(gzip_error::malformed);
    const unsigned bits = code < 4 ? 0u : code / 2 - 1;
    if (!reader.get(bits, extra)) return false;
    const auto distance = code < 4 ? code + 1 : ((2u + (code & 1)) << bits) + 1 + extra;
    if (distance > output.decoded) return reader.reject(gzip_error::malformed);
    for (unsigned i = 0; i < length; ++i) {
      const auto byte = output.tables.history[(output.decoded - distance) & (window_size - 1)];
      if (!output.put(byte)) return false;
    }
  }
}

bool read_member(bit_reader& reader, decoder_tables& tables, span<uint8_t> buffer,
                 gzip_metrics& metrics) noexcept {
  if (!read_header(reader)) return false;
  member_output output{reader, tables, buffer, metrics};
  output.update_capacity();
  unsigned last{}, kind{};
  do {
    if (!reader.check_cancel() || !reader.get(1, last) || !reader.get(2, kind)) return false;
    switch (kind) {
      case 0: if (!stored_block(reader, output)) return false; break;
      case 1: if (!coded_block(reader, output, fixed.literal, fixed.distance)) return false; break;
      case 2:
        if (!read_trees(reader, tables) || !coded_block(reader, output, tables.literal, tables.distance))
          return false;
        break;
      default: return reader.reject(gzip_error::malformed);
    }
  } while (!last);

  reader.align_byte();
  // Two 16-bit reads keep shifts in get/drop below the reservoir width.
  unsigned crc_low{}, crc_high{}, size_low{}, size_high{};
  if (!reader.get(16, crc_low) || !reader.get(16, crc_high) ||
      !reader.get(16, size_low) || !reader.get(16, size_high)) return false;
  if ((uint32_t(crc_low) | (uint32_t(crc_high) << 16)) != ~output.crc ||
      (uint32_t(size_low) | (uint32_t(size_high) << 16)) != uint32_t(output.decoded))
    return reader.reject(gzip_error::malformed);
  if (!output.flush()) return false;
  ++metrics.completed_members;
  return true;
}

} // namespace

gzip_error read_gzip(gzip_stream stream, gzip_limits limits,
    span<const uint8_t> prefix, span<uint8_t> input, span<uint8_t> output,
    gzip_workspace& workspace, gzip_metrics& metrics) noexcept {
  metrics = {};
  if (!stream.read || !stream.write || !input.data || input.empty() || !output.data ||
      output.empty() || (!prefix.data && !prefix.empty())) return gzip_error::invalid_buffers;
  if (prefix.size() > limits.max_compressed_bytes) return gzip_error::input_limit;
  bit_reader reader{stream, limits, input, prefix, prefix.size()};
  if (!reader.check_cancel()) return reader.problem;
  auto* tables = ::new (static_cast<void*>(workspace.storage)) decoder_tables;
  do {
    if (!read_member(reader, *tables, output, metrics)) break;
  } while (reader.has_byte());
  metrics.consumed_bytes = reader.consumed();
  return reader.problem;
}

} // namespace ogi::io
