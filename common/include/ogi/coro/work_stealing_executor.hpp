#pragma once

#include <coroutine>
#include <time.h>

#ifdef OGI_DIAG_WSE
#include <stdio.h>
#endif

#include <ogi/atomic.hpp>
#include <ogi/cache_line.hpp>
#include <ogi/coro/detail/chase_lev_deque.hpp>
#include <ogi/coro/detail/destroy_queue.hpp>
#include <ogi/coro/detail/executor_lifetime.hpp>
#include <ogi/coro/detail/executor_queue_capacity.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/index_sequence.hpp>
#include <ogi/coro/detail/thread_inbox.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/executor_handle.hpp>
#include <ogi/coro/executor_plan.hpp>
#include <ogi/coro/traits.hpp>
#include <ogi/memory.hpp>
#include <ogi/mman.hpp>
#include <ogi/new.hpp>
#include <ogi/pthread/key.hpp>
#include <ogi/pthread/thread.hpp>
#include <ogi/queue.hpp>

namespace ogi {

#ifdef OGI_TEST_WORK_STEALING_EXECUTOR_HOOKS
namespace detail {
struct work_stealing_executor_test_hooks {
  void (*local_deque_spill)(void*) noexcept = nullptr;
  void (*after_empty_work_scan)(void*) noexcept = nullptr;
  void (*after_work_publication)(void*) noexcept = nullptr;
  void (*after_park_announcement)(void*, size_t) noexcept = nullptr;
  void* context = nullptr;
};

inline work_stealing_executor_test_hooks*
    work_stealing_executor_active_test_hooks = nullptr;

inline void work_stealing_executor_local_deque_spill_hook() noexcept {
  auto* hooks = atomic_load(&work_stealing_executor_active_test_hooks,
                            memory_order::acquire);
  if (hooks && hooks->local_deque_spill)
    hooks->local_deque_spill(hooks->context);
}

inline void work_stealing_executor_after_empty_work_scan_hook() noexcept {
  auto* hooks = atomic_load(&work_stealing_executor_active_test_hooks,
                            memory_order::acquire);
  if (hooks && hooks->after_empty_work_scan)
    hooks->after_empty_work_scan(hooks->context);
}

inline void work_stealing_executor_after_work_publication_hook() noexcept {
  auto* hooks = atomic_load(&work_stealing_executor_active_test_hooks,
                            memory_order::acquire);
  if (hooks && hooks->after_work_publication)
    hooks->after_work_publication(hooks->context);
}

inline void work_stealing_executor_after_park_announcement_hook(
    size_t worker) noexcept {
  auto* hooks = atomic_load(&work_stealing_executor_active_test_hooks,
                            memory_order::acquire);
  if (hooks && hooks->after_park_announcement)
    hooks->after_park_announcement(hooks->context, worker);
}
}  // namespace detail
#endif

// ── work_stealing_executor ───────────────────────────────────────
//
// TMC-inspired three-tier posting:
//   1. Own local deque (LIFO, cache-warm)
//   2. Target's inbox (bounded, targeted)
//   3. Shared queue (lock-free CAS, fallback)
//
// Worker scan: own deques → inbox → randomized steal scan → shared queue.
// Spin-before-park with futex-based sleep.
// Priority: N deques per worker when Traits::priority > 1.
// The shared fallback queue's virtual reservation and the remaining worker
// policy knobs (local deque initial/max capacity, inbox capacity, spin count)
// are configurable through work_stealing_executor_options.  The shared queue
// defaults to 64 MiB of virtual address space (legacy 4 GiB remains available
// as legacy_shared_queue_capacity).  Worker policy defaults use the v2 values
// (1024 local-deque/inbox capacity, spin count 64) while enabling deque growth;
// legacy constants preserve the old externally visible values.
//
// Shutdown contract is a permit-gated drain stop.  Direct object calls may
// race stop() only while object lifetime is externally guaranteed.  External
// try_post()/try_post_to()/enqueue_destroy() acquire the submit gate before
// touching worker deques, inboxes, the shared queue, destroy queues, or wake
// state.  The stop owner closes that gate and waits for active publishers
// before publishing the stopping state and waking workers, so workers cannot
// observe a stopped-and-empty executor before an already-accepted producer has
// published its handle.  Work already resident in local deques, inboxes, or the
// shared queue may run until workers observe the executor stopped and empty,
// but in-flight work must not rely on posting new continuations back after the
// submit gate has closed.  Executor-internal final-suspend destroy enqueueing
// remains valid until stop closes and drains the internal destroy gate after
// worker join.  Concurrent stop() callers wait for teardown to complete, and
// stop() from a WSE worker is unsupported and traps.
//
// Shared lifetime: work_stealing_executor::share() returns the common owning
// executor_handle, while work_stealing_executor::handle (from share_typed() or
// share_work_stealing()) keeps the same core alive for priority posting and
// try_post_to(). The public wrapper owns one strong reference to a planned
// core. The static try_prepare path borrows the aggregate core/queue/worker/
// stack region; the compatibility constructor maps one root region and is
// named explicitly by owned_work_stealing_executor. Owner destruction stops
// the core and releases only that owner reference. Owned backing is reclaimed
// only after the last retained handle releases it.

inline constexpr size_t default_wse_local_deque_capacity =
    chase_lev_deque::default_capacity;
inline constexpr size_t legacy_wse_local_deque_capacity =
    legacy_work_deque_capacity;
inline constexpr size_t default_wse_local_deque_max_capacity =
    legacy_work_deque_capacity;
inline constexpr size_t default_wse_spin_count = 64;
inline constexpr size_t legacy_wse_spin_count = 128;

struct work_stealing_executor_options {
  size_t shared_queue_capacity = detail::default_executor_queue_capacity;
  // Initial per-priority local deque capacity.  Must be a non-zero power of
  // two.
  size_t local_deque_capacity = default_wse_local_deque_capacity;
  // Finite planned maximum. Setting this equal to local_deque_capacity
  // preserves fixed-capacity/spill mode; zero is rejected by preparation.
  size_t local_deque_max_capacity = default_wse_local_deque_max_capacity;
  size_t spin_count = default_wse_spin_count;
  size_t thread_inbox_capacity = thread_inbox::default_capacity;
  executor_thread_options threads{};
  executor_shutdown_options shutdown{};
  executor_queue_routing routing =
      executor_queue_routing::local_inbox_shared_fallback;
  // Event-rate counters are explicit because recording every post/wake is a
  // measurable policy choice. Capacity/high-water counters remain mandatory.
  bool collect_metrics = false;
};

enum class work_stealing_post_lane : uint8_t {
  none,
  local_deque,
  target_inbox,
  shared_queue,
};

// Typed admission keeps ownership with the caller on failure and identifies
// both the final budget and any bounded lane that caused routing to fall back.
// A local deque or target inbox can be full while the post still succeeds via
// the shared queue; that is an observed fallback, not a false rejection.
struct work_stealing_post_result {
  resource_errc resource{resource_errc::none};
  work_stealing_post_lane accepted_lane{work_stealing_post_lane::none};
  work_stealing_post_lane rejected_lane{work_stealing_post_lane::none};
  work_stealing_post_lane fallback_from{work_stealing_post_lane::none};

  [[nodiscard]] static constexpr work_stealing_post_result accepted(
      work_stealing_post_lane lane,
      work_stealing_post_lane fallback =
          work_stealing_post_lane::none) noexcept {
    return {resource_errc::none, lane, work_stealing_post_lane::none,
            fallback};
  }

  [[nodiscard]] static constexpr work_stealing_post_result rejected(
      resource_errc error,
      work_stealing_post_lane lane = work_stealing_post_lane::none,
      work_stealing_post_lane fallback =
          work_stealing_post_lane::none) noexcept {
    return {error, work_stealing_post_lane::none, lane, fallback};
  }

  [[nodiscard]] constexpr bool has_value() const noexcept {
    return resource == resource_errc::none;
  }
  explicit constexpr operator bool() const noexcept { return has_value(); }
  constexpr bool operator==(const work_stealing_post_result&) const noexcept =
      default;
};

struct work_stealing_executor_metrics {
  size_t accepted_posts{};
  size_t targeted_posts{};
  size_t inline_dispatches{};
  size_t executed_tasks{};
  size_t successful_steals{};
  size_t park_announcements{};
  size_t futex_waits{};
  size_t wake_requests{};
  size_t wake_syscalls{};
  size_t wake_misses{};
  size_t post_rejections{};

  constexpr bool operator==(const work_stealing_executor_metrics&) const
      noexcept = default;
};

struct work_stealing_executor_snapshot {
  resource_snapshot shared_queue{};
  resource_snapshot local_deques{};
  resource_snapshot inboxes{};
  resource_snapshot destroy_fast_lanes{};
  resource_snapshot destroy_waiter_lanes{};
  work_stealing_executor_metrics metrics{};
  size_t workers{};
  size_t priorities{};
  resource_bound worker_peak_bound{resource_bound::exact};
  bool metrics_enabled{};

  constexpr bool operator==(const work_stealing_executor_snapshot&) const
      noexcept = default;
};

template <class Traits, size_t PageShift>
struct work_stealing_executor_storage_tag {};

template <class Traits, size_t PageShift>
struct work_stealing_deque_block_tag {};

template <class Traits, size_t PageShift>
struct work_stealing_inbox_block_tag {};

template <class Traits, size_t PageShift>
struct work_stealing_destroy_block_tag {};

template <CoroTraits Traits = cpu_trait, size_t PageShift = 14>
class work_stealing_executor_core;

template <CoroTraits Traits = cpu_trait, size_t PageShift = 14>
class work_stealing_executor_handle;

template <CoroTraits Traits = cpu_trait, size_t PageShift = 14>
class work_stealing_executor;

template <CoroTraits Traits, size_t PageShift>
class work_stealing_executor_core : public detail::executor_core_base {
  using shared_queue_type = queue<std::coroutine_handle<>, PageShift>;
  using destroy_queue_type = detail::worker_destroy_queue<>;

  static constexpr size_t num_priorities =
      Traits::priority > 1 ? static_cast<size_t>(Traits::priority) : 1;
  static constexpr size_t parked_word_bits = sizeof(uint64_t) * 8;
  static constexpr uint32_t state_accepting = 0;
  static constexpr uint32_t state_stopping = 1;
  static constexpr uint32_t state_destroy_closed = 2;
  static constexpr uint32_t destroy_closed_bit = uint32_t{1};
  static constexpr uint32_t destroy_active_increment = uint32_t{2};
  static constexpr uint32_t destroy_active_mask = ~destroy_closed_bit;

