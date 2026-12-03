#pragma once

#include <coroutine>

#include <ogi/coro/detail/sync_wake.hpp>
#include <ogi/intrusive_stack.hpp>
#include <ogi/mman.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/utility.hpp>

namespace ogi {

template <class T>
struct channel_storage_tag {};

// ── channel_result ───────────────────────────────────────────────
//
// Value wrapper returned by channel::receive.  Caller must check
// closed before accessing value.

template <class T>
struct channel_result {
  union {
    T value;
  };
  bool closed;

  channel_result() noexcept : closed{true} {}

  explicit channel_result(T v) noexcept : value{ogi::move(v)}, closed{false} {}

  channel_result(channel_result&& o) noexcept : closed{o.closed} {
    if (!closed) ::new (&value) T(ogi::move(o.value));
  }

  channel_result& operator=(channel_result&&) = delete;
  channel_result(const channel_result&) = delete;
  channel_result& operator=(const channel_result&) = delete;

  ~channel_result() {
    if (!closed) value.~T();
  }
};

// ── channel ──────────────────────────────────────────────────────
//
// MPMC channel with a fixed caller-owned ring buffer. Spinlock-protected.
// Two LIFO waiter lists: one for blocked senders, one for blocked receivers.
// Capacity is configurable at construction time and must be a non-zero power
// of two; the v2 default is 1024 slots.  The v1 4096-slot default remains
// spellable via legacy_channel_capacity.
//
// send/receive return awaiters that suspend when the buffer is
// full/empty.  close() wakes all waiters.
//
// owned_channel retains the explicit mmap convenience constructors. Wake modes
// are selected in channel_options: no executor resumes inline, post_executor
// posts to one bound executor, and capture_waiter_executor captures each
// blocked sender/receiver's current post-capable executor.
//
// Capture mode requires a usable detail::current_owner() (non-empty and not
// the built-in inline/destroy-only owner) on the lock-protected sender/receiver
// enqueue path.  Send/receive paths that complete by direct handoff, buffering,
// dequeue, closed receive, or dropped closed send do not consult current-owner
// TLS.  Supplying both a bound post_executor and capture_waiter_executor traps.
//
// Destruction contract: the destructor performs an idempotent close() first,
// waking suspended receivers with `closed == true` and waking suspended senders
// as cancelled/dropped sends, then destroys any buffered values.  Normal
// concurrent send(), receive(), and close() calls are synchronized by the
// channel lock, but destruction requires external quiescence: the destructor
// must not race with active send(), receive(), or close() calls.  For a bound
// or capture-mode channel with waiters, wake target executors must still be
// alive and able to accept those destructor wakeups until the waiters resume.
// Coroutines woken by the destructor must not touch the channel again during
// or after destruction.

inline constexpr size_t default_channel_capacity = 1024;
inline constexpr size_t legacy_channel_capacity = 4096;

struct channel_options {
  size_t capacity = default_channel_capacity;
  executor_ref post_executor = {};
  bool capture_waiter_executor = false;
};

template <class T>
class channel {
 public:
  static constexpr size_t default_capacity = default_channel_capacity;

 private:
  struct sender_node {
    std::coroutine_handle<> handle;
    sender_node* next;
    T* value_ptr;
    executor_ref resume_exec;
  };

  struct receiver_node {
    std::coroutine_handle<> handle;
    receiver_node* next;
    T* result_ptr;
    bool* closed_flag;
    executor_ref resume_exec;
  };

  T* buf_;
  size_t capacity_;
  size_t mask_;
  bool owns_buf_;
  resource_provenance provenance_;
  size_t head_{0};
  size_t tail_{0};
  size_t count_{0};

  spinlock lock_;
  bool closed_{false};

  intrusive_stack<sender_node, &sender_node::next> send_waiters_;
  intrusive_stack<receiver_node, &receiver_node::next> recv_waiters_;
  executor_ref post_exec_{};
  bool capture_waiter_executor_{false};
  resource_counters counters_;

  static constexpr bool is_power_of_two(size_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
  }

  static size_t checked_capacity(size_t capacity) noexcept {
    if (!is_power_of_two(capacity)) trap();
    if (capacity > ~size_t{0} / sizeof(T)) trap();
    return capacity;
  }

  void allocate_buffer() noexcept {
    size_t bytes = capacity_ * sizeof(T);
    buf_ = static_cast<T*>(
        mmap<capi::trap_policy>(nullptr, bytes, {prot::read, prot::write},
                                {map_flag::private_, map_flag::anon}, -1, 0));
  }

  void enqueue(T v) noexcept {
    if (!counters_.try_acquire()) trap();
    ::new (&buf_[tail_]) T(ogi::move(v));
    tail_ = (tail_ + 1) & mask_;
    ++count_;
  }

  T dequeue() noexcept {
    T v = ogi::move(buf_[head_]);
    buf_[head_].~T();
    head_ = (head_ + 1) & mask_;
    --count_;
    counters_.release();
    return v;
  }

