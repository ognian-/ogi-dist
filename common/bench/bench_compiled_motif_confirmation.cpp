#ifndef OGI_COMPILED_MOTIF_TRANSACTION
#define OGI_COMPILED_MOTIF_TRANSACTION 0
#endif

#ifndef OGI_COMPILED_MOTIF_TRANSACTION_LEAF_SHIFT
#define OGI_COMPILED_MOTIF_TRANSACTION_LEAF_SHIFT 12
#endif

#if OGI_COMPILED_MOTIF_TRANSACTION
#include <ogi/experimental/compiled_motif_transaction.hpp>

#include "compiled_recipe_transaction_control.hpp"
#endif

#include <ogi/index_sequence.hpp>
#include <ogi/memory.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>

#include <stdint.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

namespace m = ogi;
#if OGI_COMPILED_MOTIF_TRANSACTION
namespace x = ogi::experimental;
namespace u = ogi::experimental::motif_transaction_control;
#endif

namespace {

static constexpr m::size_t caller_bytes =
    m::size_t{1} << OGI_COMPILED_MOTIF_TRANSACTION_LEAF_SHIFT;
static constexpr m::size_t recipe_scale = caller_bytes / 4096;
using phase_bump = m::bump_allocator<32>;

static uint64_t clock_ticks{};
static m::size_t clock_ns{};

static m::size_t now_ns() noexcept {
  timespec value{};
  if (clock_gettime(CLOCK_MONOTONIC_RAW, &value) != 0) return 0;
  return static_cast<m::size_t>(value.tv_sec) * 1000000000ULL +
         static_cast<m::size_t>(value.tv_nsec);
}

static uint64_t now_ticks() noexcept {
  uint32_t low{};
  uint32_t high{};
  __asm__ __volatile__("lfence\n\trdtsc\n\tlfence"
                       : "=a"(low), "=d"(high)
                       :
                       : "memory");
  return (static_cast<uint64_t>(high) << 32) | low;
}

static void compiler_memory_barrier() noexcept {
  __asm__ __volatile__("" : : : "memory");
}

static bool calibrate_clock() noexcept {
  constexpr m::size_t window_ns = 10 * 1000 * 1000;
  auto begin_ns = now_ns();
  auto begin_ticks = now_ticks();
  m::size_t end_ns{};
  do {
    end_ns = now_ns();
  } while (end_ns - begin_ns < window_ns);
  auto end_ticks = now_ticks();
  clock_ticks = end_ticks - begin_ticks;
  clock_ns = end_ns - begin_ns;
  return clock_ticks != 0 && clock_ns != 0;
}

static m::size_t ticks_to_ns(uint64_t ticks) noexcept {
  auto value = static_cast<long double>(ticks) *
               static_cast<long double>(clock_ns) /
               static_cast<long double>(clock_ticks);
  return value < 1 ? 1 : static_cast<m::size_t>(value);
}

static bool strings_equal(const char* lhs, const char* rhs) noexcept {
  return ::strcmp(lhs, rhs) == 0;
}

static m::size_t parse_size(const char* text) noexcept {
  if (text == nullptr || *text == '\0') return 0;
  m::size_t value = 0;
  while (*text != '\0') {
    if (*text < '0' || *text > '9') return 0;
    auto digit = static_cast<m::size_t>(*text - '0');
    if (value > (static_cast<m::size_t>(-1) - digit) / 10) return 0;
    value = value * 10 + digit;
    ++text;
  }
  return value;
}

static m::size_t candidate_constructors{};
static m::size_t candidate_copy_moves{};
static m::size_t candidate_destructors{};
static m::size_t control_constructors{};
static m::size_t control_copy_moves{};
static m::size_t control_destructors{};

static void reset_lifetimes() noexcept {
  candidate_constructors = 0;
  candidate_copy_moves = 0;
  candidate_destructors = 0;
  control_constructors = 0;
  control_copy_moves = 0;
  control_destructors = 0;
}

#if OGI_COMPILED_MOTIF_TRANSACTION
template <m::size_t Bytes, m::size_t Alignment>
struct alignas(Alignment) phase_value {
  uint64_t value{};
  m::byte padding[Bytes - sizeof(uint64_t)]{};

