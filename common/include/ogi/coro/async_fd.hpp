#pragma once

#include <ogi/config.hpp>
#include <ogi/coro/socket.hpp>
#include <ogi/resource.hpp>

namespace ogi {

// Checked descriptor attachment reports both planning pressure and the native
// validation error. A failed attachment never consumes ownership of the fd.
struct async_fd_admission_error {
  resource_errc resource{resource_errc::none};
  int system_error{};

  constexpr bool operator==(const async_fd_admission_error&) const noexcept =
      default;
  constexpr bool operator==(resource_errc value) const noexcept {
    return resource == value;
  }
};

struct socket_accept_result;

}  // namespace ogi

#if OGI_PLATFORM_FREEBSD && OGI_HAVE_FREEBSD_KQUEUE

#include <coroutine>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
#include <ogi/detail/spin_wait.hpp>
#endif
#include <ogi/atomic.hpp>
#include <ogi/coro/buffer.hpp>
#include <ogi/coro/detail/io_operation.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/io_result.hpp>
#include <ogi/pthread/mutex.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

class async_file_descriptor;

// Ownership policy for async_file_descriptor construction/reset.  The default
// fd-taking constructor owns the native fd; pass borrowed for an observing
// wrapper that never closes the fd.
enum class async_fd_ownership : uint8_t { borrowed = 0, owned = 1 };

namespace detail {

struct async_fd_test_access;

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
struct async_fd_start_gate_pause_hook {
  int fd = -1;
  int16_t filter = 0;
  size_t entered = 0;
  size_t release = 0;
};

struct async_fd_setup_pause_hook {
  int fd = -1;
  int16_t filter = 0;
  size_t entered = 0;
  size_t release = 0;
};

inline async_fd_start_gate_pause_hook* async_fd_start_gate_pause_hook_ptr =
    nullptr;
inline async_fd_setup_pause_hook* async_fd_setup_pause_hook_ptr = nullptr;

inline void async_fd_maybe_pause_after_operation_submit_permit(
    int fd, int16_t filter) noexcept {
  auto* hook =
      atomic_load(&async_fd_start_gate_pause_hook_ptr, memory_order::acquire);
  if (!hook) return;
  if (hook->fd != fd || hook->filter != filter) return;

  atomic_fetch_add(&hook->entered, size_t{1}, memory_order::release);
  bounded_spin_until([hook] noexcept {
    return atomic_load(&hook->release, memory_order::acquire) != 0;
  });
}

inline void async_fd_maybe_pause_after_slot_publish(
    io_operation_base const* op) noexcept {
  auto* hook =
      atomic_load(&async_fd_setup_pause_hook_ptr, memory_order::acquire);
  if (!hook || !op) return;
  if (hook->fd != op->fd || hook->filter != op->filter) return;

  atomic_fetch_add(&hook->entered, size_t{1}, memory_order::release);
  bounded_spin_until([hook] noexcept {
    return atomic_load(&hook->release, memory_order::acquire) != 0;
  });
}
#else
inline void async_fd_maybe_pause_after_operation_submit_permit(
    int, int16_t) noexcept {}
inline void async_fd_maybe_pause_after_slot_publish(
    io_operation_base const*) noexcept {}
#endif

enum class descriptor_capability : uint8_t {
  invalid = 0,
  supported,
  unsupported,
};

// Stable plan-backed descriptor state for FreeBSD reactor descriptors.  The
// state retains the reactor core, not the public wrapper, so descriptors can
// outlive io_reactor owner destruction after a clean stop and later operation
// starts reject through the closed core gate instead of dereferencing a
// wrapper.
//
// Lock order for paths that need more than one structure is:
//   1. io_reactor_core active native-fd/filter registry lock;
//   2. descriptor_state slot_lock_;
//   3. io_operation_base refcount/race atomics.
// No path may call kevent(), post an executor, or run user code while holding
// the registry or slot lock.  Wrapper move/assignment/close/release/destruction
// require external synchronization; pending-slot mutation by await_suspend,
// reactor completion, and descriptor cancellation APIs goes through this
// state.
struct descriptor_state {
 private:
  uint32_t ref_count_ = 1;
  size_t live_operations_ = 0;
  io_reactor_core* reactor_ = nullptr;
  int fd_ = -1;
  uint8_t owns_fd_ = 0;
  descriptor_capability capability_ = descriptor_capability::invalid;
  int validation_errno_ = EBADF;
  mutex slot_lock_;
  io_operation_base* read_pending_ = nullptr;
  io_operation_base* write_pending_ = nullptr;
  uint8_t closing_ = 0;
  uint8_t released_ = 0;
  reactor_slot_lease allocation_lease_{};

  static int errno_or_ebadf() noexcept { return errno != 0 ? errno : EBADF; }

  static bool supported_mode(mode_t mode) noexcept {
    return S_ISFIFO(mode) || S_ISSOCK(mode);
  }

  io_operation_base*& slot_ref_locked(io_operation_slot_key key) noexcept {
    switch (key) {
      case io_operation_slot_key::read:
        return read_pending_;
      case io_operation_slot_key::write:
        return write_pending_;
      default:
        trap();
    }
  }

  io_operation_base* slot_value_locked(
      io_operation_slot_key key) const noexcept {
    switch (key) {
      case io_operation_slot_key::read:
        return read_pending_;
      case io_operation_slot_key::write:
        return write_pending_;
      default:
        trap();
    }
  }

  void validate_native_handle() noexcept {
    capability_ = descriptor_capability::invalid;
    validation_errno_ = EBADF;

    if (fd_ < 0) return;

    struct stat st{};
    errno = 0;
    if (::fstat(fd_, &st) != 0) {
      validation_errno_ = errno_or_ebadf();
      return;
    }

    errno = 0;
    int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0) {
      validation_errno_ = errno_or_ebadf();
      return;
    }

    if ((flags & O_NONBLOCK) == 0) {
      capability_ = descriptor_capability::unsupported;
      validation_errno_ = EINVAL;
      return;
    }

    if (supported_mode(st.st_mode)) {
      capability_ = descriptor_capability::supported;
      validation_errno_ = 0;
      return;
    }

    capability_ = descriptor_capability::unsupported;
    validation_errno_ = EOPNOTSUPP;
  }

  void close_native_if_owned() noexcept {
    int fd = fd_;
    bool owns = owns_fd_ != 0;
    fd_ = -1;
    owns_fd_ = 0;
    capability_ = descriptor_capability::invalid;
    validation_errno_ = EBADF;
    closing_ = 1;

    if (owns && fd >= 0) (void)::close(fd);
  }

 public:
  descriptor_state(io_reactor_core& reactor, int fd, bool owns_fd,
                   reactor_slot_lease allocation_lease) noexcept
      : reactor_{&reactor},
        fd_{fd},
        owns_fd_{owns_fd ? uint8_t{1} : uint8_t{0}},
        allocation_lease_{allocation_lease} {
    if (!allocation_lease_) trap();
    reactor_->retain();
    validate_native_handle();
  }

  ~descriptor_state() noexcept {
    if (atomic_load(&ref_count_, memory_order::relaxed) != 0) trap();
    if (atomic_load(&live_operations_, memory_order::acquire) != 0) trap();
    {
      lock_guard<mutex> guard{slot_lock_};
      if (read_pending_ != nullptr || write_pending_ != nullptr) trap();
    }
    close_native_if_owned();
    reactor_ = nullptr;
    allocation_lease_ = {};
  }

  descriptor_state(descriptor_state const&) = delete;
  descriptor_state& operator=(descriptor_state const&) = delete;

  void add_ref() noexcept {
    auto old = atomic_load(&ref_count_, memory_order::acquire);
    for (;;) {
      if (old == 0 || old == UINT32_MAX) trap();
      auto desired = old + 1;
      if (atomic_compare_exchange_weak(&ref_count_, &old, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire))
        return;
    }
  }

  void release_ref() noexcept {
    auto old = atomic_load(&ref_count_, memory_order::acquire);
    for (;;) {
      if (old == 0) trap();
      auto desired = old - 1;
      if (atomic_compare_exchange_weak(&ref_count_, &old, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire)) {
        if (desired == 0) {
          auto* reactor = reactor_;
          auto lease = allocation_lease_;
          if (!reactor || !lease) trap();
          this->~descriptor_state();
          reactor->release_descriptor_state_slot(lease);
          reactor->release();
        }
        return;
      }
    }
  }

  uint32_t ref_count() const noexcept {
    return atomic_load(&ref_count_, memory_order::acquire);
  }

  void begin_live_operation(bool external_completion_target = false) noexcept {
    add_ref();
    auto old =
        atomic_fetch_add(&live_operations_, size_t{1}, memory_order::acq_rel);
    if (old == ~size_t{0}) trap();
    reactor_->increment_live_io_operation(external_completion_target);
  }

  void end_live_operation(bool external_completion_target = false) noexcept {
    auto old =
        atomic_fetch_sub(&live_operations_, size_t{1}, memory_order::acq_rel);
    if (old == 0) trap();
    reactor_->decrement_live_io_operation(external_completion_target);
    release_ref();
  }

  size_t live_operations() const noexcept {
    return atomic_load(&live_operations_, memory_order::acquire);
  }

  bool has_live_operations() const noexcept { return live_operations() != 0; }

  void require_no_live_operations() noexcept {
    if (has_live_operations()) trap();
    lock_guard<mutex> guard{slot_lock_};
    if (read_pending_ != nullptr || write_pending_ != nullptr) trap();
  }

  io_reactor_core& reactor_core() const noexcept {
    if (!reactor_) trap();
    return *reactor_;
  }

  executor_handle reactor_executor() const noexcept {
    return executor_handle{reactor_core()};
  }

  int native_handle() const noexcept { return fd_; }
  bool owns_native_handle() const noexcept { return owns_fd_ != 0; }

  descriptor_capability capability() const noexcept { return capability_; }
  bool supported() const noexcept {
    return capability_ == descriptor_capability::supported;
  }
  int validation_error() const noexcept { return validation_errno_; }

  bool try_set_pending_operation(io_operation_slot_key key,
                                 io_operation_base* op) noexcept {
    if (!op) trap();

    lock_guard<mutex> guard{slot_lock_};
    auto*& slot = slot_ref_locked(key);
    if (slot != nullptr) return false;

    if (op->descriptor != nullptr && op->descriptor != this) trap();
    if (op->slot_key != io_operation_slot_key::none && op->slot_key != key)
      trap();

    add_ref();
    op->descriptor = this;
    op->slot_key = key;
    op->add_descriptor_slot_ref();
    slot = op;
    return true;
  }

  bool clear_pending_operation(io_operation_slot_key key,
                               io_operation_base* op) noexcept {
    if (!op) trap();

    bool matched = false;
    {
      lock_guard<mutex> guard{slot_lock_};
      auto*& slot = slot_ref_locked(key);
      if (slot == op) {
        slot = nullptr;
        matched = true;
      } else if (slot != nullptr) {
        trap();
      }
    }

    if (matched) {
      op->release_descriptor_slot_ref();
      release_ref();
    }
    return matched;
  }

  bool clear_pending_operation(io_operation_base* op) noexcept {
    if (!op) trap();
    return clear_pending_operation(op->slot_key, op);
  }

  io_operation_base* pending_operation(io_operation_slot_key key) noexcept {
    lock_guard<mutex> guard{slot_lock_};
    return slot_value_locked(key);
  }

  io_operation_base* add_ref_to_pending_operation(
      io_operation_slot_key key) noexcept {
    lock_guard<mutex> guard{slot_lock_};
    auto* op = slot_value_locked(key);
    if (op) op->add_ref();
    return op;
  }

  io_operation_base* add_ref_to_pending_operation_if(
      io_operation_slot_key key, io_operation_base* expected) noexcept {
    if (!expected) trap();
    lock_guard<mutex> guard{slot_lock_};
    auto* op = slot_value_locked(key);
    if (op != expected) return nullptr;
    op->add_ref();
    return op;
  }

  io_operation_base* request_cancellation_for_pending_operation(
      io_operation_slot_key key, bool* requested,
      io_reactor_core** reactor_out) noexcept {
    if (requested) *requested = false;
    if (reactor_out) *reactor_out = nullptr;

    lock_guard<mutex> guard{slot_lock_};
    auto* op = slot_value_locked(key);
    if (!op) return nullptr;

    // A setup-in-progress operation has not yet armed descriptor
    // cancellation.  After the operation command gate closes, do not create a
    // deferred request that publish_deferred_descriptor_cancellation() would
    // later try to turn into a cancel command during stop.
    if (!op->descriptor_cancellation_ready()) {
      if (!reactor_) trap();
      if (reactor_->operation_command_gate_closed()) return nullptr;
    }

    if (requested) *requested = true;
    if (op->defer_descriptor_cancellation_unless_ready()) return nullptr;

    op->add_cancel_command_ref();
    if (reactor_out) *reactor_out = reactor_;
    return op;
  }

  io_operation_base* request_cancellation_for_pending_operation_if(
      io_operation_slot_key key, io_operation_base* expected, bool* requested,
      io_reactor_core** reactor_out) noexcept {
    if (!expected) trap();
    if (requested) *requested = false;
    if (reactor_out) *reactor_out = nullptr;

    lock_guard<mutex> guard{slot_lock_};
    auto* op = slot_value_locked(key);
    if (op != expected) return nullptr;

    // A setup-in-progress operation has not yet armed descriptor
    // cancellation.  After the operation command gate closes, do not create a
    // deferred request that publish_deferred_descriptor_cancellation() would
    // later try to turn into a cancel command during stop.
    if (!op->descriptor_cancellation_ready()) {
      if (!reactor_) trap();
      if (reactor_->operation_command_gate_closed()) return nullptr;
    }

    if (requested) *requested = true;
    if (op->defer_descriptor_cancellation_unless_ready()) return nullptr;

    op->add_cancel_command_ref();
    if (reactor_out) *reactor_out = reactor_;
    return op;
  }

  int release_native_handle() noexcept {
    require_no_live_operations();
    int fd = fd_;
    fd_ = -1;
    owns_fd_ = 0;
    capability_ = descriptor_capability::invalid;
    validation_errno_ = EBADF;
    released_ = 1;
    return fd;
  }

  void close_for_wrapper() noexcept {
    require_no_live_operations();
    close_native_if_owned();
  }
};

