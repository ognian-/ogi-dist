#pragma once

#include <coroutine>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/executor_lifetime.hpp>
#include <ogi/coro/detail/strand_queue.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_handle.hpp>
#include <ogi/coro/executor_plan.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/pthread/key.hpp>
#include <ogi/thread_pool.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace ogi {

#ifdef OGI_CORO_STRAND_TEST_HOOKS
namespace detail {
struct strand_test_access;
}
#endif

template <Executor Base, unsigned CapShift = 12>
class strand_core;

template <Executor Base, unsigned CapShift = 12>
class strand;

inline constexpr size_t default_strand_drain_batch = 64;

struct strand_options {
  executor_shutdown_options shutdown{};
  executor_queue_routing routing = executor_queue_routing::serialized_base;
  size_t drain_frame_bytes = 4096;
  size_t drain_frame_alignment = 4096;
  size_t maximum_drain_batch = default_strand_drain_batch;
};

template <class Base, unsigned CapShift>
struct strand_storage_tag {};

namespace detail {

// Non-owning base target used by the source-compatible strand<Base&>
// constructor.  The caller must keep this base object alive and accepting until
// the strand is closed and idle.
template <Executor Base>
class strand_base_target {
  Base* base_;

 public:
  explicit strand_base_target(Base& base) noexcept : base_{&base} {}

  bool try_schedule(std::coroutine_handle<> h) noexcept {
    if constexpr (requires(Base& b, std::coroutine_handle<> ch) {
                    { b.try_post(ch) } -> SameAs<bool>;
                  }) {
      return base_->try_post(h);
    } else {
      base_->post(h);
      return true;
    }
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    base_->enqueue_destroy(h);
  }

  void enqueue_destroy_after_submit_permit(
      std::coroutine_handle<> h, submit_gate::permit& permit) noexcept {
    // Copy the non-owning base pointer while the strand core is still protected
    // by its submit permit, then release that permit before delegating.  The
    // base lifetime/acceptance precondition is the legacy strand<Base&>
    // contract; the strand permit must not span a base that destroys inline.
    auto* base = base_;
    permit.release();
    base->enqueue_destroy(h);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    if constexpr (requires(Base& b, std::coroutine_handle<> ch) {
                    b.enqueue_destroy_from_final_suspend(ch);
                  }) {
      base_->enqueue_destroy_from_final_suspend(h);
    } else {
      base_->enqueue_destroy(h);
    }
  }

  size_t drain_destroy(size_t n) noexcept { return base_->drain_destroy(n); }
};

// Owning base target for strand<executor_handle>.  The handle keeps the base
// core allocated while a shared-lifetime strand core still exists.  Per the
// strand contract the base must nevertheless remain accepting until the strand
// is closed/idle; a stopped base that prevents drain scheduling is rejected
// before consuming a new try_post handle when possible, and trapping post()
// wrappers still trap on that rejection rather than silently stranding work.
template <>
class strand_base_target<executor_handle> {
  executor_handle base_;

 public:
  explicit strand_base_target(executor_handle base) noexcept
      : base_{ogi::move(base)} {
    if (!base_) trap();
  }

  bool try_schedule(std::coroutine_handle<> h) noexcept {
    return base_.try_post(h);
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    base_.enqueue_destroy(h);
  }

  void enqueue_destroy_after_submit_permit(
      std::coroutine_handle<> h, submit_gate::permit& permit) noexcept {
    // Retain the base core while the strand core is still protected by its
    // submit permit, then release the strand permit before delegating.  This
    // keeps accepted destroy publication lifetime-safe without holding the
    // strand gate across possible frame destruction in the base.
    auto base = base_;
    permit.release();
    base.enqueue_destroy(h);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    base_.enqueue_destroy_from_final_suspend(h);
  }

  size_t drain_destroy(size_t n) noexcept { return base_.drain_destroy(n); }
};

}  // namespace detail

// ── strand_core ──────────────────────────────────────────────────
//
// Planned serialized adapter core. Public strand wrappers own one intrusive
// reference; executor_handle and lifetime-aware executor_ref copies retain the
// same core. The static try_prepare path borrows the aggregate core/queue
// region; the compatibility constructor maps one root region and is named
// explicitly by owned_strand. A shared handle can therefore reject after
// wrapper destruction through the closed strand submit gate without touching
// wrapper storage. The persistent drain frame is part of the same planned
// caller-backed root.
//
// State encoding (single atomic uintptr_t):
//   0 = idle            — drain coroutine suspended, no coroutine executing
//   1 = active          — drain coroutine running, queue may be empty
//   2 = active+pending  — drain running AND new push occurred
//   3 = starting        — idle poster is probing base capacity before publish
//   4 = publishing      — active poster is publishing with pending flag clear
//   5 = publishing+pend — active poster is publishing with pending flag set
//
// Shutdown is close-gated: posters acquire submit_gate_ before touching the
// pending queue or scheduling the persistent drain coroutine on the base.  The
// close owner closes that gate, waits for accepted posters, waits for the drain
// to reach idle, then destroys the persistent drain coroutine.

