#if !defined(__FreeBSD__) && !defined(__linux__)
int main() { return 0; }
#else

#define OGI_CORO_REACTOR_TEST_HOOKS 1

#include <ogi/type_traits.hpp>

#include <arpa/inet.h>
#include <coroutine>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <new>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/async_fd.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/utility.hpp>

namespace m = ogi;

static m::size_t global_allocations{};

static void* counted_allocate(m::size_t bytes) {
  __atomic_fetch_add(&global_allocations, m::size_t{1}, __ATOMIC_RELAXED);
  auto* value = ::malloc(bytes == 0 ? m::size_t{1} : bytes);
  if (!value) ::abort();
  return value;
}

static void* counted_aligned_allocate(m::size_t bytes, m::size_t alignment) {
  __atomic_fetch_add(&global_allocations, m::size_t{1}, __ATOMIC_RELAXED);
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* value = nullptr;
  if (::posix_memalign(&value, alignment, bytes == 0 ? m::size_t{1} : bytes) !=
      0)
    ::abort();
  return value;
}

void* operator new(m::size_t bytes) { return counted_allocate(bytes); }
void* operator new[](m::size_t bytes) { return counted_allocate(bytes); }
void* operator new(m::size_t bytes, const std::nothrow_t&) noexcept {
  return counted_allocate(bytes);
}
void* operator new[](m::size_t bytes, const std::nothrow_t&) noexcept {
  return counted_allocate(bytes);
}
void* operator new(m::size_t bytes, std::align_val_t alignment) {
  return counted_aligned_allocate(bytes, static_cast<m::size_t>(alignment));
}
void* operator new[](m::size_t bytes, std::align_val_t alignment) {
  return counted_aligned_allocate(bytes, static_cast<m::size_t>(alignment));
}
void* operator new(m::size_t bytes, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  return counted_aligned_allocate(bytes, static_cast<m::size_t>(alignment));
}
void* operator new[](m::size_t bytes, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  return counted_aligned_allocate(bytes, static_cast<m::size_t>(alignment));
}

void operator delete(void* value) noexcept { ::free(value); }
void operator delete[](void* value) noexcept { ::free(value); }
void operator delete(void* value, m::size_t) noexcept { ::free(value); }
void operator delete[](void* value, m::size_t) noexcept { ::free(value); }
void operator delete(void* value, std::align_val_t) noexcept { ::free(value); }
void operator delete[](void* value, std::align_val_t) noexcept {
  ::free(value);
}
void operator delete(void* value, m::size_t, std::align_val_t) noexcept {
  ::free(value);
}
void operator delete[](void* value, m::size_t, std::align_val_t) noexcept {
  ::free(value);
}

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return false;                                    \
    }                                                  \
  } while (0)

static m::uint64_t monotonic_nanoseconds() noexcept {
  ::timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
  return static_cast<m::uint64_t>(value.tv_sec) * 1'000'000'000u +
         static_cast<m::uint64_t>(value.tv_nsec);
}

static bool wait_until(m::size_t* value, m::size_t target,
                       m::uint64_t timeout_ns = 5'000'000'000u) noexcept {
  auto start = monotonic_nanoseconds();
  for (;;) {
    if (m::atomic_load(value, m::memory_order::acquire) >= target) return true;
    auto now = monotonic_nanoseconds();
    if (start != 0 && now >= start && now - start >= timeout_ns) return false;
    ::usleep(100);
  }
}

static bool wait_for_operation_count(
    m::io_reactor& reactor, m::size_t target,
    m::uint64_t timeout_ns = 5'000'000'000u) noexcept {
  auto start = monotonic_nanoseconds();
  for (;;) {
    if (reactor.operation_pool_snapshot().current == target) return true;
    auto now = monotonic_nanoseconds();
    if (start != 0 && now >= start && now - start >= timeout_ns) return false;
    ::usleep(100);
  }
}

static bool wait_for_backend_registration_count(
    m::io_reactor& reactor, m::size_t target,
    m::uint64_t timeout_ns = 5'000'000'000u) noexcept {
  auto start = monotonic_nanoseconds();
  for (;;) {
    if (reactor.backend_registry_snapshot().current == target) return true;
    auto now = monotonic_nanoseconds();
    if (start != 0 && now >= start && now - start >= timeout_ns) return false;
    ::usleep(100);
  }
}

