#pragma once

#include <errno.h>
#include <limits.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <ogi/coro/buffer.hpp>
#include <ogi/expected.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// Scatter/gather metadata is copied into each fixed reactor operation record.
// Referenced bytes remain caller-owned.  Keeping this bound deliberately small
// makes both frame and reactor-record costs calculable; callers split wider
// vectors into explicit partial operations.
inline constexpr size_t maximum_io_vectors_per_operation = 8;

struct socket_address {
  ::sockaddr_storage storage{};
  ::socklen_t length{};

  [[nodiscard]] static expected<socket_address, resource_errc> try_copy(
      ::sockaddr const* address, ::socklen_t address_length) noexcept {
    if (!address || address_length == 0)
      return unexpected{resource_errc::invalid_region};
    if (static_cast<size_t>(address_length) > sizeof(::sockaddr_storage))
      return unexpected{resource_errc::insufficient_bytes};
    socket_address result{};
    __builtin_memcpy(&result.storage, address,
                     static_cast<size_t>(address_length));
    result.length = address_length;
    return result;
  }

  [[nodiscard]] constexpr bool valid() const noexcept {
    return length != 0 &&
           static_cast<size_t>(length) <= sizeof(::sockaddr_storage);
  }

  [[nodiscard]] ::sockaddr const* data() const noexcept {
    return reinterpret_cast<::sockaddr const*>(&storage);
  }

  [[nodiscard]] ::sockaddr* data() noexcept {
    return reinterpret_cast<::sockaddr*>(&storage);
  }

  [[nodiscard]] constexpr ::socklen_t size() const noexcept { return length; }

  [[nodiscard]] constexpr ::sa_family_t family() const noexcept {
    return valid() ? storage.ss_family : static_cast<::sa_family_t>(AF_UNSPEC);
  }
};

namespace detail {

struct io_vector_copy_error {
  int system_error{};
  resource_errc resource{resource_errc::none};
};

template <class Buffer>
[[nodiscard]] expected<size_t, io_vector_copy_error> try_copy_io_vectors(
    ::iovec* destination, size_t destination_capacity,
    span<Buffer const> buffers) noexcept {
  if (static_cast<size_t>(buffers.count) > destination_capacity ||
      static_cast<size_t>(buffers.count) > maximum_io_vectors_per_operation)
    return unexpected{
        io_vector_copy_error{EINVAL, resource_errc::capacity_exhausted}};
  if (buffers.count != 0 && (!destination || !buffers.data))
    return unexpected{
        io_vector_copy_error{EFAULT, resource_errc::invalid_region}};

  size_t total = 0;
  for (size_t i = 0; i < static_cast<size_t>(buffers.count); ++i) {
    auto length = static_cast<size_t>(buffers.data[i].count);
    if (length != 0 && !buffers.data[i].data)
      return unexpected{
          io_vector_copy_error{EFAULT, resource_errc::invalid_region}};
    if (length > static_cast<size_t>(SSIZE_MAX) - total)
      return unexpected{
          io_vector_copy_error{EINVAL, resource_errc::arithmetic_overflow}};
    destination[i].iov_base =
        const_cast<void*>(static_cast<void const*>(buffers.data[i].data));
    destination[i].iov_len = length;
    total += length;
  }
  return total;
}

// A struct instead of a pointer/union keeps native object lifetimes ordinary.
// Only one family is active for an operation, but reserving both fixed payloads
// keeps every operation slot the same size and avoids dynamic metadata.
struct native_io_operation_payload {
  ::sockaddr_storage address{};
  ::iovec vectors[maximum_io_vectors_per_operation]{};
};

}  // namespace detail

}  // namespace ogi