 public:
  struct prepared_storage {
    T* data{};
    size_t bytes{};
    channel_options options{};
    resource_provenance provenance{};
  };

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(channel_options options) noexcept {
    if (!is_power_of_two(options.capacity))
      return unexpected{resource_errc::insufficient_slots};
    if (options.capacity > resource_detail::max_size / sizeof(T))
      return unexpected{resource_errc::arithmetic_overflow};
    if (options.post_executor && options.capture_waiter_executor)
      return unexpected{resource_errc::policy_mismatch};
    auto bytes = options.capacity * sizeof(T);
    resource_requirements result{};
    result.backing_bytes = bytes;
    result.committed_bytes = bytes;
    result.object_count = 1;
    result.slot_count = options.capacity;
    result.alignment = alignof(T);
    return result;
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(borrowed_region<channel_storage_tag<T>> region,
              channel_options options = {}) noexcept {
    auto required = requirements(options);
    if (!required) return unexpected{required.error()};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};
    return prepared_storage{reinterpret_cast<T*>(region.data()),
                            required->backing_bytes, options,
                            region.provenance()};
  }

  explicit channel(prepared_storage prepared) noexcept
      : buf_{prepared.data},
        capacity_{checked_capacity(prepared.options.capacity)},
        mask_{capacity_ - 1},
        owns_buf_{false},
        provenance_{prepared.provenance},
        post_exec_{prepared.options.post_executor},
        capture_waiter_executor_{prepared.options.capture_waiter_executor},
        counters_{capacity_} {
    auto required = requirements(prepared.options);
    if (!required || buf_ == nullptr ||
        prepared.bytes != required->backing_bytes ||
        (reinterpret_cast<uintptr_t>(buf_) & (required->alignment - 1)) != 0)
      trap();
    if (post_exec_ && capture_waiter_executor_) trap();
  }

 protected:
  struct owned_storage_t {};

  explicit channel(owned_storage_t, channel_options options) noexcept
      : buf_{nullptr},
        capacity_{checked_capacity(options.capacity)},
        mask_{capacity_ - 1},
        owns_buf_{true},
        provenance_{},
        post_exec_{options.post_executor},
        capture_waiter_executor_{options.capture_waiter_executor},
        counters_{capacity_} {
    if (post_exec_ && capture_waiter_executor_) trap();
    allocate_buffer();
    counters_.record_mapping();
  }

 public:
  ~channel() {
    close();
    while (count_ > 0) {
      buf_[head_].~T();
      head_ = (head_ + 1) & mask_;
      --count_;
      counters_.release();
    }
    if (owns_buf_) munmap<capi::ignore_policy>(buf_, capacity_ * sizeof(T));
  }

  channel(const channel&) = delete;
  channel& operator=(const channel&) = delete;

  // ── send_awaiter ──────────────────────────────────────────────

  struct send_awaiter {
    channel& ch_;
    T value_;
    sender_node node_;

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
      ch_.lock_.lock();

      if (ch_.closed_) {
        ch_.lock_.unlock();
        return false;  // drop silently
      }

      // Direct handoff to a waiting receiver — move value OUTSIDE lock.
      if (!ch_.recv_waiters_.empty()) {
        auto* recv = ch_.recv_waiters_.pop();
        auto recv_handle = recv->handle;
        auto* recv_result = recv->result_ptr;
        auto* recv_closed = recv->closed_flag;
        auto resume_exec = recv->resume_exec;
        ch_.lock_.unlock();
        ::new (recv_result) T(ogi::move(value_));
        *recv_closed = false;
        detail::resume_sync_waiter(resume_exec, recv_handle);
        return false;
      }

      // Buffer has space — enqueue (move under lock, buffer needs it).
      if (ch_.count_ < ch_.capacity_) {
        ch_.enqueue(ogi::move(value_));
        ch_.lock_.unlock();
        return false;
      }

      // Buffer full — suspend sender.
      node_.handle = h;
      node_.value_ptr = &value_;
      node_.resume_exec = detail::sync_waiter_executor(
          ch_.post_exec_, ch_.capture_waiter_executor_);
      ch_.send_waiters_.push(&node_);
      ch_.lock_.unlock();
      return true;
    }

    void await_resume() noexcept {}
  };

  // ── receive_awaiter ───────────────────────────────────────────

  struct receive_awaiter {
    channel& ch_;
    union {
      T result_;
    };
    bool closed_{false};
    receiver_node node_;

    receive_awaiter(channel& ch) noexcept : ch_{ch} {}

    ~receive_awaiter() {
      // result_ lifetime managed by channel_result returned from await_resume
    }

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
      ch_.lock_.lock();

      // Buffer has data.
      if (ch_.count_ > 0) {
        // Dequeue under lock (buffer state requires it).
        ::new (&result_) T(ch_.dequeue());
        closed_ = false;
        // Admit a blocked sender into the buffer.
        if (!ch_.send_waiters_.empty()) {
          auto* sender = ch_.send_waiters_.pop();
          ch_.enqueue(ogi::move(*sender->value_ptr));
          auto sender_handle = sender->handle;
          auto resume_exec = sender->resume_exec;
          ch_.lock_.unlock();
          detail::resume_sync_waiter(resume_exec, sender_handle);
        } else {
          ch_.lock_.unlock();
        }
        return false;
      }