static bool write_until_would_block(int fd) noexcept {
  char bytes[4096]{};
  for (;;) {
    errno = 0;
    auto written = ::write(fd, bytes, sizeof(bytes));
    if (written > 0) continue;
    if (written == 0) return false;
    if (errno == EINTR) continue;
    return errno == EAGAIN || errno == EWOULDBLOCK;
  }
}

static bool configure_nonblocking_cloexec(int fd) noexcept {
  errno = 0;
  int status = ::fcntl(fd, F_GETFL, 0);
  if (status < 0) return false;
  if ((status & O_NONBLOCK) == 0 &&
      ::fcntl(fd, F_SETFL, status | O_NONBLOCK) != 0)
    return false;

  errno = 0;
  int descriptor_flags = ::fcntl(fd, F_GETFD, 0);
  if (descriptor_flags < 0) return false;
  return (descriptor_flags & FD_CLOEXEC) != 0 ||
         ::fcntl(fd, F_SETFD, descriptor_flags | FD_CLOEXEC) == 0;
}

struct native_listener {
  int fd = -1;
  m::socket_address address{};
};

static bool make_listener(native_listener* result) noexcept {
  if (!result) return false;
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return false;
  if (!configure_nonblocking_cloexec(fd)) {
    (void)::close(fd);
    return false;
  }

  int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  ::sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (::bind(fd, reinterpret_cast< ::sockaddr*>(&address), sizeof(address)) !=
          0 ||
      ::listen(fd, 16) != 0) {
    (void)::close(fd);
    return false;
  }

  ::socklen_t length = sizeof(address);
  if (::getsockname(fd, reinterpret_cast< ::sockaddr*>(&address), &length) !=
      0) {
    (void)::close(fd);
    return false;
  }
  auto copied = m::socket_address::try_copy(
      reinterpret_cast< ::sockaddr const*>(&address), length);
  if (!copied) {
    (void)::close(fd);
    return false;
  }
  result->fd = fd;
  result->address = *copied;
  return true;
}

static int make_stream_socket() noexcept {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  if (!configure_nonblocking_cloexec(fd)) {
    (void)::close(fd);
    return -1;
  }
  return fd;
}

static bool move_native_fd_to(int* source, int target) noexcept {
  if (!source || *source < 0 || target < 0) return false;
  if (*source == target) return true;
  errno = 0;
  int moved = ::dup2(*source, target);
  if (moved != target) return false;
  (void)::close(*source);
  *source = target;
  return configure_nonblocking_cloexec(target);
}

