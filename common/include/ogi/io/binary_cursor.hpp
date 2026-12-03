#pragma once
#include <ogi/interval.hpp>

namespace ogi::io {

enum class binary_cursor_mode : uint8_t { read, write, measure };
enum class binary_cursor_error : uint8_t {
  none, invalid_arguments, limit, truncated, unavailable, sink, trailer, trailing
};

struct binary_slice {
  const uint8_t* data{};
  size_t size{};
  uint64_t offset{};
};
struct binary_sink {
  void* context{};
  bool (*write)(void*,span<const uint8_t>) noexcept{};
};

// Allocation-free borrowed byte transport. Input and synchronous sink context
// outlive this immovable cursor and every returned slice. No descriptor,
// buffering, budget, schema or implicit destruction action is owned here.
class binary_cursor {
  binary_cursor_mode mode_{};
  binary_slice input_{};
  binary_sink sink_{};
  uint64_t limit_{},position_{},hash_{};
  binary_cursor_error terminal_{};
 public:
  binary_cursor(binary_slice input,uint64_t byte_limit) noexcept;
  binary_cursor(binary_cursor_mode mode,uint64_t byte_limit,binary_sink sink={}) noexcept;
  ~binary_cursor() noexcept;
  binary_cursor(const binary_cursor&) = delete;
  binary_cursor& operator=(const binary_cursor&) = delete;
  binary_cursor(binary_cursor&&) = delete;
  binary_cursor& operator=(binary_cursor&&) = delete;

  // Pure bounds check: terminal error, uint64/cap limit, then input truncation.
  // Callers may preserve their own work charging between this and transfer.
  [[nodiscard]] binary_cursor_error preflight(uint64_t count) const noexcept;
  // Read replaces the slice only on success; measure inspects no payload.
  // Write hashes before one sink call and advances only after success. A sink
  // rejection is terminal: its accepted prefix must never be replayed.
  [[nodiscard]] binary_cursor_error raw(binary_slice&) noexcept;
  [[nodiscard]] binary_cursor_error fixed16(uint16_t&) noexcept;
  [[nodiscard]] binary_cursor_error fixed64(uint64_t&) noexcept;
  // Read-only, without I/O charging or hashing; terminal error precedes mode.
  [[nodiscard]] binary_cursor_error skip(uint64_t count,binary_slice&) noexcept;
  [[nodiscard]] binary_cursor_error complete() const noexcept;
  [[nodiscard]] binary_cursor_mode mode() const noexcept;
  [[nodiscard]] binary_cursor_error terminal_error() const noexcept;
  [[nodiscard]] uint64_t position() const noexcept;
  [[nodiscard]] uint64_t offset() const noexcept;
  [[nodiscard]] uint64_t remaining() const noexcept;
  [[nodiscard]] uint64_t hash() const noexcept;
};

inline constexpr size_t binary_trailer_size=24;
inline constexpr size_t binary_marker_size=8;
struct binary_trailer { uint8_t bytes[binary_trailer_size]{}; };
struct binary_frame { binary_slice body{};uint64_t expected_hash{}; };
// Staged length/hash/marker framing only. Inspection borrows the body but does
// not hash or verify its contents; callers retain their own metered scan.
[[nodiscard]] binary_cursor_error make_binary_trailer(
  uint64_t body_bytes,uint64_t body_hash,span<const uint8_t> marker,
  binary_trailer& output) noexcept;
[[nodiscard]] binary_cursor_error inspect_binary_trailer(
  binary_slice archive,span<const uint8_t> marker,binary_frame& output) noexcept;

} // namespace ogi::io