 public:
  using storage_tag = work_stealing_executor_storage_tag<Traits, PageShift>;
  using deque_block_tag = work_stealing_deque_block_tag<Traits, PageShift>;
  using inbox_block_tag = work_stealing_inbox_block_tag<Traits, PageShift>;
  using destroy_block_tag = work_stealing_destroy_block_tag<Traits, PageShift>;

  static constexpr size_t default_shared_queue_capacity =
      detail::default_executor_queue_capacity;
  static constexpr size_t legacy_shared_queue_capacity =
      detail::legacy_executor_queue_capacity;
  static constexpr size_t default_local_deque_capacity =
      default_wse_local_deque_capacity;
  static constexpr size_t default_local_deque_max_capacity =
      default_wse_local_deque_max_capacity;
  static constexpr size_t default_spin_count = default_wse_spin_count;
  static constexpr size_t default_thread_inbox_capacity =
      thread_inbox::default_capacity;
  // Compatibility spelling for the current default local deque capacity.
  static constexpr size_t local_deque_capacity = default_local_deque_capacity;
  static size_t minimum_shared_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return detail::minimum_executor_queue_capacity<shared_queue_type>(
        required_slots);
  }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept;
  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept;
  size_t drain_destroy(size_t n) noexcept;

 private:
  // ── per-worker state ──────────────────────────────────────────

  template <size_t N, class Seq>
  struct deque_array_impl;

  template <size_t N, size_t... Is>
  struct deque_array_impl<N, index_sequence<Is...>> {
    struct prepared_storage {
      typename chase_lev_deque::prepared_storage items[N];
    };

    chase_lev_deque items[N];

    explicit deque_array_impl(const prepared_storage& prepared) noexcept
        : items{((void)Is, chase_lev_deque{prepared.items[Is]})...} {}

    chase_lev_deque& operator[](size_t i) noexcept { return items[i]; }
    const chase_lev_deque& operator[](size_t i) const noexcept {
      return items[i];
    }
  };

  template <size_t N>
  using deque_array = deque_array_impl<N, make_index_sequence<N>>;

  struct alignas(128) worker_state {
    work_stealing_executor_core* owner;
    deque_array<num_priorities> deques;
    thread_inbox inbox;
    destroy_queue_type destroy_q;
    alignas(cache_line_size) uint32_t futex_word;  // 0=running, 1=sleeping
    uint64_t steal_rng_state;
    alignas(cache_line_size) size_t executed_tasks;
    size_t successful_steals;
    size_t park_announcements;
    size_t futex_waits;
#ifdef OGI_DIAG_WSE
    alignas(cache_line_size) uint32_t dbg_parks;
    uint32_t dbg_wakes;
#endif

    worker_state(
        work_stealing_executor_core* owner_core,
        const typename deque_array<num_priorities>::prepared_storage& deques_,
        typename thread_inbox::prepared_storage inbox_,
        typename destroy_queue_type::prepared_storage destroy_) noexcept
        : owner{owner_core},
          deques{deques_},
          inbox{inbox_},
          destroy_q{destroy_},
          futex_word{0},
          steal_rng_state{0x9e3779b97f4a7c15ull},
          executed_tasks{0},
          successful_steals{0},
          park_announcements{0},
          futex_waits{0}
#ifdef OGI_DIAG_WSE
          ,
          dbg_parks{0},
          dbg_wakes{0}
#endif
    {
    }

    void seed_steal_rng(uint64_t seed) noexcept {
      steal_rng_state = seed ? seed : 0x9e3779b97f4a7c15ull;
    }
  };

 public:
  struct prepared_storage {
    byte* core_slot{};
    typename shared_queue_type::prepared_storage shared_queue{};
    worker_state* worker_records{};
    size_t worker_record_count{};
    parked_bitmap_storage parked_bitmap{};
    thread_record_storage<thread> thread_records{};
    thread_stack_storage thread_stacks{};
    borrowed_region<deque_block_tag> deque_block{};
    borrowed_region<inbox_block_tag> inbox_block{};
    borrowed_region<destroy_block_tag> destroy_block{};
    size_t deque_stride{};
    size_t inbox_stride{};
    size_t destroy_stride{};
    executor_plan_descriptor descriptor{};
    work_stealing_executor_options options{};
  };

 private:
  // ── data ──────────────────────────────────────────────────────

  worker_state* workers_;
  size_t num_workers_;
  uint64_t* parked_words_;
  size_t parked_word_count_;

  size_t shared_queue_capacity_;
  size_t local_deque_capacity_;
  size_t local_deque_max_capacity_;
  size_t spin_count_;
  size_t thread_inbox_capacity_;
  shared_queue_type shared_q_;

  thread* thread_mem_;
  thread_stack_storage thread_stacks_;
  executor_thread_options thread_options_;
  executor_shutdown_bounds shutdown_;
  size_t started_workers_;

  static inline process_thread_key<worker_state> tls_key_{};

  detail::submit_gate external_submit_gate_;
  detail::stop_latch stop_latch_;
  detail::destroy_drain_lock destroy_drain_lock_;
  alignas(cache_line_size) uint32_t stopped_;
  alignas(cache_line_size) size_t destroy_waiter_cursor_;
  // Low bit closes internal final-suspend permits; upper bits count active
  // enqueues that entered before close.
  alignas(cache_line_size) uint32_t destroy_enqueue_active_;
  bool collect_metrics_;
  alignas(cache_line_size) size_t accepted_posts_;
  size_t targeted_posts_;
  size_t inline_dispatches_;
  size_t wake_requests_;
  size_t wake_syscalls_;
  size_t wake_misses_;
  size_t post_rejections_;
#ifdef OGI_DIAG_WSE
  alignas(cache_line_size) uint32_t dbg_wake_miss_;
#endif

  // ── helpers ───────────────────────────────────────────────────

  static constexpr bool is_power_of_two(size_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
  }

  static void saturating_add(size_t* value, size_t count = 1) noexcept {
    auto observed = atomic_load(value, memory_order::relaxed);
    for (;;) {
      auto desired =
          count > resource_detail::max_size - observed
              ? resource_detail::max_size
              : observed + count;
      if (atomic_compare_exchange_weak(value, &observed, desired,
                                       memory_order::relaxed,
                                       memory_order::relaxed))
        return;
    }
  }

  void note_metric(size_t* value, size_t count = 1) noexcept {
    if (collect_metrics_) saturating_add(value, count);
  }

  void note_post_rejection() noexcept { note_metric(&post_rejections_); }

  static void add_snapshot(resource_snapshot& total,
                           resource_snapshot value) noexcept {
    auto add = [](size_t lhs, size_t rhs) noexcept {
      return rhs > resource_detail::max_size - lhs
                 ? resource_detail::max_size
                 : lhs + rhs;
    };
    total.current = add(total.current, value.current);
    total.capacity = add(total.capacity, value.capacity);
    total.high_water = add(total.high_water, value.high_water);
    total.rejections = add(total.rejections, value.rejections);
    total.failures = add(total.failures, value.failures);
    total.fallbacks = add(total.fallbacks, value.fallbacks);
    total.mappings = add(total.mappings, value.mappings);
    total.syscalls = add(total.syscalls, value.syscalls);
  }

  static size_t checked_power_of_two_capacity(size_t capacity) noexcept {
    if (!is_power_of_two(capacity)) trap();
    return capacity;
  }

  static size_t checked_optional_max_capacity(size_t initial_capacity,
                                              size_t max_capacity) noexcept {
    if (max_capacity == 0) return 0;
    if (!is_power_of_two(max_capacity)) trap();
    if (max_capacity < initial_capacity) trap();
    if (max_capacity > ~size_t{0} / sizeof(std::coroutine_handle<>)) trap();
    return max_capacity;
  }

  static size_t checked_shared_queue_capacity(size_t capacity) noexcept {
    return detail::validate_executor_queue_capacity<shared_queue_type>(
        capacity);
  }

  bool try_push_shared(std::coroutine_handle<> h) {
    return shared_q_.try_push_reserved(0, h);
  }

  byte* thread_addr(size_t i) noexcept {
    return reinterpret_cast<byte*>(thread_mem_ + i);
  }

  thread* thread_at(size_t i) noexcept {
    return launder(reinterpret_cast<thread*>(thread_addr(i)));
  }

  worker_state* current_worker() const noexcept {
    auto* ws = tls_key_.get();
    if (!ws || ws->owner != this) return nullptr;
    auto const current = reinterpret_cast<uintptr_t>(ws);
    auto const first = reinterpret_cast<uintptr_t>(workers_);
    auto const last = first + num_workers_ * sizeof(worker_state);
    if (current >= first && current < last) return ws;
    return nullptr;
  }

  size_t worker_index(worker_state* ws) const noexcept {
    return static_cast<size_t>(ws - workers_);
  }

  static size_t parked_word_index(size_t idx) noexcept {
    return idx / parked_word_bits;
  }

  static uint64_t parked_word_mask(size_t idx) noexcept {
    return uint64_t{1} << (idx % parked_word_bits);
  }