static_assert(sizeof(descriptor_state) <=
              io_reactor_core::descriptor_slot_bytes);
static_assert(alignof(descriptor_state) <=
              io_reactor_core::reactor_slot_alignment);

}  // namespace detail

// ── async_file_descriptor ─────────────────────────────────────────
//
// Movable, non-copyable public fd wrapper for the FreeBSD reactor.  The wrapper
// stores only a pointer to stable descriptor_state, so move construction is
// safe even when operations are live.  Move assignment, reset(), close(),
// release(), and destruction require the current destination state to have no
// live operations.  cancel_read(), cancel_write(), and cancel() are the
// non-blocking shutdown tools: request cancellation, let awaiting coroutines
// resume and observe ECANCELED, then close/destroy only after the
// live-operation count has reached zero.  close() never waits for cancellation.
// Multiple wrappers may observe the same numeric native fd only when operations
// do not overlap on the same (fd, EVFILT_READ/WRITE) registry key.  A second
// live same-direction operation is rejected asynchronously with EALREADY; it is
// not a trap and cannot overwrite the first operation's kqueue udata.  Use
// dup() for intentionally independent native fd identities.
class async_file_descriptor {
  friend struct detail::async_fd_test_access;

 public:
  using native_handle_type = int;
  class readiness_awaiter;
  class read_some_awaiter;
  class write_some_awaiter;
  class accept_awaiter;
  class connect_awaiter;
  class scatter_gather_awaiter;

 private:
  detail::descriptor_state* state_ = nullptr;

  struct completion_target_choice {
    executor_ref executor{};
    bool reactor_internal = true;
  };

  explicit async_file_descriptor(detail::descriptor_state* state) noexcept
      : state_{state} {}

  [[nodiscard]] static expected<detail::descriptor_state*, resource_errc>
  try_create_state_unchecked(io_reactor& reactor, native_handle_type fd,
                             async_fd_ownership ownership) noexcept {
    auto* core = executor_core_traits<io_reactor>::core(reactor);
    if (!core) return unexpected{resource_errc::invalid_region};
    auto lease = core->try_acquire_descriptor_state_slot();
    if (!lease) return unexpected{lease.error()};
    auto* state = ::new (lease->data) detail::descriptor_state{
        *core, fd, ownership == async_fd_ownership::owned, *lease};
    return state;
  }

  [[nodiscard]] static expected<detail::descriptor_state*,
                                async_fd_admission_error>
  try_create_state(io_reactor& reactor, native_handle_type fd,
                   async_fd_ownership ownership) noexcept {
    auto created = try_create_state_unchecked(reactor, fd, ownership);
    if (!created)
      return unexpected{async_fd_admission_error{created.error(), 0}};
    auto* state = *created;
    auto validation = state->validation_error();
    if (validation == 0) return state;

    // Undo the state lifetime without closing either an owned or borrowed fd;
    // ownership transfers only after this checked function succeeds.
    auto* core = executor_core_traits<io_reactor>::core(reactor);
    if (!core) trap();
    core->record_descriptor_state_failure();
    if (state->release_native_handle() != fd) trap();
    state->release_ref();
    return unexpected{async_fd_admission_error{
        resource_errc::unsupported_resource, validation}};
  }

  static bool reactor_accepting(io_reactor_core& reactor) noexcept {
    return atomic_load(&reactor.stop_state_, memory_order::acquire) ==
           io_reactor_core::state_accepting;
  }

  static detail::submit_gate::permit acquire_operation_submit_permit(
      io_reactor_core& reactor) noexcept {
    return reactor.acquire_operation_submit_permit();
  }

  static bool reserve_active_fd_filter(io_reactor_core& reactor,
                                       detail::io_operation_base* op) noexcept {
    return reactor.try_reserve_active_fd_filter(op);
  }

  static void release_active_fd_filter(io_reactor_core& reactor,
                                       detail::io_operation_base* op) noexcept {
    reactor.release_active_fd_filter(op);
  }

  [[nodiscard]] static expected<detail::io_operation_base*, resource_errc>
  try_create_operation(io_reactor_core& reactor, detail::io_operation_kind kind,
                       int fd, int16_t filter,
                       detail::io_operation_slot_key slot) noexcept {
    return reactor.try_create_operation(kind, fd, filter, slot);
  }

  static void publish_start(
      io_reactor_core& reactor, detail::io_operation_base* op,
      detail::submit_gate::permit const& operation_permit) noexcept {
    // Descriptor command publication is permitted only for await_suspend()
    // calls that acquired the operation gate before stop closed it.  The core
    // asserts that this permit belongs to its operation gate.
    reactor.publish_start_command(op, operation_permit);
  }

  static void descriptor_completion_cleanup(
      detail::io_operation_base* op) noexcept {
    if (!op) trap();

    op->uninstall_stop_callback();
    if (op->descriptor && op->slot_key != detail::io_operation_slot_key::none)
      (void)op->descriptor->clear_pending_operation(op);
    op->descriptor = nullptr;
    op->slot_key = detail::io_operation_slot_key::none;
    op->clear_descriptor_cancellation_state();
  }

  [[nodiscard]] static expected<detail::reactor_slot_lease, resource_errc>
  try_reserve_accepted_descriptor(io_reactor_core& reactor) noexcept {
    return reactor.try_acquire_descriptor_state_slot();
  }

  static void release_accepted_descriptor_reservation(
      detail::io_operation_base* op) noexcept {
    if (!op) trap();
    if (op->accepted_native_fd >= 0)
      (void)::close(exchange(op->accepted_native_fd, -1));
    if (op->accepted_descriptor_lease) {
      auto* owner = op->accepted_descriptor_owner;
      if (!owner) trap();
      auto lease = op->accepted_descriptor_lease;
      op->accepted_descriptor_lease = {};
      op->accepted_descriptor_owner = nullptr;
      owner->release_descriptor_state_slot(lease);
    } else {
      op->accepted_descriptor_owner = nullptr;
    }
  }

  static void accept_completion_cleanup(
      detail::io_operation_base* op) noexcept {
    if (!op) trap();
    if (op->accepted_native_fd < 0) release_accepted_descriptor_reservation(op);
    descriptor_completion_cleanup(op);
  }

  [[nodiscard]] static expected<detail::descriptor_state*,
                                async_fd_admission_error>
  take_accepted_descriptor_state(detail::io_operation_base* op) noexcept {
    if (!op || op->accepted_native_fd < 0 || !op->accepted_descriptor_owner ||
        !op->accepted_descriptor_lease)
      trap();
    auto fd = exchange(op->accepted_native_fd, -1);
    auto* owner = exchange(op->accepted_descriptor_owner, nullptr);
    auto lease = op->accepted_descriptor_lease;
    op->accepted_descriptor_lease = {};
    auto* state =
        ::new (lease.data) detail::descriptor_state{*owner, fd, true, lease};
    auto validation = state->validation_error();
    if (validation == 0) return state;

    owner->record_descriptor_state_failure();
    state->release_ref();
    return unexpected{async_fd_admission_error{
        resource_errc::unsupported_resource, validation}};
  }

  static bool publish_cancel_ref_if_pending(
      io_reactor_core* reactor, detail::io_operation_base* op) noexcept {
    if (!op) return false;
    if (!reactor) trap();

    if (op->race_value() == detail::race_state::idle)
      return reactor->try_publish_cancel_command_adopt_ref(op);

    op->release_cancel_command_ref();
    return true;
  }

  static void request_stop_cancellation(
      detail::io_operation_base* op) noexcept {
    // Stop-token callback path: request/cancel publication only.  It relies on
    // reactor try/coalescing command paths and must not block on reactor or
    // executor queue capacity.
    if (!op) trap();
    auto* state = op->descriptor;
    if (!state || op->slot_key == detail::io_operation_slot_key::none) return;

    io_reactor_core* reactor = nullptr;
    auto* refed = state->request_cancellation_for_pending_operation_if(
        op->slot_key, op, nullptr, &reactor);
    (void)publish_cancel_ref_if_pending(reactor, refed);
  }

  static bool request_descriptor_cancellation(
      detail::descriptor_state* state,
      detail::io_operation_slot_key key) noexcept {
    if (!state) return false;

    bool requested = false;
    io_reactor_core* reactor = nullptr;
    auto* op = state->request_cancellation_for_pending_operation(
        key, &requested, &reactor);
    if (op) return publish_cancel_ref_if_pending(reactor, op);
    return requested;
  }

  // Final await_suspend step for operations that published a descriptor slot:
  // descriptor/stop-token cancellation requests made during setup are only
  // marked on the operation.  After all callbacks and start/immediate commands
  // have been published, arm descriptor cancellation and queue one deferred
  // cancel command if a request arrived early.
  static void publish_deferred_descriptor_cancellation(
      io_reactor_core& reactor, detail::io_operation_base* op) noexcept {
    if (!op) trap();
    if (!op->arm_descriptor_cancellation_and_take_request()) return;
    if (op->race_value() != detail::race_state::idle) return;

    op->add_cancel_command_ref();
    (void)reactor.try_publish_cancel_command_adopt_ref(op);
  }

  static completion_target_choice choose_completion_target(
      io_reactor_core& reactor, io_env const* env) noexcept {
    executor_ref selected{};
    if (env && env->compute_executor)
      selected = env->compute_executor;
    else if (env && env->executor)
      selected = env->executor;
    else
      return {{}, true};

    if (same_executor(selected, reactor)) return {{}, true};
    return {selected, false};
  }

 public:
  async_file_descriptor() noexcept = default;

  async_file_descriptor(
      io_reactor& reactor, native_handle_type fd,
      async_fd_ownership ownership = async_fd_ownership::owned)
      : state_{} {
    auto state = try_create_state_unchecked(reactor, fd, ownership);
    if (!state) trap();
    state_ = *state;
  }

  async_file_descriptor(async_file_descriptor const&) = delete;
  async_file_descriptor& operator=(async_file_descriptor const&) = delete;

  async_file_descriptor(async_file_descriptor&& other) noexcept
      : state_{exchange(other.state_, nullptr)} {}

  async_file_descriptor& operator=(async_file_descriptor&& other) noexcept {
    if (this != &other) {
      reset();
      state_ = exchange(other.state_, nullptr);
    }
    return *this;
  }

  ~async_file_descriptor() noexcept { reset(); }

  static io_result<> set_nonblocking(native_handle_type fd) noexcept {
    errno = 0;
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return io_result<>{errno != 0 ? errno : EBADF};
    if ((flags & O_NONBLOCK) != 0) return io_result<>{0};

    errno = 0;
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
      return io_result<>{errno != 0 ? errno : EBADF};
    return io_result<>{0};
  }

  static async_file_descriptor borrowed(io_reactor& reactor,
                                        native_handle_type fd) {
    auto result = try_adopt(reactor, fd, async_fd_ownership::borrowed);
    if (!result) trap();
    return ogi::move(*result);
  }

  [[nodiscard]] static expected<async_file_descriptor, async_fd_admission_error>
  try_adopt(io_reactor& reactor, native_handle_type fd,
            async_fd_ownership ownership = async_fd_ownership::owned) noexcept {
    auto state = try_create_state(reactor, fd, ownership);
    if (!state) return unexpected{state.error()};
    return async_file_descriptor{*state};
  }

  [[nodiscard]] static expected<async_file_descriptor, async_fd_admission_error>
  try_borrowed(io_reactor& reactor, native_handle_type fd) noexcept {
    return try_adopt(reactor, fd, async_fd_ownership::borrowed);
  }

  void reset() noexcept {
    auto* old = exchange(state_, nullptr);
    if (!old) return;
    old->close_for_wrapper();
    old->release_ref();
  }

  void reset(io_reactor& reactor, native_handle_type fd,
             async_fd_ownership ownership = async_fd_ownership::owned) {
    auto result = try_reset(reactor, fd, ownership);
    if (!result) trap();
  }

  [[nodiscard]] expected<void, async_fd_admission_error> try_reset(
      io_reactor& reactor, native_handle_type fd,
      async_fd_ownership ownership = async_fd_ownership::owned) noexcept {
    auto replacement = try_create_state(reactor, fd, ownership);
    if (!replacement) return unexpected{replacement.error()};
    auto* old = exchange(state_, *replacement);
    if (old) {
      old->close_for_wrapper();
      old->release_ref();
    }
    return {};
  }

  void assign(io_reactor& reactor, native_handle_type fd,
              async_fd_ownership ownership = async_fd_ownership::owned) {
    reset(reactor, fd, ownership);
  }

  [[nodiscard]] expected<void, async_fd_admission_error> try_assign(
      io_reactor& reactor, native_handle_type fd,
      async_fd_ownership ownership = async_fd_ownership::owned) noexcept {
    return try_reset(reactor, fd, ownership);
  }

  native_handle_type release() noexcept {
    auto* old = exchange(state_, nullptr);
    if (!old) return -1;
    auto fd = old->release_native_handle();
    old->release_ref();
    return fd;
  }

  void close() noexcept { reset(); }

  // Thread-safe with respect to await_suspend(), reactor completion, and
  // stop-token cancellation for the pending descriptor slots.  These functions
  // only request asynchronous ECANCELED completion for currently pending
  // operations and return whether any slot was found/requested; they never
  // close the native fd and never wait for continuations.
  bool cancel_read() noexcept {
    return request_descriptor_cancellation(state_,
                                           detail::io_operation_slot_key::read);
  }

  bool cancel_write() noexcept {
    return request_descriptor_cancellation(
        state_, detail::io_operation_slot_key::write);
  }

  bool cancel() noexcept {
    auto* state = state_;
    if (!state) return false;

    bool requested = request_descriptor_cancellation(
        state, detail::io_operation_slot_key::read);
    requested = request_descriptor_cancellation(
                    state, detail::io_operation_slot_key::write) ||
                requested;
    return requested;
  }

  native_handle_type native_handle() const noexcept {
    return state_ ? state_->native_handle() : -1;
  }

  native_handle_type get() const noexcept { return native_handle(); }

  explicit operator bool() const noexcept { return native_handle() >= 0; }

  bool owns_native_handle() const noexcept {
    return state_ != nullptr && state_->owns_native_handle();
  }

  bool supported() const noexcept {
    return state_ != nullptr && state_->supported();
  }

  int validation_error() const noexcept {
    return state_ ? state_->validation_error() : EBADF;
  }

