#define OGI_TEST_PAGE_ALLOCATOR_HOOKS 1

#include <ogi/memory.hpp>

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

static long elapsed_ms_since(timespec start) noexcept {
  timespec now{};
  ::clock_gettime(CLOCK_MONOTONIC, &now);
  return (now.tv_sec - start.tv_sec) * 1000 +
         (now.tv_nsec - start.tv_nsec) / 1000000;
}

static bool wait_until_at_least(m::size_t* value, m::size_t target,
                                const char* label) noexcept {
  timespec start{};
  ::clock_gettime(CLOCK_MONOTONIC, &start);
#if defined(OGI_TSAN)
  constexpr long timeout_ms = 60000;
#else
  constexpr long timeout_ms = 10000;
#endif
  while (m::atomic_load(value, m::memory_order::acquire) < target) {
    if (elapsed_ms_since(start) > timeout_ms) {
      fprintf(stderr, "TIMEOUT: %s\n", label);
      return false;
    }
    ::sched_yield();
  }
  return true;
}

struct hook_scope {
  m::detail::page_allocator_test_hooks hooks;

  explicit hook_scope(m::detail::page_allocator_test_hooks configured) noexcept
      : hooks{configured} {
    m::atomic_store(&m::detail::page_allocator_active_test_hooks, &hooks,
                    m::memory_order::release);
  }

  ~hook_scope() noexcept {
    m::atomic_store(&m::detail::page_allocator_active_test_hooks,
                    static_cast<m::detail::page_allocator_test_hooks*>(nullptr),
                    m::memory_order::release);
  }

  hook_scope(const hook_scope&) = delete;
  hook_scope& operator=(const hook_scope&) = delete;
};

// ── Advice-before-publication ownership transfer ───────────────────

using advice_pa = m::page_allocator<18, 12>;

struct advice_hook_state {
  m::size_t before_entered = 0;
  m::size_t release_before = 0;
  m::size_t after_entered = 0;
  m::size_t release_after = 0;
};

static void pause_before_advice(void* p, m::size_t, m::size_t) noexcept {
  auto* state = static_cast<advice_hook_state*>(p);
  m::atomic_fetch_add(&state->before_entered, m::size_t{1},
                      m::memory_order::release);
  while (m::atomic_load(&state->release_before, m::memory_order::acquire) == 0)
    ::sched_yield();
}

static void pause_after_advice(void* p, m::size_t, m::size_t) noexcept {
  auto* state = static_cast<advice_hook_state*>(p);
  m::atomic_fetch_add(&state->after_entered, m::size_t{1},
                      m::memory_order::release);
  while (m::atomic_load(&state->release_after, m::memory_order::acquire) == 0)
    ::sched_yield();
}

struct advice_thread_args {
  advice_pa* allocator;
  advice_pa::page_t page;
};

struct advice_snapshot_args {
  advice_pa* allocator{};
  m::size_t done{};
  bool valid{};
};

static void* snapshot_advice(void* p) noexcept {
  auto* args = static_cast<advice_snapshot_args*>(p);
  auto snapshot = args->allocator->advice_snapshot();
  args->valid = snapshot.quarantine_runs <= snapshot.quarantine_capacity &&
                snapshot.high_water_runs <= snapshot.quarantine_capacity;
  m::atomic_store(&args->done, m::size_t{1}, m::memory_order::release);
  return nullptr;
}

static void* deallocate_one_page(void* p) noexcept {
  auto* args = static_cast<advice_thread_args*>(p);
  args->allocator->deallocate(args->page, advice_pa::page_t{1});
  return nullptr;
}

