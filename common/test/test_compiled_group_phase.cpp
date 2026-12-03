#ifndef OGI_COMPILED_GROUP_PHASE
#define OGI_COMPILED_GROUP_PHASE 0
#endif

#if OGI_COMPILED_GROUP_PHASE
#include <ogi/experimental/compiled_group_phase.hpp>

#include <stdio.h>
#include <string.h>

#include <ogi/test.hpp>

namespace m = ogi;
namespace x = ogi::experimental;

namespace {

static m::size_t constructors{};
static m::size_t copies{};
static m::size_t destructors{};
static m::size_t factory_calls{};
static void* factory_destinations[16]{};
static m::size_t factory_counts[16]{};
static m::size_t factory_first_indices[16]{};
static m::size_t factory_trace_count{};
static int destruction_order[256]{};
static m::size_t destruction_count{};

static void reset_lifetimes() noexcept {
  constructors = 0;
  copies = 0;
  destructors = 0;
  factory_calls = 0;
  factory_trace_count = 0;
  destruction_count = 0;
}

static void trace_factory(void* destination, m::size_t count,
                          m::size_t first_index) noexcept {
  if (factory_trace_count < 16) {
    factory_destinations[factory_trace_count] = destination;
    factory_counts[factory_trace_count] = count;
    factory_first_indices[factory_trace_count] = first_index;
  }
  ++factory_trace_count;
}

template <m::size_t Bytes, m::size_t Alignment>
struct alignas(Alignment) tracked {
  int value{};
  m::byte padding[Bytes - sizeof(int)]{};

