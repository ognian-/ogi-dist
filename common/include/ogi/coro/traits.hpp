#pragma once

#include <ogi/concepts.hpp>
#include <ogi/coro/frame_domain.hpp>
#include <ogi/magic/runtime_mode.hpp>

namespace ogi {

// ── priority type ──────────────────────────────────────────────────

using priority_t = int32_t;

// ── scheduler kind ─────────────────────────────────────────────────

enum class scheduler_kind : uint8_t {
  work_stealing,
  shared_queue,
  inline_only
};

// Awaited-task continuation placement is independent of the scheduler kind.
// scheduled always publishes the parent through its executor. The dispatch
// policy permits symmetric transfer only when parent and child resolve to the
// same executor and neither side carries a priority-transition contract.
enum class continuation_policy : uint8_t {
  scheduled,
  same_executor_dispatch,
};

template <class T>
constexpr continuation_policy coro_continuation_policy() noexcept {
  if constexpr (requires {
                  { T::continuation } -> SameAs<const continuation_policy&>;
                })
    return T::continuation;
  else
    return continuation_policy::scheduled;
}

// ── cancel kind ────────────────────────────────────────────────────

enum class cancel_kind : uint8_t { none, stop_token };

// ── context kind ───────────────────────────────────────────────────

enum class context_kind : uint8_t { tls_only, io_env, both };

// ── error kind ─────────────────────────────────────────────────────

enum class error_kind : uint8_t { fail_fast, exception_capture, io_result };

// ── sync kind ──────────────────────────────────────────────────────

enum class sync_kind : uint8_t { minimal, rich };

// ── CoroTraits concept ─────────────────────────────────────────────

template <class T>
concept CoroTraits = requires {
  { T::scheduler } -> SameAs<const scheduler_kind&>;
  { T::priority } -> SameAs<const priority_t&>;
  { T::cancellation } -> SameAs<const cancel_kind&>;
  { T::context } -> SameAs<const context_kind&>;
  { T::error_mode } -> SameAs<const error_kind&>;
  typename T::frame_provider;
  requires FrameProvider<typename T::frame_provider>;
  { T::sync_level } -> SameAs<const sync_kind&>;
  requires(magic::hosted_cxx_runtime ||
           T::error_mode != error_kind::exception_capture);
};

// ── trait DAG validation ───────────────────────────────────────────

template <CoroTraits T>
consteval bool validate_coro_trait_dag() noexcept {
  // stop_token requires context propagation (env carries the token)
  if (T::cancellation == cancel_kind::stop_token) {
    if (T::context == context_kind::tls_only) return false;
  }
  // io_result implies stop_token (I/O errors need cancellation)
  if (T::error_mode == error_kind::io_result) {
    if (T::cancellation != cancel_kind::stop_token) return false;
  }
  // priority > 1 requires work_stealing (shared_queue has no priority)
  if (T::priority > 1) {
    if (T::scheduler != scheduler_kind::work_stealing) return false;
  }
  // inline_only requires priority = 1
  if (T::scheduler == scheduler_kind::inline_only) {
    if (T::priority != 1) return false;
  }
  return true;
}

// ── predefined trait bundles ───────────────────────────────────────

struct cpu_trait {
  static constexpr scheduler_kind scheduler = scheduler_kind::work_stealing;
  static constexpr priority_t priority = 1;
  static constexpr cancel_kind cancellation = cancel_kind::none;
  static constexpr context_kind context = context_kind::tls_only;
  static constexpr error_kind error_mode = error_kind::fail_fast;
  using frame_provider = hosted_cache_aligned_frame_provider;
  static constexpr sync_kind sync_level = sync_kind::minimal;
  static constexpr continuation_policy continuation =
      continuation_policy::same_executor_dispatch;
};

// Generic I/O-context trait bundle.  It selects the shared-queue scheduler,
// io_env propagation, stop_token cancellation, errno-style io_result values,
// and an explicit hosted frame provider.  It is used by both io_thread blocking
// offload and reactor-style IoAwaitables.  The trait itself is not a backend
// and does not make io_thread a readiness/completion reactor.
struct io_trait {
  static constexpr scheduler_kind scheduler = scheduler_kind::shared_queue;
  static constexpr priority_t priority = 1;
  static constexpr cancel_kind cancellation = cancel_kind::stop_token;
  static constexpr context_kind context = context_kind::io_env;
  static constexpr error_kind error_mode = error_kind::io_result;
  using frame_provider = hosted_frame_provider;
  static constexpr sync_kind sync_level = sync_kind::minimal;
  static constexpr continuation_policy continuation =
      continuation_policy::same_executor_dispatch;
};

struct hybrid_trait {
  static constexpr scheduler_kind scheduler = scheduler_kind::work_stealing;
  static constexpr priority_t priority = 8;
  static constexpr cancel_kind cancellation = cancel_kind::stop_token;
  static constexpr context_kind context = context_kind::both;
  static constexpr error_kind error_mode =
      magic::hosted_cxx_runtime ? error_kind::exception_capture
                                : error_kind::fail_fast;
  using frame_provider = hosted_frame_provider;
  static constexpr sync_kind sync_level = sync_kind::rich;
  static constexpr continuation_policy continuation =
      continuation_policy::scheduled;
};

struct compute_trait {
  static constexpr scheduler_kind scheduler = scheduler_kind::work_stealing;
  static constexpr priority_t priority = 16;
  static constexpr cancel_kind cancellation = cancel_kind::none;
  static constexpr context_kind context = context_kind::tls_only;
  static constexpr error_kind error_mode = error_kind::fail_fast;
  using frame_provider = hosted_page_aligned_frame_provider;
  static constexpr sync_kind sync_level = sync_kind::rich;
  static constexpr continuation_policy continuation =
      continuation_policy::scheduled;
};

struct inline_trait {
  static constexpr scheduler_kind scheduler = scheduler_kind::inline_only;
  static constexpr priority_t priority = 1;
  static constexpr cancel_kind cancellation = cancel_kind::none;
  static constexpr context_kind context = context_kind::tls_only;
  static constexpr error_kind error_mode = error_kind::fail_fast;
  using frame_provider = hosted_cache_aligned_frame_provider;
  static constexpr sync_kind sync_level = sync_kind::minimal;
  static constexpr continuation_policy continuation =
      continuation_policy::same_executor_dispatch;
};

// Policy adapters make a custom choice visible at the trait type rather than
// at an individual suspension accident. Legacy traits without the member keep
// the conservative scheduled behavior.
template <CoroTraits Base, continuation_policy Policy>
struct continuation_trait : Base {
  static constexpr continuation_policy continuation = Policy;
};

template <CoroTraits Base>
using scheduled_continuation_trait =
    continuation_trait<Base, continuation_policy::scheduled>;

template <CoroTraits Base>
using dispatch_continuation_trait =
    continuation_trait<Base, continuation_policy::same_executor_dispatch>;

// Planning-first variants preserve every scheduling, cancellation, context,
// error, and synchronisation choice from the curated bundles while requiring
// frame allocation from the current caller-owned frame domain.  The hosted
// bundles above remain explicit migration adapters; new bounded runtimes should
// select one of these variants.
template <CoroTraits Base>
struct planned_trait : Base {
  using frame_provider = planned_frame_provider;
};

using planned_cpu_trait = planned_trait<cpu_trait>;
using planned_io_trait = planned_trait<io_trait>;
using planned_hybrid_trait = planned_trait<hybrid_trait>;
using planned_compute_trait = planned_trait<compute_trait>;
using planned_inline_trait = planned_trait<inline_trait>;

// ── compile-time DAG validation ────────────────────────────────────

static_assert(validate_coro_trait_dag<cpu_trait>());
static_assert(validate_coro_trait_dag<io_trait>());
static_assert(validate_coro_trait_dag<hybrid_trait>());
static_assert(validate_coro_trait_dag<compute_trait>());
static_assert(validate_coro_trait_dag<inline_trait>());
static_assert(validate_coro_trait_dag<planned_cpu_trait>());
static_assert(validate_coro_trait_dag<planned_io_trait>());
static_assert(validate_coro_trait_dag<planned_hybrid_trait>());
static_assert(validate_coro_trait_dag<planned_compute_trait>());
static_assert(validate_coro_trait_dag<planned_inline_trait>());

}  // namespace ogi