  static size_t count_trailing_zeroes(uint64_t bits) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<size_t>(
        __builtin_ctzll(static_cast<unsigned long long>(bits)));
#else
    size_t n = 0;
    while ((bits & uint64_t{1}) == 0) {
      bits >>= 1;
      ++n;
    }
    return n;
#endif
  }

  void mark_worker_parked(size_t idx) noexcept {
    atomic_fetch_or(&parked_words_[parked_word_index(idx)],
                    parked_word_mask(idx), memory_order::release);
  }

  void clear_worker_parked(size_t idx) noexcept {
    atomic_fetch_and(&parked_words_[parked_word_index(idx)],
                     ~parked_word_mask(idx), memory_order::acq_rel);
  }

  size_t drain_worker_destroy(worker_state* ws, size_t n) noexcept {
    return ws->destroy_q.drain_destroy(n);
  }

  static uint64_t mix64(uint64_t x) noexcept {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
  }

  uint64_t rng_salt() const noexcept {
    ::timespec ts{};
    uint64_t t = 0;
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
      t = (static_cast<uint64_t>(ts.tv_sec) << 32) ^
          static_cast<uint64_t>(ts.tv_nsec);
    }
    auto self = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this));
    auto workers = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(workers_));
    return mix64(t ^ self ^ (workers << 1));
  }

  static uint64_t next_steal_random(worker_state* ws) noexcept {
    auto x = ws->steal_rng_state;
    if (x == 0) x = 0x9e3779b97f4a7c15ull;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    ws->steal_rng_state = x;
    return x;
  }

  static size_t gcd_size(size_t a, size_t b) noexcept {
    while (b != 0) {
      auto r = a % b;
      a = b;
      b = r;
    }
    return a;
  }

  static size_t steal_stride(uint64_t r, size_t n) noexcept {
    if (n <= 1) return 1;
    auto stride = static_cast<size_t>(r % (n - 1)) + 1;
    while (gcd_size(stride, n) != 1) {
      ++stride;
      if (stride == n) stride = 1;
    }
    return stride;
  }

  size_t drain_all_destroy_with_lock(
      size_t n, detail::destroy_drain_lock::guard const& guard) noexcept {
    destroy_drain_lock_.require_held(guard);
    size_t drained = 0;
    for (size_t i = 0; i < num_workers_ && drained < n; ++i)
      drained += workers_[i].destroy_q.drain_destroy(n - drained);
    return drained;
  }

  void drain_all_destroy_fully_with_lock(
      detail::destroy_drain_lock::guard const& guard) noexcept {
    while (drain_all_destroy_with_lock(shutdown_.destroy_batch, guard) != 0) {
      detail::cpu_relax();
    }
  }

  void drain_all_destroy_fully_serialized() noexcept {
    auto guard = destroy_drain_lock_.lock();
    drain_all_destroy_fully_with_lock(guard);
  }

  // ── wake ──────────────────────────────────────────────────────

  bool wake_worker_futex(size_t idx) noexcept {
    uint32_t expected = 1;
    if (atomic_compare_exchange_strong(&workers_[idx].futex_word, &expected,
                                       uint32_t{0}, memory_order::acq_rel,
                                       memory_order::relaxed)) {
      detail::futex_wake_one(&workers_[idx].futex_word);
      note_metric(&wake_syscalls_);
      return true;
    }
    return false;
  }

  bool wake_one_worker_slow_scan() noexcept {
    for (size_t i = 0; i < num_workers_; ++i) {
      // Claim/clear before making the worker runnable.  Clearing after a
      // successful futex transition can erase a later park generation if this
      // producer is preempted while the worker wakes, runs, and parks again.
      clear_worker_parked(i);
      if (wake_worker_futex(i)) return true;
    }
    return false;
  }

  void wake_one_worker() noexcept {
    note_metric(&wake_requests_);
#ifdef OGI_TEST_WORK_STEALING_EXECUTOR_HOOKS
    detail::work_stealing_executor_after_work_publication_hook();
#endif
    // Store->load half of the publication/park handshake. Every caller reaches
    // this point after publishing work to a deque, inbox, shared queue, or
    // destroy lane. Paired with the worker fence after its parked-bit store,
    // the SC fence order forbids both sides from reading the other's old state.
    atomic_thread_fence(memory_order::seq_cst);
    bool saw_race = false;

    for (size_t word = 0; word < parked_word_count_; ++word) {
      auto bits = atomic_load(&parked_words_[word], memory_order::acquire);
      while (bits != 0) {
        auto const bit_idx = count_trailing_zeroes(bits);
        auto const bit = uint64_t{1} << bit_idx;
        auto const idx = word * parked_word_bits + bit_idx;
        auto desired = bits & ~bit;
        if (!atomic_compare_exchange_weak(&parked_words_[word], &bits, desired,
                                          memory_order::acq_rel,
                                          memory_order::acquire)) {
          saw_race = true;
          detail::cpu_relax();
          continue;
        }

        if (idx >= num_workers_) {
          saw_race = true;
          bits = atomic_load(&parked_words_[word], memory_order::acquire);
          continue;
        }

        if (wake_worker_futex(idx)) return;

        // Stale bit or a racing targeted wake/abort.  Continue through the
        // bitmap, then do a rare futex-word fallback scan before reporting a
        // miss so a cleared-bit race cannot strand a sleeper.
        saw_race = true;
        bits = atomic_load(&parked_words_[word], memory_order::acquire);
      }
    }

    if (saw_race && wake_one_worker_slow_scan()) return;
    note_metric(&wake_misses_);
#ifdef OGI_DIAG_WSE
    atomic_fetch_add(&dbg_wake_miss_, uint32_t{1}, memory_order::relaxed);
#endif
  }

  void wake_worker(size_t idx) noexcept {
    note_metric(&wake_requests_);
    // Targeted wakes follow the same generation rule as wake_one_worker(): the
    // bitmap bit is claimed before the futex word is changed from sleeping to
    // running.  The worker's leave_park() clear is harmless if this already
    // cleared the bit, and it covers races where the worker sets the bit after
    // this clear but before observing the wake.
#ifdef OGI_TEST_WORK_STEALING_EXECUTOR_HOOKS
    detail::work_stealing_executor_after_work_publication_hook();
#endif
    atomic_thread_fence(memory_order::seq_cst);
    clear_worker_parked(idx);
    if (!wake_worker_futex(idx)) note_metric(&wake_misses_);
  }

  // ── find_work ─────────────────────────────────────────────────

  std::coroutine_handle<> find_work(worker_state* ws, size_t idx) noexcept {
    std::coroutine_handle<> h;

    // 1. Own deques — LIFO pop, highest priority first.
    for (size_t p = 0; p < num_priorities; ++p) {
      h = ws->deques[p].pop();
      if (h) return h;
    }

    // 2. Own inbox.
    if (ws->inbox.pop(h)) return h;

    // 3. Steal from other workers — FIFO steal.  Each scan uses a
    // randomized permutation (random start plus a stride coprime to the worker
    // count) so every other worker is visited at most once without falling into
    // a deterministic round-robin pattern.
    if (num_workers_ > 1) {
      auto r = next_steal_random(ws);
      auto start = static_cast<size_t>(r % num_workers_);
      auto stride = steal_stride(r >> 32, num_workers_);
      auto victim = start;
      for (size_t visited = 0; visited < num_workers_; ++visited) {
        if (victim != idx) {
          for (size_t p = 0; p < num_priorities; ++p) {
            h = workers_[victim].deques[p].steal();
            if (h) {
              note_metric(&ws->successful_steals);
              return h;
            }
          }
        }
        victim = (victim + stride) % num_workers_;
      }
    }

    // 4. Shared queue.
    if (shared_q_.try_pop(h)) return h;

    return {};
  }

  // ── worker loop ───────────────────────────────────────────────

  void worker_run(size_t idx) noexcept {
    auto* ws = &workers_[idx];
    tls_key_.set(ws);
    if (tls_key_.get() != ws || ws->owner != this) trap();
    detail::current_owner_guard owner_guard{executor_ref{*this}};

    auto resume_and_drain = [this, ws](std::coroutine_handle<> h) noexcept {
      // Submission permits are never held on the consumer side; they protect
      // only producer publication/wake state, not user coroutine execution.
      note_metric(&ws->executed_tasks);
      h.resume();
      drain_worker_destroy(ws, shutdown_.destroy_batch);
    };

    // If stop is observed after an empty scan, perform a fresh post-stop scan
    // before exiting.  This closes the drain-stop window where the last
    // accepted producer publishes work after the worker's previous scan but
    // before stop() flips stopped_.
    auto stopped_and_empty =
        [this, ws, idx](std::coroutine_handle<>& h) noexcept -> bool {
      if (atomic_load(&stopped_, memory_order::acquire) == state_accepting)
        return false;
      h = find_work(ws, idx);
      return !h;
    };

    for (;;) {
      // Work phase.
      auto h = find_work(ws, idx);
      if (h) {
        resume_and_drain(h);
        continue;
      }

#ifdef OGI_TEST_WORK_STEALING_EXECUTOR_HOOKS
      detail::work_stealing_executor_after_empty_work_scan_hook();
#endif
      if (stopped_and_empty(h)) break;
      if (h) {
        resume_and_drain(h);
        continue;
      }

      // Spin phase.
      bool found = false;
      bool exit = false;
      for (size_t spin = 0; spin < spin_count_; ++spin) {
        h = find_work(ws, idx);
        if (h) {
          resume_and_drain(h);
          found = true;
          break;
        }
        if (stopped_and_empty(h)) {
          exit = true;
          break;
        }
        if (h) {
          resume_and_drain(h);
          found = true;
          break;
        }
        detail::cpu_relax();
      }
      if (found) continue;
      if (exit) break;

      // Park phase.
      drain_worker_destroy(ws, shutdown_.destroy_batch);
      note_metric(&ws->park_announcements);
#ifdef OGI_DIAG_WSE
      atomic_fetch_add(&ws->dbg_parks, uint32_t{1}, memory_order::relaxed);
#endif
      atomic_store(&ws->futex_word, uint32_t{1}, memory_order::release);
      mark_worker_parked(idx);
#ifdef OGI_TEST_WORK_STEALING_EXECUTOR_HOOKS
      detail::work_stealing_executor_after_park_announcement_hook(idx);
#endif
      // Store->load half paired with wake_one_worker()/wake_worker(). If this
      // rescan misses the published work, the producer's post-fence bitmap
      // load must observe this park generation and transition futex_word.
      atomic_thread_fence(memory_order::seq_cst);

      auto leave_park = [this, ws, idx] noexcept {
        atomic_store(&ws->futex_word, uint32_t{0}, memory_order::release);
        clear_worker_parked(idx);
      };

      // Double-check after announcing sleep.
      h = find_work(ws, idx);
      if (!h && stopped_and_empty(h)) {
        leave_park();
        break;
      }
      if (h) {
        leave_park();
        resume_and_drain(h);
        continue;
      }

#ifdef OGI_DIAG_WSE
      note_metric(&ws->futex_waits);
      detail::futex_wait_timed(&ws->futex_word, 1, 100);
      atomic_fetch_add(&ws->dbg_wakes, uint32_t{1}, memory_order::relaxed);
#else
      note_metric(&ws->futex_waits);
      detail::wait_word_equal(&ws->futex_word, 1);
#endif
      leave_park();
    }

    while (drain_worker_destroy(ws, shutdown_.destroy_batch) != 0) {
      detail::cpu_relax();
    }
    if (tls_key_.get() != ws || ws->owner != this) trap();
    tls_key_.set(nullptr);
  }

  template <class TargetTag, class SourceTag>
  [[nodiscard]] static constexpr expected<borrowed_region<TargetTag>,
                                          resource_errc>
  try_stride_region(borrowed_region<SourceTag> block, size_t index,
                    size_t stride, size_t bytes, size_t alignment) noexcept {
    size_t offset{};
    if (!resource_detail::checked_multiply(index, stride, offset))
      return unexpected{resource_errc::arithmetic_overflow};
    auto child = block.try_subregion(offset, bytes, alignment);
    if (!child) return unexpected{child.error()};
    return borrowed_region<TargetTag>::try_make(
        child->data(), child->size(), child->alignment(), child->provenance());
  }

  [[nodiscard]] static expected<
      typename deque_array<num_priorities>::prepared_storage, resource_errc>
  prepare_worker_deques(const prepared_storage& prepared,
                        size_t worker) noexcept {
    typename deque_array<num_priorities>::prepared_storage result{};
    auto required = chase_lev_deque::requirements(
        {prepared.options.local_deque_capacity,
         prepared.options.local_deque_max_capacity});
    if (!required) return unexpected{required.error()};
    for (size_t priority = 0; priority < num_priorities; ++priority) {
      size_t base{};
      if (!resource_detail::checked_multiply(worker, num_priorities, base) ||
          !resource_detail::checked_add(base, priority, base))
        return unexpected{resource_errc::arithmetic_overflow};
      auto region = try_stride_region<chase_lev_deque_storage_tag>(
          prepared.deque_block, base, prepared.deque_stride,
          required->backing_bytes, required->alignment);
      if (!region) return unexpected{region.error()};
      auto one = chase_lev_deque::try_prepare(
          *region, {prepared.options.local_deque_capacity,
                    prepared.options.local_deque_max_capacity});
      if (!one) return unexpected{one.error()};
      result.items[priority] = *one;
    }
    return result;
  }

  [[nodiscard]] static expected<typename thread_inbox::prepared_storage,
                                resource_errc>
  prepare_worker_inbox(const prepared_storage& prepared,
                       size_t worker) noexcept {
    auto required =
        thread_inbox::requirements(prepared.options.thread_inbox_capacity);
    if (!required) return unexpected{required.error()};
    auto region = try_stride_region<thread_inbox_storage_tag>(
        prepared.inbox_block, worker, prepared.inbox_stride,
        required->backing_bytes, required->alignment);
    if (!region) return unexpected{region.error()};
    return thread_inbox::try_prepare(*region,
                                     prepared.options.thread_inbox_capacity);
  }

  [[nodiscard]] static expected<typename destroy_queue_type::prepared_storage,
                                resource_errc>
  prepare_worker_destroy(const prepared_storage& prepared,
                         size_t worker) noexcept {
    auto required = destroy_queue_type::requirements();
    if (!required) return unexpected{required.error()};
    auto region = try_stride_region<typename destroy_queue_type::storage_tag>(
        prepared.destroy_block, worker, prepared.destroy_stride,
        required->backing_bytes, required->alignment);
    if (!region) return unexpected{region.error()};
    return destroy_queue_type::try_prepare(*region);
  }

  // Cores are placement-constructed in a validated aggregate region and retain
  // intrusive owner-reference lifetime. Destruction must flow through
  // executor_core_base::release() after release_owner().
  friend class work_stealing_executor<Traits, PageShift>;
  friend class detail::executor_core_base;

  // ── lifecycle ─────────────────────────────────────────────────

  explicit work_stealing_executor_core(
      const prepared_storage& prepared, void* reclaim_base = nullptr,
      size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept
      : detail::executor_core_base{
            &detail::executor_core_base::destroy_planned_as<
                work_stealing_executor_core>,
            reclaim_base, reclaim_bytes, reclaim},
        workers_{prepared.worker_records},
        num_workers_{prepared.descriptor.worker_count},
        parked_words_{prepared.parked_bitmap.data()},
        parked_word_count_{prepared.parked_bitmap.word_count()},
        shared_queue_capacity_{prepared.shared_queue.bytes},
        local_deque_capacity_{prepared.options.local_deque_capacity},
        local_deque_max_capacity_{prepared.options.local_deque_max_capacity},
        spin_count_{prepared.options.spin_count},
        thread_inbox_capacity_{prepared.options.thread_inbox_capacity},
        shared_q_{prepared.shared_queue},
        thread_mem_{prepared.thread_records.data()},
        thread_stacks_{prepared.thread_stacks},
        thread_options_{prepared.options.threads},
        shutdown_{prepared.descriptor.shutdown},
        started_workers_{0},
        external_submit_gate_{},
        stop_latch_{},
        destroy_drain_lock_{},
        stopped_{state_accepting},
        destroy_waiter_cursor_{0},
        destroy_enqueue_active_{0},
        collect_metrics_{prepared.options.collect_metrics},
        accepted_posts_{0},
        targeted_posts_{0},
        inline_dispatches_{0},
        wake_requests_{0},
        wake_syscalls_{0},
        wake_misses_{0},
        post_rejections_{0}
#ifdef OGI_DIAG_WSE
        ,
        dbg_wake_miss_{0}
#endif
  {
    auto const salt = rng_salt();
    for (size_t i = 0; i < num_workers_; ++i) {
      auto deques = prepare_worker_deques(prepared, i);
      auto inbox = prepare_worker_inbox(prepared, i);
      auto destroy = prepare_worker_destroy(prepared, i);
      if (!deques || !inbox || !destroy) trap();
      ::new (&workers_[i]) worker_state{this, *deques, *inbox, *destroy};
      workers_[i].seed_steal_rng(
          mix64(salt ^ (static_cast<uint64_t>(i) + 1) * 0x9e3779b97f4a7c15ull));
    }
  }

  struct plan_parts {
    resource_requirements shared_queue{};
    resource_requirements worker_records{};
    resource_requirements parked_bitmap{};
    resource_requirements thread_records{};
    resource_requirements thread_stacks{};
    resource_requirements deque_blocks{};
    resource_requirements inbox_blocks{};
    resource_requirements destroy_blocks{};
    size_t shared_slots{};
    size_t deque_stride{};
    size_t inbox_stride{};
    size_t destroy_stride{};
  };

  [[nodiscard]] static constexpr expected<plan_parts, resource_errc>
  build_plan_parts(size_t workers,
                   work_stealing_executor_options options) noexcept {
    if (workers == 0) return unexpected{resource_errc::insufficient_slots};
    if (options.shared_queue_capacity > detail::max_executor_queue_capacity)
      return unexpected{resource_errc::insufficient_bytes};
    auto const shared_slots = shared_queue_type::slot_capacity_for_bytes(
        options.shared_queue_capacity);
    if (shared_slots < detail::minimum_executor_queue_slots ||
        options.shared_queue_capacity < minimum_shared_queue_capacity())
      return unexpected{resource_errc::insufficient_slots};

    plan_parts parts{};
    auto shared = shared_queue_type::requirements(shared_slots);
    auto workers_required =
        worker_record_storage<worker_state>::requirements(workers);
    auto parked = parked_bitmap_storage::requirements(workers);
    auto threads = thread_record_storage<thread>::requirements(workers);
    auto stacks = thread_stack_storage::requirements(
        {workers, options.threads.stack_bytes,
         options.threads.stack_alignment});
    auto deque_unit = chase_lev_deque::requirements(
        {options.local_deque_capacity, options.local_deque_max_capacity});
    auto inbox_unit = thread_inbox::requirements(options.thread_inbox_capacity);
    auto destroy_unit = destroy_queue_type::requirements();
    if (!shared) return unexpected{shared.error()};
    if (!workers_required) return unexpected{workers_required.error()};
    if (!parked) return unexpected{parked.error()};
    if (!threads) return unexpected{threads.error()};
    if (!stacks) return unexpected{stacks.error()};
    if (!deque_unit) return unexpected{deque_unit.error()};
    if (!inbox_unit) return unexpected{inbox_unit.error()};
    if (!destroy_unit) return unexpected{destroy_unit.error()};

    size_t deque_count{};
    if (!resource_detail::checked_multiply(workers, num_priorities,
                                           deque_count))
      return unexpected{resource_errc::arithmetic_overflow};
    auto deques = deque_unit->try_scale(deque_count);
    auto inboxes = inbox_unit->try_scale(workers);
    auto destroys = destroy_unit->try_scale(workers);
    if (!deques) return unexpected{deques.error()};
    if (!inboxes) return unexpected{inboxes.error()};
    if (!destroys) return unexpected{destroys.error()};

    size_t deque_stride{};
    size_t inbox_stride{};
    size_t destroy_stride{};
    if (!resource_detail::checked_align_up(
            deque_unit->backing_bytes, deque_unit->alignment, deque_stride) ||
        !resource_detail::checked_align_up(
            inbox_unit->backing_bytes, inbox_unit->alignment, inbox_stride) ||
        !resource_detail::checked_align_up(destroy_unit->backing_bytes,
                                           destroy_unit->alignment,
                                           destroy_stride))
      return unexpected{resource_errc::arithmetic_overflow};

    parts.shared_queue = *shared;
    parts.worker_records = *workers_required;
    parts.parked_bitmap = *parked;
    parts.thread_records = *threads;
    parts.thread_stacks = *stacks;
    parts.deque_blocks = *deques;
    parts.inbox_blocks = *inboxes;
    parts.destroy_blocks = *destroys;
    parts.shared_slots = shared_slots;
    parts.deque_stride = deque_stride;
    parts.inbox_stride = inbox_stride;
    parts.destroy_stride = destroy_stride;
    return parts;
  }

  [[nodiscard]] static constexpr expected<resource_layout<9>, resource_errc>
  make_layout(size_t workers, work_stealing_executor_options options) noexcept {
    auto parts = build_plan_parts(workers, options);
    if (!parts) return unexpected{parts.error()};
    resource_layout<9> layout{};
    auto append = [&layout](uint32_t id, resource_memory_kind kind,
                            const resource_requirements& required) constexpr
        -> expected<void, resource_errc> {
      auto result = layout.try_append(id, kind, required.backing_bytes,
                                      required.alignment, required.bound);
      if (!result) return unexpected{result.error()};
      return {};
    };
    resource_requirements core{};
    core.backing_bytes = sizeof(work_stealing_executor_core);
    core.metadata_bytes = core.backing_bytes;
    core.alignment = alignof(work_stealing_executor_core);
    if (auto r = append(1, resource_memory_kind::metadata, core); !r)
      return unexpected{r.error()};
    if (auto r = append(2, resource_memory_kind::virtual_address,
                        parts->shared_queue);
        !r)
      return unexpected{r.error()};
    if (auto r =
            append(3, resource_memory_kind::metadata, parts->worker_records);
        !r)
      return unexpected{r.error()};
    if (auto r =
            append(4, resource_memory_kind::metadata, parts->parked_bitmap);
        !r)
      return unexpected{r.error()};
    if (auto r =
            append(5, resource_memory_kind::metadata, parts->thread_records);
        !r)
      return unexpected{r.error()};
    if (auto r = append(6, resource_memory_kind::stack, parts->thread_stacks);
        !r)
      return unexpected{r.error()};
    if (auto r =
            append(7, resource_memory_kind::committed, parts->deque_blocks);
        !r)
      return unexpected{r.error()};
    if (auto r =
            append(8, resource_memory_kind::committed, parts->inbox_blocks);
        !r)
      return unexpected{r.error()};
    if (auto r =
            append(9, resource_memory_kind::committed, parts->destroy_blocks);
        !r)
      return unexpected{r.error()};
    return layout;
  }

  [[nodiscard]] expected<void, executor_prepare_error> try_start() noexcept {
    for (size_t i = 0; i < num_workers_; ++i) {
      auto created = detail::try_create_plan_thread(
          thread_stacks_, thread_options_, i, [this, i] { worker_run(i); });
      if (!created) {
        stop();
        return unexpected{created.error()};
      }
      ::new (thread_addr(i)) thread{ogi::move(*created)};
      ++started_workers_;
    }
    return {};
  }

 public:
  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t workers,
               work_stealing_executor_options options = {}) noexcept {
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::work_stealing,
        executor_queue_routing::local_inbox_shared_fallback, workers,
        options.threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error().resource};
    if (options.routing != executor_queue_routing::local_inbox_shared_fallback)
      return unexpected{resource_errc::policy_mismatch};
    auto parts = build_plan_parts(workers, options);
    if (!parts) return unexpected{parts.error()};

    resource_requirements total{};
    total.backing_bytes = sizeof(work_stealing_executor_core);
    total.metadata_bytes = total.backing_bytes;
    total.object_count = 1;
    total.alignment = alignof(work_stealing_executor_core);
    auto compose = [&total](const resource_requirements& part) constexpr
        -> expected<void, resource_errc> {
      auto next = total.try_compose(part);
      if (!next) return unexpected{next.error()};
      total = *next;
      return {};
    };
    if (auto r = compose(parts->shared_queue); !r) return unexpected{r.error()};
    if (auto r = compose(parts->worker_records); !r)
      return unexpected{r.error()};
    if (auto r = compose(parts->parked_bitmap); !r)
      return unexpected{r.error()};
    if (auto r = compose(parts->thread_records); !r)
      return unexpected{r.error()};
    if (auto r = compose(parts->thread_stacks); !r)
      return unexpected{r.error()};
    if (auto r = compose(parts->deque_blocks); !r) return unexpected{r.error()};
    if (auto r = compose(parts->inbox_blocks); !r) return unexpected{r.error()};
    if (auto r = compose(parts->destroy_blocks); !r)
      return unexpected{r.error()};
    return total;
  }

  [[nodiscard]] static constexpr expected<prepared_storage,
                                          executor_prepare_error>
  try_prepare(borrowed_region<storage_tag> region, size_t workers,
              work_stealing_executor_options options = {}) noexcept {
    auto descriptor = detail::validate_executor_thread_plan(
        executor_topology::work_stealing,
        executor_queue_routing::local_inbox_shared_fallback, workers,
        options.threads, options.shutdown);
    if (!descriptor) return unexpected{descriptor.error()};
    if (options.routing !=
        executor_queue_routing::local_inbox_shared_fallback) {
      auto error = executor_prepare_error{};
      error.resource = resource_errc::policy_mismatch;
      return unexpected{error};
    }
    auto parts = build_plan_parts(workers, options);
    if (!parts) {
      auto error = executor_prepare_error{};
      error.resource = parts.error();
      return unexpected{error};
    }
    auto layout = make_layout(workers, options);
    if (!layout) {
      auto error = executor_prepare_error{};
      error.resource = layout.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto bound = layout->try_bind(region);
    if (!bound) {
      auto error = executor_prepare_error{};
      error.resource = bound.error();
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }
    auto retag =
        []<class Tag>(const borrowed_region<storage_tag>& source) constexpr
        -> expected<borrowed_region<Tag>, resource_errc> {
      return borrowed_region<Tag>::try_make(source.data(), source.size(),
                                            source.alignment(),
                                            source.provenance());
    };
    auto shared_region =
        retag.template
        operator()<queue_storage_tag<std::coroutine_handle<>, PageShift>>(
            (*bound)[1]);
    auto worker_region =
        retag.template operator()<worker_record_storage_tag>((*bound)[2]);
    auto parked_region =
        retag.template operator()<parked_bitmap_storage_tag>((*bound)[3]);
    auto thread_region =
        retag.template operator()<thread_record_storage_tag>((*bound)[4]);
    auto stack_region =
        retag.template operator()<thread_stack_storage_tag>((*bound)[5]);
    auto deque_region = retag.template operator()<deque_block_tag>((*bound)[6]);
    auto inbox_region = retag.template operator()<inbox_block_tag>((*bound)[7]);
    auto destroy_region =
        retag.template operator()<destroy_block_tag>((*bound)[8]);
    if (!shared_region || !worker_region || !parked_region || !thread_region ||
        !stack_region || !deque_region || !inbox_region || !destroy_region) {
      auto error = executor_prepare_error{};
      error.resource = resource_errc::invalid_region;
      error.stage = executor_prepare_stage::bind_backing;
      return unexpected{error};
    }

    auto shared =
        shared_queue_type::try_prepare(*shared_region, parts->shared_slots);
    auto worker_records = worker_record_storage<worker_state>::try_prepare(
        *worker_region, workers);
    auto thread_records =
        thread_record_storage<thread>::try_prepare(*thread_region, workers);
    auto stacks =
        thread_stack_storage::try_prepare(*stack_region, descriptor->stacks);
    if (!shared || !worker_records || !thread_records || !stacks) {
      auto error = executor_prepare_error{};
      error.resource = !shared           ? shared.error()
                       : !worker_records ? worker_records.error()
                       : !thread_records ? thread_records.error()
                                         : stacks.error();
      error.stage = !shared   ? executor_prepare_stage::prepare_queue
                    : !stacks ? executor_prepare_stage::prepare_stacks
                              : executor_prepare_stage::prepare_metadata;
      return unexpected{error};
    }

    prepared_storage prepared{
        (*bound)[0].data(),
        *shared,
        worker_records->data(),
        workers,
        {},
        *thread_records,
        *stacks,
        *deque_region,
        *inbox_region,
        *destroy_region,
        parts->deque_stride,
        parts->inbox_stride,
        parts->destroy_stride,
        *descriptor,
        options,
    };

    // Validate every repeated component before starting any object lifetime.
    for (size_t i = 0; i < workers; ++i) {
      auto deques = prepare_worker_deques(prepared, i);
      auto inbox = prepare_worker_inbox(prepared, i);
      auto destroy = prepare_worker_destroy(prepared, i);
      if (!deques || !inbox || !destroy) {
        auto error = executor_prepare_error{};
        error.resource = !deques  ? deques.error()
                         : !inbox ? inbox.error()
                                  : destroy.error();
        error.stage = executor_prepare_stage::prepare_metadata;
        error.index = i;
        return unexpected{error};
      }
    }

    // Bitmap initialization is the commit point of prepare and follows every
    // potentially rejecting validation above.
    auto parked = parked_bitmap_storage::try_prepare(*parked_region, workers);
    if (!parked) {
      auto error = executor_prepare_error{};
      error.resource = parked.error();
      error.stage = executor_prepare_stage::prepare_metadata;
      return unexpected{error};
    }
    prepared.parked_bitmap = *parked;
    return prepared;
  }

  [[nodiscard]] static expected<work_stealing_executor_core*,
                                executor_prepare_error>
  try_construct(
      const prepared_storage& prepared, void* reclaim_base = nullptr,
      size_t reclaim_bytes = 0,
      detail::executor_core_base::reclaim_fn reclaim = nullptr) noexcept {
    auto* core = ::new (prepared.core_slot) work_stealing_executor_core{
        prepared, reclaim_base, reclaim_bytes, reclaim};
    auto started = core->try_start();
    if (!started) {
      auto error = started.error();
      core->release_owner();
      return unexpected{error};
    }
    return core;
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return {executor_topology::work_stealing,
            executor_queue_routing::local_inbox_shared_fallback,
            num_workers_,
            {num_workers_, thread_stacks_.bytes_per_stack(),
             thread_options_.stack_alignment},
            thread_options_.affinity,
            shutdown_};
  }

  void stop() noexcept {
    // Waitable, idempotent drain stop.  The stop owner closes the external
    // submit gate before publishing the stopping state so producers that
    // acquired a permit finish all local-deque/inbox/shared-queue publication
    // and wake side effects first.  Self-stop is unsupported in this pass: a
    // WSE worker must not try to join itself.
    if (running_in_this_thread()) trap();

    if (!stop_latch_.begin_stop()) return;

    external_submit_gate_.close_and_wait();
    external_submit_gate_.require_no_active();
    auto const old_state =
        atomic_exchange(&stopped_, state_stopping, memory_order::acq_rel);
    if (old_state != state_accepting) trap();

    // Wake all sleeping workers so they can finish resident work and exit after
    // their post-stop fresh-empty scan.
    for (size_t i = 0; i < num_workers_; ++i) {
      atomic_store(&workers_[i].futex_word, uint32_t{0}, memory_order::release);
      note_metric(&wake_requests_);
      detail::futex_wake_one(&workers_[i].futex_word);
      note_metric(&wake_syscalls_);
    }

#ifdef OGI_DIAG_WSE
    fprintf(stderr, "[diag] wake_miss=%u\n",
            atomic_load(&dbg_wake_miss_, memory_order::relaxed));
    for (size_t i = 0; i < num_workers_; ++i) {
      fprintf(stderr, "[diag] worker[%zu] parks=%u wakes=%u\n", i,
              atomic_load(&workers_[i].dbg_parks, memory_order::relaxed),
              atomic_load(&workers_[i].dbg_wakes, memory_order::relaxed));
    }
#endif

    for (size_t i = 0; i < started_workers_; ++i) thread_at(i)->join();

    drain_all_destroy_fully_serialized();

    // Final-suspend destruction is executor-internal and can be produced by
    // already-accepted coroutines after the public submit gate has closed.
    // Close this separate gate only after workers have exited, then wait for
    // in-flight final-suspend enqueues before the final serialized drain.  The
    // low bit is the close flag; upper bits count enqueues that entered before
    // close.
    atomic_fetch_or(&destroy_enqueue_active_, destroy_closed_bit,
                    memory_order::acq_rel);
    detail::bounded_spin_until([this] {
      return (atomic_load(&destroy_enqueue_active_, memory_order::acquire) &
              destroy_active_mask) == 0;
    });
    drain_all_destroy_fully_serialized();
    atomic_store(&stopped_, state_destroy_closed, memory_order::release);
    stop_latch_.finish_stop();
  }

 private:
  ~work_stealing_executor_core() noexcept {
    stop();
    stop_latch_.require_stopped();
    external_submit_gate_.require_no_active();

    for (size_t i = 0; i < started_workers_; ++i) thread_at(i)->~thread();

    // Destroy worker states.
    for (size_t i = 0; i < num_workers_; ++i) workers_[i].~worker_state();
  }

 public:
  work_stealing_executor_core(const work_stealing_executor_core&) = delete;
  work_stealing_executor_core& operator=(const work_stealing_executor_core&) =
      delete;

  static executor_core_vtable const* vtable() noexcept {
    static constexpr executor_core_vtable table{
        [](void* p) noexcept {
          static_cast<work_stealing_executor_core*>(p)->retain();
        },
        [](void* p) noexcept {
          static_cast<work_stealing_executor_core*>(p)->release();
        },
        [](void const* p) noexcept -> void const* { return p; },
        [](void const*) noexcept -> void const* { return nullptr; },
        [](void* p, std::coroutine_handle<> h) noexcept -> bool {
          return static_cast<work_stealing_executor_core*>(p)->try_post(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<work_stealing_executor_core*>(p)->post(h);
        },
        [](void* p,
           std::coroutine_handle<> h) noexcept -> std::coroutine_handle<> {
          return static_cast<work_stealing_executor_core*>(p)->dispatch(h);
        },
        [](void const* p) noexcept -> bool {
          return static_cast<work_stealing_executor_core const*>(p)
              ->running_in_this_thread();
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<work_stealing_executor_core*>(p)->enqueue_destroy(h);
        },
        [](void* p, std::coroutine_handle<> h) noexcept {
          static_cast<work_stealing_executor_core*>(p)
              ->enqueue_destroy_from_final_suspend(h);
        },
        [](void* p, size_t n) noexcept -> size_t {
          return static_cast<work_stealing_executor_core*>(p)->drain_destroy(n);
        },
        [](void* p) noexcept {
          static_cast<work_stealing_executor_core*>(p)->stop();
        },
    };
    return &table;
  }

  executor_handle share() noexcept { return executor_handle{*this}; }

  // ── scheduling ────────────────────────────────────────────────

  // Acquire the external submit gate before touching worker or shared-queue
  // state.  A closed gate rejects without consuming h; shared fallback capacity
  // failure releases the permit and leaves ownership with the caller.
  [[nodiscard]] work_stealing_post_result try_post_result(
      std::coroutine_handle<> h) {
    auto permit = external_submit_gate_.try_acquire();
    if (!permit) {
      note_post_rejection();
      return work_stealing_post_result::rejected(resource_errc::closed);
    }

    auto* ws = current_worker();
    if (ws) {
      if (ws->deques[0].try_push(h)) {
        note_metric(&accepted_posts_);
        wake_one_worker();
        return work_stealing_post_result::accepted(
            work_stealing_post_lane::local_deque);
      }
#ifdef OGI_TEST_WORK_STEALING_EXECUTOR_HOOKS
      detail::work_stealing_executor_local_deque_spill_hook();
#endif
      if (!try_push_shared(h)) {
        note_post_rejection();
        return work_stealing_post_result::rejected(
            resource_errc::capacity_exhausted,
            work_stealing_post_lane::shared_queue,
            work_stealing_post_lane::local_deque);
      }
      note_metric(&accepted_posts_);
      wake_one_worker();
      return work_stealing_post_result::accepted(
          work_stealing_post_lane::shared_queue,
          work_stealing_post_lane::local_deque);
    }

    if (!try_push_shared(h)) {
      note_post_rejection();
      return work_stealing_post_result::rejected(
          resource_errc::capacity_exhausted,
          work_stealing_post_lane::shared_queue);
    }
    note_metric(&accepted_posts_);
    wake_one_worker();
    return work_stealing_post_result::accepted(
        work_stealing_post_lane::shared_queue);
  }

  bool try_post(std::coroutine_handle<> h) {
    return static_cast<bool>(try_post_result(h));
  }

  // Enqueue while accepting; trap on after-stop or capacity rejection.
  void post(std::coroutine_handle<> h) {
    if (!try_post_result(h)) trap();
  }

  [[nodiscard]] work_stealing_post_result try_post_result(
      std::coroutine_handle<> h, priority_t prio) {
    auto permit = external_submit_gate_.try_acquire();
    if (!permit) {
      note_post_rejection();
      return work_stealing_post_result::rejected(resource_errc::closed);
    }

    size_t prio_idx = 0;
    if constexpr (Traits::priority > 1) {
      auto p = static_cast<size_t>(prio);
      prio_idx = p < num_priorities ? p : num_priorities - 1;
    }
    auto* ws = current_worker();
    if (ws) {
      if (ws->deques[prio_idx].try_push(h)) {
        note_metric(&accepted_posts_);
        wake_one_worker();
        return work_stealing_post_result::accepted(
            work_stealing_post_lane::local_deque);
      }
#ifdef OGI_TEST_WORK_STEALING_EXECUTOR_HOOKS
      detail::work_stealing_executor_local_deque_spill_hook();
#endif
      if (!try_push_shared(h)) {
        note_post_rejection();
        return work_stealing_post_result::rejected(
            resource_errc::capacity_exhausted,
            work_stealing_post_lane::shared_queue,
            work_stealing_post_lane::local_deque);
      }
      note_metric(&accepted_posts_);
      wake_one_worker();
      return work_stealing_post_result::accepted(
          work_stealing_post_lane::shared_queue,
          work_stealing_post_lane::local_deque);
    }

    if (!try_push_shared(h)) {
      note_post_rejection();
      return work_stealing_post_result::rejected(
          resource_errc::capacity_exhausted,
          work_stealing_post_lane::shared_queue);
    }
    note_metric(&accepted_posts_);
    wake_one_worker();
    return work_stealing_post_result::accepted(
        work_stealing_post_lane::shared_queue);
  }

  bool try_post(std::coroutine_handle<> h, priority_t prio) {
    return static_cast<bool>(try_post_result(h, prio));
  }

  // Priority enqueue while accepting; trap on after-stop or capacity rejection.
  void post(std::coroutine_handle<> h, priority_t prio) {
    if (!try_post_result(h, prio)) trap();
  }

  // Invalid targets return false before gate acquisition and leave ownership of
  // h with the caller.  Valid targets acquire the external gate before touching
  // the target inbox or wake state.
  [[nodiscard]] work_stealing_post_result try_post_to_result(
      std::coroutine_handle<> h, size_t target) {
    if (target >= num_workers_) {
      note_post_rejection();
      return work_stealing_post_result::rejected(
          resource_errc::insufficient_slots);
    }
    auto permit = external_submit_gate_.try_acquire();
    if (!permit) {
      note_post_rejection();
      return work_stealing_post_result::rejected(resource_errc::closed);
    }

    if (workers_[target].inbox.push(h)) {
      note_metric(&accepted_posts_);
      note_metric(&targeted_posts_);
      wake_worker(target);
      return work_stealing_post_result::accepted(
          work_stealing_post_lane::target_inbox);
    }
    if (!try_push_shared(h)) {
      note_post_rejection();
      return work_stealing_post_result::rejected(
          resource_errc::capacity_exhausted,
          work_stealing_post_lane::shared_queue,
          work_stealing_post_lane::target_inbox);
    }
    note_metric(&accepted_posts_);
    note_metric(&targeted_posts_);
    wake_one_worker();
    return work_stealing_post_result::accepted(
        work_stealing_post_lane::shared_queue,
        work_stealing_post_lane::target_inbox);
  }

  bool try_post_to(std::coroutine_handle<> h, size_t target) {
    return static_cast<bool>(try_post_to_result(h, target));
  }

  // Compatibility wrapper: invalid targets still return false; after-stop or
  // capacity rejection traps like post(h).
  bool post_to(std::coroutine_handle<> h, size_t target) {
    if (target >= num_workers_) return false;
    if (!try_post_to_result(h, target)) trap();
    return true;
  }

  void push(std::coroutine_handle<> h) { post(h); }

  // See ogi::Executor concept: never calls h.resume() itself.
  // Caller receives h (for symmetric transfer) or noop_coroutine().
  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) {
    if (running_in_this_thread()) {
      note_metric(&inline_dispatches_);
      return h;
    }
    post(h);
    return std::noop_coroutine();
  }

  struct schedule_awaitable {
    executor_ref executor;

    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) { executor.post(h); }
    void await_resume() const noexcept {}
  };

  schedule_awaitable schedule() noexcept { return {executor_ref{*this}}; }

  // ── queries ───────────────────────────────────────────────────

  bool running_in_this_thread() const noexcept {
    return current_worker() != nullptr;
  }

  size_t num_workers() const noexcept { return num_workers_; }
  size_t shared_queue_capacity() const noexcept {
    return shared_queue_capacity_;
  }
  size_t configured_local_deque_capacity() const noexcept {
    return local_deque_capacity_;
  }
  size_t configured_local_deque_max_capacity() const noexcept {
    return local_deque_max_capacity_;
  }
  size_t spin_count() const noexcept { return spin_count_; }
  size_t thread_inbox_capacity() const noexcept {
    return thread_inbox_capacity_;
  }

  [[nodiscard]] work_stealing_executor_snapshot snapshot() const noexcept {
    work_stealing_executor_snapshot result{};
    result.shared_queue = shared_q_.snapshot();
    result.workers = num_workers_;
    result.priorities = num_priorities;
    result.worker_peak_bound =
        num_workers_ == 1 && num_priorities == 1
            ? resource_bound::exact
            : resource_bound::conservative_upper_bound;
    result.metrics_enabled = collect_metrics_;

    auto add_metric = [](size_t& total, size_t value) noexcept {
      total = value > resource_detail::max_size - total
                  ? resource_detail::max_size
                  : total + value;
    };
    for (size_t i = 0; i < num_workers_; ++i) {
      auto const& worker = workers_[i];
      for (size_t priority = 0; priority < num_priorities; ++priority)
        add_snapshot(result.local_deques,
                     worker.deques[priority].snapshot());
      add_snapshot(result.inboxes, worker.inbox.snapshot());
      add_snapshot(result.destroy_fast_lanes,
                   worker.destroy_q.fast_snapshot());
      add_snapshot(result.destroy_waiter_lanes,
                   worker.destroy_q.waiter_snapshot());
      add_metric(result.metrics.executed_tasks,
                 atomic_load(&worker.executed_tasks, memory_order::acquire));
      add_metric(
          result.metrics.successful_steals,
          atomic_load(&worker.successful_steals, memory_order::acquire));
      add_metric(
          result.metrics.park_announcements,
          atomic_load(&worker.park_announcements, memory_order::acquire));
      add_metric(result.metrics.futex_waits,
                 atomic_load(&worker.futex_waits, memory_order::acquire));
    }
    result.metrics.accepted_posts =
        atomic_load(&accepted_posts_, memory_order::acquire);
    result.metrics.targeted_posts =
        atomic_load(&targeted_posts_, memory_order::acquire);
    result.metrics.inline_dispatches =
        atomic_load(&inline_dispatches_, memory_order::acquire);
    result.metrics.wake_requests =
        atomic_load(&wake_requests_, memory_order::acquire);
    result.metrics.wake_syscalls =
        atomic_load(&wake_syscalls_, memory_order::acquire);
    result.metrics.wake_misses =
        atomic_load(&wake_misses_, memory_order::acquire);
    result.metrics.post_rejections =
        atomic_load(&post_rejections_, memory_order::acquire);
    return result;
  }
};