  explicit tracked(int input) noexcept : value{input} { ++constructors; }
  tracked(const tracked& other) noexcept : value{other.value} { ++copies; }
  tracked(tracked&& other) noexcept : value{other.value} { ++copies; }
  tracked& operator=(const tracked&) = delete;
  tracked& operator=(tracked&&) = delete;
  ~tracked() noexcept {
    if (destruction_count < sizeof(destruction_order) /
                                sizeof(destruction_order[0]))
      destruction_order[destruction_count++] = value;
    ++destructors;
  }
};

using small_value = tracked<8, 8>;
using wide_value = tracked<64, 64>;
using layout_phase = x::compiled_group_phase<
    x::storage_phase_group<small_value, 2>,
    x::storage_phase_group<wide_value, 1>,
    x::storage_phase_group<small_value, 3>>;
using duplicate_zero_phase = x::compiled_group_phase<
    x::storage_phase_group<small_value, 0>,
    x::storage_phase_group<small_value, 2>,
    x::storage_phase_group<wide_value, 0>,
    x::storage_phase_group<small_value, 1>>;
using empty_phase = x::compiled_group_phase<>;

struct alignas(8192) over_aligned_value {
  int value{};
  explicit over_aligned_value(int input) noexcept : value{input} {
    ++constructors;
  }
  ~over_aligned_value() noexcept { ++destructors; }
};

using over_aligned_phase = x::compiled_group_phase<
    x::storage_phase_group<over_aligned_value, 1>>;
using multiply_overflow_phase = x::compiled_group_phase<
    x::storage_phase_group<small_value, static_cast<m::size_t>(-1)>>;
using align_overflow_phase = x::compiled_group_phase<
    x::storage_phase_group<small_value,
                           static_cast<m::size_t>(-1) / sizeof(small_value)>,
    x::storage_phase_group<wide_value, 1>>;
using add_overflow_phase = x::compiled_group_phase<
    x::storage_phase_group<m::byte, static_cast<m::size_t>(-1)>,
    x::storage_phase_group<m::byte, 1>>;

static_assert(sizeof(layout_phase) <= 32);
static_assert(sizeof(layout_phase::group_view<0>) == 2 * sizeof(void*));
static_assert(sizeof(duplicate_zero_phase) == sizeof(layout_phase));
static_assert(!m::is_constructible_v<layout_phase, const layout_phase&>);
static_assert(m::is_nothrow_constructible_v<layout_phase, layout_phase&&>);

struct throwing_factory {
  void operator()(small_value*, m::size_t, m::size_t);
};
struct nothrow_factory {
  void operator()(small_value*, m::size_t, m::size_t) noexcept;
};
static_assert(!m::is_nothrow_invocable_r_v<void, throwing_factory&,
                                            small_value*, m::size_t,
                                            m::size_t>);
static_assert(m::is_nothrow_invocable_r_v<void, nothrow_factory&,
                                           small_value*, m::size_t,
                                           m::size_t>);

struct storage_tag {};

template <m::size_t Bytes, m::size_t Alignment>
static auto make_region(m::byte (&storage)[Bytes]) noexcept {
  auto region = m::borrowed_region<storage_tag>::try_make(
      storage, Bytes, Alignment, {0x4321});
  CHECK(region.has_value());
  return *region;
}

static bool bytes_are(const m::byte* data, m::size_t size,
                      unsigned char value) noexcept {
  for (m::size_t index = 0; index < size; ++index)
    if (static_cast<unsigned char>(data[index]) != value) return false;
  return true;
}

static void check_guards_and_gap(const m::byte* storage) {
  CHECK(bytes_are(storage, 64, 0xa5));
  CHECK(bytes_are(storage + 64 + 16, 48, 0xa5));
  CHECK(bytes_are(storage + 64 + 152, 40, 0xa5));
}

static void test_layout_contract() {
  constexpr auto layout = layout_phase::describe();
  static_assert(layout.has_value());
  static_assert(layout->group_count == 3);
  static_assert(layout->object_count == 6);
  static_assert(layout->object_bytes == 104);
  static_assert(layout->required_bytes == 152);
  static_assert(layout->alignment_padding_bytes == 48);
  static_assert(layout->alignment == 64);
  static_assert(layout_phase::group_offset<0>() == 0);
  static_assert(layout_phase::group_offset<1>() == 64);
  static_assert(layout_phase::group_offset<2>() == 128);
  static_assert(layout_phase::group_prefix<0>() == 0);
  static_assert(layout_phase::group_prefix<1>() == 2);
  static_assert(layout_phase::group_prefix<2>() == 3);
  static_assert(layout_phase::group_capacity<0>() == 2);
  static_assert(layout_phase::group_capacity<1>() == 1);
  static_assert(layout_phase::group_capacity<2>() == 3);

  constexpr auto duplicate = duplicate_zero_phase::describe();
  static_assert(duplicate.has_value());
  static_assert(duplicate->group_count == 4);
  static_assert(duplicate->object_count == 3);
  static_assert(duplicate_zero_phase::group_offset<0>() == 0);
  static_assert(duplicate_zero_phase::group_offset<1>() == 0);
  static_assert(duplicate_zero_phase::group_offset<2>() == 16);
  static_assert(duplicate_zero_phase::group_offset<3>() == 16);
  static_assert(duplicate->required_bytes == 24);
  static_assert(duplicate->alignment_padding_bytes == 0);
  static_assert(duplicate->alignment == 8);

  constexpr auto empty = empty_phase::describe();
  static_assert(empty.has_value());
  static_assert(empty->group_count == 0 && empty->object_count == 0);
  static_assert(empty->required_bytes == 0 && empty->alignment == 1);

  constexpr auto over_aligned = over_aligned_phase::describe();
  static_assert(over_aligned.has_value());
  static_assert(over_aligned->required_bytes == 8192);
  static_assert(over_aligned->alignment == 8192);

  constexpr auto multiply = multiply_overflow_phase::describe();
  static_assert(!multiply.has_value());
  static_assert(multiply.error() ==
                x::compiled_group_phase_errc::arithmetic_overflow);
  constexpr auto align = align_overflow_phase::describe();
  static_assert(!align.has_value());
  constexpr auto add = add_overflow_phase::describe();
  static_assert(!add.has_value());
}

template <m::size_t First, m::size_t Second, m::size_t Third>
static constexpr bool check_small_layout() noexcept {
  using phase = x::compiled_group_phase<
      x::storage_phase_group<m::uint8_t, First>,
      x::storage_phase_group<m::uint32_t, Second>,
      x::storage_phase_group<m::uint64_t, Third>>;
  constexpr auto actual = phase::describe();
  if (!actual) return false;
  m::size_t offset = First;
  auto second_offset = offset;
  if constexpr (Second != 0) {
    offset = (offset + 3) & ~m::size_t{3};
    second_offset = offset;
    offset += Second * 4;
  }
  auto third_offset = offset;
  if constexpr (Third != 0) {
    offset = (offset + 7) & ~m::size_t{7};
    third_offset = offset;
    offset += Third * 8;
  }
  auto objects = First + Second + Third;
  auto bytes = First + Second * 4 + Third * 8;
  auto alignment = Third != 0 ? 8 : (Second != 0 ? 4 : 1);
  return phase::template group_offset<0>() == 0 &&
         phase::template group_offset<1>() == second_offset &&
         phase::template group_offset<2>() == third_offset &&
         actual->object_count == objects && actual->object_bytes == bytes &&
         actual->required_bytes == offset &&
         actual->alignment_padding_bytes == offset - bytes &&
         actual->alignment == alignment;
}

template <m::size_t... Indices>
static constexpr bool check_small_layouts(m::index_sequence<Indices...>) {
  return (check_small_layout<Indices & 3, (Indices >> 2) & 3,
                             (Indices >> 4) & 3>() &&
          ...);
}
static_assert(check_small_layouts(m::make_index_sequence<64>{}));

static void test_binding_and_preflight_failures() {
  alignas(64) m::byte storage[256];
  ::memset(storage, 0xa5, sizeof(storage));
  layout_phase phase{};
  auto too_small = m::borrowed_region<>::try_make(storage, 151, 64);
  CHECK(too_small.has_value());
  auto insufficient = phase.try_bind(*too_small);
  CHECK(!insufficient.has_value());
  CHECK(insufficient.error() ==
        x::compiled_group_phase_errc::insufficient_storage);
  auto misaligned = m::borrowed_region<>::try_make(storage + 1, 200, 1);
  CHECK(misaligned.has_value());
  auto bad_alignment = phase.try_bind(*misaligned);
  CHECK(!bad_alignment.has_value());
  CHECK(bad_alignment.error() ==
        x::compiled_group_phase_errc::misaligned_storage);
  CHECK(bytes_are(storage, sizeof(storage), 0xa5));

  auto good = m::borrowed_region<>::try_make(storage, sizeof(storage), 64);
  CHECK(good && phase.try_bind(*good));
  CHECK(!phase.try_bind(*good));
  auto never = [](wide_value* destination, m::size_t count,
                  m::size_t first_index) noexcept {
    ++factory_calls;
    for (m::size_t index = 0; index < count; ++index)
      ::new (static_cast<void*>(destination + index))
          wide_value(static_cast<int>(first_index + index));
  };
  auto wrong = phase.try_construct_group<1>(never);
  CHECK(!wrong && wrong.error() ==
                      x::compiled_group_phase_errc::construction_out_of_order);
  CHECK(factory_calls == 0 && phase.constructed_size() == 0);
  auto too_many = phase.try_construct_batch<0>(
      3, [](small_value*, m::size_t, m::size_t) noexcept {});
  CHECK(!too_many && too_many.error() ==
                         x::compiled_group_phase_errc::group_capacity_exhausted);
  CHECK(factory_calls == 0 && phase.constructed_size() == 0);
  auto zero = phase.try_construct_batch<0>(
      0, [](small_value*, m::size_t, m::size_t) noexcept { ++factory_calls; });
  CHECK(zero && *zero == reinterpret_cast<small_value*>(storage));
  CHECK(factory_calls == 0 && phase.constructed_size() == 0);
  CHECK(phase.try_unbind());
  CHECK(!phase.try_unbind() && !phase.try_recycle());
  CHECK(!phase.try_construct_batch<0>(
      0, [](small_value*, m::size_t, m::size_t) noexcept {}));

  multiply_overflow_phase overflow{};
  CHECK(!overflow.try_bind(*good) && !overflow.bound());
}

static void test_batches_replay_and_guards() {
  alignas(64) m::byte storage[256];
  ::memset(storage, 0xa5, sizeof(storage));
  auto outer = make_region<sizeof(storage), 64>(storage);
  auto slice = outer.try_subregion(64, 152, 64);
  CHECK(slice);
  reset_lifetimes();
  layout_phase phase{};
  CHECK(phase.try_bind(*slice));

  auto first = phase.try_construct_batch<0>(
      1, [](small_value* destination, m::size_t count,
            m::size_t first_index) noexcept {
        ++factory_calls;
        trace_factory(destination, count, first_index);
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              small_value(static_cast<int>(first_index + index));
      });
  CHECK(first && phase.constructed_size() == 1 && factory_calls == 1);
  auto second = phase.try_construct_batch<0>(
      1, [](small_value* destination, m::size_t count,
            m::size_t first_index) noexcept {
        ++factory_calls;
        trace_factory(destination, count, first_index);
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              small_value(static_cast<int>(first_index + index));
      });
  CHECK(second && *second == *first + 1 && phase.constructed_size() == 2);
  CHECK(!phase.try_construct_group<0>(
      [](small_value*, m::size_t, m::size_t) noexcept {}));
  auto middle = phase.try_construct_group<1>(
      [](wide_value* destination, m::size_t count,
         m::size_t first_index) noexcept {
        ++factory_calls;
        trace_factory(destination, count, first_index);
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              wide_value(static_cast<int>(first_index + index + 2));
      });
  CHECK(middle && phase.constructed_size() == 3);
  auto last = phase.try_construct_group<2>(
      [](small_value* destination, m::size_t count,
         m::size_t first_index) noexcept {
        ++factory_calls;
        trace_factory(destination, count, first_index);
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              small_value(static_cast<int>(first_index + index + 3));
      });
  CHECK(last && phase.constructed_size() == 6 && factory_calls == 4);
  CHECK(factory_trace_count == 4);
  CHECK(factory_destinations[0] == storage + 64 && factory_counts[0] == 1 &&
        factory_first_indices[0] == 0);
  CHECK(factory_destinations[1] == storage + 72 && factory_counts[1] == 1 &&
        factory_first_indices[1] == 1);
  CHECK(factory_destinations[2] == storage + 128 && factory_counts[2] == 1 &&
        factory_first_indices[2] == 0);
  CHECK(factory_destinations[3] == storage + 192 && factory_counts[3] == 3 &&
        factory_first_indices[3] == 0);
  auto view = phase.try_view<2>();
  CHECK(view && view->size() == 3 && (*view)[2]->value == 5);
  check_guards_and_gap(storage);

  CHECK(phase.try_recycle());
  CHECK(!static_cast<bool>(*view));
  CHECK(destruction_count == 6 && destructors == 6);
  for (m::size_t index = 0; index < 6; ++index)
    CHECK(destruction_order[index] == static_cast<int>(5 - index));
  check_guards_and_gap(storage);

  auto replay = phase.try_construct_group<0>(
      [](small_value* destination, m::size_t count,
         m::size_t first_index) noexcept {
        ++factory_calls;
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              small_value(static_cast<int>(first_index + index + 10));
      });
  CHECK(replay && *replay == *first);
  CHECK(phase.try_construct_group<1>(
      [](wide_value* destination, m::size_t count,
         m::size_t first_index) noexcept {
        ++factory_calls;
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              wide_value(static_cast<int>(first_index + index + 12));
      }));
  CHECK(phase.try_construct_group<2>(
      [](small_value* destination, m::size_t count,
         m::size_t first_index) noexcept {
        ++factory_calls;
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              small_value(static_cast<int>(first_index + index + 13));
      }));
  CHECK(phase.try_unbind());
  CHECK(constructors == destructors && copies == 0);
  check_guards_and_gap(storage);
}

static void test_empty_zero_move_and_rebind() {
  empty_phase empty{};
  m::borrowed_region<> empty_region{};
  CHECK(empty.try_bind(empty_region));
  CHECK(empty.bound() && empty.data() == nullptr);
  CHECK(empty.try_recycle() && empty.try_unbind());

  alignas(64) m::byte first_storage[128]{};
  alignas(64) m::byte second_storage[128]{};
  auto first_region = make_region<sizeof(first_storage), 64>(first_storage);
  auto second_region = make_region<sizeof(second_storage), 64>(second_storage);
  reset_lifetimes();
  duplicate_zero_phase phase{};
  CHECK(phase.try_bind(first_region));
  CHECK(phase.try_construct_group<0>(
      [](small_value*, m::size_t, m::size_t) noexcept { ++factory_calls; }));
  CHECK(factory_calls == 0);
  auto first = phase.try_construct_group<1>(
      [](small_value* destination, m::size_t count,
         m::size_t first_index) noexcept {
        ++factory_calls;
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              small_value(static_cast<int>(first_index + index + 1));
      });
  CHECK(first);
  CHECK(phase.try_construct_group<2>(
      [](wide_value*, m::size_t, m::size_t) noexcept { ++factory_calls; }));
  CHECK(factory_calls == 1);
  CHECK(phase.try_construct_group<3>(
      [](small_value* destination, m::size_t count,
         m::size_t first_index) noexcept {
        ++factory_calls;
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(destination + index))
              small_value(static_cast<int>(first_index + index + 3));
      }));
  auto stale = phase.try_view<1>();
  duplicate_zero_phase moved{static_cast<duplicate_zero_phase&&>(phase)};
  CHECK(!phase.bound() && moved.bound() && !static_cast<bool>(*stale));
  auto moved_view = moved.try_view<3>();