  detail::descriptor_capability capability() const noexcept {
    return state_ ? state_->capability()
                  : detail::descriptor_capability::invalid;
  }

  // Deprecated compatibility shim: descriptors no longer retain a public
  // wrapper identity.  Use reactor_executor() for the lifetime-safe API.
  io_reactor* reactor() const noexcept { return nullptr; }

  executor_handle reactor_executor() const noexcept {
    return state_ ? state_->reactor_executor() : executor_handle{};
  }

  readiness_awaiter wait_readable() noexcept;
  readiness_awaiter wait_writable() noexcept;

  // Starts one nonblocking partial ::read on the reactor thread after read
  // readiness.  The supplied buffer memory must remain valid until the awaiter
  // completes; storage in the awaiting coroutine frame satisfies this
  // naturally.  Read-side EOF/hangup is not a kqueue error: when ::read returns
  // 0 the operation succeeds with a zero byte count.  Large buffers run their
  // single syscall on the lone reactor thread, so latency-sensitive users
  // should prefer reasonable chunk sizes and issue repeated partial reads from
  // the compute side for throughput.
  read_some_awaiter read_some(mutable_buffer buffer) noexcept;

  // Starts one nonblocking partial ::write on the reactor thread after write
  // readiness.  The supplied buffer memory must remain valid until the awaiter
  // completes.  The reactor thread masks SIGPIPE, so closed-peer writes report
  // the syscall errno (for example EPIPE/ECONNRESET) instead of terminating the
  // process.  write_some is partial by contract: it performs at most one
  // successful syscall per completion and returns the byte count actually
  // accepted by the kernel.
  write_some_awaiter write_some(const_buffer buffer) noexcept;

  // accept() reserves one descriptor-pool slot before submitting readiness.
  // Success transfers one nonblocking, close-on-exec descriptor plus the peer
  // address.  Capacity failure consumes no queued connection.
  accept_awaiter accept() noexcept;

  // The address is an owning bounded value and is copied again into the
  // operation record. Cancellation stops observation but does not roll back a
  // connect transition already in progress; descriptor ownership stays here.
  connect_awaiter connect(socket_address address) noexcept;

  // Vector metadata is copied immediately and then into the operation record;
  // referenced bytes remain caller-owned through completion. Each operation
  // performs one successful partial readv/writev syscall.
  scatter_gather_awaiter readv(span<mutable_buffer const> buffers) noexcept;
  scatter_gather_awaiter writev(span<const_buffer const> buffers) noexcept;
};

struct socket_accept_result {
  int ec{};
  resource_errc resource{resource_errc::none};
  async_file_descriptor descriptor{};
  socket_address peer{};

  [[nodiscard]] explicit operator bool() const noexcept {
    return ec == 0 && resource == resource_errc::none &&
           static_cast<bool>(descriptor);
  }
};

class async_file_descriptor::readiness_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::io_operation_base* op_ = nullptr;
  detail::io_operation_kind kind_ = detail::io_operation_kind::none;
  int16_t filter_ = 0;
  detail::io_operation_slot_key slot_key_ = detail::io_operation_slot_key::none;
  resource_errc resource_error_ = resource_errc::none;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  int validation_error(detail::descriptor_state& state) const noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

  void publish_immediate(
      io_reactor_core& reactor, detail::io_operation_base* op, int ec,
      detail::submit_gate::permit const& operation_permit) noexcept {
    op->kind = detail::io_operation_kind::synthetic;
    op->result_errno = ec;
    op->byte_count = 0;
    async_file_descriptor::publish_start(reactor, op, operation_permit);
  }

 public:
  readiness_awaiter() noexcept = default;

  readiness_awaiter(detail::descriptor_state* state,
                    detail::io_operation_kind kind, int16_t filter) noexcept
      : state_{state},
        kind_{kind},
        filter_{filter},
        slot_key_{detail::io_operation_slot_for_filter(filter)} {
    if (state_) state_->add_ref();
  }

  readiness_awaiter(readiness_awaiter const&) = delete;
  readiness_awaiter& operator=(readiness_awaiter const&) = delete;

  readiness_awaiter(readiness_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        kind_{other.kind_},
        filter_{other.filter_},
        slot_key_{other.slot_key_},
        resource_error_{exchange(other.resource_error_, resource_errc::none)} {}

  readiness_awaiter& operator=(readiness_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) op_->release_awaiter_ref();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      kind_ = other.kind_;
      filter_ = other.filter_;
      slot_key_ = other.slot_key_;
      resource_error_ = exchange(other.resource_error_, resource_errc::none);
    }
    return *this;
  }

  ~readiness_awaiter() noexcept {
    if (op_) op_->release_awaiter_ref();
    release_state_ref();
  }

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    detail::async_fd_maybe_pause_after_operation_submit_permit(
        state->native_handle(), filter_);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto token = env ? env->token : stop_token{};
    auto created = async_file_descriptor::try_create_operation(
        reactor, kind_, state->native_handle(), filter_, slot_key_);
    if (!created) {
      resource_error_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->set_continuation(h);
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;
    op->cancellation_token = token;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->set_completion_target(target.executor, target.reactor_internal);

    op->add_ref();
    state->begin_live_operation(!target.reactor_internal);

    bool duplicate_or_busy = false;
    bool descriptor_slot_acquired = false;
    bool immediate_error = false;
    bool pending_wait = false;
    int immediate_ec = 0;

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_fd_filter(reactor, op)) {
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(slot_key_, op)) {
      async_file_descriptor::release_active_fd_filter(reactor, op);
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else {
        pending_wait = true;
      }
    }

    if (duplicate_or_busy) {
      op->owns_registry_entry = 0;
      op->descriptor = nullptr;
    }

    if (pending_wait && token.stop_possible()) {
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);
    }

    if (immediate_error)
      publish_immediate(reactor, op, immediate_ec, operation_permit);
    else if (op->race_value() == detail::race_state::idle)
      async_file_descriptor::publish_start(reactor, op, operation_permit);

    if (descriptor_slot_acquired)
      async_file_descriptor::publish_deferred_descriptor_cancellation(reactor,
                                                                      op);

    op->release_ref();
    return true;
  }

  io_result<> await_resume() noexcept {
    if (resource_error_ != resource_errc::none) {
      auto error = exchange(resource_error_, resource_errc::none);
      release_state_ref();
      return io_result<>{EAGAIN, error};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();

    int ec = op->result_errno;
    auto resource = op->result_resource;

    if (op->owns_registry_entry)
      async_file_descriptor::release_active_fd_filter(state->reactor_core(),
                                                      op);

    if (op->descriptor && op->slot_key != detail::io_operation_slot_key::none)
      (void)op->descriptor->clear_pending_operation(op);

    state->end_live_operation(!op->completion_targets_reactor());
    op->release_awaiter_ref();
    release_state_ref();
    return io_result<>{ec, resource};
  }
};

class async_file_descriptor::read_some_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::io_operation_base* op_ = nullptr;
  mutable_buffer buffer_{};
  detail::io_operation_slot_key slot_key_ = detail::io_operation_slot_key::read;
  resource_errc resource_error_ = resource_errc::none;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  int validation_error(detail::descriptor_state& state) const noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

  void publish_immediate(
      io_reactor_core& reactor, detail::io_operation_base* op, int ec,
      size_t bytes,
      detail::submit_gate::permit const& operation_permit) noexcept {
    op->kind = detail::io_operation_kind::synthetic;
    op->result_errno = ec;
    op->byte_count = bytes;
    async_file_descriptor::publish_start(reactor, op, operation_permit);
  }

 public:
  read_some_awaiter() noexcept = default;

  read_some_awaiter(detail::descriptor_state* state,
                    mutable_buffer buffer) noexcept
      : state_{state}, buffer_{buffer} {
    if (state_) state_->add_ref();
  }

  read_some_awaiter(read_some_awaiter const&) = delete;
  read_some_awaiter& operator=(read_some_awaiter const&) = delete;

  read_some_awaiter(read_some_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        buffer_{other.buffer_},
        slot_key_{other.slot_key_},
        resource_error_{exchange(other.resource_error_, resource_errc::none)} {}

  read_some_awaiter& operator=(read_some_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) op_->release_awaiter_ref();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      buffer_ = other.buffer_;
      slot_key_ = other.slot_key_;
      resource_error_ = exchange(other.resource_error_, resource_errc::none);
    }
    return *this;
  }

  ~read_some_awaiter() noexcept {
    if (op_) op_->release_awaiter_ref();
    release_state_ref();
  }

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    detail::async_fd_maybe_pause_after_operation_submit_permit(
        state->native_handle(), EVFILT_READ);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto token = env ? env->token : stop_token{};
    auto created = async_file_descriptor::try_create_operation(
        reactor, detail::io_operation_kind::read_some, state->native_handle(),
        EVFILT_READ, slot_key_);
    if (!created) {
      resource_error_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->buffer_data = buffer_.data;
    op->buffer_count = static_cast<size_t>(buffer_.count);
    op->set_continuation(h);
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;
    op->cancellation_token = token;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->set_completion_target(target.executor, target.reactor_internal);

    op->add_ref();
    state->begin_live_operation(!target.reactor_internal);

    bool duplicate_or_busy = false;
    bool descriptor_slot_acquired = false;
    bool immediate_error = false;
    bool pending_wait = false;
    int immediate_ec = 0;
    size_t immediate_bytes = 0;

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_fd_filter(reactor, op)) {
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(slot_key_, op)) {
      async_file_descriptor::release_active_fd_filter(reactor, op);
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else if (buffer_.count == 0) {
        immediate_error = true;
        immediate_ec = 0;
        immediate_bytes = 0;
      } else {
        pending_wait = true;
      }
    }

    if (duplicate_or_busy) {
      op->owns_registry_entry = 0;
      op->descriptor = nullptr;
    }

    if (pending_wait && token.stop_possible()) {
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);
    }

    if (immediate_error)
      publish_immediate(reactor, op, immediate_ec, immediate_bytes,
                        operation_permit);
    else if (op->race_value() == detail::race_state::idle)
      async_file_descriptor::publish_start(reactor, op, operation_permit);

    if (descriptor_slot_acquired)
      async_file_descriptor::publish_deferred_descriptor_cancellation(reactor,
                                                                      op);

    op->release_ref();
    return true;
  }

  io_result<size_t> await_resume() noexcept {
    if (resource_error_ != resource_errc::none) {
      auto error = exchange(resource_error_, resource_errc::none);
      release_state_ref();
      return io_result<size_t>{EAGAIN, {0}, error};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();

    int ec = op->result_errno;
    auto resource = op->result_resource;
    size_t bytes = op->byte_count;

    if (op->owns_registry_entry)
      async_file_descriptor::release_active_fd_filter(state->reactor_core(),
                                                      op);

    if (op->descriptor && op->slot_key != detail::io_operation_slot_key::none)
      (void)op->descriptor->clear_pending_operation(op);

    state->end_live_operation(!op->completion_targets_reactor());
    op->release_awaiter_ref();
    release_state_ref();
    return io_result<size_t>{ec, {bytes}, resource};
  }
};

class async_file_descriptor::write_some_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::io_operation_base* op_ = nullptr;
  const_buffer buffer_{};
  detail::io_operation_slot_key slot_key_ =
      detail::io_operation_slot_key::write;
  resource_errc resource_error_ = resource_errc::none;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  int validation_error(detail::descriptor_state& state) const noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

  void publish_immediate(
      io_reactor_core& reactor, detail::io_operation_base* op, int ec,
      size_t bytes,
      detail::submit_gate::permit const& operation_permit) noexcept {
    op->kind = detail::io_operation_kind::synthetic;
    op->result_errno = ec;
    op->byte_count = bytes;
    async_file_descriptor::publish_start(reactor, op, operation_permit);
  }

 public:
  write_some_awaiter() noexcept = default;

  write_some_awaiter(detail::descriptor_state* state,
                     const_buffer buffer) noexcept
      : state_{state}, buffer_{buffer} {
    if (state_) state_->add_ref();
  }

  write_some_awaiter(write_some_awaiter const&) = delete;
  write_some_awaiter& operator=(write_some_awaiter const&) = delete;

  write_some_awaiter(write_some_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        buffer_{other.buffer_},
        slot_key_{other.slot_key_},
        resource_error_{exchange(other.resource_error_, resource_errc::none)} {}

  write_some_awaiter& operator=(write_some_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) op_->release_awaiter_ref();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      buffer_ = other.buffer_;
      slot_key_ = other.slot_key_;
      resource_error_ = exchange(other.resource_error_, resource_errc::none);
    }
    return *this;
  }

  ~write_some_awaiter() noexcept {
    if (op_) op_->release_awaiter_ref();
    release_state_ref();
  }

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    detail::async_fd_maybe_pause_after_operation_submit_permit(
        state->native_handle(), EVFILT_WRITE);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto token = env ? env->token : stop_token{};
    auto created = async_file_descriptor::try_create_operation(
        reactor, detail::io_operation_kind::write_some, state->native_handle(),
        EVFILT_WRITE, slot_key_);
    if (!created) {
      resource_error_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->buffer_data = buffer_.data;
    op->buffer_count = static_cast<size_t>(buffer_.count);
    op->set_continuation(h);
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;
    op->cancellation_token = token;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->set_completion_target(target.executor, target.reactor_internal);

    op->add_ref();
    state->begin_live_operation(!target.reactor_internal);

    bool duplicate_or_busy = false;
    bool descriptor_slot_acquired = false;
    bool immediate_error = false;
    bool pending_wait = false;
    int immediate_ec = 0;
    size_t immediate_bytes = 0;

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_fd_filter(reactor, op)) {
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(slot_key_, op)) {
      async_file_descriptor::release_active_fd_filter(reactor, op);
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else if (buffer_.count == 0) {
        immediate_error = true;
        immediate_ec = 0;
        immediate_bytes = 0;
      } else {
        pending_wait = true;
      }
    }

    if (duplicate_or_busy) {
      op->owns_registry_entry = 0;
      op->descriptor = nullptr;
    }

    if (pending_wait && token.stop_possible()) {
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);
    }

    if (immediate_error)
      publish_immediate(reactor, op, immediate_ec, immediate_bytes,
                        operation_permit);
    else if (op->race_value() == detail::race_state::idle)
      async_file_descriptor::publish_start(reactor, op, operation_permit);

    if (descriptor_slot_acquired)
      async_file_descriptor::publish_deferred_descriptor_cancellation(reactor,
                                                                      op);

    op->release_ref();
    return true;
  }

  io_result<size_t> await_resume() noexcept {
    if (resource_error_ != resource_errc::none) {
      auto error = exchange(resource_error_, resource_errc::none);
      release_state_ref();
      return io_result<size_t>{EAGAIN, {0}, error};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();

    int ec = op->result_errno;
    auto resource = op->result_resource;
    size_t bytes = op->byte_count;

    if (op->owns_registry_entry)
      async_file_descriptor::release_active_fd_filter(state->reactor_core(),
                                                      op);

    if (op->descriptor && op->slot_key != detail::io_operation_slot_key::none)
      (void)op->descriptor->clear_pending_operation(op);

    state->end_live_operation(!op->completion_targets_reactor());
    op->release_awaiter_ref();
    release_state_ref();
    return io_result<size_t>{ec, {bytes}, resource};
  }
};

