#include <ogi/io/gzip_reader.hpp>

#include <stdio.h>
#include <stdlib.h>

using namespace ogi;
using namespace ogi::io;

namespace {

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "gzip line %d: %s\n", __LINE__, #expr); abort(); } } while (false)

// Frozen, independently encoded vectors. The optional-header vector extends
// the stored stream with FEXTRA, FNAME, FCOMMENT and a verified CRC16.
constexpr uint8_t stored[]{
  0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x04,0x03,0x01,0x05,0x00,0xfa,0xff,0x00,
  0x1f,0xff,0x01,0x4d,0x55,0x88,0xb6,0x61,0x05,0x00,0x00,0x00,
};
constexpr uint8_t optional_header[]{
  0x1f,0x8b,0x08,0x1e,0x00,0x00,0x00,0x00,0x04,0x03,0x05,0x00,0x4f,0x47,0x01,0x00,
  0x7f,0x6e,0x61,0x6d,0x65,0x00,0x63,0x6f,0x6d,0x6d,0x65,0x6e,0x74,0x00,0x30,0xbf,
  0x01,0x05,0x00,0xfa,0xff,0x00,0x1f,0xff,0x01,0x4d,0x55,0x88,0xb6,0x61,0x05,0x00,
  0x00,0x00,
};
constexpr uint8_t fixed[]{
  0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x04,0x03,0x4b,0x4c,0x4a,0x1c,0x85,0xa3,
  0x70,0x14,0x8e,0xc2,0x51,0x48,0x47,0x08,0x00,0x5e,0x6a,0x1e,0x9f,0x78,0x05,0x00,
  0x00,
};
constexpr uint8_t dynamic[]{
  0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x02,0xff,0xed,0xc7,0x47,0x01,0x00,0x20,
  0x10,0x00,0xa0,0x73,0xcf,0xfe,0x79,0x0d,0x22,0xfc,0x88,0x94,0x4b,0x6d,0x7d,0xcc,
  0xb5,0xcf,0x0d,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,
  0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,
  0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,
  0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,
  0x11,0x11,0x11,0x91,0x3f,0xf3,0x00,0x26,0x57,0x95,0x85,0x08,0x84,0x00,0x00,
};
// Both the literal and the end-of-block code are ten bits. There are no
// distances. The dynamic codebook describes 246 zeros via repeat code 18.
constexpr uint8_t long_codes[]{
  0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0x05,0xc0,0x41,0x92,0x24,0x49,
  0x92,0x24,0x41,0x24,0x16,0x35,0x8f,0xac,0xff,0x7f,0xb8,0xe0,0xbf,0xff,0x01,0x29,
  0x57,0xde,0xab,0x01,0x00,0x00,0x00,
};
constexpr uint8_t invalid_distance[]{
  0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0x03,0x02,0x00,0x00,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,
};
constexpr uint8_t empty[]{
  0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x03,0x03,0x00,0x00,0x00,0x00,0x00,
  0x00,0x00,0x00,0x00,
};
constexpr uint8_t raw[]{0,31,255,1,77};

struct harness {
  span<const uint8_t> encoded{};
  size_t offset{};
  size_t stride{1};
  size_t output_count{};
  size_t cancel_after{~size_t{0}};
  bool fail_read{}, fail_write{};
  uint8_t decoded[34000];
  gzip_metrics metrics{};

  gzip_error run(span<const uint8_t> source, gzip_limits limits = {}, size_t prefix_size = 2) {
    uint8_t input[128];
    uint8_t output[127];
    gzip_workspace workspace;
    encoded = source;
    output_count = 0;
    offset = source.size() < prefix_size ? source.size() : prefix_size;
    for (size_t i = 0; i < offset; ++i) input[i] = source[i];
    return read_gzip({this, receive, send, cancelled}, limits,
        {input, offset}, {input, sizeof input}, {output, sizeof output}, workspace, metrics);
  }

  static bool receive(void* context, span<uint8_t> buffer, size_t& count) noexcept {
    auto& h = *static_cast<harness*>(context);
    if (h.fail_read) return false;
    count = h.encoded.size() - h.offset;
    if (count > buffer.size()) count = buffer.size();
    if (count > h.stride) count = h.stride;
    for (size_t i = 0; i < count; ++i) buffer[i] = h.encoded[h.offset++];
    return true;
  }

  static bool send(void* context, span<const uint8_t> buffer) noexcept {
    auto& h = *static_cast<harness*>(context);
    if (h.fail_write || buffer.size() > sizeof h.decoded - h.output_count) return false;
    for (const auto byte : buffer) h.decoded[h.output_count++] = byte;
    return true;
  }