static bool connect_native(int fd, m::socket_address const& address) noexcept {
  for (;;) {
    errno = 0;
    if (::connect(fd, address.data(), address.size()) == 0) return true;
    int ec = errno;
    if (ec == EINTR) continue;
    if (ec == EISCONN) return true;
    if (ec != EINPROGRESS && ec != EALREADY && ec != EWOULDBLOCK) return false;

    ::timespec pause{0, 100'000};
    (void)::nanosleep(&pause, nullptr);
  }
}

struct validation_record {
  int invalid_address_ec = -1;
  m::resource_errc invalid_address_resource = m::resource_errc::none;
  int too_many_ec = -1;
  m::resource_errc too_many_resource = m::resource_errc::none;
  int invalid_buffer_ec = -1;
  m::resource_errc invalid_buffer_resource = m::resource_errc::none;
  int overflow_ec = -1;
  m::resource_errc overflow_resource = m::resource_errc::none;
  m::size_t done = 0;
};

static m::task<void, m::io_trait> validation_task(m::async_file_descriptor* fd,
                                                  validation_record* record) {
  auto invalid = co_await fd->connect(m::socket_address{});
  record->invalid_address_ec = invalid.ec;
  record->invalid_address_resource = invalid.resource;

  m::mutable_buffer too_many[m::maximum_io_vectors_per_operation + 1]{};
  auto many =
      co_await fd->readv({too_many, m::maximum_io_vectors_per_operation + 1});
  record->too_many_ec = many.ec;
  record->too_many_resource = many.resource;

  m::mutable_buffer invalid_buffers[1]{{nullptr, 1}};
  auto bad = co_await fd->readv({invalid_buffers, 1});
  record->invalid_buffer_ec = bad.ec;
  record->invalid_buffer_resource = bad.resource;

  m::byte byte{};
  m::const_buffer overflowing[2]{{&byte, static_cast<m::size_t>(SSIZE_MAX)},
                                 {&byte, 1}};
  auto overflow = co_await fd->writev({overflowing, 2});
  record->overflow_ec = overflow.ec;
  record->overflow_resource = overflow.resource;
  m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
}

static bool test_validation() {
  m::io_reactor reactor;
  m::stop_source stop;
  m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                stop.get_token(), nullptr};
  int sockets[2] = {-1, -1};
  CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
        "validation socketpair");
  CHECK(configure_nonblocking_cloexec(sockets[0]),
        "validation first socket configured");
  CHECK(configure_nonblocking_cloexec(sockets[1]),
        "validation second socket configured");
  m::async_file_descriptor fd{reactor, sockets[0]};
  validation_record record{};
  m::spawn_detached(reactor, env,
                    [&] { return validation_task(&fd, &record); });
  CHECK(wait_until(&record.done, 1), "validation task completed");
  CHECK(record.invalid_address_ec == EINVAL &&
            record.invalid_address_resource == m::resource_errc::invalid_region,
        "invalid address is typed");
  CHECK(record.too_many_ec == EINVAL &&
            record.too_many_resource == m::resource_errc::capacity_exhausted,
        "too many vectors are typed");
  CHECK(record.invalid_buffer_ec == EFAULT &&
            record.invalid_buffer_resource == m::resource_errc::invalid_region,
        "invalid vector data is typed");
  CHECK(record.overflow_ec == EINVAL &&
            record.overflow_resource == m::resource_errc::arithmetic_overflow,
        "vector length overflow is typed");
  CHECK(reactor.operation_pool_snapshot().high_water == 0,
        "validation failures consume no operation slot");
  fd.reset();
  (void)::close(sockets[1]);
  reactor.stop();
  return true;
}

struct release_gate {
  std::coroutine_handle<>* continuation = nullptr;
  m::size_t* ready = nullptr;

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) const noexcept {
    *continuation = h;
    m::atomic_store(ready, m::size_t{1}, m::memory_order::release);
  }
  void await_resume() const noexcept {}
};

struct roundtrip_record {
  std::coroutine_handle<> continuation{};
  m::size_t ready = 0;
  m::size_t done = 0;
  int connect_ec = -1;
  int accept_ec = -1;
  int write_ec = -1;
  int read_ec = -1;
  m::size_t written = 0;
  m::size_t read = 0;
  m::size_t accepted_nonblocking = 0;
  m::size_t accepted_cloexec = 0;
  m::size_t peer_family_ok = 0;
  char first[2]{};
  char second[3]{};
  char read_decoy[5]{};
};

static char roundtrip_first[2] = {'o', 'g'};
static char roundtrip_second[3] = {'i', '!', '!'};
static char roundtrip_write_decoy[5] = {'x', 'x', 'x', 'x', 'x'};

static m::task<void, m::io_trait> roundtrip_task(
    m::async_file_descriptor* listener, m::async_file_descriptor* client,
    m::socket_address address, roundtrip_record* record) {
  co_await release_gate{&record->continuation, &record->ready};

  auto connected = co_await client->connect(address);
  record->connect_ec = connected.ec;
  if (!connected) {
    m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
    co_return;
  }

  auto accepted = co_await listener->accept();
  record->accept_ec = accepted.ec;
  if (!accepted) {
    m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
    co_return;
  }

  int status = ::fcntl(accepted.descriptor.native_handle(), F_GETFL, 0);
  int descriptor_flags =
      ::fcntl(accepted.descriptor.native_handle(), F_GETFD, 0);
  record->accepted_nonblocking =
      status >= 0 && (status & O_NONBLOCK) != 0 ? 1 : 0;
  record->accepted_cloexec =
      descriptor_flags >= 0 && (descriptor_flags & FD_CLOEXEC) != 0 ? 1 : 0;
  record->peer_family_ok = accepted.peer.family() == AF_INET ? 1 : 0;

  m::const_buffer outgoing[2]{
      {reinterpret_cast<m::byte const*>(roundtrip_first),
       sizeof(roundtrip_first)},
      {reinterpret_cast<m::byte const*>(roundtrip_second),
       sizeof(roundtrip_second)}};
  auto write_operation = client->writev({outgoing, 2});
  outgoing[0] = {reinterpret_cast<m::byte const*>(roundtrip_write_decoy), 2};
  outgoing[1] = {reinterpret_cast<m::byte const*>(roundtrip_write_decoy + 2),
                 3};
  auto written = co_await m::move(write_operation);
  record->write_ec = written.ec;
  if (written) record->written = written.get<0>();

  m::mutable_buffer incoming[2]{
      {reinterpret_cast<m::byte*>(record->first), sizeof(record->first)},
      {reinterpret_cast<m::byte*>(record->second), sizeof(record->second)}};
  auto read_operation = accepted.descriptor.readv({incoming, 2});
  incoming[0] = {reinterpret_cast<m::byte*>(record->read_decoy), 2};
  incoming[1] = {reinterpret_cast<m::byte*>(record->read_decoy + 2), 3};
  auto read = co_await m::move(read_operation);
  record->read_ec = read.ec;
  if (read) record->read = read.get<0>();

  accepted.descriptor.reset();
  m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
}