class async_file_descriptor::connect_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::io_operation_base* op_ = nullptr;
  socket_address address_{};
  resource_errc direct_resource_ = resource_errc::none;
  int direct_error_ = 0;
  bool direct_ = false;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

  void publish_immediate(
      io_reactor_core& reactor, detail::io_operation_base* op, int ec,
      detail::submit_gate::permit const& operation_permit) noexcept {
    op->kind = detail::io_operation_kind::synthetic;
    op->result_errno = ec;
    async_file_descriptor::publish_start(reactor, op, operation_permit);
  }

 public:
  connect_awaiter() noexcept = default;
  connect_awaiter(detail::descriptor_state* state,
                  socket_address address) noexcept
      : state_{state}, address_{address} {
    if (state_) state_->add_ref();
    if (!address_.valid()) {
      direct_ = true;
      direct_error_ = EINVAL;
      direct_resource_ = resource_errc::invalid_region;
    }
  }

  connect_awaiter(connect_awaiter const&) = delete;
  connect_awaiter& operator=(connect_awaiter const&) = delete;
  connect_awaiter(connect_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        address_{other.address_},
        direct_resource_{exchange(other.direct_resource_, resource_errc::none)},
        direct_error_{exchange(other.direct_error_, 0)},
        direct_{exchange(other.direct_, false)} {}

  connect_awaiter& operator=(connect_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) op_->release_awaiter_ref();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      address_ = other.address_;
      direct_resource_ = exchange(other.direct_resource_, resource_errc::none);
      direct_error_ = exchange(other.direct_error_, 0);
      direct_ = exchange(other.direct_, false);
    }
    return *this;
  }

  ~connect_awaiter() noexcept {
    if (op_) op_->release_awaiter_ref();
    release_state_ref();
  }

  bool await_ready() const noexcept { return direct_; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    detail::async_fd_maybe_pause_after_operation_submit_permit(
        state->native_handle(), EVFILT_WRITE);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto token = env ? env->token : stop_token{};
    auto created = async_file_descriptor::try_create_operation(
        reactor, detail::io_operation_kind::connect, state->native_handle(),
        EVFILT_WRITE, detail::io_operation_slot_key::write);
    if (!created) {
      direct_ = true;
      direct_error_ = EAGAIN;
      direct_resource_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    __builtin_memcpy(&op->native_payload.address, &address_.storage,
                     sizeof(address_.storage));
    op->socket_address_length = address_.length;
    op->set_continuation(h);
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;
    op->cancellation_token = token;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->set_completion_target(target.executor, target.reactor_internal);
    op->add_ref();
    state->begin_live_operation(!target.reactor_internal);

    bool duplicate_or_busy = false;
    bool descriptor_slot_acquired = false;
    bool immediate_error = false;
    bool pending_wait = false;
    int immediate_ec = 0;

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_fd_filter(reactor, op)) {
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(
                   detail::io_operation_slot_key::write, op)) {
      async_file_descriptor::release_active_fd_filter(reactor, op);
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else {
        pending_wait = true;
      }
    }

    if (duplicate_or_busy) {
      op->owns_registry_entry = 0;
      op->descriptor = nullptr;
    }
    if (pending_wait && token.stop_possible())
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);

    if (immediate_error)
      publish_immediate(reactor, op, immediate_ec, operation_permit);
    else if (op->race_value() == detail::race_state::idle)
      async_file_descriptor::publish_start(reactor, op, operation_permit);

    if (descriptor_slot_acquired)
      async_file_descriptor::publish_deferred_descriptor_cancellation(reactor,
                                                                      op);
    op->release_ref();
    return true;
  }

  io_result<> await_resume() noexcept {
    if (direct_) {
      auto ec = exchange(direct_error_, 0);
      auto resource = exchange(direct_resource_, resource_errc::none);
      direct_ = false;
      release_state_ref();
      return io_result<>{ec, resource};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();
    int ec = op->result_errno;
    auto resource = op->result_resource;
    if (op->owns_registry_entry)
      async_file_descriptor::release_active_fd_filter(state->reactor_core(),
                                                      op);
    if (op->descriptor && op->slot_key != detail::io_operation_slot_key::none)
      (void)op->descriptor->clear_pending_operation(op);
    state->end_live_operation(!op->completion_targets_reactor());
    op->release_awaiter_ref();
    release_state_ref();
    return io_result<>{ec, resource};
  }
};

class async_file_descriptor::scatter_gather_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::io_operation_base* op_ = nullptr;
  ::iovec vectors_[maximum_io_vectors_per_operation]{};
  size_t vector_count_ = 0;
  size_t total_bytes_ = 0;
  detail::io_operation_kind kind_ = detail::io_operation_kind::none;
  int16_t filter_ = 0;
  detail::io_operation_slot_key slot_key_ = detail::io_operation_slot_key::none;
  resource_errc direct_resource_ = resource_errc::none;
  int direct_error_ = 0;
  bool direct_ = false;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

  template <class Buffer>
  void copy_vectors(span<Buffer const> buffers) noexcept {
    vector_count_ = static_cast<size_t>(buffers.count);
    auto copied = detail::try_copy_io_vectors(
        vectors_, maximum_io_vectors_per_operation, buffers);
    if (!copied) {
      direct_ = true;
      direct_error_ = copied.error().system_error;
      direct_resource_ = copied.error().resource;
      vector_count_ = 0;
      return;
    }
    total_bytes_ = *copied;
    if (total_bytes_ == 0) direct_ = true;
  }

 public:
  scatter_gather_awaiter() noexcept = default;
  scatter_gather_awaiter(detail::descriptor_state* state,
                         span<mutable_buffer const> buffers) noexcept
      : state_{state},
        kind_{detail::io_operation_kind::readv},
        filter_{EVFILT_READ},
        slot_key_{detail::io_operation_slot_key::read} {
    if (state_) state_->add_ref();
    copy_vectors(buffers);
  }

  scatter_gather_awaiter(detail::descriptor_state* state,
                         span<const_buffer const> buffers) noexcept
      : state_{state},
        kind_{detail::io_operation_kind::writev},
        filter_{EVFILT_WRITE},
        slot_key_{detail::io_operation_slot_key::write} {
    if (state_) state_->add_ref();
    copy_vectors(buffers);
  }

  scatter_gather_awaiter(scatter_gather_awaiter const&) = delete;
  scatter_gather_awaiter& operator=(scatter_gather_awaiter const&) = delete;
  scatter_gather_awaiter(scatter_gather_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        vector_count_{other.vector_count_},
        total_bytes_{other.total_bytes_},
        kind_{other.kind_},
        filter_{other.filter_},
        slot_key_{other.slot_key_},
        direct_resource_{exchange(other.direct_resource_, resource_errc::none)},
        direct_error_{exchange(other.direct_error_, 0)},
        direct_{exchange(other.direct_, false)} {
    for (size_t i = 0; i < vector_count_; ++i) vectors_[i] = other.vectors_[i];
  }

  scatter_gather_awaiter& operator=(scatter_gather_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) op_->release_awaiter_ref();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      vector_count_ = other.vector_count_;
      total_bytes_ = other.total_bytes_;
      kind_ = other.kind_;
      filter_ = other.filter_;
      slot_key_ = other.slot_key_;
      direct_resource_ = exchange(other.direct_resource_, resource_errc::none);
      direct_error_ = exchange(other.direct_error_, 0);
      direct_ = exchange(other.direct_, false);
      for (size_t i = 0; i < vector_count_; ++i)
        vectors_[i] = other.vectors_[i];
    }
    return *this;
  }

  ~scatter_gather_awaiter() noexcept {
    if (op_) op_->release_awaiter_ref();
    release_state_ref();
  }

  bool await_ready() const noexcept { return direct_; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    detail::async_fd_maybe_pause_after_operation_submit_permit(
        state->native_handle(), filter_);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();
    auto token = env ? env->token : stop_token{};
    auto created = async_file_descriptor::try_create_operation(
        reactor, kind_, state->native_handle(), filter_, slot_key_);
    if (!created) {
      direct_ = true;
      direct_error_ = EAGAIN;
      direct_resource_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->vector_count = vector_count_;
    op->buffer_count = total_bytes_;
    for (size_t i = 0; i < vector_count_; ++i)
      op->native_payload.vectors[i] = vectors_[i];
    op->set_continuation(h);
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;
    op->cancellation_token = token;
    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->set_completion_target(target.executor, target.reactor_internal);
    op->add_ref();
    state->begin_live_operation(!target.reactor_internal);

    bool duplicate_or_busy = false;
    bool descriptor_slot_acquired = false;
    bool immediate_error = false;
    bool pending_wait = false;
    int immediate_ec = 0;
    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_fd_filter(reactor, op)) {
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(slot_key_, op)) {
      async_file_descriptor::release_active_fd_filter(reactor, op);
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else {
        pending_wait = true;
      }
    }

    if (duplicate_or_busy) {
      op->owns_registry_entry = 0;
      op->descriptor = nullptr;
    }
    if (pending_wait && token.stop_possible())
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);
    if (immediate_error) {
      op->kind = detail::io_operation_kind::synthetic;
      op->result_errno = immediate_ec;
      async_file_descriptor::publish_start(reactor, op, operation_permit);
    } else if (op->race_value() == detail::race_state::idle) {
      async_file_descriptor::publish_start(reactor, op, operation_permit);
    }
    if (descriptor_slot_acquired)
      async_file_descriptor::publish_deferred_descriptor_cancellation(reactor,
                                                                      op);
    op->release_ref();
    return true;
  }

  io_result<size_t> await_resume() noexcept {
    if (direct_) {
      auto ec = exchange(direct_error_, 0);
      auto resource = exchange(direct_resource_, resource_errc::none);
      direct_ = false;
      release_state_ref();
      return io_result<size_t>{ec, {0}, resource};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();
    int ec = op->result_errno;
    auto resource = op->result_resource;
    size_t bytes = op->byte_count;
    if (op->owns_registry_entry)
      async_file_descriptor::release_active_fd_filter(state->reactor_core(),
                                                      op);
    if (op->descriptor && op->slot_key != detail::io_operation_slot_key::none)
      (void)op->descriptor->clear_pending_operation(op);
    state->end_live_operation(!op->completion_targets_reactor());
    op->release_awaiter_ref();
    release_state_ref();
    return io_result<size_t>{ec, {bytes}, resource};
  }
};

class async_file_descriptor::accept_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::io_operation_base* op_ = nullptr;
  resource_errc resource_error_ = resource_errc::none;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

 public:
  accept_awaiter() noexcept = default;
  explicit accept_awaiter(detail::descriptor_state* state) noexcept
      : state_{state} {
    if (state_) state_->add_ref();
  }
  accept_awaiter(accept_awaiter const&) = delete;
  accept_awaiter& operator=(accept_awaiter const&) = delete;
  accept_awaiter(accept_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        resource_error_{exchange(other.resource_error_, resource_errc::none)} {}

  accept_awaiter& operator=(accept_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) {
        if (op_->accepted_native_fd >= 0)
          async_file_descriptor::release_accepted_descriptor_reservation(op_);
        op_->release_awaiter_ref();
      }
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      resource_error_ = exchange(other.resource_error_, resource_errc::none);
    }
    return *this;
  }

  ~accept_awaiter() noexcept {
    if (op_) {
      if (op_->accepted_native_fd >= 0)
        async_file_descriptor::release_accepted_descriptor_reservation(op_);
      op_->release_awaiter_ref();
    }
    release_state_ref();
  }

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    detail::async_fd_maybe_pause_after_operation_submit_permit(
        state->native_handle(), EVFILT_READ);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();
    auto token = env ? env->token : stop_token{};
    auto created = async_file_descriptor::try_create_operation(
        reactor, detail::io_operation_kind::accept, state->native_handle(),
        EVFILT_READ, detail::io_operation_slot_key::read);
    if (!created) {
      resource_error_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->set_continuation(h);
    op->completion_cleanup = &async_file_descriptor::accept_completion_cleanup;
    op->cancellation_token = token;
    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->set_completion_target(target.executor, target.reactor_internal);
    op->add_ref();
    state->begin_live_operation(!target.reactor_internal);

    bool duplicate_or_busy = false;
    bool descriptor_slot_acquired = false;
    bool immediate_error = false;
    bool pending_wait = false;
    int immediate_ec = 0;
    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_fd_filter(reactor, op)) {
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(
                   detail::io_operation_slot_key::read, op)) {
      async_file_descriptor::release_active_fd_filter(reactor, op);
      duplicate_or_busy = true;
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else {
        auto accepted_lease =
            async_file_descriptor::try_reserve_accepted_descriptor(reactor);
        if (!accepted_lease) {
          immediate_error = true;
          immediate_ec = EAGAIN;
          op->result_resource = accepted_lease.error();
        } else {
          op->accepted_descriptor_owner = &reactor;
          op->accepted_descriptor_lease = *accepted_lease;
          pending_wait = true;
        }
      }
    }

    if (duplicate_or_busy) {
      op->owns_registry_entry = 0;
      op->descriptor = nullptr;
    }
    if (pending_wait && token.stop_possible())
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);
    if (immediate_error) {
      op->kind = detail::io_operation_kind::synthetic;
      op->result_errno = immediate_ec;
      async_file_descriptor::publish_start(reactor, op, operation_permit);
    } else if (op->race_value() == detail::race_state::idle) {
      async_file_descriptor::publish_start(reactor, op, operation_permit);
    }
    if (descriptor_slot_acquired)
      async_file_descriptor::publish_deferred_descriptor_cancellation(reactor,
                                                                      op);
    op->release_ref();
    return true;
  }

  socket_accept_result await_resume() noexcept {
    if (resource_error_ != resource_errc::none) {
      auto error = exchange(resource_error_, resource_errc::none);
      release_state_ref();
      return socket_accept_result{EAGAIN, error, {}, {}};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();
    int ec = op->result_errno;
    auto resource = op->result_resource;
    socket_address peer{};
    if (op->socket_address_length != 0) {
      auto length = op->socket_address_length;
      if (static_cast<size_t>(length) > sizeof(peer.storage))
        length = static_cast<::socklen_t>(sizeof(peer.storage));
      __builtin_memcpy(&peer.storage, &op->native_payload.address,
                       static_cast<size_t>(length));
      peer.length = length;
    }

    detail::descriptor_state* accepted_state = nullptr;
    if (ec == 0 && resource == resource_errc::none) {
      auto accepted = async_file_descriptor::take_accepted_descriptor_state(op);
      if (accepted) {
        accepted_state = *accepted;
      } else {
        ec = accepted.error().system_error;
        resource = accepted.error().resource;
      }
    }

    if (op->owns_registry_entry)
      async_file_descriptor::release_active_fd_filter(state->reactor_core(),
                                                      op);
    if (op->descriptor && op->slot_key != detail::io_operation_slot_key::none)
      (void)op->descriptor->clear_pending_operation(op);
    state->end_live_operation(!op->completion_targets_reactor());
    op->release_awaiter_ref();
    release_state_ref();
    return socket_accept_result{ec, resource,
                                async_file_descriptor{accepted_state}, peer};
  }
};