template <CoroTraits Traits, size_t PageShift>
void work_stealing_executor_core<Traits, PageShift>::enqueue_destroy(
    std::coroutine_handle<> h) noexcept {
  if (!h) return;
  auto permit = external_submit_gate_.try_acquire();
  if (!permit) trap();

  if (auto* ws = current_worker()) {
    // Worker-local producer path: use the fast lane's bounded/trapping enqueue
    // only.  A blocking wait on this lane can self-deadlock because this worker
    // is also the consumer that drains it.
    ws->destroy_q.enqueue_fast(h);
    return;
  }

  if (num_workers_ == 0) {
    // No worker queue/wake state exists to protect.  Release the submit permit
    // before destroying the frame so the permit never spans user destructors.
    permit->release();
    h.destroy();
    return;
  }

  auto idx = atomic_fetch_add(&destroy_waiter_cursor_, size_t{1},
                              memory_order::relaxed) %
             num_workers_;
  workers_[idx].destroy_q.enqueue_waiter(h);
  wake_worker(idx);
}

template <CoroTraits Traits, size_t PageShift>
void work_stealing_executor_core<Traits, PageShift>::
    enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
  if (!h) return;

  // Acquire an internal destroy permit with the first touch of the close/count
  // word.  If the close bit was not set in the old value, this enqueue entered
  // before close and remains accepted even if stop() closes immediately after.
  auto const destroy_state =
      atomic_fetch_add(&destroy_enqueue_active_, destroy_active_increment,
                       memory_order::acq_rel);
  if (destroy_state & destroy_closed_bit) {
    atomic_fetch_sub(&destroy_enqueue_active_, destroy_active_increment,
                     memory_order::release);
    trap();
  }

  auto const state = atomic_load(&stopped_, memory_order::acquire);
  if (auto* ws = current_worker()) {
    // Final suspend is no-block, and the worker-local fast lane may need this
    // same worker to drain it.  Keep using the bounded/trapping fast enqueue,
    // never a futex-backed wait.
    ws->destroy_q.enqueue_fast(h);
  } else if (num_workers_ == 0) {
    // No internal queue/wake state exists to protect.  Drop the internal
    // final-suspend permit before destroying the frame so stop() is not waiting
    // on user destructors.
    atomic_fetch_sub(&destroy_enqueue_active_, destroy_active_increment,
                     memory_order::release);
    h.destroy();
    return;
  } else {
    auto idx = atomic_fetch_add(&destroy_waiter_cursor_, size_t{1},
                                memory_order::relaxed) %
               num_workers_;
    // Foreign-worker final-suspend cleanup also stays bounded/trapping; it
    // must not switch to wait_enqueue_waiter() because final suspend is a
    // no-block publication path and stop waits on this active counter.
    workers_[idx].destroy_q.enqueue_waiter(h);
    if (state == state_accepting) wake_worker(idx);
  }

  atomic_fetch_sub(&destroy_enqueue_active_, destroy_active_increment,
                   memory_order::release);
}

