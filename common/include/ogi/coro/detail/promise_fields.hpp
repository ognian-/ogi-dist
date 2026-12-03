#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/exception_compat.hpp>
#include <ogi/coro/executor_ref.hpp>
#include <ogi/coro/io_env.hpp>
#include <ogi/coro/stop_token.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/optional.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// ── empty field (unique per tag for [[no_unique_address]]) ────────

template <int Tag>
struct empty_field {};

template <bool Cond, class T, int Tag>
using conditional_field_t = conditional_t<Cond, T, empty_field<Tag>>;

// ── promise cancellation fields ───────────────────────────────────

namespace detail {

enum class promise_parent_token_state : uint8_t {
  configurable = 0,
  setting = 1,
  started = 2,
};

inline uint8_t promise_parent_token_state_value(
    promise_parent_token_state state) noexcept {
  return static_cast<uint8_t>(state);
}

struct task_parent_stop_bridge {
  stop_source* src;

  // operator() is part of the stop-callback no-block contract: request only
  // the promise-local source.  request_stop() may invoke callbacks already
  // registered on that source synchronously; those callback bodies are also
  // required to be non-blocking and must not call wait_* APIs.
  void operator()() const noexcept {
    if (src) src->request_stop();
  }
};

using task_parent_stop_callback = stop_callback<task_parent_stop_bridge>;

template <bool Enabled>
struct promise_cancellation_fields {};

template <>
struct promise_cancellation_fields<true> {
  // The source must outlive token and parent_stop_callback_; members are
  // destroyed in reverse declaration order, so the parent callback deregisters
  // before stop_source_ checks for registered callbacks.
  stop_source stop_source_;
  stop_token token;
  optional<task_parent_stop_callback> parent_stop_callback_;
  uint8_t parent_token_state_ = promise_parent_token_state_value(
      promise_parent_token_state::configurable);

  promise_cancellation_fields() noexcept : token{stop_source_.get_token()} {}
};

}  // namespace detail

// ── promise_fields ────────────────────────────────────────────────

struct final_state_word {
  // §7.2 R6 states:
  // bit 0 = async/result waiter owns frame reclamation
  // bit 1 = body done (release publication)
  // bit 2 = a blocking joiner may be in the native wait call
  // Normal stable values remain 0/1/2/3. Values 5/7 exist only while the
  // single owning blocking joiner has registered its sleeper presence.
  alignas(uint32_t) uint32_t word = 0;
};

template <CoroTraits Traits>
struct promise_fields
    : detail::promise_cancellation_fields<Traits::cancellation ==
                                          cancel_kind::stop_token> {
  executor_ref owner;                    // creation-time destroy owner
  std::coroutine_handle<> continuation;  // always
  std::coroutine_handle<> next_destroy;  // intrusive destroy-queue linkage
  final_state_word final_state;          // §7.2 R6 atomic/wake word
  uint8_t started = 0;
  uint8_t continuation_dispatch = 0;

  [[no_unique_address]] conditional_field_t<
      Traits::scheduler != scheduler_kind::inline_only, executor_ref, 0>
      continuation_executor;

  [[no_unique_address]] conditional_field_t<(Traits::priority > 1), priority_t,
                                            2> priority;

  [[no_unique_address]] conditional_field_t<
      Traits::context == context_kind::io_env ||
          Traits::context == context_kind::both,
      io_env const*, 3> env;

  [[no_unique_address]] conditional_field_t<Traits::error_mode ==
                                                error_kind::exception_capture,
                                            detail::captured_exception, 4>
      exception;

  [[no_unique_address]] conditional_field_t<Traits::frame_provider::planned,
                                            frame_domain_ref, 18> frame_domain;

  [[no_unique_address]] conditional_field_t<Traits::frame_provider::planned,
                                            frame_reservation_ref, 19>
      frame_reservation;

  void capture_frame_domain() noexcept {
    if constexpr (Traits::frame_provider::planned) {
      frame_domain = current_frame_domain();
      if (!frame_domain) trap();
      frame_reservation = current_frame_reservation();
      if (frame_reservation && frame_reservation.domain() != frame_domain)
        trap();
    }
  }

  void restore_frame_domain() noexcept {
    if constexpr (Traits::frame_provider::planned)
      detail::restore_current_frame_context(frame_domain, frame_reservation);
  }

  void mark_started() noexcept {
    if constexpr (Traits::cancellation == cancel_kind::stop_token) {
      uint8_t expected = detail::promise_parent_token_state_value(
          detail::promise_parent_token_state::configurable);
      if (!atomic_compare_exchange_strong(
              &this->parent_token_state_, &expected,
              detail::promise_parent_token_state_value(
                  detail::promise_parent_token_state::started),
              memory_order::acq_rel, memory_order::acquire))
        trap();
    }
    atomic_store(&started, uint8_t{1}, memory_order::release);
  }

  stop_token effective_stop_token() const noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    return this->token;
  }

  bool request_stop() noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    return this->stop_source_.request_stop();
  }

  void reset_parent_token() noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    auto state = atomic_load(&this->parent_token_state_, memory_order::acquire);
    if (state != detail::promise_parent_token_state_value(
                     detail::promise_parent_token_state::started))
      trap();
    this->parent_stop_callback_.reset();
  }

  void set_parent_token(stop_token tok) noexcept
    requires(Traits::cancellation == cancel_kind::stop_token)
  {
    uint8_t expected = detail::promise_parent_token_state_value(
        detail::promise_parent_token_state::configurable);
    if (!atomic_compare_exchange_strong(
            &this->parent_token_state_, &expected,
            detail::promise_parent_token_state_value(
                detail::promise_parent_token_state::setting),
            memory_order::acq_rel, memory_order::acquire))
      trap();

    if (atomic_load(&started, memory_order::acquire) != 0) trap();

    this->parent_stop_callback_.reset();

    if (tok.stop_possible() && tok != this->token) {
      this->parent_stop_callback_.emplace(
          tok, detail::task_parent_stop_bridge{&this->stop_source_});
    }

    atomic_store(&this->parent_token_state_,
                 detail::promise_parent_token_state_value(
                     detail::promise_parent_token_state::configurable),
                 memory_order::release);
  }
};

// cpu_trait carries owner, continuation, destroy linkage, continuation
// executor, and the R6 final-state/start fields.
static_assert(sizeof(promise_fields<cpu_trait>) >=
              4 * sizeof(std::coroutine_handle<>));

}  // namespace ogi