static int run_advice_finishes_before_publication(bool deferred) {
  constexpr m::size_t region_size = m::size_t{1} << 18;
  m::mapped_region<18> region{region_size};
  alignas(
      advice_pa::metadata_alignment) char metadata[advice_pa::metadata_size];
  m::page_advice_run quarantine[1]{};
  m::page_advice_options options{};
  if (deferred) {
    options = {m::page_advice_policy::deferred, quarantine, 1, 1};
  }
  advice_pa allocator{metadata, region.as_span().data, options};

  auto whole = allocator.allocate(advice_pa::page_t{64});
  CHECK(whole == 0, "advice_setup_whole_region");
  auto target = whole;
  region.as_span().data[0] = m::byte{0x33};

  advice_hook_state state{};
  m::detail::page_allocator_test_hooks configured{};
  configured.context = &state;
  configured.before_deallocate_advice = pause_before_advice;
  configured.after_deallocate_advice = pause_after_advice;

  {
    hook_scope hooks{configured};
    advice_thread_args args{&allocator, target};
    pthread_t thread{};
    CHECK(::pthread_create(&thread, nullptr, deallocate_one_page, &args) == 0,
          "advice_deallocator_create");
    CHECK(wait_until_at_least(&state.before_entered, 1,
                              "deallocator before advice"),
          "advice_before_hook_entered");

    // The old owner has poisoned the bytes but has not advised them yet.  L0
    // must still reject a new owner.
    CHECK(allocator.allocate(advice_pa::page_t{1}) == advice_pa::nil_page,
          "page_not_published_before_advice");

    m::atomic_store(&state.release_before, m::size_t{1},
                    m::memory_order::release);
    CHECK(wait_until_at_least(&state.after_entered, 1,
                              "deallocator after advice"),
          "advice_after_hook_entered");

    advice_snapshot_args snapshot_args{&allocator};
    pthread_t snapshot_thread{};
    bool snapshot_started{};
    bool snapshot_completed_while_locked{true};
    if (deferred) {
      snapshot_started = ::pthread_create(&snapshot_thread, nullptr,
                                          snapshot_advice, &snapshot_args) == 0;
      if (snapshot_started)
        snapshot_completed_while_locked = wait_until_at_least(
            &snapshot_args.done, 1, "lock-free advice snapshot");
    }

    // MADV_FREE has returned, but the release publication has deliberately
    // not happened yet.
    CHECK(allocator.allocate(advice_pa::page_t{1}) == advice_pa::nil_page,
          "page_not_published_until_advice_complete");

    m::atomic_store(&state.release_after, m::size_t{1},
                    m::memory_order::release);
    CHECK(::pthread_join(thread, nullptr) == 0, "advice_deallocator_join");
    if (snapshot_started)
      CHECK(::pthread_join(snapshot_thread, nullptr) == 0,
            "advice_snapshot_join");
    CHECK(!deferred || (snapshot_started && snapshot_completed_while_locked &&
                        snapshot_args.valid),
          "advice snapshot is bounded independently of quarantine lock");
  }

  auto reused = allocator.allocate(advice_pa::page_t{1});
  CHECK(reused == target, "page_reused_after_release_publication");
  region.as_span().data[static_cast<m::size_t>(reused) << 12] = m::byte{0x5a};

  allocator.deallocate(reused, advice_pa::page_t{1});
  allocator.deallocate(advice_pa::page_t{1}, advice_pa::page_t{63});
  (void)allocator.flush_deferred_advice();
  OGI_UNPOISON(region.as_span().data, region_size);
  return EXIT_SUCCESS;
}

static int test_advice_finishes_before_publication() {
  CHECK(run_advice_finishes_before_publication(false) == EXIT_SUCCESS,
        "immediate_advice_ownership_order");
  CHECK(run_advice_finishes_before_publication(true) == EXIT_SUCCESS,
        "deferred_advice_ownership_order");
  printf("PASS: immediate/deferred advice completes before publication\n");
  return EXIT_SUCCESS;
}