static bool test_connect_accept_and_metadata_copy() {
  native_listener native{};
  CHECK(make_listener(&native), "roundtrip listener created");
  int client_native = make_stream_socket();
  CHECK(client_native >= 0, "roundtrip client created");

  m::io_reactor_options options{};
  options.descriptor_capacity = 4;
  options.operation_capacity = 4;
  m::io_reactor reactor{options};
  m::stop_source stop;
  m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                stop.get_token(), nullptr};
  m::async_file_descriptor listener{reactor, native.fd};
  m::async_file_descriptor client{reactor, client_native};
  roundtrip_record record{};

  m::spawn_detached(reactor, env, [&] {
    return roundtrip_task(&listener, &client, native.address, &record);
  });
  CHECK(wait_until(&record.ready, 1), "roundtrip reached release gate");
  auto allocation_baseline =
      __atomic_load_n(&global_allocations, __ATOMIC_ACQUIRE);
  reactor.post(record.continuation);
  CHECK(wait_until(&record.done, 1), "roundtrip completed");
  CHECK(__atomic_load_n(&global_allocations, __ATOMIC_ACQUIRE) ==
            allocation_baseline,
        "socket operations allocate no global backing");
  CHECK(record.connect_ec == 0, "async connect succeeded");
  CHECK(record.accept_ec == 0, "async accept succeeded");
  CHECK(record.accepted_nonblocking == 1, "accepted descriptor is nonblocking");
  CHECK(record.accepted_cloexec == 1, "accepted descriptor is close-on-exec");
  CHECK(record.peer_family_ok == 1, "accepted peer address copied");
  CHECK(record.write_ec == 0 && record.written == 5,
        "writev completed one full small transfer");
  CHECK(record.read_ec == 0 && record.read == 5,
        "readv completed one full small transfer");
  CHECK(::memcmp(record.first, "og", 2) == 0 &&
            ::memcmp(record.second, "i!!", 3) == 0,
        "copied vector metadata retained original destinations");
  CHECK(::memcmp(record.read_decoy, "\0\0\0\0\0", 5) == 0,
        "mutated vector metadata was not observed");
  auto plan = reactor.resource_plan();
  CHECK(
      plan.socket_operation_records == options.operation_capacity &&
          plan.operation_record_bytes >=
              sizeof(m::detail::native_io_operation_payload) &&
          plan.scatter_gather_vectors_per_operation ==
              m::maximum_io_vectors_per_operation &&
          plan.socket_address_bytes_per_operation == sizeof(::sockaddr_storage),
      "socket resources published in reactor plan");
  listener.reset();
  client.reset();
  reactor.stop();
  return true;
}

struct accept_record {
  m::socket_accept_result result{};
  m::size_t done = 0;
};

static m::task<void, m::io_trait> accept_task(
    m::async_file_descriptor* listener, accept_record* record) {
  record->result = co_await listener->accept();
  m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
}