  duplicate_zero_phase destination{};
  CHECK(destination.try_bind(second_region));
  CHECK(destination.try_construct_batch<1>(
      1, [](small_value* output, m::size_t count, m::size_t) noexcept {
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(output + index)) small_value(44);
      }));
  auto destination_view = destination.try_view<1>();
  destination = static_cast<duplicate_zero_phase&&>(moved);
  CHECK(!moved.bound() && destination.bound());
  CHECK(!static_cast<bool>(*moved_view));
  CHECK(!static_cast<bool>(*destination_view));
  CHECK(destination.try_unbind());
  CHECK(destination.try_bind(second_region));
  auto rebound = destination.try_construct_batch<1>(
      1, [](small_value* output, m::size_t count, m::size_t) noexcept {
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(output + index)) small_value(55);
      });
  CHECK(rebound && reinterpret_cast<m::byte*>(*rebound) == second_storage);
  CHECK(destination.try_unbind());
  CHECK(constructors == destructors && copies == 0);
}

static void test_scope_overalignment_and_slices() {
  alignas(64) m::byte storage[256]{};
  auto region = make_region<sizeof(storage), 64>(storage);
  reset_lifetimes();
  {
    layout_phase phase{};
    CHECK(phase.try_bind(region));
    CHECK(phase.try_construct_group<0>(
        [](small_value* output, m::size_t count,
           m::size_t first_index) noexcept {
          for (m::size_t index = 0; index < count; ++index)
            ::new (static_cast<void*>(output + index))
                small_value(static_cast<int>(first_index + index));
        }));
  }
  CHECK(constructors == 2 && destructors == 2 && copies == 0);

  alignas(8192) m::byte wide_storage[8192]{};
  auto wide_region = m::borrowed_region<>::try_make(
      wide_storage, sizeof(wide_storage), 8192);
  CHECK(wide_region);
  over_aligned_phase over{};
  CHECK(over.try_bind(*wide_region));
  auto value = over.try_construct_group<0>(
      [](over_aligned_value* output, m::size_t count, m::size_t) noexcept {
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(output + index)) over_aligned_value(17);
      });
  CHECK(value && (*value)->value == 17);
  CHECK(reinterpret_cast<m::uintptr_t>(*value) % 8192 == 0);
  CHECK(over.try_unbind());

  alignas(128) m::byte slices[1024]{};
  auto root = m::borrowed_region<storage_tag>::try_make(
      slices, sizeof(slices), 128, {77});
  CHECK(root);
  auto left = root->try_subregion(128, 192, 64);
  auto right = root->try_subregion(512, 192, 64);
  CHECK(left && right && left->provenance().value == 77);
  m::borrowed_region<storage_tag> regions[]{*left, *right};
  CHECK(m::validate_non_overlapping_regions(regions, 2));
  regions[1] = *left;
  CHECK(!m::validate_non_overlapping_regions(regions, 2));
  layout_phase first_phase{};
  layout_phase second_phase{};
  CHECK(first_phase.try_bind(*left) && second_phase.try_bind(*right));
  auto a = first_phase.try_construct_batch<0>(
      1, [](small_value* output, m::size_t count, m::size_t) noexcept {
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(output + index)) small_value(1);
      });
  auto b = second_phase.try_construct_batch<0>(
      1, [](small_value* output, m::size_t count, m::size_t) noexcept {
        for (m::size_t index = 0; index < count; ++index)
          ::new (static_cast<void*>(output + index)) small_value(2);
      });
  CHECK(a && b && *a != *b);
  CHECK(first_phase.try_unbind() && second_phase.try_unbind());

  alignas(64) m::byte matrix[640]{};
  for (m::size_t offset = 0; offset < 256; ++offset) {
    auto candidate = m::borrowed_region<>::try_make(
        matrix + offset, sizeof(matrix) - offset, 1);
    CHECK(candidate);
    layout_phase phase{};
    auto bound = phase.try_bind(*candidate);
    CHECK(bound.has_value() == (offset % 64 == 0));
    if (bound) CHECK(phase.try_unbind());
  }
}