template <CoroTraits Traits, size_t PageShift>
size_t work_stealing_executor_core<Traits, PageShift>::drain_destroy(
    size_t n) noexcept {
  // Public/handle drains serialize with stop's final all-worker drain.  The
  // worker loop uses drain_worker_destroy() directly for its private internal
  // maintenance path; calls through the public Executor API take the per-core
  // lock even when made from a worker thread.  Foreign callers must not hold
  // the drain lock while waiting for stop(), because the stop owner needs that
  // same lock for its final drain before it can publish stopped.
  if (auto* ws = current_worker()) {
    auto guard = destroy_drain_lock_.lock();
    destroy_drain_lock_.require_held(guard);
    return drain_worker_destroy(ws, n);
  }

  auto const stop_state = stop_latch_.state();
  if (stop_state == detail::stop_latch::state_accepting) return 0;
  if (stop_state == detail::stop_latch::state_stopping)
    stop_latch_.wait_stopped();

  auto guard = destroy_drain_lock_.lock();
  return drain_all_destroy_with_lock(n, guard);
}

template <CoroTraits Traits, size_t PageShift>
class work_stealing_executor_handle {
  using core_type = work_stealing_executor_core<Traits, PageShift>;

  core_type* core_;

  void retain() noexcept {
    if (core_) core_->retain();
  }