static int test_deferred_advice_policies() {
  constexpr m::size_t region_size = m::size_t{1} << 18;
  constexpr auto immediate_required =
      m::page_advice_requirements(m::page_advice_policy::immediate);
  constexpr auto deferred_required =
      m::page_advice_requirements(m::page_advice_policy::deferred, 8, 64);
  constexpr auto missing_records =
      m::page_advice_requirements(m::page_advice_policy::deferred, 0, 64);
  constexpr auto mismatched_policy =
      m::page_advice_requirements(m::page_advice_policy::skip, 1, 0);
  constexpr auto overflow = m::page_advice_requirements(
      m::page_advice_policy::deferred,
      m::resource_detail::max_size / sizeof(m::page_advice_run) + 1, 1);
  static_assert(immediate_required && immediate_required->backing_bytes == 0 &&
                immediate_required->slot_count == 0);
  static_assert(
      deferred_required &&
      deferred_required->backing_bytes == sizeof(m::page_advice_run) * 8 &&
      deferred_required->metadata_bytes == deferred_required->backing_bytes &&
      deferred_required->object_count == 8 &&
      deferred_required->slot_count == 8 &&
      deferred_required->alignment == alignof(m::page_advice_run) &&
      deferred_required->bound == m::resource_bound::exact);
  static_assert(!missing_records && missing_records.error() ==
                                        m::resource_errc::insufficient_slots);
  static_assert(!mismatched_policy &&
                mismatched_policy.error() == m::resource_errc::policy_mismatch);
  static_assert(!overflow &&
                overflow.error() == m::resource_errc::arithmetic_overflow);
  {
    constexpr auto maximum = m::resource_detail::max_size;
    m::size_t value = maximum - 1;
    advice_pa::saturating_advice_add_for_test(&value, 2);
    CHECK(value == maximum, "advice_counter_reaches_saturation");
    advice_pa::saturating_advice_add_for_test(&value);
    CHECK(value == maximum, "advice_counter_remains_saturated");
  }
  {
    m::mapped_region<18> region{region_size};
    alignas(
        advice_pa::metadata_alignment) char metadata[advice_pa::metadata_size];
    m::page_advice_run quarantine[8]{};
    advice_pa allocator{metadata,
                        region.as_span().data,
                        {m::page_advice_policy::deferred, quarantine, 8, 64}};
    CHECK(allocator.allocate(advice_pa::page_t{64}) == 0,
          "deferred_coalesce_claim_whole");
    for (m::size_t i = 0; i < 63; ++i)
      allocator.deallocate(static_cast<advice_pa::page_t>(i),
                           advice_pa::page_t{1});
    auto pending = allocator.advice_snapshot();
    CHECK(pending.quarantine_runs == 1 && pending.quarantine_pages == 63 &&
              pending.high_water_runs == 1 && pending.high_water_pages == 63 &&
              pending.flushes == 0 && pending.advice_calls == 0,
          "deferred_coalesce_pending_snapshot");
    CHECK(allocator.allocate(advice_pa::page_t{1}) == advice_pa::nil_page,
          "deferred_coalesce_quarantine_unavailable");
    allocator.deallocate(advice_pa::page_t{63}, advice_pa::page_t{1});
    auto flushed = allocator.advice_snapshot();
    CHECK(flushed.quarantine_runs == 0 && flushed.quarantine_pages == 0 &&
              flushed.high_water_runs == 1 && flushed.high_water_pages == 64 &&
              flushed.flushes == 1 && flushed.pressure_flushes == 0 &&
              flushed.advice_calls == 1 && flushed.advised_pages == 64,
          "deferred_coalesce_flush_snapshot");
    auto whole = allocator.allocate(advice_pa::page_t{64});
    CHECK(whole == 0, "deferred_coalesce_whole_reusable");
    allocator.deallocate(whole, advice_pa::page_t{64});
    OGI_UNPOISON(region.as_span().data, region_size);
  }

  {
    m::mapped_region<18> region{region_size};
    alignas(
        advice_pa::metadata_alignment) char metadata[advice_pa::metadata_size];
    m::page_advice_run quarantine[8]{};
    advice_pa allocator{metadata,
                        region.as_span().data,
                        {m::page_advice_policy::deferred, quarantine, 8, 64}};
    CHECK(allocator.allocate(advice_pa::page_t{64}) == 0,
          "deferred_pressure_claim_whole");
    for (m::size_t i = 0; i < 8; ++i)
      allocator.deallocate(static_cast<advice_pa::page_t>(i * 2),
                           advice_pa::page_t{1});
    auto full = allocator.advice_snapshot();
    CHECK(full.quarantine_runs == 8 && full.quarantine_pages == 8 &&
              full.high_water_runs == 8 && full.flushes == 0,
          "deferred_pressure_full_snapshot");
    allocator.deallocate(advice_pa::page_t{16}, advice_pa::page_t{1});
    auto pressure = allocator.advice_snapshot();
    CHECK(pressure.quarantine_runs == 1 && pressure.quarantine_pages == 1 &&
              pressure.high_water_runs == 8 && pressure.pressure_flushes == 1 &&
              pressure.flushes == 1 && pressure.advice_calls == 8 &&
              pressure.advised_pages == 8,
          "deferred_pressure_flush_snapshot");

    advice_pa::page_t reclaimed[8]{};
    for (m::size_t i = 0; i < 8; ++i) {
      reclaimed[i] = allocator.allocate(advice_pa::page_t{1});
      CHECK(reclaimed[i] != advice_pa::nil_page && reclaimed[i] != 16,
            "deferred_pressure_only_flushed_pages_reusable");
    }
    CHECK(allocator.allocate(advice_pa::page_t{1}) == advice_pa::nil_page,
          "deferred_pressure_ninth_still_quarantined");
    CHECK(allocator.flush_deferred_advice() == 1,
          "deferred_pressure_explicit_flush_count");
    auto ninth = allocator.allocate(advice_pa::page_t{1});
    CHECK(ninth == 16, "deferred_pressure_ninth_reused_after_flush");
    for (auto page : reclaimed)
      allocator.deallocate(page, advice_pa::page_t{1});
    allocator.deallocate(ninth, advice_pa::page_t{1});
    (void)allocator.flush_deferred_advice();
    OGI_UNPOISON(region.as_span().data, region_size);
  }

  {
    m::mapped_region<18> region{region_size};
    alignas(
        advice_pa::metadata_alignment) char metadata[advice_pa::metadata_size];
    advice_pa allocator{metadata,
                        region.as_span().data,
                        {m::page_advice_policy::skip, nullptr, 0, 0}};
    CHECK(allocator.allocate(advice_pa::page_t{64}) == 0,
          "skip_advice_claim_whole");
    allocator.deallocate(advice_pa::page_t{7}, advice_pa::page_t{1});
    auto skipped = allocator.advice_snapshot();
    CHECK(skipped.skipped_pages == 1 && skipped.advice_calls == 0 &&
              skipped.flushes == 0 && skipped.quarantine_pages == 0,
          "skip_advice_snapshot");
    CHECK(allocator.allocate(advice_pa::page_t{1}) == 7,
          "skip_advice_immediate_reuse");
    allocator.deallocate(advice_pa::page_t{0}, advice_pa::page_t{64});
    OGI_UNPOISON(region.as_span().data, region_size);
  }

  printf("PASS: deferred advice coalescing, pressure, and skip policy\n");
  return EXIT_SUCCESS;
}

// ── Forced stale hint writer and authoritative L0 fallback ─────────

using hint_pa = m::page_allocator<16, 6>;

struct hint_hook_state {
  m::size_t pause_taken = 0;
  m::size_t entered = 0;
  m::size_t release = 0;
  m::size_t word_index = ~m::size_t{0};
  m::uint64_t observed_word = 0;
};

