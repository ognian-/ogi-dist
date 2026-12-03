#pragma once

#include <ogi/interval.hpp>

namespace ogi::io {

enum class gzip_error : uint8_t {
  none, invalid_buffers, input_failed, output_failed, input_limit,
  output_limit, truncated, malformed, cancelled
};

struct gzip_limits {
  uint64_t max_compressed_bytes{~uint64_t{0}};
  uint64_t max_decoded_bytes{~uint64_t{0}};
};

struct gzip_stream {
  void* context{};
  // On success, report the bytes written into the span. Zero reports EOF.
  bool (*read)(void*, span<uint8_t>, size_t&) noexcept{};
  bool (*write)(void*, span<const uint8_t>) noexcept{};
  bool (*cancelled)(void*) noexcept{};
};

struct gzip_metrics {
  uint64_t consumed_bytes{};
  uint64_t written_bytes{};
  uint64_t completed_members{};
};

// Borrowed work area for the fixed 32 KiB history window and decode tables.
struct alignas(uint32_t) gzip_workspace {
  uint8_t storage[40 * 1024];
};

// Decode complete RFC 1952 members. Require valid headers, DEFLATE blocks and
// trailers. Concatenated members are accepted; any trailing data must start
// another valid member. A verified prefix is not implied by writes: a later
// checksum or I/O error can invalidate the stream. The caller owns publication.
// Read/write buffers and workspace must be disjoint; prefix may name the start
// of the read buffer. Callbacks run synchronously. No allocation or file I/O.
[[nodiscard]] gzip_error read_gzip(gzip_stream, gzip_limits,
    span<const uint8_t> prefix, span<uint8_t> input, span<uint8_t> output,
    gzip_workspace&, gzip_metrics&) noexcept;

} // namespace ogi::io
