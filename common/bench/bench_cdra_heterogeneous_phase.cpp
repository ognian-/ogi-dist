#ifndef OGI_CDRA_HETEROGENEOUS_PHASE
#define OGI_CDRA_HETEROGENEOUS_PHASE 0
#endif

#if OGI_CDRA_HETEROGENEOUS_PHASE
#include <ogi/experimental/cdra_heterogeneous_phase.hpp>
#endif

// Reuse the established 4 GiB arena, CDRA topology controls, clock, and
// recovery helpers.  Its entry point is renamed and is never called.
#define main ogi_cdra_topology_embedded_main
#include "bench_cdra_topology.cpp"
#undef main

namespace {

using phase_bump = m::bump_allocator<32>;

static uint64_t heterogeneous_ticks{};
static m::size_t heterogeneous_ns{};

static uint64_t heterogeneous_now_ticks() noexcept {
  uint32_t low{};
  uint32_t high{};
  __asm__ __volatile__("lfence\n\trdtsc\n\tlfence"
                       : "=a"(low), "=d"(high)
                       :
                       : "memory");
  return (static_cast<uint64_t>(high) << 32) | low;
}

static bool heterogeneous_calibrate_clock() noexcept {
  constexpr m::size_t window_ns = 20 * 1000 * 1000;
  auto start_ns = now_ns();
  auto start_ticks = heterogeneous_now_ticks();
  m::size_t end_ns{};
  do {
    end_ns = now_ns();
  } while (end_ns - start_ns < window_ns);
  auto end_ticks = heterogeneous_now_ticks();
  heterogeneous_ticks = end_ticks - start_ticks;
  heterogeneous_ns = end_ns - start_ns;
  return heterogeneous_ticks != 0 && heterogeneous_ns != 0;
}

static m::size_t heterogeneous_ticks_to_ns(uint64_t ticks) noexcept {
  auto value = static_cast<long double>(ticks) *
               static_cast<long double>(heterogeneous_ns) /
               static_cast<long double>(heterogeneous_ticks);
  return value < 1 ? 1 : static_cast<m::size_t>(value);
}

static m::size_t lifecycle_constructors{};
static m::size_t lifecycle_copy_moves{};
static m::size_t lifecycle_destructors{};
static m::size_t control_constructors{};
static m::size_t control_copy_moves{};
static m::size_t control_destructors{};

static void reset_lifetimes() noexcept {
  lifecycle_constructors = 0;
  lifecycle_copy_moves = 0;
  lifecycle_destructors = 0;
  control_constructors = 0;
  control_copy_moves = 0;
  control_destructors = 0;
}

template <m::size_t Bytes, m::size_t Alignment>
struct alignas(Alignment) phase_value {
  uint64_t value{};
  m::byte padding[Bytes - sizeof(uint64_t)]{};

  explicit phase_value(uint64_t input) noexcept : value{input} {
    ++lifecycle_constructors;
  }
  phase_value(const phase_value& other) noexcept : value{other.value} {
    ++lifecycle_copy_moves;
  }
  phase_value(phase_value&& other) noexcept : value{other.value} {
    ++lifecycle_copy_moves;
  }
  phase_value& operator=(const phase_value&) = delete;
  phase_value& operator=(phase_value&&) = delete;
  ~phase_value() noexcept { ++lifecycle_destructors; }
};

using value8 = phase_value<8, 8>;
using value32 = phase_value<32, 8>;
using value64 = phase_value<64, 8>;
using value128 = phase_value<128, 8>;
using padded128 = phase_value<128, 128>;

template <m::size_t Bytes, m::size_t Alignment>
struct alignas(Alignment) control_value {
  uint64_t value{};
  m::byte padding[Bytes - sizeof(uint64_t)]{};