static bool test_would_block_cancel_and_stop() {
  native_listener native{};
  CHECK(make_listener(&native), "cancel listener created");
  m::io_reactor_options options{};
  options.descriptor_capacity = 3;
  options.operation_capacity = 2;
  m::io_reactor reactor{options};
  m::stop_source stop;
  m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                stop.get_token(), nullptr};
  m::async_file_descriptor listener{reactor, native.fd};
  accept_record record{};
  m::spawn_detached(reactor, env,
                    [&] { return accept_task(&listener, &record); });
  CHECK(wait_for_backend_registration_count(reactor, 1),
        "would-block accept remains pending");
  CHECK(reactor.descriptor_pool_snapshot().current == 2,
        "pending accept reserves descriptor state");
  CHECK(listener.cancel_read(), "pending accept cancellation requested");
  CHECK(wait_until(&record.done, 1), "cancelled accept completed");
  CHECK(record.result.ec == ECANCELED &&
            record.result.resource == m::resource_errc::none &&
            !record.result.descriptor,
        "cancelled accept has unambiguous ownership");
  CHECK(wait_for_operation_count(reactor, 0),
        "cancelled accept operation released");
  CHECK(reactor.descriptor_pool_snapshot().current == 1,
        "cancelled accept descriptor reservation released");
  listener.reset();
  reactor.stop();
  return true;
}

struct transfer_record {
  int ec = -1;
  m::size_t bytes = 0;
  m::size_t done = 0;
};

static char partial_first[131072]{};
static char partial_second[131072]{};

static m::task<void, m::io_trait> partial_write_task(
    m::async_file_descriptor* fd, transfer_record* record) {
  m::const_buffer buffers[2]{
      {reinterpret_cast<m::byte const*>(partial_first), sizeof(partial_first)},
      {reinterpret_cast<m::byte const*>(partial_second),
       sizeof(partial_second)}};
  auto result = co_await fd->writev({buffers, 2});
  record->ec = result.ec;
  if (result) record->bytes = result.get<0>();
  m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
}

static m::task<void, m::io_trait> eof_read_task(m::async_file_descriptor* fd,
                                                transfer_record* record) {
  char first[2]{};
  char second[2]{};
  m::mutable_buffer buffers[2]{
      {reinterpret_cast<m::byte*>(first), sizeof(first)},
      {reinterpret_cast<m::byte*>(second), sizeof(second)}};
  auto result = co_await fd->readv({buffers, 2});
  record->ec = result.ec;
  if (result) record->bytes = result.get<0>();
  m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
}

static m::task<void, m::io_trait> connect_task(m::async_file_descriptor* fd,
                                               m::socket_address address,
                                               transfer_record* record) {
  auto result = co_await fd->connect(address);
  record->ec = result.ec;
  m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
}

static bool test_partial_and_peer_close() {
  {
    int sockets[2] = {-1, -1};
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "partial socketpair");
    CHECK(configure_nonblocking_cloexec(sockets[0]),
          "partial sender configured");
    CHECK(configure_nonblocking_cloexec(sockets[1]),
          "partial receiver configured");
    int send_buffer = 4096;
    CHECK(::setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &send_buffer,
                       sizeof(send_buffer)) == 0,
          "partial send buffer bounded");
    m::io_reactor reactor;
    m::stop_source stop;
    m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                  stop.get_token(), nullptr};
    m::async_file_descriptor sender{reactor, sockets[0]};
    transfer_record record{};
    m::spawn_detached(reactor, env,
                      [&] { return partial_write_task(&sender, &record); });
    CHECK(wait_until(&record.done, 1), "partial writev completed");
    CHECK(record.ec == 0 && record.bytes > 0 &&
              record.bytes < sizeof(partial_first) + sizeof(partial_second),
          "writev reports one partial syscall without retry loop");
    sender.reset();
    (void)::close(sockets[1]);
    reactor.stop();
  }

  {
    int sockets[2] = {-1, -1};
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "peer-close socketpair");
    CHECK(configure_nonblocking_cloexec(sockets[0]),
          "peer-close reader configured");
    CHECK(configure_nonblocking_cloexec(sockets[1]),
          "peer-close writer configured");
    m::io_reactor reactor;
    m::stop_source stop;
    m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                  stop.get_token(), nullptr};
    m::async_file_descriptor reader{reactor, sockets[0]};
    transfer_record record{};
    m::spawn_detached(reactor, env,
                      [&] { return eof_read_task(&reader, &record); });
    CHECK(wait_for_backend_registration_count(reactor, 1),
          "readv waits before peer close");
    (void)::close(sockets[1]);
    CHECK(wait_until(&record.done, 1), "peer-close readv completed");
    CHECK(record.ec == 0 && record.bytes == 0,
          "peer close is successful zero-byte readv");
    reader.reset();
    reactor.stop();
  }
  return true;
}