  void release() noexcept {
    if (core_) core_->release();
  }

  void require_core() const noexcept {
    if (!core_) trap();
  }

  friend struct executor_core_traits<
      work_stealing_executor_handle<Traits, PageShift>>;

 public:
  work_stealing_executor_handle() noexcept : core_{nullptr} {}
  work_stealing_executor_handle(nullptr_t) noexcept
      : work_stealing_executor_handle{} {}

  explicit work_stealing_executor_handle(core_type& core) noexcept
      : core_{&core} {
    core_->retain();
  }

  explicit work_stealing_executor_handle(
      work_stealing_executor<Traits, PageShift>& ex) noexcept;

  work_stealing_executor_handle(
      work_stealing_executor_handle const& other) noexcept
      : core_{other.core_} {
    retain();
  }

  work_stealing_executor_handle(work_stealing_executor_handle&& other) noexcept
      : core_{other.core_} {
    other.core_ = nullptr;
  }

  work_stealing_executor_handle& operator=(
      work_stealing_executor_handle const& other) noexcept {
    if (this != &other) {
      if (other.core_) other.core_->retain();
      release();
      core_ = other.core_;
    }
    return *this;
  }

  work_stealing_executor_handle& operator=(
      work_stealing_executor_handle&& other) noexcept {
    if (this != &other) {
      release();
      core_ = other.core_;
      other.core_ = nullptr;
    }
    return *this;
  }