template <Executor Base, unsigned CapShift>
class strand_core : public detail::executor_core_base {
  using pending_queue_type = detail::strand_queue<CapShift>;

 public:
  using storage_tag = strand_storage_tag<Base, CapShift>;

  struct prepared_storage {
    byte* core_slot{};
    typename pending_queue_type::prepared_storage pending{};
    frame_domain_ref frame_domain{};
    executor_plan_descriptor descriptor{};
    strand_options options{};
  };

 private:
  struct drain_task {
    struct promise_type {
      drain_task get_return_object() noexcept {
        return {std::coroutine_handle<promise_type>::from_promise(*this)};
      }
      static drain_task get_return_object_on_allocation_failure() noexcept {
        return {};
      }
      static void* operator new(size_t size) noexcept {
        return planned_frame_provider::try_allocate(size);
      }
      static void operator delete(void* ptr, size_t size) noexcept {
        planned_frame_provider::deallocate(ptr, size);
      }
      std::suspend_always initial_suspend() noexcept { return {}; }
      std::suspend_always final_suspend() noexcept { return {}; }
      void return_void() noexcept {}
      void unhandled_exception() noexcept { trap(); }
    };
    std::coroutine_handle<promise_type> handle{};
    explicit operator bool() const noexcept { return bool(handle); }
  };

  struct release_awaiter {
    strand_core& s_;

    bool await_ready() noexcept { return false; }

    // false keeps executing this coroutine without a resume call; true leaves
    // it suspended.  Returning `self` from a handle-returning await_suspend
    // looks equivalent, but GCC's Debug coroutine lowering can recursively
    // resume the same frame and exhaust the worker stack under sustained
    // publication.
    bool await_suspend(std::coroutine_handle<>) noexcept {
      for (;;) {
        auto old = atomic_load(&s_.state_, memory_order::acquire);

        if (old == 2) {
          if (atomic_compare_exchange_strong(&s_.state_, &old, uintptr_t{1},
                                             memory_order::acq_rel,
                                             memory_order::acquire))
            return false;
          detail::cpu_relax();
          continue;
        }

        if (old == 1) {
          if (atomic_compare_exchange_strong(&s_.state_, &old, uintptr_t{0},
                                             memory_order::release,
                                             memory_order::relaxed))
            return true;
          detail::cpu_relax();
          continue;
        }

        if (old == 3 || old == 4 || old == 5) {
          detail::cpu_relax();
          return false;
        }

        trap();
      }
    }

    void await_resume() noexcept {}
  };

  struct repost_awaiter {
    strand_core& s_;

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> self) noexcept {
      // Accepted strand work owns a progress obligation. The base must remain
      // accepting and have one planned admission available for this fairness
      // repost until close observes the strand idle.
      if (!s_.base_.try_schedule(self)) trap();
      return true;
    }

    void await_resume() noexcept {}
  };

  drain_task make_drain() {
    for (;;) {
      std::coroutine_handle<> h;
      size_t drained = 0;
      while (drained < options_.maximum_drain_batch && pending_.try_pop(h)) {
        auto* previous = tls_key_.get();
        tls_key_.set(this);
        if (tls_key_.get() != this) trap();
        // Strand submit permits protect queue publication and drain scheduling
        // only.  The persistent drain coroutine resumes user work after the
        // poster's permit has been released.
        h.resume();
        if (tls_key_.get() != this) trap();
        tls_key_.set(previous);
        ++drained;
      }
      if (drained == options_.maximum_drain_batch && !pending_.empty()) {
        co_await repost_awaiter{*this};
        continue;
      }
      co_await release_awaiter{*this};
    }
  }

  detail::strand_base_target<Base> base_;
  pending_queue_type pending_;
  uintptr_t state_;
  detail::submit_gate submit_gate_;
  detail::stop_latch close_latch_;
  drain_task drain_;
  std::coroutine_handle<> drain_handle_;
  resource_errc drain_error_{resource_errc::capacity_exhausted};
  executor_plan_descriptor descriptor_;
  strand_options options_;

  static inline process_thread_key<strand_core> tls_key_{};

  friend class strand<Base, CapShift>;
  friend class detail::executor_core_base;