  explicit control_value(uint64_t input) noexcept : value{input} {
    ++control_constructors;
  }
  control_value(const control_value& other) noexcept : value{other.value} {
    ++control_copy_moves;
  }
  control_value(control_value&& other) noexcept : value{other.value} {
    ++control_copy_moves;
  }
  control_value& operator=(const control_value&) = delete;
  control_value& operator=(control_value&&) = delete;
  ~control_value() noexcept { ++control_destructors; }
};

using control_value8 = control_value<8, 8>;
using control_value32 = control_value<32, 8>;
using control_value64 = control_value<64, 8>;
using control_value128 = control_value<128, 8>;
using control_padded128 = control_value<128, 128>;

static_assert(sizeof(value8) == 8);
static_assert(sizeof(value32) == 32);
static_assert(sizeof(value64) == 64);
static_assert(sizeof(value128) == 128);
static_assert(sizeof(padded128) == 128);

struct heterogeneous_metrics {
  m::size_t operations{};
  m::size_t elapsed_ns{};
  m::size_t group_count{};
  m::size_t object_count{};
  m::size_t object_bytes{};
  m::size_t payload_bytes{};
  m::size_t alignment_padding_bytes{};
  m::size_t required_alignment{};
  m::size_t reserved_leaves{};
  m::size_t inner_cycles{};
  m::size_t allocation_calls{};
  m::size_t release_calls{};
  m::size_t recycle_calls{};
  m::size_t peak_reserved_bytes{};
  m::size_t peak_live_bytes{};
  m::size_t reserved_per_live_milli{};
  m::size_t acquire_searches{};
  m::size_t visited_nodes{};
  m::size_t exact_claim_attempts{};
  m::size_t ownership_validation_nodes{};
  m::size_t release_parent_nodes{};
  m::size_t split_operations{};
  m::size_t coalesce_operations{};
  m::size_t allocator_bytes{sizeof(cdra)};
  m::size_t region_bytes{sizeof(x::cdra_region)};
  m::size_t typed_state_bytes{};
  m::size_t view_bytes{};
  m::size_t bump_bytes{};
  m::size_t constructors{};
  m::size_t copy_moves{};
  m::size_t destructors{};
  m::size_t stable_address_failures{};
  m::size_t live_value_failures{};
  m::size_t global_mutation_failures{};
  m::size_t full_recovery{};
  uint64_t checksum{};
  m::size_t timer_boundaries{};
};

static m::size_t heterogeneous_delta(m::size_t after,
                                     m::size_t before) noexcept {
  return after >= before ? after - before : 0;
}

static void record_work(heterogeneous_metrics& out,
                        const x::cdra_snapshot& before,
                        const x::cdra_snapshot& after) noexcept {
  out.acquire_searches =
      heterogeneous_delta(after.acquire_searches, before.acquire_searches);
  out.visited_nodes =
      heterogeneous_delta(after.visited_nodes, before.visited_nodes);
  out.exact_claim_attempts = heterogeneous_delta(after.exact_claim_attempts,
                                                  before.exact_claim_attempts);
  out.ownership_validation_nodes = heterogeneous_delta(
      after.ownership_validation_nodes, before.ownership_validation_nodes);
  out.release_parent_nodes = heterogeneous_delta(after.release_parent_nodes,
                                                  before.release_parent_nodes);
  out.split_operations = heterogeneous_delta(after.split_operations,
                                               before.split_operations);
  out.coalesce_operations = heterogeneous_delta(after.coalesce_operations,
                                                  before.coalesce_operations);
}

static bool snapshots_equal(const x::cdra_snapshot& lhs,
                            const x::cdra_snapshot& rhs) noexcept {
  return lhs.arena_bytes == rhs.arena_bytes &&
         lhs.leaf_bytes == rhs.leaf_bytes &&
         lhs.metadata_bytes == rhs.metadata_bytes &&
         lhs.free_bytes == rhs.free_bytes &&
         lhs.unavailable_bytes == rhs.unavailable_bytes &&
         lhs.free_nodes == rhs.free_nodes && lhs.full_nodes == rhs.full_nodes &&
         lhs.split_nodes == rhs.split_nodes &&
         lhs.largest_free_order == rhs.largest_free_order &&
         lhs.has_free_region == rhs.has_free_region &&
         lhs.acquire_searches == rhs.acquire_searches &&
         lhs.visited_nodes == rhs.visited_nodes &&
         lhs.split_operations == rhs.split_operations &&
         lhs.coalesce_operations == rhs.coalesce_operations &&
         lhs.exact_claim_attempts == rhs.exact_claim_attempts &&
         lhs.exact_claim_successes == rhs.exact_claim_successes &&
         lhs.expansion_attempts == rhs.expansion_attempts &&
         lhs.expansion_successes == rhs.expansion_successes &&
         lhs.composite_attempts == rhs.composite_attempts &&
         lhs.composite_successes == rhs.composite_successes &&
         lhs.composite_visited_nodes == rhs.composite_visited_nodes &&
         lhs.composite_segments == rhs.composite_segments &&
         lhs.composite_rollbacks == rhs.composite_rollbacks &&
         lhs.composite_plan_attempts == rhs.composite_plan_attempts &&
         lhs.composite_envelope_visited_nodes ==
             rhs.composite_envelope_visited_nodes &&
         lhs.composite_fallback_visited_nodes ==
             rhs.composite_fallback_visited_nodes &&
         lhs.claim_preflight_nodes == rhs.claim_preflight_nodes &&
         lhs.claim_commit_nodes == rhs.claim_commit_nodes &&
         lhs.release_parent_nodes == rhs.release_parent_nodes &&
         lhs.ownership_validation_nodes == rhs.ownership_validation_nodes &&
         lhs.full_validation_state_reads == rhs.full_validation_state_reads &&
         lhs.frontier_bytes == rhs.frontier_bytes &&
         lhs.frontier_queries == rhs.frontier_queries &&
         lhs.frontier_order_reads == rhs.frontier_order_reads &&
         lhs.frontier_skipped_orders == rhs.frontier_skipped_orders &&
         lhs.frontier_capacity_rejections ==
             rhs.frontier_capacity_rejections &&
         lhs.frontier_consistent == rhs.frontier_consistent;
}

static uint64_t hash_bytes(const void* storage, m::size_t bytes) noexcept {
  auto* data = static_cast<const unsigned char*>(storage);
  uint64_t hash = 1469598103934665603ULL;
  for (m::size_t index = 0; index < bytes; ++index) {
    hash ^= data[index];
    hash *= 1099511628211ULL;
  }
  return hash;
}

template <bool WithFrontier>
static x::cdra_region acquire_marker(
    cdra_environment<WithFrontier>& environment) noexcept {
  auto marker =
      environment.allocator.try_claim_exact({0, cdra::leaf_count - 1});
  if (!marker) return {};
  marker->data[0] = static_cast<m::byte>(0x5a);
  return *marker;
}

template <bool WithFrontier>
static bool finish_lifecycle(cdra_environment<WithFrontier>& environment,
                             x::cdra_region marker,
                             heterogeneous_metrics& out) noexcept {
  if (!marker || marker.data[0] != static_cast<m::byte>(0x5a)) return false;
  if (!environment.allocator.release(marker)) return false;
  metrics common{};
  if (!finish_cdra(environment, common)) return false;
  out.full_recovery = common.full_recovery;
  return out.full_recovery != 0;
}

#if OGI_CDRA_HETEROGENEOUS_PHASE

template <class Sequence, bool High>
struct padded_phase_for;

template <m::size_t... Indices>
struct padded_phase_for<m::index_sequence<Indices...>, false> {
  template <m::size_t Index>
  using alternating_group = x::cdra_phase_group<
      m::conditional_t<(Index & 1) == 0, value8, padded128>, 1>;
  using type =
      x::cdra_compiled_phase<cdra, alternating_group<Indices>...>;
};

template <m::size_t... Indices>
struct padded_phase_for<m::index_sequence<Indices...>, true> {
  static constexpr m::size_t scale = leaf_bytes / 4096;
  template <m::size_t Index>
  using alternating_group = x::cdra_phase_group<
      m::conditional_t<(Index & 1) == 0, value8, padded128>, 1>;
  using type = x::cdra_compiled_phase<
      cdra, alternating_group<Indices>...,
      x::cdra_phase_group<value64, 18 * scale>>;
};

static constexpr m::size_t recipe_scale = leaf_bytes / 4096;
using dense_half_phase = x::cdra_compiled_phase<
    cdra, x::cdra_phase_group<value32, 8 * recipe_scale>,
    x::cdra_phase_group<value64, 8 * recipe_scale>,
    x::cdra_phase_group<value128, 10 * recipe_scale>>;
using dense_high_phase = x::cdra_compiled_phase<
    cdra, x::cdra_phase_group<value32, 16 * recipe_scale>,
    x::cdra_phase_group<value64, 16 * recipe_scale>,
    x::cdra_phase_group<value128, 13 * recipe_scale>>;
using padded_half_phase = typename padded_phase_for<
    m::make_index_sequence<16 * recipe_scale>, false>::type;
using padded_high_phase = typename padded_phase_for<
    m::make_index_sequence<16 * recipe_scale>, true>::type;

template <class Phase, m::size_t Group = 0>
static bool typed_construct(Phase& phase, m::size_t salt,
                            void*& first_address,
                            heterogeneous_metrics& out) noexcept {
  if constexpr (Group == Phase::group_count) {
    return true;
  } else {
    using value_type = typename Phase::template group_value_type<Group>;
    for (m::size_t index = 0; index < Phase::template group_capacity<Group>();
         ++index) {
      auto value = phase.template try_emplace<Group>(
          static_cast<uint64_t>(salt + index + Group * 131));
      if (!value) return false;
      compiler_memory_barrier();
      if (first_address == nullptr) first_address = *value;
      auto expected = static_cast<uint64_t>(salt + index + Group * 131);
      if ((*value)->value != expected) ++out.live_value_failures;
      out.checksum += (*value)->value;
      static_assert(sizeof(value_type) != 0);
    }
    return typed_construct<Phase, Group + 1>(phase, salt, first_address, out);
  }
}

template <class Phase, m::size_t Group = 0>
static bool bump_construct(phase_bump& bump, m::byte* base, m::size_t salt,
                           void*& first_address,
                           heterogeneous_metrics& out) noexcept {
  if constexpr (Group == Phase::group_count) {
    return true;
  } else {
    using value_type = typename Phase::template group_value_type<Group>;
    constexpr auto count = Phase::template group_capacity<Group>();
    auto* values = bump.template alloc_array<value_type>(count);
    if (count != 0 && values == nullptr) return false;
    if (count != 0 && reinterpret_cast<m::byte*>(values) !=
                          base + Phase::template group_offset<Group>())
      return false;
    for (m::size_t index = 0; index < count; ++index) {
      auto expected = static_cast<uint64_t>(salt + index + Group * 131);
      ::new (static_cast<void*>(values + index)) value_type(expected);
      compiler_memory_barrier();
      if (first_address == nullptr) first_address = values + index;
      if (values[index].value != expected) ++out.live_value_failures;
      out.checksum += values[index].value;
    }
    return bump_construct<Phase, Group + 1>(bump, base, salt, first_address,
                                             out);
  }
}

template <class Phase, m::size_t Group = Phase::group_count>
static void bump_destroy(m::byte* base) noexcept {
  if constexpr (Group != 0) {
    constexpr m::size_t index = Group - 1;
    using value_type = typename Phase::template group_value_type<index>;
    auto* values = reinterpret_cast<value_type*>(
        base + Phase::template group_offset<index>());
    auto count = Phase::template group_capacity<index>();
    while (count != 0) values[--count].~value_type();
    bump_destroy<Phase, index>(base);
  }
}

template <class Phase, bool WithFrontier>
static bool verify_recycle_is_local(heterogeneous_metrics& out) noexcept {
  cdra_environment<WithFrontier> environment{};
  Phase phase{};
  if (!phase.try_enter(environment.allocator)) return false;
  void* first = nullptr;
  if (!typed_construct(phase, 17, first, out)) return false;
  auto metadata_before = hash_bytes(environment.metadata.data(),
                                    cdra::metadata_size);
  auto frontier_before =
      WithFrontier
          ? hash_bytes(environment.frontier.data(), cdra::frontier_size)
          : uint64_t{};
  auto snapshot_before = environment.allocator.snapshot();
  if (!phase.try_recycle()) return false;
  auto snapshot_after = environment.allocator.snapshot();
  auto metadata_after = hash_bytes(environment.metadata.data(),
                                   cdra::metadata_size);
  auto frontier_after =
      WithFrontier
          ? hash_bytes(environment.frontier.data(), cdra::frontier_size)
          : uint64_t{};
  if (metadata_before != metadata_after || frontier_before != frontier_after ||
      !snapshots_equal(snapshot_before, snapshot_after))
    ++out.global_mutation_failures;
  if (!phase.try_exit()) return false;
  return environment.allocator.debug_validate_state();
}

template <class Phase>
static void set_layout(heterogeneous_metrics& out, bool typed) noexcept {
  constexpr auto described = Phase::describe();
  static_assert(described.has_value());
  out.group_count = described->group_count;
  out.object_count = described->object_count;
  out.object_bytes = described->object_bytes;
  out.payload_bytes = described->payload_bytes;
  out.alignment_padding_bytes = described->alignment_padding_bytes;
  out.required_alignment = described->alignment;
  out.reserved_leaves = described->leaf_count;
  out.peak_reserved_bytes = described->reserved_bytes;
  out.peak_live_bytes = described->object_bytes;
  out.reserved_per_live_milli =
      described->object_bytes == 0
          ? 0
          : described->reserved_bytes * 1000 / described->object_bytes;
  out.typed_state_bytes = typed ? sizeof(Phase) : 0;
  out.view_bytes =
      typed ? sizeof(typename Phase::template group_view<0>) : 0;
  out.bump_bytes = typed ? 0 : sizeof(phase_bump);
}

template <class Phase, bool WithFrontier, bool Retained>
static bool typed_lifecycle(heterogeneous_metrics& out, m::size_t reuse,
                            m::size_t generations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto marker = acquire_marker(environment);
  if (!marker || !verify_recycle_is_local<Phase, WithFrontier>(out))
    return false;
  auto before = environment.allocator.snapshot();
  auto phases = generations / reuse;
  if (phases == 0) phases = 1;
  void* stable = nullptr;
  auto constructors = lifecycle_constructors;
  auto copies = lifecycle_copy_moves;
  auto destructors = lifecycle_destructors;

  compiler_memory_barrier();
  auto start = heterogeneous_now_ticks();
  for (m::size_t outer = 0; outer < phases; ++outer) {
    if constexpr (Retained) {
      Phase phase{};
      if (!phase.try_enter(environment.allocator)) return false;
      for (m::size_t generation = 0; generation < reuse; ++generation) {
        void* first = nullptr;
        if (!typed_construct(phase, outer * reuse + generation, first, out))
          return false;
        if (stable == nullptr) stable = first;
        else if (stable != first) ++out.stable_address_failures;
        if (!phase.try_recycle()) return false;
      }
      if (!phase.try_exit()) return false;
    } else {
      for (m::size_t generation = 0; generation < reuse; ++generation) {
        Phase phase{};
        if (!phase.try_enter(environment.allocator)) return false;
        void* first = nullptr;
        if (!typed_construct(phase, outer * reuse + generation, first, out))
          return false;
        if (stable == nullptr) stable = first;
        else if (stable != first) ++out.stable_address_failures;
        if (!phase.try_exit()) return false;
      }
    }
  }
  auto elapsed = heterogeneous_now_ticks() - start;
  compiler_memory_barrier();

  out.operations = phases;
  out.elapsed_ns = elapsed;
  out.inner_cycles = phases * reuse;
  out.allocation_calls = Retained ? phases : out.inner_cycles;
  out.release_calls = Retained ? phases : out.inner_cycles;
  out.recycle_calls = Retained ? out.inner_cycles : 0;
  out.constructors = lifecycle_constructors - constructors;
  out.copy_moves = lifecycle_copy_moves - copies;
  out.destructors = lifecycle_destructors - destructors;
  out.timer_boundaries = 2;
  set_layout<Phase>(out, true);
  auto after = environment.allocator.snapshot();
  record_work(out, before, after);
  return finish_lifecycle(environment, marker, out);
}

template <class Phase, bool WithFrontier, bool Retained>
static bool bump_lifecycle(heterogeneous_metrics& out, m::size_t reuse,
                           m::size_t generations) noexcept {
  cdra_environment<WithFrontier> environment{};
  auto marker = acquire_marker(environment);
  if (!marker) return false;
  constexpr auto layout = Phase::describe();
  static_assert(layout.has_value() && layout->leaf_count == 1);
  auto before = environment.allocator.snapshot();
  auto phases = generations / reuse;
  if (phases == 0) phases = 1;
  void* stable = nullptr;
  auto constructors = lifecycle_constructors;
  auto copies = lifecycle_copy_moves;
  auto destructors = lifecycle_destructors;
  constexpr x::cdra_request request{0, 0, 0,
                                    x::cdra_placement::pack_for_coalescing,
                                    x::cdra_no_growth_order};

  compiler_memory_barrier();
  auto start = heterogeneous_now_ticks();
  for (m::size_t outer = 0; outer < phases; ++outer) {
    if constexpr (Retained) {
      auto region = environment.allocator.try_acquire(request);
      if (!region) return false;
      phase_bump bump{m::writable_memory<32>{
          region->data, static_cast<phase_bump::size_type>(region->size)}};
      for (m::size_t generation = 0; generation < reuse; ++generation) {
        void* first = nullptr;
        if (!bump_construct<Phase>(bump, region->data,
                                   outer * reuse + generation, first, out))
          return false;
        if (stable == nullptr) stable = first;
        else if (stable != first) ++out.stable_address_failures;
        bump_destroy<Phase>(region->data);
        bump.reset();
      }
      if (!environment.allocator.release(*region)) return false;
    } else {
      for (m::size_t generation = 0; generation < reuse; ++generation) {
        auto region = environment.allocator.try_acquire(request);
        if (!region) return false;
        phase_bump bump{m::writable_memory<32>{
            region->data, static_cast<phase_bump::size_type>(region->size)}};
        void* first = nullptr;
        if (!bump_construct<Phase>(bump, region->data,
                                   outer * reuse + generation, first, out))
          return false;
        if (stable == nullptr) stable = first;
        else if (stable != first) ++out.stable_address_failures;
        bump_destroy<Phase>(region->data);
        if (!environment.allocator.release(*region)) return false;
      }
    }
  }
  auto elapsed = heterogeneous_now_ticks() - start;
  compiler_memory_barrier();

  out.operations = phases;
  out.elapsed_ns = elapsed;
  out.inner_cycles = phases * reuse;
  out.allocation_calls = Retained ? phases : out.inner_cycles;
  out.release_calls = Retained ? phases : out.inner_cycles;
  out.recycle_calls = Retained ? out.inner_cycles : 0;
  out.constructors = lifecycle_constructors - constructors;
  out.copy_moves = lifecycle_copy_moves - copies;
  out.destructors = lifecycle_destructors - destructors;
  out.timer_boundaries = 2;
  set_layout<Phase>(out, false);
  auto after = environment.allocator.snapshot();
  record_work(out, before, after);
  return finish_lifecycle(environment, marker, out);
}

template <class Phase>
static bool dispatch_topology(const char* variant, m::size_t reuse,
                              m::size_t generations,
                              heterogeneous_metrics& out) noexcept {
  if (strings_equal(variant, "typed_phase_packed"))
    return typed_lifecycle<Phase, false, true>(out, reuse, generations);
  if (strings_equal(variant, "typed_phase_frontier"))
    return typed_lifecycle<Phase, true, true>(out, reuse, generations);
  if (strings_equal(variant, "typed_reenter_packed"))
    return typed_lifecycle<Phase, false, false>(out, reuse, generations);
  if (strings_equal(variant, "typed_reenter_frontier"))
    return typed_lifecycle<Phase, true, false>(out, reuse, generations);
  if (strings_equal(variant, "bump_phase_packed"))
    return bump_lifecycle<Phase, false, true>(out, reuse, generations);
  if (strings_equal(variant, "bump_phase_frontier"))
    return bump_lifecycle<Phase, true, true>(out, reuse, generations);
  if (strings_equal(variant, "bump_reenter_packed"))
    return bump_lifecycle<Phase, false, false>(out, reuse, generations);
  if (strings_equal(variant, "bump_reenter_frontier"))
    return bump_lifecycle<Phase, true, false>(out, reuse, generations);
  return false;
}

static bool heterogeneous_dispatch(const char* recipe, const char* occupancy,
                                   const char* variant, m::size_t reuse,
                                   m::size_t generations,
                                   heterogeneous_metrics& out) noexcept {
  if (strings_equal(recipe, "dense") && strings_equal(occupancy, "half"))
    return dispatch_topology<dense_half_phase>(variant, reuse, generations,
                                                out);
  if (strings_equal(recipe, "dense") && strings_equal(occupancy, "high"))
    return dispatch_topology<dense_high_phase>(variant, reuse, generations,
                                                out);
  if (strings_equal(recipe, "padded") && strings_equal(occupancy, "half"))
    return dispatch_topology<padded_half_phase>(variant, reuse, generations,
                                                 out);
  if (strings_equal(recipe, "padded") && strings_equal(occupancy, "high"))
    return dispatch_topology<padded_high_phase>(variant, reuse, generations,
                                                 out);
  return false;
}

#endif

template <class Value>
static void destroy_manual_values(Value* values, m::size_t count) noexcept {
  while (count != 0) values[--count].~Value();
}

struct manual_addresses {
  control_value32* dense32{};
  control_value64* dense64{};
  control_value128* dense128{};
  control_value8* small[32]{};
  control_padded128* wide[32]{};
  control_value64* tail{};
};

static bool construct_manual_recipe(const char* recipe, const char* occupancy,
                                    phase_bump& bump, m::size_t salt,
                                    manual_addresses& addresses, void*& first,
                                    heterogeneous_metrics& out) noexcept {
  auto scale = leaf_bytes / 4096;
  if (strings_equal(recipe, "dense")) {
    auto count32 = (strings_equal(occupancy, "half") ? 8 : 16) * scale;
    auto count64 = (strings_equal(occupancy, "half") ? 8 : 16) * scale;
    auto count128 = (strings_equal(occupancy, "half") ? 10 : 13) * scale;
    addresses.dense32 = bump.template alloc_array<control_value32>(count32);
    addresses.dense64 = bump.template alloc_array<control_value64>(count64);
    addresses.dense128 =
        bump.template alloc_array<control_value128>(count128);
    if (!addresses.dense32 || !addresses.dense64 || !addresses.dense128)
      return false;
    for (m::size_t i = 0; i < count32; ++i) {
      auto expected = static_cast<uint64_t>(salt + i);
      ::new (static_cast<void*>(addresses.dense32 + i))
          control_value32(expected);
      compiler_memory_barrier();
      if (first == nullptr) first = addresses.dense32 + i;
      if (addresses.dense32[i].value != expected) ++out.live_value_failures;
      out.checksum += addresses.dense32[i].value;
    }
    for (m::size_t i = 0; i < count64; ++i) {
      auto expected = static_cast<uint64_t>(salt + i + 131);
      ::new (static_cast<void*>(addresses.dense64 + i))
          control_value64(expected);
      compiler_memory_barrier();
      if (addresses.dense64[i].value != expected) ++out.live_value_failures;
      out.checksum += addresses.dense64[i].value;
    }
    for (m::size_t i = 0; i < count128; ++i) {
      auto expected = static_cast<uint64_t>(salt + i + 262);
      ::new (static_cast<void*>(addresses.dense128 + i))
          control_value128(expected);
      compiler_memory_barrier();
      if (addresses.dense128[i].value != expected)
        ++out.live_value_failures;
      out.checksum += addresses.dense128[i].value;
    }
    return true;
  }
  if (!strings_equal(recipe, "padded")) return false;
  auto pairs = 8 * scale;
  for (m::size_t pair = 0; pair < pairs; ++pair) {
    addresses.small[pair] = bump.template alloc_array<control_value8>(1);
    addresses.wide[pair] =
        bump.template alloc_array<control_padded128>(1);
    if (!addresses.small[pair] || !addresses.wide[pair]) return false;
    auto small_value = static_cast<uint64_t>(salt + pair * 262);
    auto wide_value = static_cast<uint64_t>(salt + pair * 262 + 131);
    ::new (static_cast<void*>(addresses.small[pair]))
        control_value8(small_value);
    ::new (static_cast<void*>(addresses.wide[pair]))
        control_padded128(wide_value);
    compiler_memory_barrier();
    if (first == nullptr) first = addresses.small[pair];
    if (addresses.small[pair]->value != small_value ||
        addresses.wide[pair]->value != wide_value)
      ++out.live_value_failures;
    out.checksum += addresses.small[pair]->value + addresses.wide[pair]->value;
  }
  auto tail_count = strings_equal(occupancy, "high") ? 18 * scale : 0;
  addresses.tail = bump.template alloc_array<control_value64>(tail_count);
  for (m::size_t i = 0; i < tail_count; ++i) {
    auto expected = static_cast<uint64_t>(salt + i + pairs * 262);
    ::new (static_cast<void*>(addresses.tail + i)) control_value64(expected);
    compiler_memory_barrier();
    if (addresses.tail[i].value != expected) ++out.live_value_failures;
    out.checksum += addresses.tail[i].value;
  }
  return true;
}

static void destroy_manual_recipe(const char* recipe, const char* occupancy,
                                  manual_addresses& addresses) noexcept {
  auto scale = leaf_bytes / 4096;
  if (strings_equal(recipe, "dense")) {
    destroy_manual_values(addresses.dense128,
                          (strings_equal(occupancy, "half") ? 10 : 13) *
                              scale);
    destroy_manual_values(addresses.dense64,
                          (strings_equal(occupancy, "half") ? 8 : 16) *
                              scale);
    destroy_manual_values(addresses.dense32,
                          (strings_equal(occupancy, "half") ? 8 : 16) *
                              scale);
    return;
  }
  destroy_manual_values(addresses.tail,
                        strings_equal(occupancy, "high") ? 18 * scale : 0);
  auto pairs = 8 * scale;
  while (pairs != 0) {
    --pairs;
    destroy_manual_values(addresses.wide[pairs], 1);
    destroy_manual_values(addresses.small[pairs], 1);
  }
}

static bool set_manual_layout(const char* recipe, const char* occupancy,
                              heterogeneous_metrics& out) noexcept {
  auto scale = leaf_bytes / 4096;
  out.required_alignment = strings_equal(recipe, "padded") ? 128 : 8;
  out.reserved_leaves = 1;
  out.peak_reserved_bytes = leaf_bytes;
  if (strings_equal(recipe, "dense")) {
    out.group_count = 3;
    out.object_count =
        (strings_equal(occupancy, "half") ? 26 : 45) * scale;
    out.object_bytes =
        (strings_equal(occupancy, "half") ? 2048 : 3200) * scale;
    out.payload_bytes = out.object_bytes;
  } else if (strings_equal(recipe, "padded")) {
    out.group_count = 16 * scale +
                      (strings_equal(occupancy, "high") ? 1 : 0);
    out.object_count =
        (strings_equal(occupancy, "half") ? 16 : 34) * scale;
    out.object_bytes =
        (strings_equal(occupancy, "half") ? 1088 : 2240) * scale;
    out.alignment_padding_bytes = 960 * scale;
    out.payload_bytes =
        (strings_equal(occupancy, "half") ? 2048 : 3200) * scale;
  } else {
    return false;
  }
  out.peak_live_bytes = out.object_bytes;
  out.reserved_per_live_milli = leaf_bytes * 1000 / out.object_bytes;
  out.bump_bytes = sizeof(phase_bump);
  return strings_equal(occupancy, "half") || strings_equal(occupancy, "high");
}

template <bool WithFrontier>
__attribute__((noinline, noipa))
static bool ordinary_reenter(const char* recipe, const char* occupancy,
                             heterogeneous_metrics& out, m::size_t reuse,
                             m::size_t generations) noexcept {
  if (!set_manual_layout(recipe, occupancy, out)) return false;
  cdra_environment<WithFrontier> environment{};
  auto marker = acquire_marker(environment);
  if (!marker) return false;
  auto before = environment.allocator.snapshot();
  auto phases = generations / reuse;
  if (phases == 0) phases = 1;
  void* stable = nullptr;
  auto constructors = control_constructors;
  auto copies = control_copy_moves;
  auto destructors = control_destructors;
  constexpr x::cdra_request request{0, 0, 0,
                                    x::cdra_placement::pack_for_coalescing,
                                    x::cdra_no_growth_order};
  compiler_memory_barrier();
  auto start = heterogeneous_now_ticks();
  for (m::size_t outer = 0; outer < phases; ++outer) {
    for (m::size_t generation = 0; generation < reuse; ++generation) {
      auto region = environment.allocator.try_acquire(request);
      if (!region) return false;
      phase_bump bump{m::writable_memory<32>{
          region->data, static_cast<phase_bump::size_type>(region->size)}};
      manual_addresses addresses{};
      void* first = nullptr;
      if (!construct_manual_recipe(recipe, occupancy, bump,
                                   outer * reuse + generation, addresses,
                                   first, out))
        return false;
      if (stable == nullptr) stable = first;
      else if (stable != first) ++out.stable_address_failures;
      destroy_manual_recipe(recipe, occupancy, addresses);
      if (!environment.allocator.release(*region)) return false;
    }
  }
  auto elapsed = heterogeneous_now_ticks() - start;
  compiler_memory_barrier();
  out.operations = phases;
  out.elapsed_ns = elapsed;
  out.inner_cycles = phases * reuse;
  out.allocation_calls = out.inner_cycles;
  out.release_calls = out.inner_cycles;
  out.constructors = control_constructors - constructors;
  out.copy_moves = control_copy_moves - copies;
  out.destructors = control_destructors - destructors;
  out.timer_boundaries = 2;
  auto after = environment.allocator.snapshot();
  record_work(out, before, after);
  return finish_lifecycle(environment, marker, out);
}

static void heterogeneous_print_header() noexcept {
  puts(
      "schema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\t"
      "group_count\tobject_count\tobject_bytes\tpayload_bytes\t"
      "alignment_padding_bytes\trequired_alignment\treserved_leaves\t"
      "inner_cycles\tallocation_calls\trelease_calls\trecycle_calls\t"
      "peak_reserved_bytes\tpeak_live_bytes\treserved_per_live_milli\t"
      "acquire_searches\tvisited_nodes\texact_claim_attempts\t"
      "ownership_validation_nodes\trelease_parent_nodes\tsplit_operations\t"
      "coalesce_operations\tallocator_bytes\tregion_bytes\ttyped_state_bytes\t"
      "view_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\t"
      "stable_address_failures\tlive_value_failures\tglobal_mutation_failures\t"
      "full_recovery\tchecksum\ttimer_boundaries");
}

static void heterogeneous_print_result(
    const char* recipe, const char* occupancy, m::size_t reuse,
    const char* variant, const heterogeneous_metrics& out) noexcept {
  printf("cdra-heterogeneous-phase-v1\t%s\t%s\t%zu\t%s",
         recipe, occupancy, static_cast<size_t>(reuse), variant);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.operations),
         static_cast<size_t>(out.elapsed_ns),
         static_cast<size_t>(out.group_count),
         static_cast<size_t>(out.object_count),
         static_cast<size_t>(out.object_bytes),
         static_cast<size_t>(out.payload_bytes),
         static_cast<size_t>(out.alignment_padding_bytes),
         static_cast<size_t>(out.required_alignment),
         static_cast<size_t>(out.reserved_leaves),
         static_cast<size_t>(out.inner_cycles));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.allocation_calls),
         static_cast<size_t>(out.release_calls),
         static_cast<size_t>(out.recycle_calls),
         static_cast<size_t>(out.peak_reserved_bytes),
         static_cast<size_t>(out.peak_live_bytes),
         static_cast<size_t>(out.reserved_per_live_milli),
         static_cast<size_t>(out.acquire_searches),
         static_cast<size_t>(out.visited_nodes),
         static_cast<size_t>(out.exact_claim_attempts),
         static_cast<size_t>(out.ownership_validation_nodes),
         static_cast<size_t>(out.release_parent_nodes),
         static_cast<size_t>(out.split_operations));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.coalesce_operations),
         static_cast<size_t>(out.allocator_bytes),
         static_cast<size_t>(out.region_bytes),
         static_cast<size_t>(out.typed_state_bytes),
         static_cast<size_t>(out.view_bytes),
         static_cast<size_t>(out.bump_bytes),
         static_cast<size_t>(out.constructors),
         static_cast<size_t>(out.copy_moves),
         static_cast<size_t>(out.destructors),
         static_cast<size_t>(out.stable_address_failures),
         static_cast<size_t>(out.live_value_failures),
         static_cast<size_t>(out.global_mutation_failures));
  printf("\t%zu\t%llu\t%zu\n", static_cast<size_t>(out.full_recovery),
         static_cast<unsigned long long>(out.checksum),
         static_cast<size_t>(out.timer_boundaries));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(leaf_bytes));
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strings_equal(argv[1], "--feature")) {
    printf("%d\n", OGI_CDRA_HETEROGENEOUS_PHASE ? 1 : 0);
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strings_equal(argv[1], "--layouts")) {
#if OGI_CDRA_HETEROGENEOUS_PHASE
    printf("%zu\t%zu\t%zu\t%zu\t%zu\n", sizeof(cdra),
           sizeof(x::cdra_region), sizeof(dense_half_phase),
           sizeof(typename dense_half_phase::template group_view<0>),
           sizeof(phase_bump));
#else
    printf("%zu\t%zu\t0\t0\t%zu\n", sizeof(cdra),
           sizeof(x::cdra_region), sizeof(phase_bump));
#endif
    return EXIT_SUCCESS;
  }
  if (argc != 6) {
    fprintf(stderr,
            "usage: %s VARIANT RECIPE OCCUPANCY REUSE GENERATIONS\n",
            argv[0]);
    return EXIT_FAILURE;
  }

  auto reuse = parse_size(argv[4]);
  auto generations = parse_size(argv[5]);
  if (reuse == 0 || generations == 0 || generations % reuse != 0 ||
      !heterogeneous_calibrate_clock())
    return EXIT_FAILURE;
  reset_lifetimes();
  heterogeneous_metrics out{};
  bool success{};
  if (strings_equal(argv[1], "bump_reenter_packed"))
    success = ordinary_reenter<false>(argv[2], argv[3], out, reuse,
                                      generations);
  else if (strings_equal(argv[1], "bump_reenter_frontier"))
    success = ordinary_reenter<true>(argv[2], argv[3], out, reuse,
                                     generations);
#if OGI_CDRA_HETEROGENEOUS_PHASE
  else
    success = heterogeneous_dispatch(argv[2], argv[3], argv[1], reuse,
                                     generations, out);
#endif
  if (!success || out.operations == 0 || out.elapsed_ns == 0 ||
      out.timer_boundaries != 2 || out.copy_moves != 0 ||
      out.constructors != out.destructors ||
      out.stable_address_failures != 0 || out.live_value_failures != 0 ||
      out.global_mutation_failures != 0 || out.full_recovery == 0 ||
      lifecycle_copy_moves != 0 ||
      lifecycle_constructors != lifecycle_destructors ||
      control_copy_moves != 0 || control_constructors != control_destructors) {
    fprintf(stderr, "CDRA heterogeneous-phase benchmark invariant failure\n");
    return EXIT_FAILURE;
  }
  out.elapsed_ns = heterogeneous_ticks_to_ns(out.elapsed_ns);
  heterogeneous_print_header();
  heterogeneous_print_result(argv[2], argv[3], reuse, argv[1], out);
  return EXIT_SUCCESS;
}