  static bool cancelled(void* context) noexcept {
    const auto& h = *static_cast<harness*>(context);
    return h.output_count >= h.cancel_after;
  }
};

template<size_t N>
void checked_stream(harness& h, const uint8_t (&encoded)[N], size_t size) {
  CHECK(h.run({encoded, N}) == gzip_error::none);
  CHECK(h.output_count == size && h.metrics.written_bytes == size);
  CHECK(h.metrics.completed_members == 1 && h.metrics.consumed_bytes == N);
}

void valid_streams() {
  harness h;
  checked_stream(h, stored, sizeof raw);
  for (size_t i = 0; i < sizeof raw; ++i) CHECK(h.decoded[i] == raw[i]);
  checked_stream(h, optional_header, sizeof raw);
  for (size_t i = 0; i < sizeof raw; ++i) CHECK(h.decoded[i] == raw[i]);
  checked_stream(h, fixed, 1400);
  for (size_t i = 0; i < 1400; ++i) CHECK(h.decoded[i] == (i % 2 ? 'b' : 'a'));
  checked_stream(h, dynamic, 33800);
  for (size_t i = 0; i < 33800; ++i) CHECK(h.decoded[i] == i % 13);
  checked_stream(h, long_codes, 1);
  CHECK(h.decoded[0] == 9);
  checked_stream(h, empty, 0);

  uint8_t joined[sizeof stored + sizeof empty + sizeof dynamic];
  size_t position{};
  for (const auto byte : stored) joined[position++] = byte;
  for (const auto byte : empty) joined[position++] = byte;
  for (const auto byte : dynamic) joined[position++] = byte;
  h.stride = 67;
  CHECK(h.run({joined, sizeof joined}, {sizeof joined, sizeof raw + 33800}, 0) == gzip_error::none);
  CHECK(h.metrics.completed_members == 3 && h.metrics.consumed_bytes == sizeof joined);
  CHECK(h.output_count == sizeof raw + 33800);
  for (size_t i = 0; i < sizeof raw; ++i) CHECK(h.decoded[i] == raw[i]);
  for (size_t i = 0; i < 33800; ++i) CHECK(h.decoded[i + sizeof raw] == i % 13);
}

void invalid_streams() {
  harness h;
  CHECK(h.run({invalid_distance, sizeof invalid_distance}) == gzip_error::malformed);
  for (size_t cut = 0; cut < sizeof dynamic; ++cut)
    CHECK(h.run({dynamic, cut}) == gzip_error::truncated);

  uint8_t copy[sizeof optional_header + 1];
  for (size_t i = 0; i < sizeof optional_header; ++i) copy[i] = optional_header[i];
  copy[sizeof optional_header] = 0;
  CHECK(h.run({copy, sizeof copy}) == gzip_error::malformed);
  CHECK(h.metrics.completed_members == 1);
  constexpr size_t corrupt_positions[]{3, 30, 35, sizeof optional_header - 8, sizeof optional_header - 4};
  for (const auto index : corrupt_positions) {
    const auto saved = copy[index];
    copy[index] ^= 0x80;
    CHECK(h.run({copy, sizeof optional_header}) == gzip_error::malformed);
    CHECK(h.metrics.completed_members == 0);
    copy[index] = saved;
  }
}

void bounded_streams() {
  harness h;
  CHECK(h.run({stored, sizeof stored}, {sizeof stored - 1, 5}) == gzip_error::input_limit);
  CHECK(h.run({stored, sizeof stored}, {sizeof stored, 4}) == gzip_error::output_limit);
  CHECK(h.output_count == 4 && h.metrics.completed_members == 0);
  CHECK(h.run({empty, sizeof empty}, {sizeof empty, 0}) == gzip_error::none);
  h.fail_read = true;
  CHECK(h.run({stored, sizeof stored}) == gzip_error::input_failed);
  h.fail_read = false;
  h.fail_write = true;
  CHECK(h.run({fixed, sizeof fixed}) == gzip_error::output_failed);
  CHECK(!h.metrics.written_bytes);
  h.fail_write = false;
  h.cancel_after = 127;
  CHECK(h.run({dynamic, sizeof dynamic}) == gzip_error::cancelled);
  CHECK(h.output_count == 127 && h.metrics.completed_members == 0);
}

} // namespace

int main() {
  valid_streams();
  invalid_streams();
  bounded_streams();
}