  explicit phase_value(uint64_t input) noexcept : value{input} {
    ++candidate_constructors;
  }
  phase_value(const phase_value& other) noexcept : value{other.value} {
    ++candidate_copy_moves;
  }
  phase_value(phase_value&& other) noexcept : value{other.value} {
    ++candidate_copy_moves;
  }
  phase_value& operator=(const phase_value&) = delete;
  phase_value& operator=(phase_value&&) = delete;
  ~phase_value() noexcept { ++candidate_destructors; }
};

using value8 = phase_value<8, 8>;
using value32 = phase_value<32, 8>;
using value64 = phase_value<64, 8>;
using value128 = phase_value<128, 8>;
using padded128 = phase_value<128, 128>;
#endif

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

struct benchmark_metrics {
  m::size_t operations{};
  m::size_t elapsed_ns{};
  m::size_t segment_count{};
  m::size_t group_count{};
  m::size_t repeat_blocks{};
  m::size_t object_count{};
  m::size_t object_bytes{};
  m::size_t required_bytes{};
  m::size_t padding_bytes{};
  m::size_t required_alignment{};
  m::size_t inner_generations{};
  m::size_t bind_calls{};
  m::size_t unbind_calls{};
  m::size_t recycle_calls{};
  m::size_t typed_accesses{};
  m::size_t motif_iterations{};
  m::size_t transaction_calls{};
  m::size_t closure_calls{};
  m::size_t state_commits{};
  m::size_t typed_state_bytes{};
  m::size_t access_bytes{};
  m::size_t group_view_bytes{};
  m::size_t motif_view_bytes{};
  m::size_t borrowed_region_bytes{sizeof(m::borrowed_region<>)};
  m::size_t bump_bytes{};
  m::size_t constructors{};
  m::size_t copy_moves{};
  m::size_t destructors{};
  m::size_t stable_address_failures{};
  m::size_t live_value_failures{};
  m::size_t guard_failures{};
  uint64_t checksum{};
  m::size_t timer_boundaries{};
  int cpu_start{-1};
  int cpu_end{-1};
  m::size_t voluntary_context_switches{};
  m::size_t involuntary_context_switches{};
  uint64_t calibration_ticks{};
  m::size_t calibration_ns{};
};

struct timed_observation {
  rusage before{};
  uint64_t begin_ticks{};

  bool start(benchmark_metrics& out) noexcept {
    if (::getrusage(RUSAGE_SELF, &before) != 0) return false;
    out.cpu_start = ::sched_getcpu();
    if (out.cpu_start < 0) return false;
    out.calibration_ticks = clock_ticks;
    out.calibration_ns = clock_ns;
    compiler_memory_barrier();
    begin_ticks = now_ticks();
    return true;
  }