static bool test_connect_and_vector_cancellation() {
  {
    native_listener native{};
    CHECK(make_listener(&native), "connect cancellation listener created");
    int client_native = make_stream_socket();
    CHECK(client_native >= 0, "connect cancellation client created");
    m::io_reactor reactor;
    m::stop_source stop;
    m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                  stop.get_token(), nullptr};
    m::async_file_descriptor client{reactor, client_native};
    m::detail::async_fd_setup_pause_hook hook{};
    hook.fd = client.native_handle();
#if defined(__FreeBSD__)
    hook.filter = EVFILT_WRITE;
#else
    hook.slot_key = m::detail::linux_io_operation_slot_key::write;
#endif
    m::atomic_store(&m::detail::async_fd_setup_pause_hook_ptr, &hook,
                    m::memory_order::release);
    transfer_record record{};
    m::spawn_detached(reactor, env, [&] {
      return connect_task(&client, native.address, &record);
    });
    CHECK(wait_until(&hook.entered, 1),
          "connect cancellation reached setup pause");
    bool requested = client.cancel_write();
    m::atomic_store(&hook.release, m::size_t{1}, m::memory_order::release);
    CHECK(wait_until(&record.done, 1), "connect cancellation completed");
    m::atomic_store(&m::detail::async_fd_setup_pause_hook_ptr,
                    static_cast<m::detail::async_fd_setup_pause_hook*>(nullptr),
                    m::memory_order::release);
    CHECK(requested && record.ec == ECANCELED,
          "connect cancellation wins before native submission");
    ::sockaddr_storage peer{};
    ::socklen_t peer_length = sizeof(peer);
    errno = 0;
    int accepted = ::accept(native.fd, reinterpret_cast< ::sockaddr*>(&peer),
                            &peer_length);
    CHECK(accepted < 0 && (errno == EAGAIN || errno == EWOULDBLOCK),
          "cancelled connect created no queued connection");
    client.reset();
    (void)::close(native.fd);
    reactor.stop();
  }

  {
    int sockets[2] = {-1, -1};
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "vector cancellation socketpair");
    CHECK(configure_nonblocking_cloexec(sockets[0]),
          "vector cancellation sender configured");
    CHECK(configure_nonblocking_cloexec(sockets[1]),
          "vector cancellation receiver configured");
    CHECK(write_until_would_block(sockets[0]),
          "vector cancellation sender filled");
    m::io_reactor reactor;
    m::stop_source stop;
    m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                  stop.get_token(), nullptr};
    m::async_file_descriptor sender{reactor, sockets[0]};
    transfer_record record{};
    m::spawn_detached(reactor, env,
                      [&] { return partial_write_task(&sender, &record); });
    CHECK(wait_for_backend_registration_count(reactor, 1),
          "blocked writev remains pending");
    CHECK(sender.cancel_write(), "blocked writev cancellation requested");
    CHECK(wait_until(&record.done, 1), "cancelled writev completed");
    CHECK(record.ec == ECANCELED && record.bytes == 0,
          "cancelled writev transfers no hidden bytes");
    sender.reset();
    (void)::close(sockets[1]);
    reactor.stop();
  }

  {
    int sockets[2] = {-1, -1};
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
          "readv cancellation socketpair");
    CHECK(configure_nonblocking_cloexec(sockets[0]),
          "readv cancellation reader configured");
    CHECK(configure_nonblocking_cloexec(sockets[1]),
          "readv cancellation writer configured");
    m::io_reactor reactor;
    m::stop_source stop;
    m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                  stop.get_token(), nullptr};
    m::async_file_descriptor reader{reactor, sockets[0]};
    transfer_record record{};
    m::spawn_detached(reactor, env,
                      [&] { return eof_read_task(&reader, &record); });
    CHECK(wait_for_backend_registration_count(reactor, 1),
          "blocked readv remains pending");
    CHECK(reader.cancel_read(), "blocked readv cancellation requested");
    CHECK(wait_until(&record.done, 1), "cancelled readv completed");
    CHECK(record.ec == ECANCELED && record.bytes == 0,
          "cancelled readv transfers no hidden bytes");
    reader.reset();
    (void)::close(sockets[1]);
    reactor.stop();
  }
  return true;
}