static m::uint64_t random_state = 0x9e3779b97f4a7c15ULL;
static m::uint64_t random_next() noexcept {
  random_state ^= random_state << 7;
  random_state ^= random_state >> 9;
  random_state ^= random_state << 8;
  return random_state;
}

static bool construct_random_batch(layout_phase& phase, m::size_t prefix,
                                   m::size_t count, int salt) {
  if (prefix < 2)
    return phase.try_construct_batch<0>(
        count, [salt](small_value* output, m::size_t range_count,
                      m::size_t first_index) noexcept {
          for (m::size_t index = 0; index < range_count; ++index)
            ::new (static_cast<void*>(output + index)) small_value(
                salt + static_cast<int>(first_index + index));
        }).has_value();
  if (prefix == 2)
    return phase.try_construct_batch<1>(
        count, [salt](wide_value* output, m::size_t range_count,
                      m::size_t first_index) noexcept {
          for (m::size_t index = 0; index < range_count; ++index)
            ::new (static_cast<void*>(output + index)) wide_value(
                salt + static_cast<int>(first_index + index));
        }).has_value();
  return phase.try_construct_batch<2>(
      count, [salt](small_value* output, m::size_t range_count,
                    m::size_t first_index) noexcept {
        for (m::size_t index = 0; index < range_count; ++index)
          ::new (static_cast<void*>(output + index))
              small_value(salt + static_cast<int>(first_index + index));
      }).has_value();
}