      // Buffer empty, sender waiting — direct handoff OUTSIDE lock.
      if (!ch_.send_waiters_.empty()) {
        auto* sender = ch_.send_waiters_.pop();
        auto sender_handle = sender->handle;
        auto* sender_value = sender->value_ptr;
        auto resume_exec = sender->resume_exec;
        ch_.lock_.unlock();
        ::new (&result_) T(ogi::move(*sender_value));
        closed_ = false;
        detail::resume_sync_waiter(resume_exec, sender_handle);
        return false;
      }

      // Empty and closed.
      if (ch_.closed_) {
        closed_ = true;
        ch_.lock_.unlock();
        return false;
      }

      // Empty and open — suspend receiver.
      node_.handle = h;
      node_.result_ptr = &result_;
      node_.closed_flag = &closed_;
      node_.resume_exec = detail::sync_waiter_executor(
          ch_.post_exec_, ch_.capture_waiter_executor_);
      ch_.recv_waiters_.push(&node_);
      ch_.lock_.unlock();
      return true;
    }

    channel_result<T> await_resume() noexcept {
      if (closed_) return {};
      channel_result<T> r{ogi::move(result_)};
      result_.~T();
      return r;
    }
  };

  send_awaiter send(T value) noexcept { return {*this, ogi::move(value), {}}; }

  // Immediate, ownership-preserving admission. On closed/full failure the
  // supplied value is untouched; successful direct handoff or buffering moves
  // it exactly once.
  [[nodiscard]] expected<void, resource_errc> try_send(T& value) noexcept {
    lock_.lock();
    if (closed_) {
      counters_.record_rejection();
      lock_.unlock();
      return unexpected{resource_errc::closed};
    }

    if (!recv_waiters_.empty()) {
      auto* recv = recv_waiters_.pop();
      auto recv_handle = recv->handle;
      auto* recv_result = recv->result_ptr;
      auto* recv_closed = recv->closed_flag;
      auto resume_exec = recv->resume_exec;
      lock_.unlock();
      ::new (recv_result) T(ogi::move(value));
      *recv_closed = false;
      detail::resume_sync_waiter(resume_exec, recv_handle);
      return {};
    }

    if (count_ < capacity_) {
      enqueue(ogi::move(value));
      lock_.unlock();
      return {};
    }

    counters_.record_rejection();
    lock_.unlock();
    return unexpected{resource_errc::capacity_exhausted};
  }

  [[nodiscard]] expected<void, resource_errc> try_send(T&& value) noexcept {
    return try_send(value);
  }

  receive_awaiter receive() noexcept { return {*this}; }

  size_t capacity() const noexcept { return capacity_; }
  resource_snapshot snapshot() const noexcept { return counters_.snapshot(); }
  resource_provenance provenance() const noexcept { return provenance_; }

  void close() noexcept {
    sender_node* senders = nullptr;
    receiver_node* receivers = nullptr;

    lock_.lock();
    closed_ = true;
    senders = send_waiters_.drain();
    receivers = recv_waiters_.drain();
    lock_.unlock();

    while (receivers) {
      auto* next = receivers->next;
      auto resume_exec = receivers->resume_exec;
      auto handle = receivers->handle;
      auto* closed_flag = receivers->closed_flag;
      *closed_flag = true;
      detail::resume_sync_waiter(resume_exec, handle);
      receivers = next;
    }
    while (senders) {
      auto* next = senders->next;
      auto resume_exec = senders->resume_exec;
      auto handle = senders->handle;
      detail::resume_sync_waiter(resume_exec, handle);
      senders = next;
    }
  }
};

// Explicit compatibility adapter for channel-owned anonymous mappings.
template <class T>
class owned_channel : public channel<T> {
  using base_type = channel<T>;

 public:
  owned_channel() noexcept
      : base_type{typename base_type::owned_storage_t{}, channel_options{}} {}

  explicit owned_channel(channel_options options) noexcept
      : base_type{typename base_type::owned_storage_t{}, options} {}

  explicit owned_channel(executor_ref exec) noexcept
      : owned_channel(channel_options{base_type::default_capacity, exec}) {}

  explicit owned_channel(capture_current_executor_t) noexcept
      : owned_channel(channel_options{base_type::default_capacity, {}, true}) {}

  explicit owned_channel(size_t capacity) noexcept
      : owned_channel(channel_options{capacity, {}}) {}

  owned_channel(size_t capacity, executor_ref exec) noexcept
      : owned_channel(channel_options{capacity, exec}) {}

  owned_channel(size_t capacity, capture_current_executor_t) noexcept
      : owned_channel(channel_options{capacity, {}, true}) {}
};

}  // namespace ogi