static void pause_first_hint_writer(void* p, m::size_t word_index,
                                    m::uint64_t observed) noexcept {
  auto* state = static_cast<hint_hook_state*>(p);
  m::size_t expected = 0;
  if (!m::atomic_compare_exchange_strong(&state->pause_taken, &expected,
                                         m::size_t{1}, m::memory_order::acq_rel,
                                         m::memory_order::acquire))
    return;

  state->word_index = word_index;
  state->observed_word = observed;
  m::atomic_store(&state->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    ::sched_yield();
}

struct allocate_one_args {
  hint_pa* allocator;
  hint_pa::page_t result = hint_pa::nil_page;
};

static void* allocate_one_page(void* p) noexcept {
  auto* args = static_cast<allocate_one_args*>(p);
  auto result = args->allocator->allocate(hint_pa::page_t{1});
  m::atomic_store(&args->result, result, m::memory_order::release);
  return nullptr;
}

static int run_stale_hint_fallback(bool scatter) {
  alignas(hint_pa::metadata_alignment) char metadata[hint_pa::metadata_size];
  hint_pa allocator{metadata};

  auto bulk = allocator.allocate(hint_pa::page_t{1023});
  CHECK(bulk == 0, "stale_hint_setup_bulk");

  hint_hook_state state{};
  m::detail::page_allocator_test_hooks configured{};
  configured.context = &state;
  configured.after_hint_l0_load = pause_first_hint_writer;

  hint_pa::page_t recovered = hint_pa::nil_page;
  {
    hook_scope hooks{configured};
    allocate_one_args args{&allocator};
    pthread_t thread{};
    CHECK(::pthread_create(&thread, nullptr, allocate_one_page, &args) == 0,
          "stale_hint_allocator_create");
    CHECK(wait_until_at_least(&state.entered, 1, "old hint writer"),
          "stale_hint_old_writer_entered");
    CHECK(state.word_index == 15, "stale_hint_old_writer_word");
    CHECK(state.observed_word == ~m::uint64_t{0},
          "stale_hint_old_writer_saw_full_word");

    // The newer free computes a positive hint for the same word.  Releasing
    // the older updater afterward deterministically overwrites it with zero.
    allocator.deallocate(hint_pa::page_t{1022}, hint_pa::page_t{1});
    m::atomic_store(&state.release, m::size_t{1}, m::memory_order::release);
    CHECK(::pthread_join(thread, nullptr) == 0, "stale_hint_allocator_join");
    CHECK(m::atomic_load(&args.result, m::memory_order::acquire) == 1023,
          "stale_hint_final_page_claimed");

    if (scatter) {
      hint_pa::page_run run{};
      m::size_t count = 1;
      auto entries = allocator.allocate(count, &run, 1);
      CHECK(entries == 1 && count == 1, "scatter_l0_fallback_found_capacity");
      CHECK(run.start == 1022 && run.count == 1,
            "scatter_l0_fallback_exact_page");
      recovered = run.start;
    } else {
      recovered = allocator.allocate(hint_pa::page_t{1});
      CHECK(recovered == 1022, "single_l0_fallback_found_capacity");
    }
  }

  allocator.deallocate(hint_pa::page_t{0}, hint_pa::page_t{1022});
  allocator.deallocate(recovered, hint_pa::page_t{1});
  allocator.deallocate(hint_pa::page_t{1023}, hint_pa::page_t{1});
  return EXIT_SUCCESS;
}

static int test_stale_hint_fallbacks() {
  CHECK(run_stale_hint_fallback(false) == EXIT_SUCCESS,
        "single_stale_hint_fallback");
  CHECK(run_stale_hint_fallback(true) == EXIT_SUCCESS,
        "scatter_stale_hint_fallback");
  printf("PASS: stale hint writer cannot hide L0 capacity\n");
  return EXIT_SUCCESS;
}

// ── Distributed multi-word start, wrap, and candidate reconsideration ─

struct zone_hook_state {
  m::size_t selected{};
  m::size_t announced{~m::size_t{0}};
  m::size_t search_count{};
};

static m::size_t select_forced_zone(void* p, m::size_t,
                                    m::size_t words) noexcept {
  auto* state = static_cast<zone_hook_state*>(p);
  return state->selected % words;
}

static void record_forced_zone(void* p, m::size_t start, m::size_t) noexcept {
  auto* state = static_cast<zone_hook_state*>(p);
  state->announced = start;
  ++state->search_count;
}

static m::size_t select_word_zero(void*, m::size_t, m::size_t) noexcept {
  return 0;
}

static int test_multiword_zone_wrap_and_reconsideration() {
  {
    alignas(hint_pa::metadata_alignment) char metadata[hint_pa::metadata_size];
    hint_pa allocator{metadata};
    CHECK(allocator.allocate(hint_pa::page_t{1024}) == 0,
          "zone_wrap_setup_whole_region");
    allocator.deallocate(hint_pa::page_t{511}, hint_pa::page_t{65});

    zone_hook_state state{.selected = 8};
    m::detail::page_allocator_test_hooks configured{};
    configured.context = &state;
    configured.select_multi_start_word = select_forced_zone;
    configured.before_multi_search = record_forced_zone;
    hook_scope hooks{configured};
    auto run = allocator.allocate(hint_pa::page_t{65});
    CHECK(state.search_count == 1 && state.announced == 8,
          "zone_wrap_selected_start_observed");
    CHECK(run == 511, "zone_wrap_finds_run_crossing_start_boundary");
  }

  {
    alignas(hint_pa::metadata_alignment) char metadata[hint_pa::metadata_size];
    hint_pa allocator{metadata};
    CHECK(allocator.allocate(hint_pa::page_t{1024}) == 0,
          "candidate_reconsider_setup_whole_region");
    allocator.deallocate(hint_pa::page_t{54}, hint_pa::page_t{20});
    allocator.deallocate(hint_pa::page_t{75}, hint_pa::page_t{65});

    zone_hook_state state{.selected = 0};
    m::detail::page_allocator_test_hooks configured{};
    configured.context = &state;
    configured.select_multi_start_word = select_forced_zone;
    hook_scope hooks{configured};
    CHECK(allocator.allocate(hint_pa::page_t{65}) == 75,
          "candidate_reconsiders_tail_after_short_head_run");
  }

  {
    alignas(hint_pa::metadata_alignment) char metadata[hint_pa::metadata_size];
    hint_pa allocator{metadata};
    CHECK(allocator.allocate(hint_pa::page_t{1024}) == 0,
          "noncircular_setup_whole_region");
    allocator.deallocate(hint_pa::page_t{984}, hint_pa::page_t{40});
    allocator.deallocate(hint_pa::page_t{0}, hint_pa::page_t{40});

    zone_hook_state state{.selected = 15};
    m::detail::page_allocator_test_hooks configured{};
    configured.context = &state;
    configured.select_multi_start_word = select_forced_zone;
    hook_scope hooks{configured};
    CHECK(allocator.allocate(hint_pa::page_t{65}) == hint_pa::nil_page,
          "zone_wrap_never_treats_bitmap_as_circular");
  }

  printf("PASS: multi-word zones wrap once and reconsider candidates\n");
  return EXIT_SUCCESS;
}

// ── Forced multi-word rollback ─────────────────────────────────────

struct rollback_hook_state {
  m::size_t pause_taken = 0;
  m::size_t entered = 0;
  m::size_t release = 0;
  m::size_t rollback_count = 0;
};

static void pause_first_last_word_claim(void* p, m::size_t,
                                        m::size_t) noexcept {
  auto* state = static_cast<rollback_hook_state*>(p);
  m::size_t expected = 0;
  if (!m::atomic_compare_exchange_strong(&state->pause_taken, &expected,
                                         m::size_t{1}, m::memory_order::acq_rel,
                                         m::memory_order::acquire))
    return;
  m::atomic_store(&state->entered, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(&state->release, m::memory_order::acquire) == 0)
    ::sched_yield();
}

static void count_multi_rollback(void* p, m::size_t, m::size_t) noexcept {
  auto* state = static_cast<rollback_hook_state*>(p);
  m::atomic_fetch_add(&state->rollback_count, m::size_t{1},
                      m::memory_order::release);
}

struct allocate_many_args {
  hint_pa* allocator;
  hint_pa::page_t count;
  hint_pa::page_t result = hint_pa::nil_page;
};

static void* allocate_many_pages(void* p) noexcept {
  auto* args = static_cast<allocate_many_args*>(p);
  auto result = args->allocator->allocate(args->count);
  m::atomic_store(&args->result, result, m::memory_order::release);
  return nullptr;
}

static int test_forced_multiword_rollback() {
  alignas(hint_pa::metadata_alignment) char metadata[hint_pa::metadata_size];
  hint_pa allocator{metadata};
  CHECK(allocator.allocate(hint_pa::page_t{1024}) == 0,
        "rollback_setup_whole_region");
  allocator.deallocate(hint_pa::page_t{0}, hint_pa::page_t{65});

  rollback_hook_state state{};
  m::detail::page_allocator_test_hooks configured{};
  configured.context = &state;
  configured.select_multi_start_word = select_word_zero;
  configured.before_multi_last_claim = pause_first_last_word_claim;
  configured.after_multi_rollback = count_multi_rollback;

  hint_pa::page_t contender = hint_pa::nil_page;
  hint_pa::page_t prefix = hint_pa::nil_page;
  {
    hook_scope hooks{configured};
    allocate_many_args args{&allocator, hint_pa::page_t{65}};
    pthread_t thread{};
    CHECK(::pthread_create(&thread, nullptr, allocate_many_pages, &args) == 0,
          "rollback_allocator_create");
    CHECK(wait_until_at_least(&state.entered, 1, "before last-word claim"),
          "rollback_last_word_hook_entered");

    contender = allocator.allocate(hint_pa::page_t{1});
    CHECK(contender == 64, "rollback_contender_claimed_last_word");
    m::atomic_store(&state.release, m::size_t{1}, m::memory_order::release);
    CHECK(::pthread_join(thread, nullptr) == 0, "rollback_allocator_join");
    CHECK(m::atomic_load(&args.result, m::memory_order::acquire) ==
              hint_pa::nil_page,
          "rollback_original_request_failed_cleanly");
    CHECK(m::atomic_load(&state.rollback_count, m::memory_order::acquire) > 0,
          "rollback_path_observed");

    prefix = allocator.allocate(hint_pa::page_t{64});
    CHECK(prefix == 0, "rollback_restored_exact_first_word");
  }

  allocator.deallocate(prefix, hint_pa::page_t{64});
  allocator.deallocate(contender, hint_pa::page_t{1});
  allocator.deallocate(hint_pa::page_t{65}, hint_pa::page_t{959});
  printf("PASS: forced multi-word rollback restores exact L0 state\n");
  return EXIT_SUCCESS;
}

// ── Caller-selected exact claims and right growth ──────────────────

static int test_exact_and_right_growth_controls() {
  alignas(hint_pa::metadata_alignment) char metadata[hint_pa::metadata_size];
  hint_pa allocator{metadata};

  CHECK(!allocator.try_allocate_exact(hint_pa::page_t{0},
                                      hint_pa::page_t{0}),
        "exact_rejects_zero_count");
  CHECK(!allocator.try_allocate_exact(hint_pa::nil_page,
                                      hint_pa::page_t{1}),
        "exact_rejects_nil_start");
  CHECK(!allocator.try_allocate_exact(hint_pa::page_t{1023},
                                      hint_pa::page_t{2}),
        "exact_rejects_end_overflow");

  CHECK(allocator.try_allocate_exact(hint_pa::page_t{7},
                                     hint_pa::page_t{13}),
        "exact_single_word_success");
  CHECK(!allocator.try_allocate_exact(hint_pa::page_t{7},
                                      hint_pa::page_t{13}),
        "exact_single_word_occupied_failure");
  CHECK(!allocator.try_allocate_exact(hint_pa::page_t{0},
                                      hint_pa::page_t{8}),
        "exact_single_word_partial_overlap_failure");
  CHECK(allocator.try_allocate_exact(hint_pa::page_t{0},
                                     hint_pa::page_t{7}),
        "exact_failure_did_not_claim_prefix");
  allocator.deallocate(hint_pa::page_t{0}, hint_pa::page_t{7});
  allocator.deallocate(hint_pa::page_t{7}, hint_pa::page_t{13});

  CHECK(allocator.try_allocate_exact(hint_pa::page_t{60},
                                     hint_pa::page_t{10}),
        "exact_cross_word_success");
  CHECK(!allocator.try_allocate_exact(hint_pa::page_t{50},
                                      hint_pa::page_t{16}),
        "exact_cross_word_overlap_failure");
  CHECK(allocator.try_allocate_exact(hint_pa::page_t{50},
                                     hint_pa::page_t{10}),
        "exact_cross_word_failure_transactional_prefix");
  allocator.deallocate(hint_pa::page_t{50}, hint_pa::page_t{10});
  allocator.deallocate(hint_pa::page_t{60}, hint_pa::page_t{10});

  CHECK(allocator.try_allocate_exact(hint_pa::page_t{100},
                                     hint_pa::page_t{10}),
        "growth_setup_owner");
  CHECK(allocator.try_allocate_exact(hint_pa::page_t{115},
                                     hint_pa::page_t{1}),
        "growth_setup_blocker");
  CHECK(!allocator.try_expand_right(hint_pa::page_t{100},
                                    hint_pa::page_t{10},
                                    hint_pa::page_t{6}),
        "growth_occupied_suffix_failure");
  CHECK(allocator.try_allocate_exact(hint_pa::page_t{110},
                                     hint_pa::page_t{5}),
        "growth_failure_left_suffix_free");
  allocator.deallocate(hint_pa::page_t{110}, hint_pa::page_t{5});
  allocator.deallocate(hint_pa::page_t{115}, hint_pa::page_t{1});
  CHECK(allocator.try_expand_right(hint_pa::page_t{100},
                                   hint_pa::page_t{10},
                                   hint_pa::page_t{10}),
        "growth_success");
  CHECK(!allocator.try_allocate_exact(hint_pa::page_t{100},
                                      hint_pa::page_t{20}),
        "growth_preserved_prefix_and_claimed_suffix");
  CHECK(!allocator.try_expand_right(hint_pa::page_t{100},
                                    hint_pa::page_t{0},
                                    hint_pa::page_t{1}),
        "growth_rejects_zero_owned");
  CHECK(!allocator.try_expand_right(hint_pa::page_t{100},
                                    hint_pa::page_t{20},
                                    hint_pa::page_t{0}),
        "growth_rejects_zero_additional");
  CHECK(!allocator.try_expand_right(hint_pa::page_t{1020},
                                    hint_pa::page_t{4},
                                    hint_pa::page_t{1}),
        "growth_rejects_end_overflow");
  allocator.deallocate(hint_pa::page_t{100}, hint_pa::page_t{20});

  auto whole = allocator.allocate(hint_pa::page_t{1024});
  CHECK(whole == 0, "exact_controls_preserve_legacy_full_allocation");
  allocator.deallocate(whole, hint_pa::page_t{1024});
  printf("PASS: exact and right-growth bitmap controls\n");
  return EXIT_SUCCESS;
}

struct exact_growth_args {
  hint_pa* allocator;
  hint_pa::page_t start;
  hint_pa::page_t owned;
  hint_pa::page_t additional;
  bool result{};
};

static void* expand_exact_pages(void* p) noexcept {
  auto* args = static_cast<exact_growth_args*>(p);
  auto result = args->allocator->try_expand_right(
      args->start, args->owned, args->additional);
  m::atomic_store(&args->result, result, m::memory_order::release);
  return nullptr;
}

static int test_exact_growth_forced_rollback() {
  alignas(hint_pa::metadata_alignment) char metadata[hint_pa::metadata_size];
  hint_pa allocator{metadata};
  CHECK(allocator.try_allocate_exact(hint_pa::page_t{0},
                                     hint_pa::page_t{32}),
        "exact_growth_rollback_owner_setup");

  rollback_hook_state state{};
  m::detail::page_allocator_test_hooks configured{};
  configured.context = &state;
  configured.before_multi_last_claim = pause_first_last_word_claim;
  configured.after_multi_rollback = count_multi_rollback;

  hint_pa::page_t contender = hint_pa::nil_page;
  {
    hook_scope hooks{configured};
    // The attempted suffix is [32, 97): first-word bits are published before
    // the hook pauses immediately ahead of the last-word CAS.
    exact_growth_args args{&allocator, hint_pa::page_t{0},
                           hint_pa::page_t{32}, hint_pa::page_t{65}};
    pthread_t thread{};
    CHECK(::pthread_create(&thread, nullptr, expand_exact_pages, &args) == 0,
          "exact_growth_rollback_thread_create");
    CHECK(wait_until_at_least(&state.entered, 1,
                              "exact growth before last-word claim"),
          "exact_growth_rollback_hook_entered");
    contender = hint_pa::page_t{64};
    CHECK(allocator.try_allocate_exact(contender, hint_pa::page_t{1}),
          "exact_growth_rollback_contender_claimed_last_word");
    m::atomic_store(&state.release, m::size_t{1}, m::memory_order::release);
    CHECK(::pthread_join(thread, nullptr) == 0,
          "exact_growth_rollback_thread_join");
    CHECK(!m::atomic_load(&args.result, m::memory_order::acquire),
          "exact_growth_rollback_attempt_failed");
    CHECK(m::atomic_load(&state.rollback_count, m::memory_order::acquire) == 1,
          "exact_growth_rollback_observed_once");
  }

  CHECK(!allocator.try_allocate_exact(hint_pa::page_t{0},
                                      hint_pa::page_t{32}),
        "exact_growth_rollback_kept_owned_prefix");
  CHECK(allocator.try_allocate_exact(hint_pa::page_t{32},
                                     hint_pa::page_t{32}),
        "exact_growth_rollback_restored_new_prefix_word");
  allocator.deallocate(hint_pa::page_t{32}, hint_pa::page_t{32});
  allocator.deallocate(contender, hint_pa::page_t{1});

  CHECK(allocator.try_expand_right(hint_pa::page_t{0}, hint_pa::page_t{32},
                                   hint_pa::page_t{65}),
        "exact_growth_retry_succeeds_after_interference");
  CHECK(!allocator.try_allocate_exact(hint_pa::page_t{0},
                                      hint_pa::page_t{97}),
        "exact_growth_retry_owns_combined_interval");
  allocator.deallocate(hint_pa::page_t{0}, hint_pa::page_t{97});
  auto whole = allocator.allocate(hint_pa::page_t{1024});
  CHECK(whole == 0, "exact_growth_rollback_full_recovery");
  allocator.deallocate(whole, hint_pa::page_t{1024});
  printf("PASS: exact right-growth rollback preserves the owned prefix\n");
  return EXIT_SUCCESS;
}

// ── N-thread 65..200 page stress with exact live accounting ────────

struct stress_state {
  hint_pa* allocator;
  pthread_barrier_t barrier;
  pthread_mutex_t occupancy_lock;
  unsigned char occupied[1024];
  m::size_t failed = 0;
  m::size_t successes = 0;
  m::size_t rollback_count = 0;
};

struct stress_args {
  stress_state* state;
  m::uint32_t seed;
};

static m::uint32_t next_random(m::uint32_t& state) noexcept {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

static void count_stress_rollback(void* p, m::size_t, m::size_t) noexcept {
  auto* state = static_cast<stress_state*>(p);
  m::atomic_fetch_add(&state->rollback_count, m::size_t{1},
                      m::memory_order::relaxed);
}

static void* page_stress_worker(void* p) noexcept {
  auto* args = static_cast<stress_args*>(p);
  auto& state = *args->state;
  auto random = args->seed;
#if defined(OGI_ASAN) || defined(OGI_TSAN)
  constexpr m::size_t iterations = 1000;
#else
  constexpr m::size_t iterations = 5000;
#endif

  (void)::pthread_barrier_wait(&state.barrier);
  for (m::size_t iteration = 0; iteration < iterations; ++iteration) {
    auto count = static_cast<hint_pa::page_t>(65 + next_random(random) % 136);
    auto page = state.allocator->allocate(count);
    if (page == hint_pa::nil_page) {
      ::sched_yield();
      continue;
    }

    ::pthread_mutex_lock(&state.occupancy_lock);
    auto end = static_cast<m::size_t>(page) + count;
    if (end > 1024) {
      m::atomic_store(&state.failed, m::size_t{1}, m::memory_order::release);
    } else {
      for (auto i = static_cast<m::size_t>(page); i < end; ++i) {
        if (state.occupied[i] != 0)
          m::atomic_store(&state.failed, m::size_t{1},
                          m::memory_order::release);
        state.occupied[i] = 1;
      }
    }
    ::pthread_mutex_unlock(&state.occupancy_lock);

    if ((next_random(random) & 3u) == 0) ::sched_yield();

    ::pthread_mutex_lock(&state.occupancy_lock);
    for (auto i = static_cast<m::size_t>(page); i < end && i < 1024; ++i) {
      if (state.occupied[i] != 1)
        m::atomic_store(&state.failed, m::size_t{1}, m::memory_order::release);
      state.occupied[i] = 0;
    }
    state.allocator->deallocate(page, count);
    ::pthread_mutex_unlock(&state.occupancy_lock);
    m::atomic_fetch_add(&state.successes, m::size_t{1},
                        m::memory_order::relaxed);
  }
  return nullptr;
}

static int test_multiword_stress() {
  alignas(hint_pa::metadata_alignment) char metadata[hint_pa::metadata_size];
  hint_pa allocator{metadata};
  stress_state state{.allocator = &allocator,
                     .barrier = {},
                     .occupancy_lock = {},
                     .occupied = {}};
  constexpr m::size_t thread_count = 8;
  pthread_t threads[thread_count]{};
  stress_args args[thread_count]{};

  CHECK(::pthread_mutex_init(&state.occupancy_lock, nullptr) == 0,
        "stress_mutex_init");
  CHECK(::pthread_barrier_init(&state.barrier, nullptr, thread_count + 1) == 0,
        "stress_barrier_init");

  m::detail::page_allocator_test_hooks configured{};
  configured.context = &state;
  configured.after_multi_rollback = count_stress_rollback;
  {
    hook_scope hooks{configured};
    for (m::size_t i = 0; i < thread_count; ++i) {
      args[i] = {&state, static_cast<m::uint32_t>(0x9e3779b9u * (i + 1))};
      CHECK(::pthread_create(&threads[i], nullptr, page_stress_worker,
                             &args[i]) == 0,
            "stress_thread_create");
    }
    (void)::pthread_barrier_wait(&state.barrier);
    for (auto& thread : threads)
      CHECK(::pthread_join(thread, nullptr) == 0, "stress_thread_join");
  }

  CHECK(m::atomic_load(&state.failed, m::memory_order::acquire) == 0,
        "stress_no_overlap_or_accounting_failure");
  CHECK(m::atomic_load(&state.successes, m::memory_order::acquire) > 0,
        "stress_completed_allocations");
  for (auto occupied : state.occupied)
    CHECK(occupied == 0, "stress_live_accounting_empty");

  auto whole = allocator.allocate(hint_pa::page_t{1024});
  CHECK(whole == 0, "stress_exact_bitmap_fully_reusable");
  allocator.deallocate(whole, hint_pa::page_t{1024});
  CHECK(::pthread_barrier_destroy(&state.barrier) == 0,
        "stress_barrier_destroy");
  CHECK(::pthread_mutex_destroy(&state.occupancy_lock) == 0,
        "stress_mutex_destroy");

  printf("PASS: 8-thread 65..200 page stress (%zu successes, %zu rollbacks)\n",
         static_cast<size_t>(
             m::atomic_load(&state.successes, m::memory_order::relaxed)),
         static_cast<size_t>(
             m::atomic_load(&state.rollback_count, m::memory_order::relaxed)));
  return EXIT_SUCCESS;
}

int main() {
  if (test_advice_finishes_before_publication() != EXIT_SUCCESS)
    return EXIT_FAILURE;
  if (test_deferred_advice_policies() != EXIT_SUCCESS) return EXIT_FAILURE;
  if (test_stale_hint_fallbacks() != EXIT_SUCCESS) return EXIT_FAILURE;
  if (test_multiword_zone_wrap_and_reconsideration() != EXIT_SUCCESS)
    return EXIT_FAILURE;
  if (test_forced_multiword_rollback() != EXIT_SUCCESS) return EXIT_FAILURE;
  if (test_exact_and_right_growth_controls() != EXIT_SUCCESS)
    return EXIT_FAILURE;
  if (test_exact_growth_forced_rollback() != EXIT_SUCCESS)
    return EXIT_FAILURE;
  if (test_multiword_stress() != EXIT_SUCCESS) return EXIT_FAILURE;
  return EXIT_SUCCESS;
}
