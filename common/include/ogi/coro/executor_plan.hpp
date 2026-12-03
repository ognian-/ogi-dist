#pragma once

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>

#include <ogi/capi/error.hpp>
#include <ogi/expected.hpp>
#include <ogi/mman.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/resource.hpp>
#include <ogi/runtime_storage.hpp>

namespace ogi {

inline constexpr size_t default_executor_stack_bytes = size_t{8} << 20;
inline constexpr size_t default_executor_stack_alignment = 4096;

enum class executor_topology : uint8_t {
  shared_queue,
  work_stealing,
  blocking_io,
  reactor,
  serialized,
};

enum class executor_queue_routing : uint8_t {
  shared_fifo,
  local_inbox_shared_fallback,
  reactor_commands,
  serialized_base,
};

enum class executor_affinity_policy : uint8_t {
  inherit,
  per_thread,
};

struct executor_thread_options {
  size_t stack_bytes = default_executor_stack_bytes;
  size_t stack_alignment = default_executor_stack_alignment;
  executor_affinity_policy affinity = executor_affinity_policy::inherit;
#if OGI_HAVE_CPU_SET
  // Read while threads are constructed; pthread attributes copy each selected
  // set. Keep this array alive through core::try_construct when using the
  // advanced two-step API.
  const cpu_set* affinity_sets = nullptr;
#else
  const void* affinity_sets = nullptr;
#endif
  size_t affinity_count = 0;

  // Optional deterministic admission gate. A non-zero result rejects the
  // indexed create before pthread_create and exercises transactional rollback.
  int (*before_create)(void*, size_t) noexcept = nullptr;
  void* before_create_context = nullptr;
};

struct executor_shutdown_options {
  size_t destroy_batch = 16;
};

struct executor_shutdown_bounds {
  size_t destroy_batch{};
  // Stop publishes at most one terminal wake/token per worker. Reactor and
  // strand cores use one terminal command/wake.
  size_t terminal_wake_bound{};
};

struct executor_plan_descriptor {
  executor_topology topology{};
  executor_queue_routing routing{};
  size_t worker_count{};
  thread_stack_options stacks{};
  executor_affinity_policy affinity{};
  executor_shutdown_bounds shutdown{};
};

enum class executor_prepare_stage : uint8_t {
  validate,
  bind_backing,
  prepare_queue,
  prepare_metadata,
  prepare_stacks,
  prepare_platform,
  create_thread,
  create_kernel_state,
};

struct executor_prepare_error {
  resource_errc resource{resource_errc::unsupported_resource};
  int system_error{};
  executor_prepare_stage stage{executor_prepare_stage::validate};
  size_t index{};