inline async_file_descriptor::readiness_awaiter
async_file_descriptor::wait_readable() noexcept {
  return readiness_awaiter{state_, detail::io_operation_kind::wait_readable,
                           EVFILT_READ};
}

inline async_file_descriptor::readiness_awaiter
async_file_descriptor::wait_writable() noexcept {
  return readiness_awaiter{state_, detail::io_operation_kind::wait_writable,
                           EVFILT_WRITE};
}

inline async_file_descriptor::read_some_awaiter
async_file_descriptor::read_some(mutable_buffer buffer) noexcept {
  return read_some_awaiter{state_, buffer};
}

inline async_file_descriptor::write_some_awaiter
async_file_descriptor::write_some(const_buffer buffer) noexcept {
  return write_some_awaiter{state_, buffer};
}

inline async_file_descriptor::accept_awaiter
async_file_descriptor::accept() noexcept {
  return accept_awaiter{state_};
}

inline async_file_descriptor::connect_awaiter async_file_descriptor::connect(
    socket_address address) noexcept {
  return connect_awaiter{state_, address};
}

inline async_file_descriptor::scatter_gather_awaiter
async_file_descriptor::readv(span<mutable_buffer const> buffers) noexcept {
  return scatter_gather_awaiter{state_, buffers};
}

inline async_file_descriptor::scatter_gather_awaiter
async_file_descriptor::writev(span<const_buffer const> buffers) noexcept {
  return scatter_gather_awaiter{state_, buffers};
}

namespace detail {

struct async_fd_test_access {
  static descriptor_state* state(async_file_descriptor& fd) noexcept {
    return fd.state_;
  }

  static descriptor_state const* state(
      async_file_descriptor const& fd) noexcept {
    return fd.state_;
  }
};

}  // namespace detail

}  // namespace ogi

#elif OGI_PLATFORM_LINUX && OGI_HAVE_LINUX_EPOLL_EVENTFD

#include <coroutine>

#include <ogi/type_traits.hpp>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/buffer.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/io_reactor.hpp>
#include <ogi/coro/io_result.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/pthread/mutex.hpp>
#include <ogi/utility.hpp>

namespace ogi {

class async_file_descriptor;

enum class async_fd_ownership : uint8_t { borrowed = 0, owned = 1 };

namespace detail {

enum class descriptor_capability : uint8_t {
  invalid = 0,
  supported,
  unsupported,
};

struct async_fd_test_access;

#ifdef OGI_CORO_REACTOR_TEST_HOOKS
struct async_fd_setup_pause_hook {
  int fd = -1;
  linux_io_operation_slot_key slot_key = linux_io_operation_slot_key::none;
  size_t entered = 0;
  size_t release = 0;
};

inline async_fd_setup_pause_hook* async_fd_setup_pause_hook_ptr = nullptr;

inline void async_fd_maybe_pause_after_slot_publish(
    linux_io_operation const* op) noexcept {
  auto* hook =
      atomic_load(&async_fd_setup_pause_hook_ptr, memory_order::acquire);
  if (!hook || !op) return;
  if (hook->fd != op->fd || hook->slot_key != op->slot_key) return;

  atomic_fetch_add(&hook->entered, size_t{1}, memory_order::release);
  bounded_spin_until([hook] noexcept {
    return atomic_load(&hook->release, memory_order::acquire) != 0;
  });
}
#else
inline void async_fd_maybe_pause_after_slot_publish(
    linux_io_operation const*) noexcept {}
#endif

struct descriptor_state {
 private:
  uint32_t ref_count_ = 1;
  size_t live_operations_ = 0;
  io_reactor_core* reactor_ = nullptr;
  int fd_ = -1;
  uint8_t owns_fd_ = 0;
  descriptor_capability capability_ = descriptor_capability::invalid;
  int validation_errno_ = EBADF;
  mutex slot_lock_;
  linux_io_operation* read_pending_ = nullptr;
  linux_io_operation* write_pending_ = nullptr;
  uint8_t closing_ = 0;
  uint8_t released_ = 0;
  reactor_slot_lease allocation_lease_{};

  static int errno_or_ebadf() noexcept { return errno != 0 ? errno : EBADF; }

  static bool eventfd_proc_target(int fd) noexcept {
    char path[64];
    int n = ::snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(path)) return false;

    char target[128];
    errno = 0;
    auto len = ::readlink(path, target, sizeof(target) - 1);
    if (len < 0) return false;
    target[len] = '\0';

    char const prefix[] = "anon_inode:[eventfd";
    for (size_t i = 0; i < sizeof(prefix) - 1; ++i) {
      if (target[i] != prefix[i]) return false;
    }
    return true;
  }

  static bool supported_mode(int fd, mode_t mode) noexcept {
    return S_ISFIFO(mode) || S_ISSOCK(mode) || eventfd_proc_target(fd);
  }

  linux_io_operation*& slot_ref_locked(
      linux_io_operation_slot_key key) noexcept {
    switch (key) {
      case linux_io_operation_slot_key::read:
        return read_pending_;
      case linux_io_operation_slot_key::write:
        return write_pending_;
      default:
        trap();
    }
  }

  linux_io_operation* slot_value_locked(
      linux_io_operation_slot_key key) const noexcept {
    switch (key) {
      case linux_io_operation_slot_key::read:
        return read_pending_;
      case linux_io_operation_slot_key::write:
        return write_pending_;
      default:
        trap();
    }
  }

  void validate_native_handle() noexcept {
    capability_ = descriptor_capability::invalid;
    validation_errno_ = EBADF;

    if (fd_ < 0) return;

    struct stat st{};
    errno = 0;
    if (::fstat(fd_, &st) != 0) {
      validation_errno_ = errno_or_ebadf();
      return;
    }

    errno = 0;
    int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0) {
      validation_errno_ = errno_or_ebadf();
      return;
    }

    if ((flags & O_NONBLOCK) == 0) {
      capability_ = descriptor_capability::unsupported;
      validation_errno_ = EINVAL;
      return;
    }

    if (supported_mode(fd_, st.st_mode)) {
      capability_ = descriptor_capability::supported;
      validation_errno_ = 0;
      return;
    }

    capability_ = descriptor_capability::unsupported;
    validation_errno_ = EOPNOTSUPP;
  }

  void close_native_if_owned() noexcept {
    int fd = fd_;
    bool owns = owns_fd_ != 0;
    fd_ = -1;
    owns_fd_ = 0;
    capability_ = descriptor_capability::invalid;
    validation_errno_ = EBADF;
    closing_ = 1;

    if (owns && fd >= 0) (void)::close(fd);
  }

 public:
  descriptor_state(io_reactor_core& reactor, int fd, bool owns_fd,
                   reactor_slot_lease allocation_lease) noexcept
      : reactor_{&reactor},
        fd_{fd},
        owns_fd_{owns_fd ? uint8_t{1} : uint8_t{0}},
        allocation_lease_{allocation_lease} {
    if (!allocation_lease_) trap();
    reactor_->retain();
    validate_native_handle();
  }

  ~descriptor_state() noexcept {
    if (atomic_load(&ref_count_, memory_order::relaxed) != 0) trap();
    if (atomic_load(&live_operations_, memory_order::acquire) != 0) trap();
    {
      lock_guard<mutex> guard{slot_lock_};
      if (read_pending_ != nullptr || write_pending_ != nullptr) trap();
    }
    close_native_if_owned();
    reactor_ = nullptr;
    allocation_lease_ = {};
  }

  descriptor_state(descriptor_state const&) = delete;
  descriptor_state& operator=(descriptor_state const&) = delete;

  void add_ref() noexcept {
    auto old = atomic_load(&ref_count_, memory_order::acquire);
    for (;;) {
      if (old == 0 || old == ~uint32_t{0}) trap();
      auto desired = old + 1;
      if (atomic_compare_exchange_weak(&ref_count_, &old, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire))
        return;
    }
  }

  void release_ref() noexcept {
    auto old = atomic_load(&ref_count_, memory_order::acquire);
    for (;;) {
      if (old == 0) trap();
      auto desired = old - 1;
      if (atomic_compare_exchange_weak(&ref_count_, &old, desired,
                                       memory_order::acq_rel,
                                       memory_order::acquire)) {
        if (desired == 0) {
          auto* reactor = reactor_;
          auto lease = allocation_lease_;
          if (!reactor || !lease) trap();
          this->~descriptor_state();
          reactor->release_descriptor_state_slot(lease);
          reactor->release();
        }
        return;
      }
    }
  }

  void begin_live_operation(bool external_completion_target = false) noexcept {
    add_ref();
    auto old =
        atomic_fetch_add(&live_operations_, size_t{1}, memory_order::acq_rel);
    if (old == ~size_t{0}) trap();
    reactor_->increment_live_io_operation(external_completion_target);
  }

  void end_live_operation(bool external_completion_target = false) noexcept {
    auto old =
        atomic_fetch_sub(&live_operations_, size_t{1}, memory_order::acq_rel);
    if (old == 0) trap();
    reactor_->decrement_live_io_operation(external_completion_target);
    release_ref();
  }

  size_t live_operations() const noexcept {
    return atomic_load(&live_operations_, memory_order::acquire);
  }

  bool has_live_operations() const noexcept { return live_operations() != 0; }

  void require_no_live_operations() noexcept {
    if (has_live_operations()) trap();
    lock_guard<mutex> guard{slot_lock_};
    if (read_pending_ != nullptr || write_pending_ != nullptr) trap();
  }

  io_reactor_core& reactor_core() const noexcept {
    if (!reactor_) trap();
    return *reactor_;
  }

  executor_handle reactor_executor() const noexcept {
    return executor_handle{reactor_core()};
  }

  int native_handle() const noexcept { return fd_; }
  bool owns_native_handle() const noexcept { return owns_fd_ != 0; }
  descriptor_capability capability() const noexcept { return capability_; }
  bool supported() const noexcept {
    return capability_ == descriptor_capability::supported;
  }
  int validation_error() const noexcept { return validation_errno_; }

  bool try_set_pending_operation(linux_io_operation_slot_key key,
                                 linux_io_operation* op) noexcept {
    if (!op) trap();
    lock_guard<mutex> guard{slot_lock_};
    auto*& slot = slot_ref_locked(key);
    if (slot != nullptr) return false;

    if (op->descriptor != nullptr && op->descriptor != this) trap();
    if (op->slot_key != linux_io_operation_slot_key::none &&
        op->slot_key != key)
      trap();

    op->add_ref();
    op->descriptor = this;
    op->slot_key = key;
    slot = op;
    return true;
  }

  bool clear_pending_operation(linux_io_operation* op) noexcept {
    if (!op) trap();
    if (op->slot_key == linux_io_operation_slot_key::none) return false;

    bool matched = false;
    {
      lock_guard<mutex> guard{slot_lock_};
      auto*& slot = slot_ref_locked(op->slot_key);
      if (slot == op) {
        slot = nullptr;
        matched = true;
      } else if (slot != nullptr) {
        trap();
      }
    }
    if (matched) op->release_ref();
    return matched;
  }

  bool has_pending_operation(linux_io_operation_slot_key key) noexcept {
    lock_guard<mutex> guard{slot_lock_};
    return slot_value_locked(key) != nullptr;
  }

  bool pending_operation_registered(linux_io_operation_slot_key key) noexcept {
    lock_guard<mutex> guard{slot_lock_};
    auto* op = slot_value_locked(key);
    return op && atomic_load(&op->registered, memory_order::acquire) != 0;
  }

  linux_io_operation* request_cancellation_for_pending_operation(
      linux_io_operation_slot_key key, bool* requested) noexcept {
    if (requested) *requested = false;

    lock_guard<mutex> guard{slot_lock_};
    auto* op = slot_value_locked(key);
    if (!op) return nullptr;

    if (requested) *requested = true;
    if (op->defer_descriptor_cancellation_unless_ready()) return nullptr;

    op->add_ref();
    return op;
  }

  linux_io_operation* request_cancellation_for_pending_operation_if(
      linux_io_operation_slot_key key, linux_io_operation* expected,
      bool* requested) noexcept {
    if (!expected) trap();
    if (requested) *requested = false;

    lock_guard<mutex> guard{slot_lock_};
    auto* op = slot_value_locked(key);
    if (op != expected) return nullptr;

    if (requested) *requested = true;
    if (op->defer_descriptor_cancellation_unless_ready()) return nullptr;

    op->add_ref();
    return op;
  }

  int release_native_handle() noexcept {
    require_no_live_operations();
    int fd = fd_;
    fd_ = -1;
    owns_fd_ = 0;
    capability_ = descriptor_capability::invalid;
    validation_errno_ = EBADF;
    released_ = 1;
    return fd;
  }