#ifdef OGI_CORO_STRAND_TEST_HOOKS
  friend struct detail::strand_test_access;
#endif

  explicit strand_core(const prepared_storage& prepared, Base& base,
                       void* reclaim_base = nullptr, size_t reclaim_bytes = 0,
                       detail::executor_core_base::reclaim_fn reclaim = nullptr)
    requires(!SameAs<remove_cv_t<Base>, executor_handle>)
      : detail::executor_core_base{
            &detail::executor_core_base::destroy_planned_as<strand_core>,
            reclaim_base, reclaim_bytes, reclaim},
        base_{base},
        pending_{prepared.pending},
        state_{0},
        submit_gate_{},
        close_latch_{},
        drain_{},
        drain_handle_{},
        descriptor_{prepared.descriptor},
        options_{prepared.options} {
    scoped_frame_domain frame_scope{prepared.frame_domain};
    drain_ = make_drain();
    if (!drain_) {
      drain_error_ = frame_scope.failed() ? frame_scope.error()
                                          : resource_errc::capacity_exhausted;
      return;
    }
    drain_handle_ = drain_.handle;
  }

  explicit strand_core(const prepared_storage& prepared, executor_handle base,
                       void* reclaim_base = nullptr, size_t reclaim_bytes = 0,
                       detail::executor_core_base::reclaim_fn reclaim = nullptr)
    requires SameAs<remove_cv_t<Base>, executor_handle>
      : detail::executor_core_base{
            &detail::executor_core_base::destroy_planned_as<strand_core>,
            reclaim_base, reclaim_bytes, reclaim},
        base_{ogi::move(base)},
        pending_{prepared.pending},
        state_{0},
        submit_gate_{},
        close_latch_{},
        drain_{},
        drain_handle_{},
        descriptor_{prepared.descriptor},
        options_{prepared.options} {
    scoped_frame_domain frame_scope{prepared.frame_domain};
    drain_ = make_drain();
    if (!drain_) {
      drain_error_ = frame_scope.failed() ? frame_scope.error()
                                          : resource_errc::capacity_exhausted;
      return;
    }
    drain_handle_ = drain_.handle;
  }

  ~strand_core() noexcept {
    // Defensive: normal owner destruction closes before release_owner(), but a
    // retained core must never destroy its queue/drain storage while a drain is
    // active.  base_ is destroyed after this body, releasing an owning base
    // handle only after the strand has reached idle.
    close();
    close_latch_.require_stopped();
    submit_gate_.require_no_active();
  }

  enum class post_result { accepted, closed, queue_full, base_rejected };

  post_result try_post_impl(std::coroutine_handle<> h) noexcept {
    // The strand gate covers both pending_ publication and the one transition
    // that schedules drain_handle_ on the base executor.  A closed handle call
    // rejects here before touching the queue or base wake state.
    auto permit = submit_gate_.try_acquire();
    if (!permit) return post_result::closed;

    for (;;) {
      auto old = atomic_load(&state_, memory_order::acquire);

      if (old == 0) {
        if (!atomic_compare_exchange_strong(&state_, &old, uintptr_t{3},
                                            memory_order::acq_rel,
                                            memory_order::acquire)) {
          detail::cpu_relax();
          continue;
        }

        // Probe the base before publishing h into the strand queue.  A false
        // result may be ordinary base capacity exhaustion, so try_post() must
        // return false without consuming h.  post() still traps on that
        // rejection through its compatibility wrapper.
        if (!base_.try_schedule(drain_handle_)) {
          atomic_store(&state_, uintptr_t{0}, memory_order::release);
          // A capacity waiter may have been woken by the drain's final pop and
          // found the strand idle, but base scheduling rejection does not
          // consume that freed slot.  Wake the remaining capacity waiters so
          // they do not stay asleep on the old epoch after only one producer
          // observed the base_rejected condition.
          pending_.notify_capacity_waiters();
          return post_result::base_rejected;
        }

        if (!pending_.try_push(h)) {
          atomic_store(&state_, uintptr_t{1}, memory_order::release);
          return post_result::queue_full;
        }
        atomic_store(&state_, uintptr_t{2}, memory_order::release);
        return post_result::accepted;
      }

      if (old == 1) {
        if (!atomic_compare_exchange_strong(&state_, &old, uintptr_t{4},
                                            memory_order::acq_rel,
                                            memory_order::acquire)) {
          detail::cpu_relax();
          continue;
        }

        if (!pending_.try_push(h)) {
          atomic_store(&state_, uintptr_t{1}, memory_order::release);
          return post_result::queue_full;
        }
        atomic_store(&state_, uintptr_t{2}, memory_order::release);
        return post_result::accepted;
      }

      if (old == 2) {
        if (!atomic_compare_exchange_strong(&state_, &old, uintptr_t{5},
                                            memory_order::acq_rel,
                                            memory_order::acquire)) {
          detail::cpu_relax();
          continue;
        }

        if (!pending_.try_push(h)) {
          atomic_store(&state_, uintptr_t{2}, memory_order::release);
          return post_result::queue_full;
        }
        atomic_store(&state_, uintptr_t{2}, memory_order::release);
        return post_result::accepted;
      }

      if (old == 3 || old == 4 || old == 5) {
        detail::cpu_relax();
        continue;
      }

      trap();
    }
  }

  bool wait_post(std::coroutine_handle<> h) noexcept {
    for (;;) {
      auto result = try_post_impl(h);
      if (result == post_result::accepted) return true;
      if (result == post_result::closed || result == post_result::base_rejected)
        return false;

      if (result != post_result::queue_full) trap();

      if (running_in_this_thread()) {
        // The drain coroutine is the only consumer that can free pending_
        // capacity.  Blocking here would wait for this same coroutine to make
        // progress, so fail fast instead of self-deadlocking.
        trap();
      }

      auto const epoch = pending_.capacity_epoch();

      result = try_post_impl(h);
      if (result == post_result::accepted) return true;
      if (result == post_result::closed || result == post_result::base_rejected)
        return false;

      if (result != post_result::queue_full) trap();

      if (running_in_this_thread()) {
        // Preserve the in-strand accepted fast path but never let the strand
        // drain block waiting for itself to publish capacity.
        trap();
      }

      if (pending_.capacity_epoch() == epoch)
        pending_.wait_capacity_change(epoch);
    }
  }

 public:
  strand_core(strand_core const&) = delete;
  strand_core& operator=(strand_core const&) = delete;

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(strand_options options = {}) noexcept {
    if (options.routing != executor_queue_routing::serialized_base)
      return unexpected{resource_errc::policy_mismatch};
    if (options.maximum_drain_batch == 0)
      return unexpected{resource_errc::insufficient_slots};
    executor_thread_options no_threads{};
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::serialized, executor_queue_routing::serialized_base,
        0, no_threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error().resource};
    resource_requirements core{};
    core.backing_bytes = sizeof(strand_core);
    core.metadata_bytes = sizeof(strand_core);
    core.object_count = 1;
    core.alignment = alignof(strand_core);
    auto pending = pending_queue_type::requirements();
    if (!pending) return unexpected{pending.error()};
    frame_class_options frame_class{options.drain_frame_bytes, 1,
                                    options.drain_frame_alignment};
    frame_domain_options frame_options{&frame_class,
                                       1,
                                       frame_oversize_policy::reject,
                                       no_frame_class,
                                       {},
                                       0,
                                       0};
    auto frame = frame_domain::requirements(frame_options);
    if (!frame) return unexpected{frame.error()};
    auto total = core.try_compose(*pending);
    if (!total) return unexpected{total.error()};
    return total->try_compose(*frame);
  }

  [[nodiscard]] static constexpr expected<prepared_storage,
                                          executor_prepare_error>
  try_prepare(borrowed_region<storage_tag> region,
              strand_options options = {}) noexcept {
    auto error = executor_prepare_error{};
    if (options.routing != executor_queue_routing::serialized_base) {
      error.resource = resource_errc::policy_mismatch;
      return unexpected{error};
    }
    if (options.maximum_drain_batch == 0) {
      error.resource = resource_errc::insufficient_slots;
      return unexpected{error};
    }
    executor_thread_options no_threads{};
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::serialized, executor_queue_routing::serialized_base,
        0, no_threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error()};
    auto pending_required = pending_queue_type::requirements();
    if (!pending_required) {
      error.resource = pending_required.error();
      return unexpected{error};
    }
    frame_class_options frame_class{options.drain_frame_bytes, 1,
                                    options.drain_frame_alignment};
    frame_domain_options frame_options{&frame_class,
                                       1,
                                       frame_oversize_policy::reject,
                                       no_frame_class,
                                       {},
                                       0,
                                       0};
    auto frame_required = frame_domain::requirements(frame_options);
    if (!frame_required) {
      error.resource = frame_required.error();
      return unexpected{error};
    }
    resource_layout<3> layout{};
    auto core = layout.try_append(1, resource_memory_kind::metadata,
                                  sizeof(strand_core), alignof(strand_core));
    if (!core) {
      error.resource = core.error();
      return unexpected{error};
    }
    auto queue = layout.try_append(2, resource_memory_kind::committed,
                                   pending_required->backing_bytes,
                                   pending_required->alignment);
    if (!queue) {
      error.resource = queue.error();
      return unexpected{error};
    }
    auto frame = layout.try_append(3, resource_memory_kind::committed,
                                   frame_required->backing_bytes,
                                   frame_required->alignment);
    if (!frame) {
      error.resource = frame.error();
      return unexpected{error};
    }
    auto bound = layout.try_bind(region);
    if (!bound) {
      error.resource = bound.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto pending_region =
        borrowed_region<detail::strand_queue_storage_tag<CapShift>>::try_make(
            (*bound)[1].data(), (*bound)[1].size(), (*bound)[1].alignment(),
            (*bound)[1].provenance());
    if (!pending_region) {
      error.resource = pending_region.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto frame_region = borrowed_region<frame_domain_storage_tag>::try_make(
        (*bound)[2].data(), (*bound)[2].size(), (*bound)[2].alignment(),
        (*bound)[2].provenance());
    if (!frame_region) {
      error.resource = frame_region.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto prepared_frame =
        frame_domain::try_prepare(*frame_region, frame_options);
    if (!prepared_frame) {
      error.resource = prepared_frame.error();
      error.stage = executor_prepare_stage::prepare_metadata;
      return unexpected{error};
    }
    auto pending = pending_queue_type::try_prepare(*pending_region);
    if (!pending) {
      error.resource = pending.error();
      error.stage = executor_prepare_stage::prepare_queue;
      return unexpected{error};
    }
    return prepared_storage{(*bound)[0].data(), *pending, *prepared_frame,
                            *descriptor, options};
  }

  [[nodiscard]] static expected<strand_core*, executor_prepare_error>
  try_construct(
      const prepared_storage& prepared, Base& base,
      void* reclaim_base = nullptr, size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept
    requires(!SameAs<remove_cv_t<Base>, executor_handle>)
  {
    auto* core = ::new (prepared.core_slot)
        strand_core{prepared, base, reclaim_base, reclaim_bytes, reclaim};
    if (core->drain_) return core;
    executor_prepare_error error{};
    error.resource = core->drain_error_;
    error.stage = executor_prepare_stage::prepare_metadata;
    core->release_owner();
    return unexpected{error};
  }

  [[nodiscard]] static expected<strand_core*, executor_prepare_error>
  try_construct(
      const prepared_storage& prepared, executor_handle base,
      void* reclaim_base = nullptr, size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept
    requires SameAs<remove_cv_t<Base>, executor_handle>
  {
    if (!base) {
      auto error = executor_prepare_error{};
      error.resource = resource_errc::invalid_region;
      if (reclaim) reclaim(reclaim_base, reclaim_bytes);
      return unexpected{error};
    }
    auto* core = ::new (prepared.core_slot) strand_core{
        prepared, ogi::move(base), reclaim_base, reclaim_bytes, reclaim};
    if (core->drain_) return core;
    executor_prepare_error error{};
    error.resource = core->drain_error_;
    error.stage = executor_prepare_stage::prepare_metadata;
    core->release_owner();
    return unexpected{error};
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return descriptor_;
  }

  size_t maximum_drain_batch() const noexcept {
    return options_.maximum_drain_batch;
  }

  static executor_core_vtable const* vtable() noexcept {
    static constexpr executor_core_vtable table{
        [](void* p) noexcept { static_cast<strand_core*>(p)->retain(); },
        [](void* p) noexcept { static_cast<strand_core*>(p)->release(); },
        [](void const* p) noexcept -> void const* { return p; },
        [](void const*) noexcept -> void const* { return nullptr; },
        [](void* p, std::coroutine_handle<> h) noexcept -> bool {
          return static_cast<strand_core*>(p)->try_post(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<strand_core*>(p)->post(h);
        },
        [](void* p,
           std::coroutine_handle<> h) noexcept -> std::coroutine_handle<> {
          return static_cast<strand_core*>(p)->dispatch(h);
        },
        [](void const* p) noexcept -> bool {
          return static_cast<strand_core const*>(p)->running_in_this_thread();
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<strand_core*>(p)->enqueue_destroy(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<strand_core*>(p)->enqueue_destroy_from_final_suspend(h);
        },
        [](void* p, size_t n) noexcept -> size_t {
          return static_cast<strand_core*>(p)->drain_destroy(n);
        },
        [](void* p) noexcept { static_cast<strand_core*>(p)->close(); },
    };
    return &table;
  }

  executor_handle share() noexcept { return executor_handle{*this}; }

  bool try_post(std::coroutine_handle<> h) noexcept {
    return try_post_impl(h) == post_result::accepted;
  }

  [[nodiscard]] expected<void, resource_errc> try_post_result(
      std::coroutine_handle<> h) noexcept {
    switch (try_post_impl(h)) {
      case post_result::accepted:
        return {};
      case post_result::closed:
        return unexpected{resource_errc::closed};
      case post_result::queue_full:
        return unexpected{resource_errc::capacity_exhausted};
      case post_result::base_rejected:
        return unexpected{resource_errc::base_rejected};
    }
    trap();
  }

  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) trap();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    if (running_in_this_thread()) return h;
    post(h);
    return std::noop_coroutine();
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (!h) return;
    auto permit = submit_gate_.try_acquire();
    if (!permit) trap();
    base_.enqueue_destroy_after_submit_permit(h, *permit);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    if (!h) return;
    // Strand final-suspend destruction is executor-internal and no-block: it
    // does not use the public submit gate or wait_post()/wait_enqueue_* paths,
    // and it is rejected once close() has destroyed the persistent drain
    // coroutine and the base path may no longer be accepting.
    if (close_latch_.stopped()) trap();
    base_.enqueue_destroy_from_final_suspend(h);
  }

  void close() noexcept {
    if (running_in_this_thread()) trap();

    if (!close_latch_.begin_stop()) return;

    // Close before waiting for idle/destroying the drain coroutine so accepted
    // posters finish pending_ publication and new handle calls reject without
    // touching strand queue storage.  Concurrent close()/stop() callers wait in
    // close_latch_ until this teardown is complete.
    submit_gate_.close_and_wait();
    submit_gate_.require_no_active();
    pending_.notify_capacity_waiters();
    detail::bounded_spin_until([this] noexcept {
      return atomic_load(&state_, memory_order::acquire) == 0;
    });

    if (drain_.handle) {
      drain_.handle.destroy();
      drain_.handle = {};
      drain_handle_ = {};
    }

    close_latch_.finish_stop();
  }

  size_t drain_destroy(size_t n) noexcept {
    if (close_latch_.stopped()) return 0;
    return base_.drain_destroy(n);
  }

  bool running_in_this_thread() const noexcept {
    return tls_key_.get() == this;
  }

  [[nodiscard]] resource_snapshot pending_snapshot() const noexcept {
    return pending_.snapshot();
  }
};

// ── strand ───────────────────────────────────────────────────────
//
// Executor adapter that serializes coroutine execution through an underlying
// base executor.  Existing strand<Base> construction from Base& remains
// source-compatible and non-owning with respect to the base wrapper lifetime.
// For destruction-safe external producers, construct strand<executor_handle>
// from an owning base handle and publish strand::share() to producers.

template <Executor Base, unsigned CapShift>
class strand {
  using core_type = strand_core<Base, CapShift>;

  core_type* core_;
  // Counts direct calls that entered before destruction.  The destructor waits
  // for these counts to return to zero after its own close() call before
  // releasing the owner core reference, preserving direct call/destructor
  // sequencing when the call had already entered while lifetime was guaranteed.
  uint32_t close_call_active_;
  uint32_t wait_post_call_active_;

  struct adopt_core_t {};

  explicit strand(adopt_core_t, core_type* core) noexcept
      : core_{core}, close_call_active_{0}, wait_post_call_active_{0} {
    if (!core_) trap();
  }

  template <class BaseArg>
  static core_type* make_owned_core(BaseArg&& base,
                                    strand_options options) noexcept {
    auto required = core_type::requirements(options);
    if (!required) trap();
    size_t mapped_bytes{};
    if (!resource_detail::checked_add(required->backing_bytes,
                                      required->alignment - 1, mapped_bytes))
      trap();
    auto* mapped = mmap<capi::trap_policy>(
        nullptr, mapped_bytes, {prot::read, prot::write},
        {map_flag::private_, map_flag::anon}, -1, 0);
    size_t aligned{};
    if (!resource_detail::checked_align_up(reinterpret_cast<size_t>(mapped),
                                           required->alignment, aligned))
      trap();
    auto region = borrowed_region<typename core_type::storage_tag>::try_make(
        reinterpret_cast<void*>(aligned), required->backing_bytes,
        required->alignment);
    if (!region) {
      munmap<capi::ignore_policy>(mapped, mapped_bytes);
      trap();
    }
    auto prepared = core_type::try_prepare(*region, options);
    if (!prepared) {
      munmap<capi::ignore_policy>(mapped, mapped_bytes);
      trap();
    }
    auto core = core_type::try_construct(
        *prepared, ogi::forward<BaseArg>(base), mapped, mapped_bytes,
        &detail::reclaim_mapped_executor_backing);
    if (!core) {
      trap();
    }
    return *core;
  }

  friend struct executor_core_traits<strand<Base, CapShift>>;
#ifdef OGI_CORO_STRAND_TEST_HOOKS
  friend struct detail::strand_test_access;
#endif

  struct close_call_guard {
    strand& s_;

    explicit close_call_guard(strand& s) noexcept : s_{s} {
      auto const old = atomic_fetch_add(&s_.close_call_active_, uint32_t{1},
                                        memory_order::acq_rel);
      if (old == ~uint32_t{0}) trap();
    }

    close_call_guard(close_call_guard const&) = delete;
    close_call_guard& operator=(close_call_guard const&) = delete;

    ~close_call_guard() noexcept {
      auto const old = atomic_fetch_sub(&s_.close_call_active_, uint32_t{1},
                                        memory_order::release);
      if (old == 0) trap();
    }
  };

  struct wait_post_call_guard {
    strand& s_;

    explicit wait_post_call_guard(strand& s) noexcept : s_{s} {
      auto const old = atomic_fetch_add(&s_.wait_post_call_active_, uint32_t{1},
                                        memory_order::acq_rel);
      if (old == ~uint32_t{0}) trap();
    }

    wait_post_call_guard(wait_post_call_guard const&) = delete;
    wait_post_call_guard& operator=(wait_post_call_guard const&) = delete;

    ~wait_post_call_guard() noexcept {
      auto const old = atomic_fetch_sub(&s_.wait_post_call_active_, uint32_t{1},
                                        memory_order::release);
      if (old == 0) trap();
    }
  };

  void wait_no_close_calls() noexcept {
    detail::bounded_spin_until([this] noexcept {
      return atomic_load(&close_call_active_, memory_order::acquire) == 0;
    });
  }

  void wait_no_wait_post_calls() noexcept {
    detail::bounded_spin_until([this] noexcept {
      return atomic_load(&wait_post_call_active_, memory_order::acquire) == 0;
    });
  }

 public:
  using handle = executor_handle;
  using storage_tag = typename core_type::storage_tag;

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(strand_options options = {}) noexcept {
    return core_type::requirements(options);
  }

  explicit strand(Base& base, strand_options options = {})
    requires(!SameAs<remove_cv_t<Base>, executor_handle>)
      : core_{make_owned_core(base, options)},
        close_call_active_{0},
        wait_post_call_active_{0} {}

  explicit strand(executor_handle base, strand_options options = {})
    requires SameAs<remove_cv_t<Base>, executor_handle>
      : core_{make_owned_core(ogi::move(base), options)},
        close_call_active_{0},
        wait_post_call_active_{0} {}

  [[nodiscard]] static expected<strand, executor_prepare_error> try_prepare(
      borrowed_region<storage_tag> region, Base& base,
      strand_options options = {}) noexcept
    requires(!SameAs<remove_cv_t<Base>, executor_handle>)
  {
    auto prepared = core_type::try_prepare(region, options);
    if (!prepared) return unexpected{prepared.error()};
    auto core = core_type::try_construct(*prepared, base);
    if (!core) return unexpected{core.error()};
    return strand{adopt_core_t{}, *core};
  }

  [[nodiscard]] static expected<strand, executor_prepare_error> try_prepare(
      borrowed_region<storage_tag> region, executor_handle base,
      strand_options options = {}) noexcept
    requires SameAs<remove_cv_t<Base>, executor_handle>
  {
    auto prepared = core_type::try_prepare(region, options);
    if (!prepared) return unexpected{prepared.error()};
    auto core = core_type::try_construct(*prepared, ogi::move(base));
    if (!core) return unexpected{core.error()};
    return strand{adopt_core_t{}, *core};
  }

  ~strand() noexcept {
    if (!core_) return;
    close();
    wait_no_close_calls();
    wait_no_wait_post_calls();
    core_->release_owner();
    core_ = nullptr;
  }

  strand(strand const&) = delete;
  strand& operator=(strand const&) = delete;

  strand(strand&& other) noexcept
      : core_{other.core_}, close_call_active_{0}, wait_post_call_active_{0} {
    if (atomic_load(&other.close_call_active_, memory_order::acquire) != 0 ||
        atomic_load(&other.wait_post_call_active_, memory_order::acquire) != 0)
      trap();
    other.core_ = nullptr;
  }

  strand& operator=(strand&& other) noexcept {
    if (this != &other) {
      if (atomic_load(&close_call_active_, memory_order::acquire) != 0 ||
          atomic_load(&wait_post_call_active_, memory_order::acquire) != 0 ||
          atomic_load(&other.close_call_active_, memory_order::acquire) != 0 ||
          atomic_load(&other.wait_post_call_active_, memory_order::acquire) !=
              0)
        trap();
      if (core_) {
        core_->close();
        core_->release_owner();
      }
      core_ = other.core_;
      other.core_ = nullptr;
    }
    return *this;
  }

  handle share() noexcept { return executor_handle{*this}; }

  bool try_post(std::coroutine_handle<> h) noexcept {
    return core_->try_post(h);
  }

  [[nodiscard]] expected<void, resource_errc> try_post_result(
      std::coroutine_handle<> h) noexcept {
    return core_->try_post_result(h);
  }

  // Direct-object-only blocking capacity path.  true transfers ownership to
  // the strand; false leaves h owned by the caller because the strand is closed
  // or the base rejected drain scheduling.  Not exposed through
  // executor_handle.
  bool wait_post(std::coroutine_handle<> h) noexcept {
    wait_post_call_guard wait_call{*this};
    return core_->wait_post(h);
  }

  void post(std::coroutine_handle<> h) noexcept { core_->post(h); }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    return core_->dispatch(h);
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy(h);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy_from_final_suspend(h);
  }

  void close() noexcept {
    close_call_guard close_call{*this};
    core_->close();
  }

  void stop() noexcept { close(); }

  size_t drain_destroy(size_t n) noexcept { return core_->drain_destroy(n); }

  size_t maximum_drain_batch() const noexcept {
    return core_->maximum_drain_batch();
  }

  struct schedule_awaitable {
    executor_ref executor;

    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) { executor.post(h); }
    void await_resume() const noexcept {}
  };

  schedule_awaitable schedule() noexcept { return {executor_ref{*this}}; }

  bool running_in_this_thread() const noexcept {
    return core_->running_in_this_thread();
  }

  [[nodiscard]] resource_snapshot pending_snapshot() const noexcept {
    return core_->pending_snapshot();
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return core_->plan_descriptor();
  }

  [[nodiscard]] bool uses_owned_backing() const noexcept {
    return core_->has_owned_backing();
  }
};

template <Executor Base, unsigned CapShift = 12>
using owned_strand = strand<Base, CapShift>;

template <Executor Base>
strand(Base&, strand_options = {}) -> strand<Base>;

strand(executor_handle, strand_options = {}) -> strand<executor_handle>;

template <Executor Base, unsigned CapShift>
struct executor_core_traits<strand_core<Base, CapShift>> {
  static constexpr bool enabled = true;
  using core_type = strand_core<Base, CapShift>;
  static core_type* core(core_type& ex) noexcept { return &ex; }
  static executor_core_vtable const* vtable() noexcept {
    return core_type::vtable();
  }
};

template <Executor Base, unsigned CapShift>
struct executor_core_traits<strand<Base, CapShift>> {
  static constexpr bool enabled = true;
  using core_type = strand_core<Base, CapShift>;
  static core_type* core(strand<Base, CapShift>& ex) noexcept {
    return ex.core_;
  }
  static executor_core_vtable const* vtable() noexcept {
    return core_type::vtable();
  }
};

#ifdef OGI_CORO_STRAND_TEST_HOOKS
namespace detail {
struct strand_test_access {
  template <Executor Base, unsigned CapShift>
  static bool submit_gate_closed(strand<Base, CapShift> const& s) noexcept {
    return s.core_->submit_gate_.closed();
  }

  template <Executor Base, unsigned CapShift>
  static uint32_t submit_gate_active_count(
      strand<Base, CapShift> const& s) noexcept {
    return s.core_->submit_gate_.active_count();
  }
};
}  // namespace detail
#endif

static_assert(Executor<strand_core<thread_pool<>>>);
static_assert(Executor<strand<thread_pool<>>>);
static_assert(Executor<strand<executor_handle>>);
static_assert(SharedExecutorCore<strand_core<thread_pool<>>>);
static_assert(SharedExecutorCore<strand<thread_pool<>>>);
static_assert(SharedExecutorCore<strand<executor_handle>>);

}  // namespace ogi