  constexpr bool operator==(const executor_prepare_error&) const noexcept =
      default;
};

namespace detail {

inline void reclaim_mapped_executor_backing(void* base, size_t bytes) noexcept {
  munmap<capi::ignore_policy>(base, bytes);
}

[[nodiscard]] constexpr long executor_stack_minimum() noexcept {
  // A dynamic PTHREAD_STACK_MIN can expand to a private libc entry point.
  if constexpr (__builtin_constant_p(PTHREAD_STACK_MIN)) {
    return PTHREAD_STACK_MIN;
  } else {
    return ::sysconf(_SC_THREAD_STACK_MIN);
  }
}

[[nodiscard]] constexpr expected<executor_plan_descriptor,
                                 executor_prepare_error>
validate_executor_thread_plan(executor_topology topology,
                              executor_queue_routing routing, size_t workers,
                              executor_thread_options options,
                              executor_shutdown_options shutdown) noexcept {
  executor_prepare_error error{};
  error.stage = executor_prepare_stage::validate;

  if (shutdown.destroy_batch == 0) {
    error.resource = resource_errc::insufficient_slots;
    return unexpected{error};
  }
  if (!resource_detail::valid_alignment(options.stack_alignment)) {
    error.resource = resource_errc::invalid_alignment;
    return unexpected{error};
  }
  if (workers != 0) {
    const long minimum = executor_stack_minimum();
    if (minimum > 0 && options.stack_bytes < static_cast<size_t>(minimum)) {
      error.resource = resource_errc::insufficient_bytes;
      return unexpected{error};
    }
    if (minimum <= 0 || !thread_attr::supports_stack()) {
      error.resource = resource_errc::unsupported_resource;
      error.system_error = ENOTSUP;
      error.stage = executor_prepare_stage::prepare_platform;
      return unexpected{error};
    }
  }
  if (options.affinity == executor_affinity_policy::inherit) {
    if (options.affinity_sets != nullptr || options.affinity_count != 0) {
      error.resource = resource_errc::policy_mismatch;
      return unexpected{error};
    }
  } else if (options.affinity == executor_affinity_policy::per_thread) {
#if OGI_HAVE_CPU_SET
    if (options.affinity_sets == nullptr || options.affinity_count != workers) {
      error.resource = resource_errc::insufficient_slots;
      return unexpected{error};
    }
    // Affinity must be part of pthread attributes so an unsupported optional
    // capability is rejected before the first worker exists.
    if (!thread_attr::supports_affinity()) {
      error.resource = resource_errc::unsupported_resource;
      error.system_error = ENOTSUP;
      error.stage = executor_prepare_stage::prepare_platform;
      return unexpected{error};
    }
#else
    error.resource = resource_errc::unsupported_resource;
    error.system_error = ENOTSUP;
    error.stage = executor_prepare_stage::prepare_platform;
    return unexpected{error};
#endif
  } else {
    error.resource = resource_errc::policy_mismatch;
    return unexpected{error};
  }

  auto terminal_wake_bound = workers;
  if (topology == executor_topology::serialized) terminal_wake_bound = 1;

  return executor_plan_descriptor{
      topology,
      routing,
      workers,
      thread_stack_options{workers, options.stack_bytes,
                           options.stack_alignment},
      options.affinity,
      executor_shutdown_bounds{shutdown.destroy_batch, terminal_wake_bound},
  };
}

template <class Fn>
[[nodiscard]] expected<thread, executor_prepare_error> try_create_plan_thread(
    const thread_stack_storage& stacks, const executor_thread_options& options,
    size_t index, Fn&& fn) noexcept {
  executor_prepare_error error{};
  error.index = index;

  if (options.before_create) {
    auto rc = options.before_create(options.before_create_context, index);
    if (rc != 0) {
      error.resource = resource_errc::injected_failure;
      error.system_error = rc;
      error.stage = executor_prepare_stage::create_thread;
      return unexpected{error};
    }
  }

  auto stack = stacks.try_stack(index);
  if (!stack) {
    error.resource = stack.error();
    error.stage = executor_prepare_stage::prepare_stacks;
    return unexpected{error};
  }

  thread_attr attr;
  auto set_stack =
      attr.set_stack<capi::expected_policy>(stack->data(), stack->size());
  if (!set_stack) {
    error.resource = resource_errc::unsupported_resource;
    error.system_error = set_stack.error();
    error.stage = executor_prepare_stage::prepare_platform;
    return unexpected{error};
  }

#if OGI_HAVE_CPU_SET
  if (options.affinity == executor_affinity_policy::per_thread) {
    auto set_affinity =
        attr.set_affinity<capi::expected_policy>(options.affinity_sets[index]);
    if (!set_affinity) {
      error.resource = resource_errc::unsupported_resource;
      error.system_error = set_affinity.error();
      error.stage = executor_prepare_stage::prepare_platform;
      return unexpected{error};
    }
  }
#endif

  auto created =
      thread::create<capi::expected_policy>(attr, ogi::forward<Fn>(fn));
  if (!created) {
    error.resource = resource_errc::unsupported_resource;
    error.system_error = created.error();
    error.stage = executor_prepare_stage::create_thread;
    return unexpected{error};
  }
  return ogi::move(*created);
}

}  // namespace detail

}  // namespace ogi