  void close_for_wrapper() noexcept {
    require_no_live_operations();
    close_native_if_owned();
  }
};

static_assert(sizeof(descriptor_state) <=
              io_reactor_core::descriptor_slot_bytes);
static_assert(alignof(descriptor_state) <=
              io_reactor_core::reactor_slot_alignment);

}  // namespace detail

class async_file_descriptor {
  friend struct detail::async_fd_test_access;

 public:
  using native_handle_type = int;
  class readiness_awaiter;
  class read_some_awaiter;
  class write_some_awaiter;
  class accept_awaiter;
  class connect_awaiter;
  class scatter_gather_awaiter;

 private:
  detail::descriptor_state* state_ = nullptr;

  struct completion_target_choice {
    executor_ref executor{};
    bool external = false;
  };

  explicit async_file_descriptor(detail::descriptor_state* state) noexcept
      : state_{state} {}

  [[nodiscard]] static expected<detail::descriptor_state*, resource_errc>
  try_create_state_unchecked(io_reactor& reactor, native_handle_type fd,
                             async_fd_ownership ownership) noexcept {
    auto* core = executor_core_traits<io_reactor>::core(reactor);
    if (!core) return unexpected{resource_errc::invalid_region};
    auto lease = core->try_acquire_descriptor_state_slot();
    if (!lease) return unexpected{lease.error()};
    auto* state = ::new (lease->data) detail::descriptor_state{
        *core, fd, ownership == async_fd_ownership::owned, *lease};
    return state;
  }

  [[nodiscard]] static expected<detail::descriptor_state*,
                                async_fd_admission_error>
  try_create_state(io_reactor& reactor, native_handle_type fd,
                   async_fd_ownership ownership) noexcept {
    auto created = try_create_state_unchecked(reactor, fd, ownership);
    if (!created)
      return unexpected{async_fd_admission_error{created.error(), 0}};
    auto* state = *created;
    auto validation = state->validation_error();
    if (validation == 0) return state;

    // Checked attachment is transactional: validation failure returns the
    // descriptor unchanged even when the requested policy was owned.
    auto* core = executor_core_traits<io_reactor>::core(reactor);
    if (!core) trap();
    core->record_descriptor_state_failure();
    if (state->release_native_handle() != fd) trap();
    state->release_ref();
    return unexpected{async_fd_admission_error{
        resource_errc::unsupported_resource, validation}};
  }

  static bool reactor_accepting(io_reactor_core& reactor) noexcept {
    return reactor.accepting_operations();
  }

  static detail::submit_gate::permit acquire_operation_submit_permit(
      io_reactor_core& reactor) noexcept {
    return reactor.acquire_operation_submit_permit();
  }

  static bool reserve_active_operation(
      io_reactor_core& reactor, detail::linux_io_operation* op) noexcept {
    return reactor.try_reserve_active_operation(op);
  }

  static void release_active_operation(
      io_reactor_core& reactor, detail::linux_io_operation* op) noexcept {
    reactor.release_active_operation(op);
  }

  [[nodiscard]] static expected<detail::linux_io_operation*, resource_errc>
  try_create_operation(io_reactor_core& reactor) noexcept {
    return reactor.try_create_operation();
  }

  static void start_operation(
      io_reactor_core& reactor, detail::linux_io_operation* op,
      detail::submit_gate::permit const& operation_permit) noexcept {
    reactor.start_operation(op, operation_permit);
  }

  static void complete_immediate(io_reactor_core& reactor,
                                 detail::linux_io_operation* op, int ec,
                                 size_t bytes) noexcept {
    reactor.complete_immediate(op, ec, bytes);
  }

  static void cancel_immediate(io_reactor_core& reactor,
                               detail::linux_io_operation* op) noexcept {
    reactor.cancel_immediate(op);
  }

  static bool publish_cancel_adopt_ref(
      io_reactor_core& reactor, detail::linux_io_operation* op) noexcept {
    return reactor.try_publish_cancel_adopt_ref(op);
  }

  static void descriptor_completion_cleanup(
      detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    op->uninstall_stop_callback();
    if (op->descriptor &&
        op->slot_key != detail::linux_io_operation_slot_key::none)
      (void)op->descriptor->clear_pending_operation(op);
    op->descriptor = nullptr;
    op->slot_key = detail::linux_io_operation_slot_key::none;
    op->clear_descriptor_cancellation_state();
  }

  [[nodiscard]] static expected<detail::reactor_slot_lease, resource_errc>
  try_reserve_accepted_descriptor(io_reactor_core& reactor) noexcept {
    return reactor.try_acquire_descriptor_state_slot();
  }

  static void release_accepted_descriptor_reservation(
      detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    if (op->accepted_native_fd >= 0)
      (void)::close(exchange(op->accepted_native_fd, -1));
    if (op->accepted_descriptor_lease) {
      auto* owner = op->accepted_descriptor_owner;
      if (!owner) trap();
      auto lease = op->accepted_descriptor_lease;
      op->accepted_descriptor_lease = {};
      op->accepted_descriptor_owner = nullptr;
      owner->release_descriptor_state_slot(lease);
    } else {
      op->accepted_descriptor_owner = nullptr;
    }
  }

  static void accept_completion_cleanup(
      detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    if (op->accepted_native_fd < 0) release_accepted_descriptor_reservation(op);
    descriptor_completion_cleanup(op);
  }

  [[nodiscard]] static expected<detail::descriptor_state*,
                                async_fd_admission_error>
  take_accepted_descriptor_state(detail::linux_io_operation* op) noexcept {
    if (!op || op->accepted_native_fd < 0 || !op->accepted_descriptor_owner ||
        !op->accepted_descriptor_lease)
      trap();
    auto fd = exchange(op->accepted_native_fd, -1);
    auto* owner = exchange(op->accepted_descriptor_owner, nullptr);
    auto lease = op->accepted_descriptor_lease;
    op->accepted_descriptor_lease = {};
    auto* state =
        ::new (lease.data) detail::descriptor_state{*owner, fd, true, lease};
    auto validation = state->validation_error();
    if (validation == 0) return state;

    owner->record_descriptor_state_failure();
    state->release_ref();
    return unexpected{async_fd_admission_error{
        resource_errc::unsupported_resource, validation}};
  }

  static completion_target_choice choose_completion_target(
      io_reactor_core& reactor, io_env const* env) noexcept {
    executor_ref selected{};
    if (env && env->compute_executor)
      selected = env->compute_executor;
    else if (env && env->executor)
      selected = env->executor;
    else
      selected = executor_ref{reactor};

    return {selected, !same_executor(selected, reactor)};
  }

  static bool request_descriptor_cancellation(
      detail::descriptor_state* state,
      detail::linux_io_operation_slot_key key) noexcept {
    if (!state) return false;

    bool requested = false;
    auto* op =
        state->request_cancellation_for_pending_operation(key, &requested);
    if (op) return publish_cancel_adopt_ref(state->reactor_core(), op);
    return requested;
  }

  static void request_stop_cancellation(
      detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    auto* state = op->descriptor;
    if (!state || op->slot_key == detail::linux_io_operation_slot_key::none)
      return;
    auto* refed = state->request_cancellation_for_pending_operation_if(
        op->slot_key, op, nullptr);
    if (!refed) return;
    (void)publish_cancel_adopt_ref(state->reactor_core(), refed);
  }

  static bool publish_deferred_descriptor_cancellation(
      io_reactor_core& reactor, detail::linux_io_operation* op) noexcept {
    if (!op) trap();
    if (!op->arm_descriptor_cancellation_and_take_request()) return false;
    if (op->race_value() != detail::race_state::idle) return true;

    op->add_ref();
    return publish_cancel_adopt_ref(reactor, op);
  }

 public:
  async_file_descriptor() noexcept = default;

  async_file_descriptor(
      io_reactor& reactor, native_handle_type fd,
      async_fd_ownership ownership = async_fd_ownership::owned)
      : state_{} {
    auto state = try_create_state_unchecked(reactor, fd, ownership);
    if (!state) trap();
    state_ = *state;
  }

  async_file_descriptor(async_file_descriptor const&) = delete;
  async_file_descriptor& operator=(async_file_descriptor const&) = delete;
  async_file_descriptor(async_file_descriptor&& other) noexcept
      : state_{exchange(other.state_, nullptr)} {}

  async_file_descriptor& operator=(async_file_descriptor&& other) noexcept {
    if (this != &other) {
      reset();
      state_ = exchange(other.state_, nullptr);
    }
    return *this;
  }

  ~async_file_descriptor() noexcept { reset(); }

  static io_result<> set_nonblocking(native_handle_type fd) noexcept {
    errno = 0;
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return io_result<>{errno != 0 ? errno : EBADF};
    if ((flags & O_NONBLOCK) != 0) return io_result<>{0};

    errno = 0;
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
      return io_result<>{errno != 0 ? errno : EBADF};
    return io_result<>{0};
  }

  static async_file_descriptor borrowed(io_reactor& reactor,
                                        native_handle_type fd) {
    auto result = try_adopt(reactor, fd, async_fd_ownership::borrowed);
    if (!result) trap();
    return ogi::move(*result);
  }

  [[nodiscard]] static expected<async_file_descriptor, async_fd_admission_error>
  try_adopt(io_reactor& reactor, native_handle_type fd,
            async_fd_ownership ownership = async_fd_ownership::owned) noexcept {
    auto state = try_create_state(reactor, fd, ownership);
    if (!state) return unexpected{state.error()};
    return async_file_descriptor{*state};
  }

  [[nodiscard]] static expected<async_file_descriptor, async_fd_admission_error>
  try_borrowed(io_reactor& reactor, native_handle_type fd) noexcept {
    return try_adopt(reactor, fd, async_fd_ownership::borrowed);
  }

  void reset() noexcept {
    auto* old = exchange(state_, nullptr);
    if (!old) return;
    old->close_for_wrapper();
    old->release_ref();
  }

  void reset(io_reactor& reactor, native_handle_type fd,
             async_fd_ownership ownership = async_fd_ownership::owned) {
    auto result = try_reset(reactor, fd, ownership);
    if (!result) trap();
  }

  [[nodiscard]] expected<void, async_fd_admission_error> try_reset(
      io_reactor& reactor, native_handle_type fd,
      async_fd_ownership ownership = async_fd_ownership::owned) noexcept {
    auto replacement = try_create_state(reactor, fd, ownership);
    if (!replacement) return unexpected{replacement.error()};
    auto* old = exchange(state_, *replacement);
    if (old) {
      old->close_for_wrapper();
      old->release_ref();
    }
    return {};
  }

  void assign(io_reactor& reactor, native_handle_type fd,
              async_fd_ownership ownership = async_fd_ownership::owned) {
    reset(reactor, fd, ownership);
  }

  [[nodiscard]] expected<void, async_fd_admission_error> try_assign(
      io_reactor& reactor, native_handle_type fd,
      async_fd_ownership ownership = async_fd_ownership::owned) noexcept {
    return try_reset(reactor, fd, ownership);
  }

  native_handle_type release() noexcept {
    auto* old = exchange(state_, nullptr);
    if (!old) return -1;
    auto fd = old->release_native_handle();
    old->release_ref();
    return fd;
  }
  void close() noexcept { reset(); }

  bool cancel_read() noexcept {
    return request_descriptor_cancellation(
        state_, detail::linux_io_operation_slot_key::read);
  }

  bool cancel_write() noexcept {
    return request_descriptor_cancellation(
        state_, detail::linux_io_operation_slot_key::write);
  }

  bool cancel() noexcept {
    auto* state = state_;
    if (!state) return false;
    bool requested = request_descriptor_cancellation(
        state, detail::linux_io_operation_slot_key::read);
    requested = request_descriptor_cancellation(
                    state, detail::linux_io_operation_slot_key::write) ||
                requested;
    return requested;
  }

  native_handle_type native_handle() const noexcept {
    return state_ ? state_->native_handle() : -1;
  }
  native_handle_type get() const noexcept { return native_handle(); }
  explicit operator bool() const noexcept { return native_handle() >= 0; }

  bool owns_native_handle() const noexcept {
    return state_ != nullptr && state_->owns_native_handle();
  }
  bool supported() const noexcept {
    return state_ != nullptr && state_->supported();
  }
  int validation_error() const noexcept {
    return state_ ? state_->validation_error() : EBADF;
  }
  detail::descriptor_capability capability() const noexcept {
    return state_ ? state_->capability()
                  : detail::descriptor_capability::invalid;
  }

  io_reactor* reactor() const noexcept { return nullptr; }
  executor_handle reactor_executor() const noexcept {
    return state_ ? state_->reactor_executor() : executor_handle{};
  }

  readiness_awaiter wait_readable() noexcept;
  readiness_awaiter wait_writable() noexcept;
  read_some_awaiter read_some(mutable_buffer buffer) noexcept;
  write_some_awaiter write_some(const_buffer buffer) noexcept;
  accept_awaiter accept() noexcept;
  connect_awaiter connect(socket_address address) noexcept;
  scatter_gather_awaiter readv(span<mutable_buffer const> buffers) noexcept;
  scatter_gather_awaiter writev(span<const_buffer const> buffers) noexcept;
};

struct socket_accept_result {
  int ec{};
  resource_errc resource{resource_errc::none};
  async_file_descriptor descriptor{};
  socket_address peer{};

  [[nodiscard]] explicit operator bool() const noexcept {
    return ec == 0 && resource == resource_errc::none &&
           static_cast<bool>(descriptor);
  }
};