  bool finish(benchmark_metrics& out) noexcept {
    auto elapsed_ticks = now_ticks() - begin_ticks;
    compiler_memory_barrier();
    out.cpu_end = ::sched_getcpu();
    rusage after{};
    if (out.cpu_end < 0 || ::getrusage(RUSAGE_SELF, &after) != 0 ||
        after.ru_nvcsw < before.ru_nvcsw ||
        after.ru_nivcsw < before.ru_nivcsw)
      return false;
    out.elapsed_ns = ticks_to_ns(elapsed_ticks);
    out.voluntary_context_switches =
        static_cast<m::size_t>(after.ru_nvcsw - before.ru_nvcsw);
    out.involuntary_context_switches =
        static_cast<m::size_t>(after.ru_nivcsw - before.ru_nivcsw);
    return true;
  }
};

static bool set_manual_layout(const char* recipe, const char* occupancy,
                              benchmark_metrics& out) noexcept {
  auto high = strings_equal(occupancy, "high");
  if (!high && !strings_equal(occupancy, "half")) return false;
  if (strings_equal(recipe, "dense")) {
    out.group_count = 3;
    out.object_count = (high ? 45 : 26) * recipe_scale;
    out.object_bytes = (high ? 3200 : 2048) * recipe_scale;
    out.required_bytes = out.object_bytes;
    out.required_alignment = 8;
  } else if (strings_equal(recipe, "padded")) {
    out.group_count = 16 * recipe_scale + (high ? 1 : 0);
    out.object_count = (high ? 34 : 16) * recipe_scale;
    out.object_bytes = (high ? 2240 : 1088) * recipe_scale;
    out.required_bytes = (high ? 3200 : 2048) * recipe_scale;
    out.padding_bytes = 960 * recipe_scale;
    out.required_alignment = 128;
  } else {
    return false;
  }
  return true;
}

static bool bytes_are(const m::byte* data, m::size_t count,
                      unsigned char value) noexcept {
  for (m::size_t index = 0; index < count; ++index)
    if (static_cast<unsigned char>(data[index]) != value) return false;
  return true;
}

static void verify_guards(const m::byte* storage, m::size_t required,
                          benchmark_metrics& out) noexcept {
  if (!bytes_are(storage, 128, 0xa5) ||
      !bytes_are(storage + 128 + required, caller_bytes - required, 0xa5) ||
      !bytes_are(storage + 128 + caller_bytes, 128, 0xa5))
    ++out.guard_failures;
}

struct manual_addresses {
  control_value32* dense32{};
  control_value64* dense64{};
  control_value128* dense128{};
  control_value8* small[32]{};
  control_padded128* wide[32]{};
  control_value64* tail{};
};

template <bool UseBump>
static bool construct_manual(const char* recipe, const char* occupancy,
                             m::byte* base, phase_bump* bump, m::size_t salt,
                             manual_addresses& addresses, void*& first,
                             benchmark_metrics& out) noexcept {
  auto high = strings_equal(occupancy, "high");
  if (strings_equal(recipe, "dense")) {
    auto count32 = (high ? 16 : 8) * recipe_scale;
    auto count64 = (high ? 16 : 8) * recipe_scale;
    auto count128 = (high ? 13 : 10) * recipe_scale;
    if constexpr (UseBump) {
      addresses.dense32 = bump->template alloc_array<control_value32>(count32);
      addresses.dense64 = bump->template alloc_array<control_value64>(count64);
      addresses.dense128 =
          bump->template alloc_array<control_value128>(count128);
    } else {
      addresses.dense32 = reinterpret_cast<control_value32*>(base);
      addresses.dense64 = reinterpret_cast<control_value64*>(
          base + count32 * sizeof(control_value32));
      addresses.dense128 = reinterpret_cast<control_value128*>(
          base + count32 * sizeof(control_value32) +
          count64 * sizeof(control_value64));
    }
    if (!addresses.dense32 || !addresses.dense64 || !addresses.dense128)
      return false;
    for (m::size_t index = 0; index < count32; ++index) {
      auto expected = static_cast<uint64_t>(salt + index);
      ::new (static_cast<void*>(addresses.dense32 + index))
          control_value32(expected);
      compiler_memory_barrier();
      if (first == nullptr) first = addresses.dense32 + index;
      if (addresses.dense32[index].value != expected)
        ++out.live_value_failures;
      out.checksum += addresses.dense32[index].value;
    }
    for (m::size_t index = 0; index < count64; ++index) {
      auto expected = static_cast<uint64_t>(salt + index + 131);
      ::new (static_cast<void*>(addresses.dense64 + index))
          control_value64(expected);
      compiler_memory_barrier();
      if (addresses.dense64[index].value != expected)
        ++out.live_value_failures;
      out.checksum += addresses.dense64[index].value;
    }
    for (m::size_t index = 0; index < count128; ++index) {
      auto expected = static_cast<uint64_t>(salt + index + 262);
      ::new (static_cast<void*>(addresses.dense128 + index))
          control_value128(expected);
      compiler_memory_barrier();
      if (addresses.dense128[index].value != expected)
        ++out.live_value_failures;
      out.checksum += addresses.dense128[index].value;
    }
    return true;
  }
  if (!strings_equal(recipe, "padded")) return false;
  auto pairs = 8 * recipe_scale;
  for (m::size_t pair = 0; pair < pairs; ++pair) {
    if constexpr (UseBump) {
      addresses.small[pair] = bump->template alloc_array<control_value8>(1);
      addresses.wide[pair] =
          bump->template alloc_array<control_padded128>(1);
    } else {
      addresses.small[pair] =
          reinterpret_cast<control_value8*>(base + pair * 256);
      addresses.wide[pair] =
          reinterpret_cast<control_padded128*>(base + pair * 256 + 128);
    }
    if (!addresses.small[pair] || !addresses.wide[pair]) return false;
    auto small_input = static_cast<uint64_t>(salt + pair * 262);
    auto wide_input = static_cast<uint64_t>(salt + pair * 262 + 131);
    ::new (static_cast<void*>(addresses.small[pair]))
        control_value8(small_input);
    ::new (static_cast<void*>(addresses.wide[pair]))
        control_padded128(wide_input);
    compiler_memory_barrier();
    if (first == nullptr) first = addresses.small[pair];
    if (addresses.small[pair]->value != small_input ||
        addresses.wide[pair]->value != wide_input)
      ++out.live_value_failures;
    out.checksum += addresses.small[pair]->value + addresses.wide[pair]->value;
  }
  auto tail_count = high ? 18 * recipe_scale : 0;
  if constexpr (UseBump)
    addresses.tail = bump->template alloc_array<control_value64>(tail_count);
  else
    addresses.tail = reinterpret_cast<control_value64*>(
        base + 2048 * recipe_scale);
  if (tail_count != 0 && addresses.tail == nullptr) return false;
  for (m::size_t index = 0; index < tail_count; ++index) {
    auto expected = static_cast<uint64_t>(salt + index + pairs * 262);
    ::new (static_cast<void*>(addresses.tail + index))
        control_value64(expected);
    compiler_memory_barrier();
    if (addresses.tail[index].value != expected) ++out.live_value_failures;
    out.checksum += addresses.tail[index].value;
  }
  return true;
}

template <class Value>
static void destroy_values(Value* values, m::size_t count) noexcept {
  while (count != 0) values[--count].~Value();
}

static void destroy_manual(const char* recipe, const char* occupancy,
                           manual_addresses& addresses) noexcept {
  auto high = strings_equal(occupancy, "high");
  if (strings_equal(recipe, "dense")) {
    destroy_values(addresses.dense128, (high ? 13 : 10) * recipe_scale);
    destroy_values(addresses.dense64, (high ? 16 : 8) * recipe_scale);
    destroy_values(addresses.dense32, (high ? 16 : 8) * recipe_scale);
    return;
  }
  destroy_values(addresses.tail, high ? 18 * recipe_scale : 0);
  auto pairs = 8 * recipe_scale;
  while (pairs != 0) {
    --pairs;
    destroy_values(addresses.wide[pairs], 1);
    destroy_values(addresses.small[pairs], 1);
  }
}

template <bool UseBump>
__attribute__((noinline, noipa)) static bool manual_lifecycle(
    const char* recipe, const char* occupancy, m::size_t reuse,
    m::size_t generations, benchmark_metrics& out) noexcept {
  if (!set_manual_layout(recipe, occupancy, out)) return false;
  alignas(128) m::byte storage[caller_bytes + 256];
  ::memset(storage, 0xa5, sizeof(storage));
  auto* base = storage + 128;
  auto phases = generations / reuse;
  void* stable = nullptr;
  auto before_constructors = control_constructors;
  auto before_copies = control_copy_moves;
  auto before_destructors = control_destructors;
  timed_observation timing{};
  if (!timing.start(out)) return false;
  for (m::size_t outer = 0; outer < phases; ++outer) {
    phase_bump bump{m::writable_memory<32>{
        base, static_cast<phase_bump::size_type>(caller_bytes)}};
    for (m::size_t generation = 0; generation < reuse; ++generation) {
      manual_addresses addresses{};
      void* first = nullptr;
      if (!construct_manual<UseBump>(recipe, occupancy, base, &bump,
                                     outer * reuse + generation, addresses,
                                     first, out))
        return false;
      if (stable == nullptr)
        stable = first;
      else if (stable != first)
        ++out.stable_address_failures;
      destroy_manual(recipe, occupancy, addresses);
      if constexpr (UseBump) bump.reset();
    }
  }
  if (!timing.finish(out)) return false;
  out.operations = phases;
  out.inner_generations = generations;
  out.bump_bytes = UseBump ? sizeof(phase_bump) : 0;
  out.constructors = control_constructors - before_constructors;
  out.copy_moves = control_copy_moves - before_copies;
  out.destructors = control_destructors - before_destructors;
  out.timer_boundaries = 2;
  verify_guards(storage, out.required_bytes, out);
  return true;
}

#if OGI_COMPILED_MOTIF_TRANSACTION

template <class Sequence, bool High>
struct uncompressed_padded_for;

template <m::size_t... Indices>
struct uncompressed_padded_for<m::index_sequence<Indices...>, false> {
  template <m::size_t Index>
  using alternating_group = u::storage_phase_group<
      m::conditional_t<(Index & 1) == 0, value8, padded128>, 1>;
  using type = u::compiled_recipe_transaction<alternating_group<Indices>...>;
};

template <m::size_t... Indices>
struct uncompressed_padded_for<m::index_sequence<Indices...>, true> {
  template <m::size_t Index>
  using alternating_group = u::storage_phase_group<
      m::conditional_t<(Index & 1) == 0, value8, padded128>, 1>;
  using type = u::compiled_recipe_transaction<
      alternating_group<Indices>...,
      u::storage_phase_group<value64, 18 * recipe_scale>>;
};

using dense_half_phase = x::compiled_motif_transaction<
    x::storage_group<value32, 8 * recipe_scale>,
    x::storage_group<value64, 8 * recipe_scale>,
    x::storage_group<value128, 10 * recipe_scale>>;
using dense_high_phase = x::compiled_motif_transaction<
    x::storage_group<value32, 16 * recipe_scale>,
    x::storage_group<value64, 16 * recipe_scale>,
    x::storage_group<value128, 13 * recipe_scale>>;
using padded_half_phase = x::compiled_motif_transaction<
    x::storage_repeat<8 * recipe_scale, x::storage_group<value8, 1>,
                      x::storage_group<padded128, 1>>>;
using padded_high_phase = x::compiled_motif_transaction<
    x::storage_repeat<8 * recipe_scale, x::storage_group<value8, 1>,
                      x::storage_group<padded128, 1>>,
    x::storage_group<value64, 18 * recipe_scale>>;

using dense_half_control = u::compiled_recipe_transaction<
    u::storage_phase_group<value32, 8 * recipe_scale>,
    u::storage_phase_group<value64, 8 * recipe_scale>,
    u::storage_phase_group<value128, 10 * recipe_scale>>;
using dense_high_control = u::compiled_recipe_transaction<
    u::storage_phase_group<value32, 16 * recipe_scale>,
    u::storage_phase_group<value64, 16 * recipe_scale>,
    u::storage_phase_group<value128, 13 * recipe_scale>>;
using padded_half_control = typename uncompressed_padded_for<
    m::make_index_sequence<16 * recipe_scale>, false>::type;
using padded_high_control = typename uncompressed_padded_for<
    m::make_index_sequence<16 * recipe_scale>, true>::type;

template <class Value>
__attribute__((always_inline)) static inline void construct_typed_range(
    Value* destination, m::size_t count, uint64_t first_value, void*& first,
    benchmark_metrics& out) noexcept {
  for (m::size_t index = 0; index < count; ++index) {
    auto* output = destination + index;
    auto expected = first_value + index;
    ::new (static_cast<void*>(output)) Value(expected);
    compiler_memory_barrier();
    if (first == nullptr) first = output;
    if (output->value != expected) ++out.live_value_failures;
    out.checksum += output->value;
  }
}

template <class Phase, bool Padded, bool High>
__attribute__((always_inline)) static inline bool construct_motif_recipe(
    Phase& phase, m::size_t salt, void*& first,
    benchmark_metrics& out) noexcept {
  auto result = phase.try_construct(
      [&](typename Phase::construction_access access) noexcept {
        if constexpr (!Padded) {
          construct_typed_range(
              access.template group_data<0>(),
              Phase::template group_capacity<0>(),
              static_cast<uint64_t>(salt), first, out);
          construct_typed_range(
              access.template group_data<1>(),
              Phase::template group_capacity<1>(),
              static_cast<uint64_t>(salt + 131), first, out);
          construct_typed_range(
              access.template group_data<2>(),
              Phase::template group_capacity<2>(),
              static_cast<uint64_t>(salt + 262), first, out);
        } else {
          constexpr auto blocks = Phase::template repeat_count<0>();
          for (m::size_t block = 0; block < blocks; ++block) {
            construct_typed_range(
                access.template motif_data<0, 0>(block),
                Phase::template motif_member_capacity<0, 0>(),
                static_cast<uint64_t>(salt + block * 262), first, out);
            construct_typed_range(
                access.template motif_data<0, 1>(block),
                Phase::template motif_member_capacity<0, 1>(),
                static_cast<uint64_t>(salt + block * 262 + 131), first, out);
          }
          if constexpr (High) {
            construct_typed_range(
                access.template group_data<1>(),
                Phase::template group_capacity<1>(),
                static_cast<uint64_t>(salt + blocks * 262), first, out);
          }
        }
      });
  return result.has_value();
}

template <class Phase, m::size_t Group>
__attribute__((always_inline)) static inline void
construct_uncompressed_group(typename Phase::construction_access access,
                             m::size_t salt, void*& first,
                             benchmark_metrics& out) noexcept {
  construct_typed_range(
      access.template data<Group>(), Phase::template group_capacity<Group>(),
      static_cast<uint64_t>(salt + Group * 131), first, out);
}

template <class Phase, m::size_t... Groups>
__attribute__((always_inline)) static inline bool construct_uncompressed_recipe(
    Phase& phase, m::size_t salt, void*& first, benchmark_metrics& out,
    m::index_sequence<Groups...>) noexcept {
  auto result = phase.try_construct(
      [&](typename Phase::construction_access access) noexcept {
        (construct_uncompressed_group<Phase, Groups>(
             access, salt, first, out),
         ...);
      });
  return result.has_value();
}

template <class Phase>
static void set_motif_layout(benchmark_metrics& out) noexcept {
  constexpr auto layout = Phase::describe();
  static_assert(layout.has_value());
  out.segment_count = layout->segment_count;
  out.group_count = layout->group_count;
  out.repeat_blocks = layout->repeat_block_count;
  out.object_count = layout->object_count;
  out.object_bytes = layout->object_bytes;
  out.required_bytes = layout->required_bytes;
  out.padding_bytes = layout->alignment_padding_bytes;
  out.required_alignment = layout->alignment;
  out.typed_state_bytes = sizeof(Phase);
  out.access_bytes = sizeof(typename Phase::construction_access);
  out.group_view_bytes =
      sizeof(typename dense_half_phase::template group_view<0>);
  out.motif_view_bytes =
      sizeof(typename padded_half_phase::template motif_view<0, 0>);
}

template <class Phase>
static void set_uncompressed_layout(benchmark_metrics& out) noexcept {
  constexpr auto layout = Phase::describe();
  static_assert(layout.has_value());
  out.segment_count = layout->group_count;
  out.group_count = layout->group_count;
  out.object_count = layout->object_count;
  out.object_bytes = layout->object_bytes;
  out.required_bytes = layout->required_bytes;
  out.padding_bytes = layout->alignment_padding_bytes;
  out.required_alignment = layout->alignment;
  out.typed_state_bytes = sizeof(Phase);
  out.access_bytes = sizeof(typename Phase::construction_access);
  out.group_view_bytes =
      sizeof(typename dense_half_control::template group_view<0>);
}

template <class Phase, bool Padded, bool High, bool Retained>
__attribute__((noinline, noipa)) static bool motif_lifecycle(
    m::size_t reuse, m::size_t generations, benchmark_metrics& out) noexcept {
  set_motif_layout<Phase>(out);
  alignas(128) m::byte storage[caller_bytes + 256];
  ::memset(storage, 0xa5, sizeof(storage));
  auto region = m::borrowed_region<>::try_make(
      storage + 128, caller_bytes, out.required_alignment);
  if (!region) return false;
  auto phases = generations / reuse;
  void* stable = nullptr;
  auto before_constructors = candidate_constructors;
  auto before_copies = candidate_copy_moves;
  auto before_destructors = candidate_destructors;
  timed_observation timing{};
  if (!timing.start(out)) return false;
  for (m::size_t outer = 0; outer < phases; ++outer) {
    if constexpr (Retained) {
      Phase phase{};
      if (!phase.try_bind(*region)) return false;
      for (m::size_t generation = 0; generation < reuse; ++generation) {
        void* first = nullptr;
        if (!construct_motif_recipe<Phase, Padded, High>(
                phase, outer * reuse + generation, first, out))
          return false;
        if (stable == nullptr)
          stable = first;
        else if (stable != first)
          ++out.stable_address_failures;
        if (!phase.try_recycle()) return false;
      }
      if (!phase.try_unbind()) return false;
    } else {
      for (m::size_t generation = 0; generation < reuse; ++generation) {
        Phase phase{};
        if (!phase.try_bind(*region)) return false;
        void* first = nullptr;
        if (!construct_motif_recipe<Phase, Padded, High>(
                phase, outer * reuse + generation, first, out))
          return false;
        if (stable == nullptr)
          stable = first;
        else if (stable != first)
          ++out.stable_address_failures;
        if (!phase.try_unbind()) return false;
      }
    }
  }
  if (!timing.finish(out)) return false;
  out.operations = phases;
  out.inner_generations = generations;
  out.bind_calls = Retained ? phases : generations;
  out.unbind_calls = out.bind_calls;
  out.recycle_calls = Retained ? generations : 0;
  out.typed_accesses = generations * out.group_count;
  out.motif_iterations = Padded ? generations * out.repeat_blocks : 0;
  out.transaction_calls = generations;
  out.closure_calls = generations;
  out.state_commits = generations;
  out.constructors = candidate_constructors - before_constructors;
  out.copy_moves = candidate_copy_moves - before_copies;
  out.destructors = candidate_destructors - before_destructors;
  out.timer_boundaries = 2;
  verify_guards(storage, out.required_bytes, out);
  return true;
}

template <class Phase>
__attribute__((noinline, noipa)) static bool uncompressed_lifecycle(
    m::size_t reuse, m::size_t generations, benchmark_metrics& out) noexcept {
  set_uncompressed_layout<Phase>(out);
  alignas(128) m::byte storage[caller_bytes + 256];
  ::memset(storage, 0xa5, sizeof(storage));
  auto region = m::borrowed_region<>::try_make(
      storage + 128, caller_bytes, out.required_alignment);
  if (!region) return false;
  auto phases = generations / reuse;
  void* stable = nullptr;
  auto before_constructors = candidate_constructors;
  auto before_copies = candidate_copy_moves;
  auto before_destructors = candidate_destructors;
  timed_observation timing{};
  if (!timing.start(out)) return false;
  for (m::size_t outer = 0; outer < phases; ++outer) {
    Phase phase{};
    if (!phase.try_bind(*region)) return false;
    for (m::size_t generation = 0; generation < reuse; ++generation) {
      void* first = nullptr;
      if (!construct_uncompressed_recipe(
              phase, outer * reuse + generation, first, out,
              m::make_index_sequence<Phase::group_count>{}))
        return false;
      if (stable == nullptr)
        stable = first;
      else if (stable != first)
        ++out.stable_address_failures;
      if (!phase.try_recycle()) return false;
    }
    if (!phase.try_unbind()) return false;
  }
  if (!timing.finish(out)) return false;
  out.operations = phases;
  out.inner_generations = generations;
  out.bind_calls = phases;
  out.unbind_calls = phases;
  out.recycle_calls = generations;
  out.typed_accesses = generations * out.group_count;
  out.transaction_calls = generations;
  out.closure_calls = generations;
  out.state_commits = generations;
  out.constructors = candidate_constructors - before_constructors;
  out.copy_moves = candidate_copy_moves - before_copies;
  out.destructors = candidate_destructors - before_destructors;
  out.timer_boundaries = 2;
  verify_guards(storage, out.required_bytes, out);
  return true;
}

template <class MotifPhase, class RecipePhase, bool Padded, bool High>
static bool dispatch_phase(const char* variant, m::size_t reuse,
                           m::size_t generations,
                           benchmark_metrics& out) noexcept {
  if (strings_equal(variant, "motif_retained"))
    return motif_lifecycle<MotifPhase, Padded, High, true>(
        reuse, generations, out);
  if (strings_equal(variant, "motif_rebind"))
    return motif_lifecycle<MotifPhase, Padded, High, false>(
        reuse, generations, out);
  if (strings_equal(variant, "recipe_retained"))
    return uncompressed_lifecycle<RecipePhase>(reuse, generations, out);
  return false;
}

static bool dispatch_compiled(const char* recipe, const char* occupancy,
                              const char* variant, m::size_t reuse,
                              m::size_t generations,
                              benchmark_metrics& out) noexcept {
  if (strings_equal(recipe, "dense") && strings_equal(occupancy, "half"))
    return dispatch_phase<dense_half_phase, dense_half_control, false, false>(
        variant, reuse, generations, out);
  if (strings_equal(recipe, "dense") && strings_equal(occupancy, "high"))
    return dispatch_phase<dense_high_phase, dense_high_control, false, true>(
        variant, reuse, generations, out);
  if (strings_equal(recipe, "padded") && strings_equal(occupancy, "half"))
    return dispatch_phase<padded_half_phase, padded_half_control, true, false>(
        variant, reuse, generations, out);
  if (strings_equal(recipe, "padded") && strings_equal(occupancy, "high"))
    return dispatch_phase<padded_high_phase, padded_high_control, true, true>(
        variant, reuse, generations, out);
  return false;
}

#endif

static void print_header() noexcept {
  puts("schema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\t"
       "segment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\t"
       "required_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\t"
       "inner_generations\tbind_calls\tunbind_calls\trecycle_calls\t"
       "typed_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\t"
       "state_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\t"
       "motif_view_bytes\tborrowed_region_bytes\t"
       "bump_bytes\tconstructors\tcopy_moves\tdestructors\t"
       "stable_address_failures\tlive_value_failures\tguard_failures\tchecksum\t"
       "timer_boundaries\tcpu_start\tcpu_end\tvoluntary_context_switches\t"
       "involuntary_context_switches\tcalibration_ticks\tcalibration_ns");
}

static void print_result(const char* recipe, const char* occupancy,
                         m::size_t reuse, const char* variant,
                         const benchmark_metrics& out) noexcept {
  printf("compiled-motif-confirmation-v2\t%s\t%s\t%zu\t%s", recipe, occupancy,
         static_cast<size_t>(reuse), variant);
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.operations),
         static_cast<size_t>(out.elapsed_ns),
         static_cast<size_t>(out.segment_count),
         static_cast<size_t>(out.group_count),
         static_cast<size_t>(out.repeat_blocks),
         static_cast<size_t>(out.object_count),
         static_cast<size_t>(out.object_bytes),
         static_cast<size_t>(out.required_bytes),
         static_cast<size_t>(out.padding_bytes),
         static_cast<size_t>(out.required_alignment),
         static_cast<size_t>(caller_bytes),
         static_cast<size_t>(out.inner_generations));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.bind_calls),
         static_cast<size_t>(out.unbind_calls),
         static_cast<size_t>(out.recycle_calls),
         static_cast<size_t>(out.typed_accesses),
         static_cast<size_t>(out.motif_iterations),
         static_cast<size_t>(out.transaction_calls),
         static_cast<size_t>(out.closure_calls),
         static_cast<size_t>(out.state_commits));
  printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
         static_cast<size_t>(out.typed_state_bytes),
         static_cast<size_t>(out.access_bytes),
         static_cast<size_t>(out.group_view_bytes),
         static_cast<size_t>(out.motif_view_bytes),
         static_cast<size_t>(out.borrowed_region_bytes),
         static_cast<size_t>(out.bump_bytes),
         static_cast<size_t>(out.constructors),
         static_cast<size_t>(out.copy_moves),
         static_cast<size_t>(out.destructors),
         static_cast<size_t>(out.stable_address_failures),
         static_cast<size_t>(out.live_value_failures),
         static_cast<size_t>(out.guard_failures));
  printf("\t%llu\t%zu\t%d\t%d\t%zu\t%zu\t%llu\t%zu\n",
         static_cast<unsigned long long>(out.checksum),
         static_cast<size_t>(out.timer_boundaries), out.cpu_start, out.cpu_end,
         static_cast<size_t>(out.voluntary_context_switches),
         static_cast<size_t>(out.involuntary_context_switches),
         static_cast<unsigned long long>(out.calibration_ticks),
         static_cast<size_t>(out.calibration_ns));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strings_equal(argv[1], "--leaf-bytes")) {
    printf("%zu\n", static_cast<size_t>(caller_bytes));
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strings_equal(argv[1], "--feature")) {
    printf("%d\n", OGI_COMPILED_MOTIF_TRANSACTION ? 1 : 0);
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strings_equal(argv[1], "--layouts")) {
#if OGI_COMPILED_MOTIF_TRANSACTION
    printf("%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\n",
           sizeof(dense_half_phase), sizeof(padded_high_phase),
           sizeof(typename dense_half_phase::construction_access),
           sizeof(typename dense_half_phase::template group_view<0>),
           sizeof(typename padded_half_phase::template motif_view<0, 0>),
           sizeof(dense_half_control),
           sizeof(typename dense_half_control::construction_access),
           sizeof(typename dense_half_control::template group_view<0>),
           sizeof(m::borrowed_region<>), sizeof(phase_bump));
#else
    printf("0\t0\t0\t0\t0\t0\t0\t0\t%zu\t%zu\n",
           sizeof(m::borrowed_region<>), sizeof(phase_bump));
#endif
    return EXIT_SUCCESS;
  }
  if (argc != 6) {
    fprintf(stderr, "usage: %s VARIANT RECIPE OCCUPANCY REUSE GENERATIONS\n",
            argv[0]);
    return EXIT_FAILURE;
  }
  auto reuse = parse_size(argv[4]);
  auto generations = parse_size(argv[5]);
  if (reuse == 0 || generations == 0 || generations % reuse != 0 ||
      !calibrate_clock())
    return EXIT_FAILURE;
  reset_lifetimes();
  benchmark_metrics out{};
  bool success{};
  if (strings_equal(argv[1], "manual_direct"))
    success = manual_lifecycle<false>(argv[2], argv[3], reuse, generations,
                                      out);
  else if (strings_equal(argv[1], "manual_bump"))
    success = manual_lifecycle<true>(argv[2], argv[3], reuse, generations,
                                     out);
#if OGI_COMPILED_MOTIF_TRANSACTION
  else
    success = dispatch_compiled(argv[2], argv[3], argv[1], reuse, generations,
                                out);
#endif
  if (!success || out.operations == 0 || out.elapsed_ns == 0 ||
      out.timer_boundaries != 2 || out.copy_moves != 0 ||
      out.constructors != out.destructors ||
      out.stable_address_failures != 0 || out.live_value_failures != 0 ||
      out.guard_failures != 0 || candidate_copy_moves != 0 ||
      candidate_constructors != candidate_destructors ||
      control_copy_moves != 0 || control_constructors != control_destructors) {
    fprintf(stderr, "compiled-motif confirmation benchmark invariant failure\n");
    return EXIT_FAILURE;
  }
  print_header();
  print_result(argv[2], argv[3], reuse, argv[1], out);
  return EXIT_SUCCESS;
}