static bool test_descriptor_capacity_is_transactional() {
  native_listener native{};
  CHECK(make_listener(&native), "capacity listener created");
  int client = make_stream_socket();
  CHECK(client >= 0, "capacity client created");
  CHECK(connect_native(client, native.address),
        "capacity connection queued natively");

  m::io_reactor_options options{};
  options.descriptor_capacity = 1;
  options.operation_capacity = 1;
  m::io_reactor reactor{options};
  m::stop_source stop;
  m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                stop.get_token(), nullptr};
  m::async_file_descriptor listener{reactor, native.fd};
  accept_record record{};
  m::spawn_detached(reactor, env,
                    [&] { return accept_task(&listener, &record); });
  CHECK(wait_until(&record.done, 1), "capacity accept rejected");
  CHECK(record.result.ec == EAGAIN &&
            record.result.resource == m::resource_errc::capacity_exhausted &&
            !record.result.descriptor,
        "descriptor exhaustion is a typed accept result");
  CHECK(reactor.descriptor_pool_snapshot().current == 1 &&
            reactor.descriptor_pool_snapshot().rejections >= 1,
        "descriptor exhaustion leaves pool balanced");

  ::sockaddr_storage peer{};
  ::socklen_t peer_length = sizeof(peer);
  int accepted = ::accept(listener.native_handle(),
                          reinterpret_cast< ::sockaddr*>(&peer), &peer_length);
  CHECK(accepted >= 0,
        "descriptor rejection did not consume queued connection");
  (void)::close(accepted);
  (void)::close(client);
  listener.reset();
  reactor.stop();
  return true;
}

static bool test_operation_capacity_and_connect_failure() {
  native_listener first_native{};
  native_listener second_native{};
  CHECK(make_listener(&first_native), "first operation listener created");
  CHECK(make_listener(&second_native), "second operation listener created");
  m::io_reactor_options options{};
  options.descriptor_capacity = 4;
  options.operation_capacity = 1;
  m::io_reactor reactor{options};
  m::stop_source stop;
  m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                stop.get_token(), nullptr};
  m::async_file_descriptor first{reactor, first_native.fd};
  m::async_file_descriptor second{reactor, second_native.fd};
  accept_record pending{};
  accept_record rejected{};
  m::spawn_detached(reactor, env,
                    [&] { return accept_task(&first, &pending); });
  CHECK(wait_for_backend_registration_count(reactor, 1),
        "first accept consumes sole operation slot");
  m::spawn_detached(reactor, env,
                    [&] { return accept_task(&second, &rejected); });
  CHECK(wait_until(&rejected.done, 1), "second accept rejected promptly");
  CHECK(rejected.result.ec == EAGAIN &&
            rejected.result.resource == m::resource_errc::capacity_exhausted,
        "operation exhaustion is typed");
  CHECK(first.cancel_read(), "sole pending operation cancelled");
  CHECK(wait_until(&pending.done, 1), "sole pending operation drained");
  CHECK(pending.result.ec == ECANCELED,
        "pending operation observes cancellation");
  first.reset();
  second.reset();
  reactor.stop();

  native_listener refused{};
  CHECK(make_listener(&refused), "refusal address reserved");
  (void)::close(refused.fd);
  int client_native = make_stream_socket();
  CHECK(client_native >= 0, "refusal client created");
  m::io_reactor refusal_reactor;
  m::stop_source refusal_stop;
  m::io_env refusal_env{m::executor_ref{refusal_reactor},
                        m::executor_ref{refusal_reactor},
                        refusal_stop.get_token(), nullptr};
  m::async_file_descriptor client{refusal_reactor, client_native};
  transfer_record failure{};
  auto connect_failure =
      [](m::async_file_descriptor* fd, m::socket_address address,
         transfer_record* record) -> m::task<void, m::io_trait> {
    auto result = co_await fd->connect(address);
    record->ec = result.ec;
    m::atomic_store(&record->done, m::size_t{1}, m::memory_order::release);
  };
  m::spawn_detached(refusal_reactor, refusal_env, [&] {
    return connect_failure(&client, refused.address, &failure);
  });
  CHECK(wait_until(&failure.done, 1), "refused connect completed");
  CHECK(failure.ec != 0, "connect reports native refusal");
  client.reset();
  refusal_reactor.stop();
  return true;
}