class async_file_descriptor::readiness_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::linux_io_operation* op_ = nullptr;
  detail::linux_io_operation_kind kind_ = detail::linux_io_operation_kind::none;
  uint32_t epoll_events_ = 0;
  detail::linux_io_operation_slot_key slot_key_ =
      detail::linux_io_operation_slot_key::none;
  resource_errc resource_error_ = resource_errc::none;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

 public:
  readiness_awaiter() noexcept = default;
  readiness_awaiter(detail::descriptor_state* state,
                    detail::linux_io_operation_kind kind, uint32_t epoll_events,
                    detail::linux_io_operation_slot_key slot_key) noexcept
      : state_{state},
        kind_{kind},
        epoll_events_{epoll_events},
        slot_key_{slot_key} {
    if (state_) state_->add_ref();
  }

  readiness_awaiter(readiness_awaiter const&) = delete;
  readiness_awaiter& operator=(readiness_awaiter const&) = delete;
  readiness_awaiter(readiness_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        kind_{other.kind_},
        epoll_events_{other.epoll_events_},
        slot_key_{other.slot_key_},
        resource_error_{exchange(other.resource_error_, resource_errc::none)} {}

  readiness_awaiter& operator=(readiness_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) trap();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      kind_ = other.kind_;
      epoll_events_ = other.epoll_events_;
      slot_key_ = other.slot_key_;
      resource_error_ = exchange(other.resource_error_, resource_errc::none);
    }
    return *this;
  }

  ~readiness_awaiter() noexcept {
    if (op_) trap();
    release_state_ref();
  }

  bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto created = async_file_descriptor::try_create_operation(reactor);
    if (!created) {
      resource_error_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->kind = kind_;
    op->slot_key = slot_key_;
    op->fd = state->native_handle();
    op->epoll_events = epoll_events_;
    op->continuation = h;
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->completion_executor = ogi::move(target.executor);
    op->external_completion_target = target.external ? uint8_t{1} : uint8_t{0};

    op->add_ref();
    state->begin_live_operation(op->external_completion_target != 0);

    bool immediate_error = false;
    bool pending_wait = false;
    bool descriptor_slot_acquired = false;
    int immediate_ec = 0;
    stop_token token = env ? env->token : stop_token{};

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_operation(reactor, op)) {
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(slot_key_, op)) {
      async_file_descriptor::release_active_operation(reactor, op);
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else {
        pending_wait = true;
      }
    }

    if (pending_wait && token.stop_possible()) {
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);
    }

    bool deferred_cancel = false;
    if (descriptor_slot_acquired)
      deferred_cancel =
          async_file_descriptor::publish_deferred_descriptor_cancellation(
              reactor, op);

    if (!deferred_cancel) {
      if (immediate_error && immediate_ec == ECANCELED)
        async_file_descriptor::cancel_immediate(reactor, op);
      else if (immediate_error)
        async_file_descriptor::complete_immediate(reactor, op, immediate_ec, 0);
      else if (pending_wait)
        async_file_descriptor::start_operation(reactor, op, operation_permit);
      else
        trap();
    }

    op->release_ref();
    return true;
  }

  io_result<> await_resume() noexcept {
    if (resource_error_ != resource_errc::none) {
      auto error = exchange(resource_error_, resource_errc::none);
      release_state_ref();
      return io_result<>{EAGAIN, error};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();

    int ec = op->result_errno;
    auto resource = op->result_resource;
    if (op->owns_active_slot)
      async_file_descriptor::release_active_operation(state->reactor_core(),
                                                      op);
    state->end_live_operation(op->external_completion_target != 0);
    op->release_ref();
    release_state_ref();
    return io_result<>{ec, resource};
  }
};

class async_file_descriptor::read_some_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::linux_io_operation* op_ = nullptr;
  mutable_buffer buffer_{};
  detail::linux_io_operation_slot_key slot_key_ =
      detail::linux_io_operation_slot_key::read;
  resource_errc resource_error_ = resource_errc::none;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

 public:
  read_some_awaiter() noexcept = default;
  read_some_awaiter(detail::descriptor_state* state,
                    mutable_buffer buffer) noexcept
      : state_{state}, buffer_{buffer} {
    if (state_) state_->add_ref();
  }
  read_some_awaiter(read_some_awaiter const&) = delete;
  read_some_awaiter& operator=(read_some_awaiter const&) = delete;
  read_some_awaiter(read_some_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        buffer_{other.buffer_},
        slot_key_{other.slot_key_},
        resource_error_{exchange(other.resource_error_, resource_errc::none)} {}

  read_some_awaiter& operator=(read_some_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) trap();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      buffer_ = other.buffer_;
      slot_key_ = other.slot_key_;
      resource_error_ = exchange(other.resource_error_, resource_errc::none);
    }
    return *this;
  }

  ~read_some_awaiter() noexcept {
    if (op_) trap();
    release_state_ref();
  }

  bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto created = async_file_descriptor::try_create_operation(reactor);
    if (!created) {
      resource_error_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->kind = detail::linux_io_operation_kind::read_some;
    op->slot_key = slot_key_;
    op->fd = state->native_handle();
    op->epoll_events = EPOLLIN;
    op->buffer_data = buffer_.data;
    op->buffer_count = static_cast<size_t>(buffer_.count);
    op->continuation = h;
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->completion_executor = ogi::move(target.executor);
    op->external_completion_target = target.external ? uint8_t{1} : uint8_t{0};

    op->add_ref();
    state->begin_live_operation(op->external_completion_target != 0);

    bool immediate_error = false;
    bool pending_wait = false;
    bool descriptor_slot_acquired = false;
    int immediate_ec = 0;
    size_t immediate_bytes = 0;
    stop_token token = env ? env->token : stop_token{};

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_operation(reactor, op)) {
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(slot_key_, op)) {
      async_file_descriptor::release_active_operation(reactor, op);
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else if (buffer_.count == 0) {
        immediate_error = true;
        immediate_ec = 0;
        immediate_bytes = 0;
      } else {
        pending_wait = true;
      }
    }

    if (pending_wait && token.stop_possible()) {
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);
    }

    bool deferred_cancel = false;
    if (descriptor_slot_acquired)
      deferred_cancel =
          async_file_descriptor::publish_deferred_descriptor_cancellation(
              reactor, op);

    if (!deferred_cancel) {
      if (immediate_error && immediate_ec == ECANCELED)
        async_file_descriptor::cancel_immediate(reactor, op);
      else if (immediate_error)
        async_file_descriptor::complete_immediate(reactor, op, immediate_ec,
                                                  immediate_bytes);
      else if (pending_wait)
        async_file_descriptor::start_operation(reactor, op, operation_permit);
      else
        trap();
    }

    op->release_ref();
    return true;
  }

  io_result<size_t> await_resume() noexcept {
    if (resource_error_ != resource_errc::none) {
      auto error = exchange(resource_error_, resource_errc::none);
      release_state_ref();
      return io_result<size_t>{EAGAIN, {0}, error};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();

    int ec = op->result_errno;
    auto resource = op->result_resource;
    size_t bytes = op->byte_count;
    if (op->owns_active_slot)
      async_file_descriptor::release_active_operation(state->reactor_core(),
                                                      op);
    state->end_live_operation(op->external_completion_target != 0);
    op->release_ref();
    release_state_ref();
    return io_result<size_t>{ec, {bytes}, resource};
  }
};

class async_file_descriptor::write_some_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::linux_io_operation* op_ = nullptr;
  const_buffer buffer_{};
  detail::linux_io_operation_slot_key slot_key_ =
      detail::linux_io_operation_slot_key::write;
  resource_errc resource_error_ = resource_errc::none;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

 public:
  write_some_awaiter() noexcept = default;
  write_some_awaiter(detail::descriptor_state* state,
                     const_buffer buffer) noexcept
      : state_{state}, buffer_{buffer} {
    if (state_) state_->add_ref();
  }
  write_some_awaiter(write_some_awaiter const&) = delete;
  write_some_awaiter& operator=(write_some_awaiter const&) = delete;
  write_some_awaiter(write_some_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        buffer_{other.buffer_},
        slot_key_{other.slot_key_},
        resource_error_{exchange(other.resource_error_, resource_errc::none)} {}

  write_some_awaiter& operator=(write_some_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) trap();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      buffer_ = other.buffer_;
      slot_key_ = other.slot_key_;
      resource_error_ = exchange(other.resource_error_, resource_errc::none);
    }
    return *this;
  }

  ~write_some_awaiter() noexcept {
    if (op_) trap();
    release_state_ref();
  }

  bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto created = async_file_descriptor::try_create_operation(reactor);
    if (!created) {
      resource_error_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->kind = detail::linux_io_operation_kind::write_some;
    op->slot_key = slot_key_;
    op->fd = state->native_handle();
    op->epoll_events = EPOLLOUT;
    op->buffer_data = buffer_.data;
    op->buffer_count = static_cast<size_t>(buffer_.count);
    op->continuation = h;
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->completion_executor = ogi::move(target.executor);
    op->external_completion_target = target.external ? uint8_t{1} : uint8_t{0};

    op->add_ref();
    state->begin_live_operation(op->external_completion_target != 0);

    bool immediate_error = false;
    bool pending_wait = false;
    bool descriptor_slot_acquired = false;
    int immediate_ec = 0;
    size_t immediate_bytes = 0;
    stop_token token = env ? env->token : stop_token{};

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_operation(reactor, op)) {
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(slot_key_, op)) {
      async_file_descriptor::release_active_operation(reactor, op);
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else if (buffer_.count == 0) {
        immediate_error = true;
        immediate_ec = 0;
        immediate_bytes = 0;
      } else {
        pending_wait = true;
      }
    }

    if (pending_wait && token.stop_possible()) {
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);
    }

    bool deferred_cancel = false;
    if (descriptor_slot_acquired)
      deferred_cancel =
          async_file_descriptor::publish_deferred_descriptor_cancellation(
              reactor, op);

    if (!deferred_cancel) {
      if (immediate_error && immediate_ec == ECANCELED)
        async_file_descriptor::cancel_immediate(reactor, op);
      else if (immediate_error)
        async_file_descriptor::complete_immediate(reactor, op, immediate_ec,
                                                  immediate_bytes);
      else if (pending_wait)
        async_file_descriptor::start_operation(reactor, op, operation_permit);
      else
        trap();
    }

    op->release_ref();
    return true;
  }

  io_result<size_t> await_resume() noexcept {
    if (resource_error_ != resource_errc::none) {
      auto error = exchange(resource_error_, resource_errc::none);
      release_state_ref();
      return io_result<size_t>{EAGAIN, {0}, error};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();

    int ec = op->result_errno;
    auto resource = op->result_resource;
    size_t bytes = op->byte_count;
    if (op->owns_active_slot)
      async_file_descriptor::release_active_operation(state->reactor_core(),
                                                      op);
    state->end_live_operation(op->external_completion_target != 0);
    op->release_ref();
    release_state_ref();
    return io_result<size_t>{ec, {bytes}, resource};
  }
};

class async_file_descriptor::connect_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::linux_io_operation* op_ = nullptr;
  socket_address address_{};
  resource_errc direct_resource_ = resource_errc::none;
  int direct_error_ = 0;
  bool direct_ = false;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

 public:
  connect_awaiter() noexcept = default;
  connect_awaiter(detail::descriptor_state* state,
                  socket_address address) noexcept
      : state_{state}, address_{address} {
    if (state_) state_->add_ref();
    if (!address_.valid()) {
      direct_ = true;
      direct_error_ = EINVAL;
      direct_resource_ = resource_errc::invalid_region;
    }
  }

  connect_awaiter(connect_awaiter const&) = delete;
  connect_awaiter& operator=(connect_awaiter const&) = delete;
  connect_awaiter(connect_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        address_{other.address_},
        direct_resource_{exchange(other.direct_resource_, resource_errc::none)},
        direct_error_{exchange(other.direct_error_, 0)},
        direct_{exchange(other.direct_, false)} {}

  connect_awaiter& operator=(connect_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) trap();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      address_ = other.address_;
      direct_resource_ = exchange(other.direct_resource_, resource_errc::none);
      direct_error_ = exchange(other.direct_error_, 0);
      direct_ = exchange(other.direct_, false);
    }
    return *this;
  }

  ~connect_awaiter() noexcept {
    if (op_) trap();
    release_state_ref();
  }

  bool await_ready() const noexcept { return direct_; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto created = async_file_descriptor::try_create_operation(reactor);
    if (!created) {
      direct_ = true;
      direct_error_ = EAGAIN;
      direct_resource_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->kind = detail::linux_io_operation_kind::connect;
    op->slot_key = detail::linux_io_operation_slot_key::write;
    op->fd = state->native_handle();
    op->epoll_events = EPOLLOUT;
    __builtin_memcpy(&op->native_payload.address, &address_.storage,
                     sizeof(address_.storage));
    op->socket_address_length = address_.length;
    op->continuation = h;
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->completion_executor = ogi::move(target.executor);
    op->external_completion_target = target.external ? uint8_t{1} : uint8_t{0};
    op->add_ref();
    state->begin_live_operation(op->external_completion_target != 0);

    bool immediate_error = false;
    bool pending_wait = false;
    bool descriptor_slot_acquired = false;
    int immediate_ec = 0;
    stop_token token = env ? env->token : stop_token{};

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_operation(reactor, op)) {
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(
                   detail::linux_io_operation_slot_key::write, op)) {
      async_file_descriptor::release_active_operation(reactor, op);
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else {
        pending_wait = true;
      }
    }

    if (pending_wait && token.stop_possible())
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);

    bool deferred_cancel = false;
    if (descriptor_slot_acquired)
      deferred_cancel =
          async_file_descriptor::publish_deferred_descriptor_cancellation(
              reactor, op);

    if (!deferred_cancel) {
      if (immediate_error && immediate_ec == ECANCELED)
        async_file_descriptor::cancel_immediate(reactor, op);
      else if (immediate_error)
        async_file_descriptor::complete_immediate(reactor, op, immediate_ec, 0);
      else if (pending_wait)
        async_file_descriptor::start_operation(reactor, op, operation_permit);
      else
        trap();
    }

    op->release_ref();
    return true;
  }

  io_result<> await_resume() noexcept {
    if (direct_) {
      auto ec = exchange(direct_error_, 0);
      auto resource = exchange(direct_resource_, resource_errc::none);
      direct_ = false;
      release_state_ref();
      return io_result<>{ec, resource};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();
    int ec = op->result_errno;
    auto resource = op->result_resource;
    if (op->owns_active_slot)
      async_file_descriptor::release_active_operation(state->reactor_core(),
                                                      op);
    state->end_live_operation(op->external_completion_target != 0);
    op->release_ref();
    release_state_ref();
    return io_result<>{ec, resource};
  }
};