  work_stealing_executor_handle& operator=(nullptr_t) noexcept {
    reset();
    return *this;
  }

  ~work_stealing_executor_handle() noexcept { release(); }

  void reset() noexcept {
    release();
    core_ = nullptr;
  }

  [[nodiscard]] work_stealing_post_result try_post_result(
      std::coroutine_handle<> h) const {
    require_core();
    return core_->try_post_result(h);
  }

  bool try_post(std::coroutine_handle<> h) const {
    require_core();
    return core_->try_post(h);
  }

  void post(std::coroutine_handle<> h) const {
    require_core();
    core_->post(h);
  }

  [[nodiscard]] work_stealing_post_result try_post_result(
      std::coroutine_handle<> h, priority_t prio) const {
    require_core();
    return core_->try_post_result(h, prio);
  }

  bool try_post(std::coroutine_handle<> h, priority_t prio) const {
    require_core();
    return core_->try_post(h, prio);
  }

  void post(std::coroutine_handle<> h, priority_t prio) const {
    require_core();
    core_->post(h, prio);
  }

  [[nodiscard]] work_stealing_post_result try_post_to_result(
      std::coroutine_handle<> h, size_t target) const {
    require_core();
    return core_->try_post_to_result(h, target);
  }

  bool try_post_to(std::coroutine_handle<> h, size_t target) const {
    require_core();
    return core_->try_post_to(h, target);
  }

  bool post_to(std::coroutine_handle<> h, size_t target) const {
    require_core();
    return core_->post_to(h, target);
  }

