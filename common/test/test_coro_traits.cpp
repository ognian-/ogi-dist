#include <ogi/coro/traits.hpp>

#include <stdio.h>
#include <stdlib.h>

// ── positive: all five bundles satisfy CoroTraits ───────────────────

#if OGI_HOSTED_CXX_RUNTIME
static_assert(ogi::magic::hosted_cxx_runtime);
static_assert(ogi::hybrid_trait::error_mode ==
              ogi::error_kind::exception_capture);
#else
static_assert(!ogi::magic::hosted_cxx_runtime);
static_assert(ogi::hybrid_trait::error_mode == ogi::error_kind::fail_fast);
#endif

static_assert(ogi::CoroTraits<ogi::cpu_trait>);
static_assert(ogi::CoroTraits<ogi::io_trait>);
static_assert(ogi::CoroTraits<ogi::hybrid_trait>);
static_assert(ogi::CoroTraits<ogi::compute_trait>);
static_assert(ogi::CoroTraits<ogi::inline_trait>);
static_assert(ogi::CoroTraits<ogi::planned_cpu_trait>);
static_assert(ogi::CoroTraits<ogi::planned_io_trait>);
static_assert(ogi::CoroTraits<ogi::planned_hybrid_trait>);
static_assert(ogi::CoroTraits<ogi::planned_compute_trait>);
static_assert(ogi::CoroTraits<ogi::planned_inline_trait>);

// ── positive: all five pass DAG validation ─────────────────────────

static_assert(ogi::validate_coro_trait_dag<ogi::cpu_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::io_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::hybrid_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::compute_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::inline_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::planned_cpu_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::planned_io_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::planned_hybrid_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::planned_compute_trait>());
static_assert(ogi::validate_coro_trait_dag<ogi::planned_inline_trait>());

static_assert(ogi::coro_continuation_policy<ogi::cpu_trait>() ==
              ogi::continuation_policy::same_executor_dispatch);
static_assert(ogi::coro_continuation_policy<ogi::io_trait>() ==
              ogi::continuation_policy::same_executor_dispatch);
static_assert(ogi::coro_continuation_policy<ogi::hybrid_trait>() ==
              ogi::continuation_policy::scheduled);
static_assert(ogi::coro_continuation_policy<ogi::compute_trait>() ==
              ogi::continuation_policy::scheduled);

// ── negative: four invalid bundles, one DAG rule violated each ─────

namespace {

struct throwing_frame_provider {
  static constexpr bool planned = false;
  static void* try_allocate(ogi::size_t) { return nullptr; }
  static void deallocate(void*, ogi::size_t) {}
};

static_assert(!ogi::FrameProvider<throwing_frame_provider>);

// Violates Rule 1: stop_token requires context != tls_only
struct bad_rule1 {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::work_stealing;
  static constexpr ogi::priority_t priority = 1;
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::stop_token;
  static constexpr ogi::context_kind context =
      ogi::context_kind::tls_only;  // BAD
  static constexpr ogi::error_kind error_mode = ogi::error_kind::fail_fast;
  using frame_provider = ogi::hosted_cache_aligned_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};

// Violates Rule 2: io_result requires cancellation = stop_token
struct bad_rule2 {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::shared_queue;
  static constexpr ogi::priority_t priority = 1;
  static constexpr ogi::cancel_kind cancellation =
      ogi::cancel_kind::none;  // BAD
  static constexpr ogi::context_kind context = ogi::context_kind::io_env;
  static constexpr ogi::error_kind error_mode = ogi::error_kind::io_result;
  using frame_provider = ogi::hosted_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};

// Violates Rule 3: priority > 1 requires scheduler = work_stealing
struct bad_rule3 {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::shared_queue;  // BAD
  static constexpr ogi::priority_t priority = 4;
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::stop_token;
  static constexpr ogi::context_kind context = ogi::context_kind::io_env;
  static constexpr ogi::error_kind error_mode = ogi::error_kind::fail_fast;
  using frame_provider = ogi::hosted_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};

// Violates Rule 4: inline_only requires priority = 1
struct bad_rule4 {
  static constexpr ogi::scheduler_kind scheduler =
      ogi::scheduler_kind::inline_only;
  static constexpr ogi::priority_t priority = 0;  // BAD
  static constexpr ogi::cancel_kind cancellation = ogi::cancel_kind::none;
  static constexpr ogi::context_kind context = ogi::context_kind::tls_only;
  static constexpr ogi::error_kind error_mode = ogi::error_kind::fail_fast;
  using frame_provider = ogi::hosted_cache_aligned_frame_provider;
  static constexpr ogi::sync_kind sync_level = ogi::sync_kind::minimal;
};

static_assert(ogi::coro_continuation_policy<bad_rule1>() ==
              ogi::continuation_policy::scheduled);
using explicit_dispatch = ogi::dispatch_continuation_trait<bad_rule2>;
using explicit_scheduled = ogi::scheduled_continuation_trait<explicit_dispatch>;
static_assert(ogi::coro_continuation_policy<explicit_dispatch>() ==
              ogi::continuation_policy::same_executor_dispatch);
static_assert(ogi::coro_continuation_policy<explicit_scheduled>() ==
              ogi::continuation_policy::scheduled);

}  // namespace

static_assert(!ogi::validate_coro_trait_dag<bad_rule1>());
static_assert(!ogi::validate_coro_trait_dag<bad_rule2>());
static_assert(!ogi::validate_coro_trait_dag<bad_rule3>());
static_assert(!ogi::validate_coro_trait_dag<bad_rule4>());

// ── main ───────────────────────────────────────────────────────────

int main() {
  printf("PASS: coro_traits\n");
  return EXIT_SUCCESS;
}