class async_file_descriptor::scatter_gather_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::linux_io_operation* op_ = nullptr;
  ::iovec vectors_[maximum_io_vectors_per_operation]{};
  size_t vector_count_ = 0;
  size_t total_bytes_ = 0;
  detail::linux_io_operation_kind kind_ = detail::linux_io_operation_kind::none;
  uint32_t epoll_events_ = 0;
  detail::linux_io_operation_slot_key slot_key_ =
      detail::linux_io_operation_slot_key::none;
  resource_errc direct_resource_ = resource_errc::none;
  int direct_error_ = 0;
  bool direct_ = false;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

  template <class Buffer>
  void copy_vectors(span<Buffer const> buffers) noexcept {
    vector_count_ = static_cast<size_t>(buffers.count);
    auto copied = detail::try_copy_io_vectors(
        vectors_, maximum_io_vectors_per_operation, buffers);
    if (!copied) {
      direct_ = true;
      direct_error_ = copied.error().system_error;
      direct_resource_ = copied.error().resource;
      vector_count_ = 0;
      return;
    }
    total_bytes_ = *copied;
    if (total_bytes_ == 0) direct_ = true;
  }

 public:
  scatter_gather_awaiter() noexcept = default;
  scatter_gather_awaiter(detail::descriptor_state* state,
                         span<mutable_buffer const> buffers) noexcept
      : state_{state},
        kind_{detail::linux_io_operation_kind::readv},
        epoll_events_{EPOLLIN},
        slot_key_{detail::linux_io_operation_slot_key::read} {
    if (state_) state_->add_ref();
    copy_vectors(buffers);
  }

  scatter_gather_awaiter(detail::descriptor_state* state,
                         span<const_buffer const> buffers) noexcept
      : state_{state},
        kind_{detail::linux_io_operation_kind::writev},
        epoll_events_{EPOLLOUT},
        slot_key_{detail::linux_io_operation_slot_key::write} {
    if (state_) state_->add_ref();
    copy_vectors(buffers);
  }

  scatter_gather_awaiter(scatter_gather_awaiter const&) = delete;
  scatter_gather_awaiter& operator=(scatter_gather_awaiter const&) = delete;
  scatter_gather_awaiter(scatter_gather_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        vector_count_{other.vector_count_},
        total_bytes_{other.total_bytes_},
        kind_{other.kind_},
        epoll_events_{other.epoll_events_},
        slot_key_{other.slot_key_},
        direct_resource_{exchange(other.direct_resource_, resource_errc::none)},
        direct_error_{exchange(other.direct_error_, 0)},
        direct_{exchange(other.direct_, false)} {
    for (size_t i = 0; i < vector_count_; ++i) vectors_[i] = other.vectors_[i];
  }

  scatter_gather_awaiter& operator=(scatter_gather_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) trap();
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      vector_count_ = other.vector_count_;
      total_bytes_ = other.total_bytes_;
      kind_ = other.kind_;
      epoll_events_ = other.epoll_events_;
      slot_key_ = other.slot_key_;
      direct_resource_ = exchange(other.direct_resource_, resource_errc::none);
      direct_error_ = exchange(other.direct_error_, 0);
      direct_ = exchange(other.direct_, false);
      for (size_t i = 0; i < vector_count_; ++i)
        vectors_[i] = other.vectors_[i];
    }
    return *this;
  }

  ~scatter_gather_awaiter() noexcept {
    if (op_) trap();
    release_state_ref();
  }

  bool await_ready() const noexcept { return direct_; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto created = async_file_descriptor::try_create_operation(reactor);
    if (!created) {
      direct_ = true;
      direct_error_ = EAGAIN;
      direct_resource_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->kind = kind_;
    op->slot_key = slot_key_;
    op->fd = state->native_handle();
    op->epoll_events = epoll_events_;
    op->vector_count = vector_count_;
    op->buffer_count = total_bytes_;
    for (size_t i = 0; i < vector_count_; ++i)
      op->native_payload.vectors[i] = vectors_[i];
    op->continuation = h;
    op->completion_cleanup =
        &async_file_descriptor::descriptor_completion_cleanup;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->completion_executor = ogi::move(target.executor);
    op->external_completion_target = target.external ? uint8_t{1} : uint8_t{0};
    op->add_ref();
    state->begin_live_operation(op->external_completion_target != 0);

    bool immediate_error = false;
    bool pending_wait = false;
    bool descriptor_slot_acquired = false;
    int immediate_ec = 0;
    stop_token token = env ? env->token : stop_token{};

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_operation(reactor, op)) {
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(slot_key_, op)) {
      async_file_descriptor::release_active_operation(reactor, op);
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else {
        pending_wait = true;
      }
    }

    if (pending_wait && token.stop_possible())
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);

    bool deferred_cancel = false;
    if (descriptor_slot_acquired)
      deferred_cancel =
          async_file_descriptor::publish_deferred_descriptor_cancellation(
              reactor, op);

    if (!deferred_cancel) {
      if (immediate_error && immediate_ec == ECANCELED)
        async_file_descriptor::cancel_immediate(reactor, op);
      else if (immediate_error)
        async_file_descriptor::complete_immediate(reactor, op, immediate_ec, 0);
      else if (pending_wait)
        async_file_descriptor::start_operation(reactor, op, operation_permit);
      else
        trap();
    }

    op->release_ref();
    return true;
  }

  io_result<size_t> await_resume() noexcept {
    if (direct_) {
      auto ec = exchange(direct_error_, 0);
      auto resource = exchange(direct_resource_, resource_errc::none);
      direct_ = false;
      release_state_ref();
      return io_result<size_t>{ec, {0}, resource};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();
    int ec = op->result_errno;
    auto resource = op->result_resource;
    size_t bytes = op->byte_count;
    if (op->owns_active_slot)
      async_file_descriptor::release_active_operation(state->reactor_core(),
                                                      op);
    state->end_live_operation(op->external_completion_target != 0);
    op->release_ref();
    release_state_ref();
    return io_result<size_t>{ec, {bytes}, resource};
  }
};

class async_file_descriptor::accept_awaiter {
  detail::descriptor_state* state_ = nullptr;
  detail::linux_io_operation* op_ = nullptr;
  resource_errc resource_error_ = resource_errc::none;

  void release_state_ref() noexcept {
    auto* state = exchange(state_, nullptr);
    if (state) state->release_ref();
  }

  static int validation_error(detail::descriptor_state& state) noexcept {
    auto ec = state.validation_error();
    return ec != 0 ? ec : EBADF;
  }

 public:
  accept_awaiter() noexcept = default;
  explicit accept_awaiter(detail::descriptor_state* state) noexcept
      : state_{state} {
    if (state_) state_->add_ref();
  }
  accept_awaiter(accept_awaiter const&) = delete;
  accept_awaiter& operator=(accept_awaiter const&) = delete;
  accept_awaiter(accept_awaiter&& other) noexcept
      : state_{exchange(other.state_, nullptr)},
        op_{exchange(other.op_, nullptr)},
        resource_error_{exchange(other.resource_error_, resource_errc::none)} {}

  accept_awaiter& operator=(accept_awaiter&& other) noexcept {
    if (this != &other) {
      if (op_) {
        if (op_->accepted_native_fd >= 0)
          async_file_descriptor::release_accepted_descriptor_reservation(op_);
        trap();
      }
      release_state_ref();
      state_ = exchange(other.state_, nullptr);
      op_ = exchange(other.op_, nullptr);
      resource_error_ = exchange(other.resource_error_, resource_errc::none);
    }
    return *this;
  }

  ~accept_awaiter() noexcept {
    if (op_) {
      if (op_->accepted_native_fd >= 0)
        async_file_descriptor::release_accepted_descriptor_reservation(op_);
      trap();
    }
    release_state_ref();
  }

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> h, io_env const* env) {
    auto* state = state_;
    if (!state) trap();
    auto& reactor = state->reactor_core();
    auto operation_permit =
        async_file_descriptor::acquire_operation_submit_permit(reactor);
    if (!async_file_descriptor::reactor_accepting(reactor)) trap();

    auto created = async_file_descriptor::try_create_operation(reactor);
    if (!created) {
      resource_error_ = created.error();
      return false;
    }
    auto* op = *created;
    op_ = op;
    op->kind = detail::linux_io_operation_kind::accept;
    op->slot_key = detail::linux_io_operation_slot_key::read;
    op->fd = state->native_handle();
    op->epoll_events = EPOLLIN;
    op->continuation = h;
    op->completion_cleanup = &async_file_descriptor::accept_completion_cleanup;

    auto target = async_file_descriptor::choose_completion_target(reactor, env);
    op->completion_executor = ogi::move(target.executor);
    op->external_completion_target = target.external ? uint8_t{1} : uint8_t{0};
    op->add_ref();
    state->begin_live_operation(op->external_completion_target != 0);

    bool immediate_error = false;
    bool pending_wait = false;
    bool descriptor_slot_acquired = false;
    int immediate_ec = 0;
    stop_token token = env ? env->token : stop_token{};

    if (token.stop_requested()) {
      immediate_error = true;
      immediate_ec = ECANCELED;
    } else if (state->capability() == detail::descriptor_capability::invalid) {
      immediate_error = true;
      immediate_ec = validation_error(*state);
    } else if (!async_file_descriptor::reserve_active_operation(reactor, op)) {
      immediate_error = true;
      immediate_ec = EALREADY;
    } else if (!state->try_set_pending_operation(
                   detail::linux_io_operation_slot_key::read, op)) {
      async_file_descriptor::release_active_operation(reactor, op);
      immediate_error = true;
      immediate_ec = EALREADY;
    } else {
      descriptor_slot_acquired = true;
      detail::async_fd_maybe_pause_after_slot_publish(op);
      if (!state->supported()) {
        immediate_error = true;
        immediate_ec = validation_error(*state);
      } else {
        auto accepted_lease =
            async_file_descriptor::try_reserve_accepted_descriptor(reactor);
        if (!accepted_lease) {
          immediate_error = true;
          immediate_ec = EAGAIN;
          op->result_resource = accepted_lease.error();
        } else {
          op->accepted_descriptor_owner = &reactor;
          op->accepted_descriptor_lease = *accepted_lease;
          pending_wait = true;
        }
      }
    }

    if (pending_wait && token.stop_possible())
      op->install_stop_callback(
          token, &async_file_descriptor::request_stop_cancellation);

    bool deferred_cancel = false;
    if (descriptor_slot_acquired)
      deferred_cancel =
          async_file_descriptor::publish_deferred_descriptor_cancellation(
              reactor, op);

    if (!deferred_cancel) {
      if (immediate_error && immediate_ec == ECANCELED)
        async_file_descriptor::cancel_immediate(reactor, op);
      else if (immediate_error)
        async_file_descriptor::complete_immediate(reactor, op, immediate_ec, 0);
      else if (pending_wait)
        async_file_descriptor::start_operation(reactor, op, operation_permit);
      else
        trap();
    }

    op->release_ref();
    return true;
  }

  socket_accept_result await_resume() noexcept {
    if (resource_error_ != resource_errc::none) {
      auto error = exchange(resource_error_, resource_errc::none);
      release_state_ref();
      return socket_accept_result{EAGAIN, error, {}, {}};
    }
    auto* op = exchange(op_, nullptr);
    auto* state = state_;
    if (!op || !state) trap();
    int ec = op->result_errno;
    auto resource = op->result_resource;
    socket_address peer{};
    if (op->socket_address_length != 0) {
      auto length = op->socket_address_length;
      if (static_cast<size_t>(length) > sizeof(peer.storage))
        length = static_cast<::socklen_t>(sizeof(peer.storage));
      __builtin_memcpy(&peer.storage, &op->native_payload.address,
                       static_cast<size_t>(length));
      peer.length = length;
    }

    detail::descriptor_state* accepted_state = nullptr;
    if (ec == 0 && resource == resource_errc::none) {
      auto accepted = async_file_descriptor::take_accepted_descriptor_state(op);
      if (accepted) {
        accepted_state = *accepted;
      } else {
        ec = accepted.error().system_error;
        resource = accepted.error().resource;
      }
    }

    if (op->owns_active_slot)
      async_file_descriptor::release_active_operation(state->reactor_core(),
                                                      op);
    state->end_live_operation(op->external_completion_target != 0);
    op->release_ref();
    release_state_ref();
    return socket_accept_result{ec, resource,
                                async_file_descriptor{accepted_state}, peer};
  }
};

inline async_file_descriptor::readiness_awaiter
async_file_descriptor::wait_readable() noexcept {
  return readiness_awaiter{state_,
                           detail::linux_io_operation_kind::wait_readable,
                           EPOLLIN, detail::linux_io_operation_slot_key::read};
}

inline async_file_descriptor::readiness_awaiter
async_file_descriptor::wait_writable() noexcept {
  return readiness_awaiter{
      state_, detail::linux_io_operation_kind::wait_writable, EPOLLOUT,
      detail::linux_io_operation_slot_key::write};
}

inline async_file_descriptor::read_some_awaiter
async_file_descriptor::read_some(mutable_buffer buffer) noexcept {
  return read_some_awaiter{state_, buffer};
}

inline async_file_descriptor::write_some_awaiter
async_file_descriptor::write_some(const_buffer buffer) noexcept {
  return write_some_awaiter{state_, buffer};
}

inline async_file_descriptor::accept_awaiter
async_file_descriptor::accept() noexcept {
  return accept_awaiter{state_};
}

inline async_file_descriptor::connect_awaiter async_file_descriptor::connect(
    socket_address address) noexcept {
  return connect_awaiter{state_, address};
}

inline async_file_descriptor::scatter_gather_awaiter
async_file_descriptor::readv(span<mutable_buffer const> buffers) noexcept {
  return scatter_gather_awaiter{state_, buffers};
}

inline async_file_descriptor::scatter_gather_awaiter
async_file_descriptor::writev(span<const_buffer const> buffers) noexcept {
  return scatter_gather_awaiter{state_, buffers};
}

namespace detail {

struct async_fd_test_access {
  static descriptor_state* state(async_file_descriptor& fd) noexcept {
    return fd.state_;
  }

  static descriptor_state const* state(
      async_file_descriptor const& fd) noexcept {
    return fd.state_;
  }

  static bool pending_operation_registered(
      async_file_descriptor& fd, linux_io_operation_slot_key key) noexcept {
    auto* s = fd.state_;
    return s && s->pending_operation_registered(key);
  }
};

}  // namespace detail

}  // namespace ogi

#else
#error \
    "ogi/coro/async_fd.hpp requires a configured FreeBSD kqueue or Linux epoll backend"
#endif