static bool test_accept_fd_reuse_guard() {
  native_listener old_native{};
  CHECK(make_listener(&old_native), "reuse old listener created");
  int reused_number = old_native.fd;

  m::io_reactor_options options{};
  options.descriptor_capacity = 4;
  options.operation_capacity = 3;
  m::io_reactor reactor{options};
  m::stop_source stop;
  m::io_env env{m::executor_ref{reactor}, m::executor_ref{reactor},
                stop.get_token(), nullptr};
  auto old_result =
      m::async_file_descriptor::try_borrowed(reactor, old_native.fd);
  CHECK(old_result.has_value(), "reuse old listener borrowed");
  auto old_listener = m::move(*old_result);
  accept_record old_pending{};
  m::spawn_detached(reactor, env,
                    [&] { return accept_task(&old_listener, &old_pending); });
  CHECK(wait_for_backend_registration_count(reactor, 1),
        "reuse old accept pending");

  (void)::close(old_native.fd);
  old_native.fd = -1;
  native_listener replacement_native{};
  CHECK(make_listener(&replacement_native), "reuse replacement created");
  CHECK(move_native_fd_to(&replacement_native.fd, reused_number),
        "reuse replacement forced to old number");
  m::async_file_descriptor replacement{reactor, replacement_native.fd};

  accept_record rejected{};
  m::spawn_detached(reactor, env,
                    [&] { return accept_task(&replacement, &rejected); });
  CHECK(wait_until(&rejected.done, 1), "reuse overlap rejected");
  CHECK(rejected.result.ec == EALREADY &&
            rejected.result.resource == m::resource_errc::none &&
            !rejected.result.descriptor,
        "reused descriptor cannot alias live accept registry entry");

  CHECK(old_listener.cancel_read(), "reuse old accept cancellation requested");
  CHECK(wait_until(&old_pending.done, 1), "reuse old accept cancelled");
  CHECK(old_pending.result.ec == ECANCELED,
        "reuse old accept has one cancellation result");

  accept_record retried{};
  m::spawn_detached(reactor, env,
                    [&] { return accept_task(&replacement, &retried); });
  CHECK(wait_for_backend_registration_count(reactor, 1),
        "reuse retry accept pending");
  int client = make_stream_socket();
  CHECK(client >= 0, "reuse retry client created");
  CHECK(connect_native(client, replacement_native.address),
        "reuse retry client connected");
  CHECK(wait_until(&retried.done, 1), "reuse retry accept completed");
  CHECK(retried.result.ec == 0 && retried.result.descriptor,
        "reuse retry succeeds after old registry release");
  retried.result.descriptor.reset();
  (void)::close(client);
  old_listener.reset();
  replacement.reset();
  reactor.stop();
  return true;
}

int main() {
  if (!test_validation()) return EXIT_FAILURE;
  printf("PASS: socket_io_validation\n");
  if (!test_connect_accept_and_metadata_copy()) return EXIT_FAILURE;
  printf("PASS: socket_connect_accept_metadata_and_allocation\n");
  if (!test_would_block_cancel_and_stop()) return EXIT_FAILURE;
  printf("PASS: socket_accept_would_block_cancel_stop\n");
  if (!test_partial_and_peer_close()) return EXIT_FAILURE;
  printf("PASS: socket_vector_partial_and_peer_close\n");
  if (!test_connect_and_vector_cancellation()) return EXIT_FAILURE;
  printf("PASS: socket_connect_and_vector_cancellation\n");
  if (!test_descriptor_capacity_is_transactional()) return EXIT_FAILURE;
  printf("PASS: socket_accept_descriptor_capacity_transaction\n");
  if (!test_operation_capacity_and_connect_failure()) return EXIT_FAILURE;
  printf("PASS: socket_operation_capacity_and_connect_failure\n");
  if (!test_accept_fd_reuse_guard()) return EXIT_FAILURE;
  printf("PASS: socket_accept_fd_reuse_guard\n");
  return EXIT_SUCCESS;
}

#endif