  void push(std::coroutine_handle<> h) const { post(h); }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) const {
    require_core();
    return core_->dispatch(h);
  }

  bool running_in_this_thread() const noexcept {
    require_core();
    return core_->running_in_this_thread();
  }

  void enqueue_destroy(std::coroutine_handle<> h) const noexcept {
    require_core();
    core_->enqueue_destroy(h);
  }

  void enqueue_destroy_from_final_suspend(
      std::coroutine_handle<> h) const noexcept {
    require_core();
    core_->enqueue_destroy_from_final_suspend(h);
  }

  size_t drain_destroy(size_t n) const noexcept {
    require_core();
    return core_->drain_destroy(n);
  }

  void stop() const noexcept {
    require_core();
    core_->stop();
  }

  size_t num_workers() const noexcept {
    require_core();
    return core_->num_workers();
  }
  size_t shared_queue_capacity() const noexcept {
    require_core();
    return core_->shared_queue_capacity();
  }
  size_t configured_local_deque_capacity() const noexcept {
    require_core();
    return core_->configured_local_deque_capacity();
  }
  size_t configured_local_deque_max_capacity() const noexcept {
    require_core();
    return core_->configured_local_deque_max_capacity();
  }
  size_t spin_count() const noexcept {
    require_core();
    return core_->spin_count();
  }
  size_t thread_inbox_capacity() const noexcept {
    require_core();
    return core_->thread_inbox_capacity();
  }
  [[nodiscard]] work_stealing_executor_snapshot snapshot() const noexcept {
    require_core();
    return core_->snapshot();
  }

  explicit operator bool() const noexcept { return core_ != nullptr; }
};

template <CoroTraits Traits, size_t PageShift>
class work_stealing_executor {
 public:
  using core_type = work_stealing_executor_core<Traits, PageShift>;
  using handle = work_stealing_executor_handle<Traits, PageShift>;

  static constexpr size_t default_shared_queue_capacity =
      core_type::default_shared_queue_capacity;
  static constexpr size_t legacy_shared_queue_capacity =
      core_type::legacy_shared_queue_capacity;
  static constexpr size_t default_local_deque_capacity =
      core_type::default_local_deque_capacity;
  static constexpr size_t default_local_deque_max_capacity =
      core_type::default_local_deque_max_capacity;
  static constexpr size_t default_spin_count = core_type::default_spin_count;
  static constexpr size_t default_thread_inbox_capacity =
      core_type::default_thread_inbox_capacity;
  // Compatibility spelling for the current default local deque capacity.
  static constexpr size_t local_deque_capacity =
      core_type::local_deque_capacity;

  static size_t minimum_shared_queue_capacity(
      size_t required_slots = detail::minimum_executor_queue_slots) noexcept {
    return core_type::minimum_shared_queue_capacity(required_slots);
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t workers,
               work_stealing_executor_options options = {}) noexcept {
    return core_type::requirements(workers, options);
  }

 private:
  core_type* core_;

  struct adopt_core_t {};

  explicit work_stealing_executor(adopt_core_t, core_type* core) noexcept
      : core_{core} {
    if (!core_) trap();
  }

  static core_type* make_owned_core(
      size_t workers, work_stealing_executor_options options) noexcept {
    auto required = core_type::requirements(workers, options);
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
    auto prepared = core_type::try_prepare(*region, workers, options);
    if (!prepared) {
      munmap<capi::ignore_policy>(mapped, mapped_bytes);
      trap();
    }
    auto core =
        core_type::try_construct(*prepared, mapped, mapped_bytes,
                                 &detail::reclaim_mapped_executor_backing);
    if (!core) trap();
    return *core;
  }

  friend struct executor_core_traits<work_stealing_executor<Traits, PageShift>>;
  friend class work_stealing_executor_handle<Traits, PageShift>;

 public:
  using storage_tag = typename core_type::storage_tag;

  explicit work_stealing_executor(size_t num_workers,
                                  work_stealing_executor_options options = {})
      : core_{make_owned_core(num_workers, options)} {}

  [[nodiscard]] static expected<work_stealing_executor, executor_prepare_error>
  try_prepare(borrowed_region<storage_tag> region, size_t num_workers,
              work_stealing_executor_options options = {}) noexcept {
    auto prepared = core_type::try_prepare(region, num_workers, options);
    if (!prepared) return unexpected{prepared.error()};
    auto core = core_type::try_construct(*prepared);
    if (!core) return unexpected{core.error()};
    return work_stealing_executor{adopt_core_t{}, *core};
  }

  ~work_stealing_executor() noexcept {
    if (!core_) return;
    core_->stop();
    core_->release_owner();
    core_ = nullptr;
  }

  work_stealing_executor(const work_stealing_executor&) = delete;
  work_stealing_executor& operator=(const work_stealing_executor&) = delete;

  work_stealing_executor(work_stealing_executor&& other) noexcept
      : core_{other.core_} {
    other.core_ = nullptr;
  }

  work_stealing_executor& operator=(work_stealing_executor&& other) noexcept {
    if (this != &other) {
      if (core_) {
        core_->stop();
        core_->release_owner();
      }
      core_ = other.core_;
      other.core_ = nullptr;
    }
    return *this;
  }

  // Common type-erased owning handle for ordinary posting.
  executor_handle share() noexcept { return executor_handle{*this}; }

  // Typed owning handle for WSE-specific priority and targeted posting.
  handle share_typed() noexcept { return handle{*this}; }
  handle share_work_stealing() noexcept { return handle{*this}; }

  // ── scheduling ───────────────────────────────────────────────

  [[nodiscard]] work_stealing_post_result try_post_result(
      std::coroutine_handle<> h) {
    return core_->try_post_result(h);
  }

  bool try_post(std::coroutine_handle<> h) { return core_->try_post(h); }
  void post(std::coroutine_handle<> h) { core_->post(h); }
  void push(std::coroutine_handle<> h) { post(h); }

  bool try_post(std::coroutine_handle<> h, priority_t prio) {
    return core_->try_post(h, prio);
  }
  [[nodiscard]] work_stealing_post_result try_post_result(
      std::coroutine_handle<> h, priority_t prio) {
    return core_->try_post_result(h, prio);
  }
  void post(std::coroutine_handle<> h, priority_t prio) {
    core_->post(h, prio);
  }

  bool try_post_to(std::coroutine_handle<> h, size_t target) {
    return core_->try_post_to(h, target);
  }
  [[nodiscard]] work_stealing_post_result try_post_to_result(
      std::coroutine_handle<> h, size_t target) {
    return core_->try_post_to_result(h, target);
  }
  bool post_to(std::coroutine_handle<> h, size_t target) {
    return core_->post_to(h, target);
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) {
    return core_->dispatch(h);
  }

  struct schedule_awaitable {
    executor_ref executor;

    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) { executor.post(h); }
    void await_resume() const noexcept {}
  };

  schedule_awaitable schedule() noexcept { return {executor_ref{*this}}; }

  // ── destroy queue and stop ────────────────────────────────────

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy(h);
  }

  void enqueue_destroy_from_final_suspend(std::coroutine_handle<> h) noexcept {
    core_->enqueue_destroy_from_final_suspend(h);
  }

  size_t drain_destroy(size_t n) noexcept { return core_->drain_destroy(n); }

  void stop() noexcept { core_->stop(); }

  // ── queries ──────────────────────────────────────────────────

  bool running_in_this_thread() const noexcept {
    return core_->running_in_this_thread();
  }

  size_t num_workers() const noexcept { return core_->num_workers(); }
  size_t shared_queue_capacity() const noexcept {
    return core_->shared_queue_capacity();
  }
  size_t configured_local_deque_capacity() const noexcept {
    return core_->configured_local_deque_capacity();
  }
  size_t configured_local_deque_max_capacity() const noexcept {
    return core_->configured_local_deque_max_capacity();
  }
  size_t spin_count() const noexcept { return core_->spin_count(); }
  size_t thread_inbox_capacity() const noexcept {
    return core_->thread_inbox_capacity();
  }
  [[nodiscard]] work_stealing_executor_snapshot snapshot() const noexcept {
    return core_->snapshot();
  }

  [[nodiscard]] executor_plan_descriptor plan_descriptor() const noexcept {
    return core_->plan_descriptor();
  }

  [[nodiscard]] bool uses_owned_backing() const noexcept {
    return core_->has_owned_backing();
  }
};

template <CoroTraits Traits = cpu_trait, size_t PageShift = 14>
using owned_work_stealing_executor = work_stealing_executor<Traits, PageShift>;

template <CoroTraits Traits, size_t PageShift>
work_stealing_executor_handle<Traits, PageShift>::work_stealing_executor_handle(
    work_stealing_executor<Traits, PageShift>& ex) noexcept
    : core_{ex.core_} {
  require_core();
  core_->retain();
}

template <CoroTraits Traits, size_t PageShift>
struct executor_core_traits<work_stealing_executor_core<Traits, PageShift>> {
  static constexpr bool enabled = true;
  using core_type = work_stealing_executor_core<Traits, PageShift>;
  static core_type* core(core_type& ex) noexcept { return &ex; }
  static executor_core_vtable const* vtable() noexcept {
    return core_type::vtable();
  }
};

template <CoroTraits Traits, size_t PageShift>
struct executor_core_traits<work_stealing_executor<Traits, PageShift>> {
  static constexpr bool enabled = true;
  using core_type = work_stealing_executor_core<Traits, PageShift>;
  static core_type* core(
      work_stealing_executor<Traits, PageShift>& ex) noexcept {
    return ex.core_;
  }
  static executor_core_vtable const* vtable() noexcept {
    return core_type::vtable();
  }
};

template <CoroTraits Traits, size_t PageShift>
struct executor_core_traits<work_stealing_executor_handle<Traits, PageShift>> {
  static constexpr bool enabled = true;
  using core_type = work_stealing_executor_core<Traits, PageShift>;
  static core_type* core(
      work_stealing_executor_handle<Traits, PageShift>& ex) noexcept {
    return ex.core_;
  }
  static executor_core_vtable const* vtable() noexcept {
    return core_type::vtable();
  }
};

static_assert(Executor<work_stealing_executor_core<>>);
static_assert(Executor<work_stealing_executor<>>);
static_assert(Executor<work_stealing_executor<compute_trait>>);
static_assert(Executor<work_stealing_executor<>::handle>);
static_assert(Executor<work_stealing_executor<compute_trait>::handle>);
static_assert(Executor<work_stealing_executor<>::handle const>);
static_assert(SharedExecutorCore<work_stealing_executor_core<>>);
static_assert(SharedExecutorCore<work_stealing_executor<>>);
static_assert(SharedExecutorCore<work_stealing_executor<>::handle>);
static_assert(
    SharedExecutorCore<work_stealing_executor<compute_trait>::handle>);
static_assert(SharedExecutorCore<work_stealing_executor<>::handle const>);

}  // namespace ogi