static void test_randomized_transitions() {
  alignas(64) m::byte storage_a[256];
  alignas(64) m::byte storage_b[256];
  ::memset(storage_a, 0xa5, sizeof(storage_a));
  ::memset(storage_b, 0xa5, sizeof(storage_b));
  auto outer_a = make_region<sizeof(storage_a), 64>(storage_a);
  auto outer_b = make_region<sizeof(storage_b), 64>(storage_b);
  auto region_a = outer_a.try_subregion(64, 152, 64);
  auto region_b = outer_b.try_subregion(64, 152, 64);
  CHECK(region_a && region_b);
  reset_lifetimes();
  random_state = 0x0fedcba987654321ULL;
  layout_phase phase{};
  CHECK(phase.try_bind(*region_a));
  bool using_a = true;
  for (m::size_t iteration = 0; iteration < 10000; ++iteration) {
    auto target = static_cast<m::size_t>(random_next() % 7);
    m::size_t prefix = 0;
    while (prefix < target) {
      m::size_t group_end = prefix < 2 ? 2 : (prefix == 2 ? 3 : 6);
      auto remaining = group_end - prefix;
      auto count = 1 + static_cast<m::size_t>(random_next() % remaining);
      if (count > target - prefix) count = target - prefix;
      CHECK(construct_random_batch(phase, prefix, count,
                                   static_cast<int>(iteration * 16 + prefix)));
      prefix += count;
    }
    CHECK(phase.constructed_size() == target);
    auto action = random_next() & 3;
    if (action == 0) {
      auto view = phase.try_view<0>();
      CHECK(view && phase.try_recycle() && !static_cast<bool>(*view));
    } else if (action == 1) {
      auto view = phase.try_view<2>();
      layout_phase moved{static_cast<layout_phase&&>(phase)};
      CHECK(!phase.bound() && moved.bound() && !static_cast<bool>(*view));
      CHECK(moved.try_recycle());
      phase = static_cast<layout_phase&&>(moved);
      CHECK(phase.bound() && !moved.bound());
    } else {
      auto view = phase.try_view<1>();
      CHECK(view && phase.try_unbind() && !static_cast<bool>(*view));
      if (action == 2) using_a = !using_a;
      CHECK(phase.try_bind(using_a ? *region_a : *region_b));
    }
    CHECK(phase.constructed_size() == 0);
    check_guards_and_gap(storage_a);
    check_guards_and_gap(storage_b);
  }
  CHECK(phase.try_unbind());
  CHECK(constructors == destructors && copies == 0);
}

}  // namespace

int main() {
  test_layout_contract();
  test_binding_and_preflight_failures();
  test_batches_replay_and_guards();
  test_empty_zero_move_and_rebind();
  test_scope_overalignment_and_slices();
  test_randomized_transitions();
  puts("compiled group phase tests passed");
}

#else

int main() { return 0; }

#endif
