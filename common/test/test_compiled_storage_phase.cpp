#ifndef OGI_COMPILED_STORAGE_PHASE
#define OGI_COMPILED_STORAGE_PHASE 0
#endif

#if OGI_COMPILED_STORAGE_PHASE
#include <ogi/experimental/compiled_storage_phase.hpp>

#include <stdio.h>
#include <string.h>

#include <ogi/test.hpp>

namespace m = ogi;
namespace x = ogi::experimental;

namespace {

static m::size_t constructors{};
static m::size_t copies{};
static m::size_t destructors{};
static int destruction_order[128]{};
static m::size_t destruction_count{};

static void reset_lifetimes() noexcept {
  constructors = 0;
  copies = 0;
  destructors = 0;
  destruction_count = 0;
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
using layout_phase = x::compiled_storage_phase<
    x::storage_phase_group<small_value, 2>,
    x::storage_phase_group<wide_value, 1>,
    x::storage_phase_group<small_value, 3>>;
using duplicate_zero_phase = x::compiled_storage_phase<
    x::storage_phase_group<small_value, 0>,
    x::storage_phase_group<small_value, 2>,
    x::storage_phase_group<wide_value, 0>,
    x::storage_phase_group<small_value, 1>>;
using empty_phase = x::compiled_storage_phase<>;

struct alignas(8192) over_aligned_value {
  int value{};
  explicit over_aligned_value(int input) noexcept : value{input} {
    ++constructors;
  }
  ~over_aligned_value() noexcept { ++destructors; }
};

using over_aligned_phase = x::compiled_storage_phase<
    x::storage_phase_group<over_aligned_value, 1>>;
using multiply_overflow_phase = x::compiled_storage_phase<
    x::storage_phase_group<small_value, static_cast<m::size_t>(-1)>>;
using align_overflow_phase = x::compiled_storage_phase<
    x::storage_phase_group<small_value,
                           static_cast<m::size_t>(-1) / sizeof(small_value)>,
    x::storage_phase_group<wide_value, 1>>;
using add_overflow_phase = x::compiled_storage_phase<
    x::storage_phase_group<m::byte, static_cast<m::size_t>(-1)>,
    x::storage_phase_group<m::byte, 1>>;

static_assert(sizeof(layout_phase) <= 32);
static_assert(sizeof(layout_phase::group_view<0>) == 2 * sizeof(void*));
static_assert(sizeof(duplicate_zero_phase) == sizeof(layout_phase));
static_assert(!m::is_constructible_v<layout_phase, const layout_phase&>);
static_assert(!m::is_nothrow_assignable_v<layout_phase&, const layout_phase&>);
static_assert(m::is_nothrow_constructible_v<layout_phase, layout_phase&&>);

struct storage_tag {};

template <m::size_t Bytes, m::size_t Alignment>
static auto make_region(m::byte (&storage)[Bytes]) noexcept {
  auto region = m::borrowed_region<storage_tag>::try_make(
      storage, Bytes, Alignment, {0x1234});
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
  static_assert(multiply.error() == x::compiled_phase_errc::arithmetic_overflow);
  constexpr auto align = align_overflow_phase::describe();
  static_assert(!align.has_value());
  static_assert(align.error() == x::compiled_phase_errc::arithmetic_overflow);
  constexpr auto add = add_overflow_phase::describe();
  static_assert(!add.has_value());
  static_assert(add.error() == x::compiled_phase_errc::arithmetic_overflow);
}

template <m::size_t First, m::size_t Second, m::size_t Third>
static constexpr bool check_small_layout() noexcept {
  using phase = x::compiled_storage_phase<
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

static void test_binding_failures() {
  alignas(64) m::byte storage[256]{};
  layout_phase phase{};
  auto too_small = m::borrowed_region<>::try_make(storage, 151, 64);
  CHECK(too_small.has_value());
  auto insufficient = phase.try_bind(*too_small);
  CHECK(!insufficient.has_value());
  CHECK(insufficient.error() == x::compiled_phase_errc::insufficient_storage);
  CHECK(!phase.bound() && phase.data() == nullptr);

  auto misaligned = m::borrowed_region<>::try_make(storage + 1, 200, 1);
  CHECK(misaligned.has_value());
  auto bad_alignment = phase.try_bind(*misaligned);
  CHECK(!bad_alignment.has_value());
  CHECK(bad_alignment.error() == x::compiled_phase_errc::misaligned_storage);
  CHECK(!phase.bound() && phase.constructed_size() == 0);

  auto good = m::borrowed_region<>::try_make(storage, sizeof(storage), 64);
  CHECK(good.has_value() && phase.try_bind(*good).has_value());
  auto duplicate = phase.try_bind(*good);
  CHECK(!duplicate.has_value());
  CHECK(duplicate.error() == x::compiled_phase_errc::invalid_state);
  CHECK(phase.try_unbind().has_value());
  CHECK(!phase.try_unbind().has_value());
  CHECK(!phase.try_recycle().has_value());
  CHECK(!phase.try_emplace<0>(1).has_value());

  auto invalid = m::borrowed_region<>::try_make(nullptr, 1, 1);
  CHECK(!invalid.has_value());
  CHECK(invalid.error() == m::resource_errc::invalid_region);

  multiply_overflow_phase overflow{};
  CHECK(!overflow.try_bind(*good).has_value());
  CHECK(!overflow.bound());
}

static void test_lifetime_replay_and_guards() {
  alignas(64) m::byte storage[256];
  ::memset(storage, 0xa5, sizeof(storage));
  auto outer = make_region<sizeof(storage), 64>(storage);
  auto slice = outer.try_subregion(64, 152, 64);
  CHECK(slice.has_value());
  reset_lifetimes();
  layout_phase phase{};
  CHECK(phase.try_bind(*slice).has_value());
  auto wrong = phase.try_emplace<1>(10);
  CHECK(!wrong.has_value());
  CHECK(wrong.error() == x::compiled_phase_errc::construction_out_of_order);
  check_guards_and_gap(storage);

  auto first = phase.try_emplace<0>(0);
  auto second = phase.try_emplace<0>(1);
  CHECK(first.has_value() && second.has_value());
  CHECK(!phase.try_emplace<0>(2).has_value());
  auto middle = phase.try_emplace<1>(2);
  auto last0 = phase.try_emplace<2>(3);
  auto last1 = phase.try_emplace<2>(4);
  CHECK(middle && last0 && last1);
  auto partial = phase.try_view<2>();
  CHECK(partial && partial->size() == 2);
  CHECK((*partial)[0] == *last0 && (*partial)[1] == *last1);
  CHECK((*partial)[2] == nullptr);
  check_guards_and_gap(storage);

  CHECK(phase.try_recycle().has_value());
  CHECK(!static_cast<bool>(*partial));
  CHECK(destructors == 5 && destruction_count == 5);
  for (m::size_t index = 0; index < 5; ++index)
    CHECK(destruction_order[index] == static_cast<int>(4 - index));
  check_guards_and_gap(storage);

  auto replay0 = phase.try_emplace<0>(20);
  auto replay1 = phase.try_emplace<0>(21);
  CHECK(replay0 && replay1 && *replay0 == *first && *replay1 == *second);
  CHECK(phase.try_emplace<1>(22).has_value());
  CHECK(phase.try_emplace<2>(23).has_value());
  CHECK(phase.try_emplace<2>(24).has_value());
  CHECK(phase.try_emplace<2>(25).has_value());
  CHECK(!phase.try_emplace<2>(26).has_value());
  auto fresh = phase.try_view<0>();
  CHECK(fresh && fresh->size() == 2);
  CHECK(phase.try_unbind().has_value());
  CHECK(!static_cast<bool>(*fresh));
  CHECK(constructors == destructors && copies == 0);
  check_guards_and_gap(storage);
}

static void test_empty_duplicate_move_and_rebind() {
  empty_phase empty{};
  m::borrowed_region<> empty_region{};
  CHECK(empty.try_bind(empty_region).has_value());
  CHECK(empty.bound() && empty.data() == nullptr);
  CHECK(empty.try_recycle().has_value());
  CHECK(empty.try_unbind().has_value());

  alignas(64) m::byte first_storage[128]{};
  alignas(64) m::byte second_storage[128]{};
  auto first_region = make_region<sizeof(first_storage), 64>(first_storage);
  auto second_region = make_region<sizeof(second_storage), 64>(second_storage);
  reset_lifetimes();
  duplicate_zero_phase phase{};
  CHECK(phase.try_bind(first_region).has_value());
  CHECK(!phase.try_emplace<0>(0).has_value());
  auto one = phase.try_emplace<1>(1);
  auto two = phase.try_emplace<1>(2);
  CHECK(one && two);
  CHECK(!phase.try_emplace<2>(3).has_value());
  auto three = phase.try_emplace<3>(3);
  CHECK(three);
  auto stale = phase.try_view<1>();
  CHECK(stale && stale->size() == 2);

  duplicate_zero_phase moved{static_cast<duplicate_zero_phase&&>(phase)};
  CHECK(!phase.bound() && moved.bound());
  CHECK(!static_cast<bool>(*stale));
  auto moved_view = moved.try_view<3>();
  CHECK(moved_view && moved_view->size() == 1);

  duplicate_zero_phase destination{};
  CHECK(destination.try_bind(second_region).has_value());
  CHECK(destination.try_emplace<1>(44).has_value());
  auto destination_view = destination.try_view<1>();
  destination = static_cast<duplicate_zero_phase&&>(moved);
  CHECK(!moved.bound() && destination.bound());
  CHECK(!static_cast<bool>(*moved_view));
  CHECK(!static_cast<bool>(*destination_view));
  CHECK(destination.try_unbind().has_value());
  CHECK(destination.try_bind(second_region).has_value());
  auto rebound = destination.try_emplace<1>(55);
  CHECK(rebound && reinterpret_cast<m::byte*>(*rebound) == second_storage);
  CHECK(destination.try_unbind().has_value());
  CHECK(constructors == destructors && copies == 0);
}

static void test_destructor_and_over_alignment() {
  alignas(64) m::byte storage[256]{};
  auto region = make_region<sizeof(storage), 64>(storage);
  reset_lifetimes();
  {
    layout_phase phase{};
    CHECK(phase.try_bind(region).has_value());
    CHECK(phase.try_emplace<0>(1).has_value());
    CHECK(phase.try_emplace<0>(2).has_value());
  }
  CHECK(constructors == 2 && destructors == 2 && copies == 0);

  alignas(8192) m::byte wide_storage[8192]{};
  auto wide_region = m::borrowed_region<>::try_make(
      wide_storage, sizeof(wide_storage), 8192);
  CHECK(wide_region.has_value());
  over_aligned_phase phase{};
  CHECK(phase.try_bind(*wide_region).has_value());
  auto value = phase.try_emplace<0>(17);
  CHECK(value && (*value)->value == 17);
  CHECK(reinterpret_cast<m::uintptr_t>(*value) % 8192 == 0);
  CHECK(phase.try_unbind().has_value());
  CHECK(constructors == destructors);
}

static void test_slices_and_alignment_matrix() {
  alignas(128) m::byte storage[1024]{};
  auto root = m::borrowed_region<storage_tag>::try_make(
      storage, sizeof(storage), 128, {77});
  CHECK(root.has_value());
  auto left = root->try_subregion(128, 192, 64);
  auto right = root->try_subregion(512, 192, 64);
  CHECK(left && right);
  CHECK(left->provenance().value == 77 && right->provenance().value == 77);
  m::borrowed_region<storage_tag> regions[]{*left, *right};
  CHECK(m::validate_non_overlapping_regions(regions, 2).has_value());
  regions[1] = *left;
  CHECK(!m::validate_non_overlapping_regions(regions, 2).has_value());

  layout_phase first{};
  layout_phase second{};
  CHECK(first.try_bind(*left).has_value());
  CHECK(second.try_bind(*right).has_value());
  auto first_value = first.try_emplace<0>(1);
  auto second_value = second.try_emplace<0>(2);
  CHECK(first_value && second_value && *first_value != *second_value);
  CHECK(first.try_unbind().has_value());
  CHECK(second.try_unbind().has_value());

  alignas(64) m::byte matrix[640]{};
  for (m::size_t offset = 0; offset < 256; ++offset) {
    auto candidate = m::borrowed_region<>::try_make(
        matrix + offset, sizeof(matrix) - offset, 1);
    CHECK(candidate.has_value());
    layout_phase phase{};
    auto bound = phase.try_bind(*candidate);
    CHECK(bound.has_value() == (offset % 64 == 0));
    if (bound) CHECK(phase.try_unbind().has_value());
  }
}

static bool emplace_prefix(layout_phase& phase, m::size_t index, int value) {
  if (index < 2) return phase.try_emplace<0>(value).has_value();
  if (index == 2) return phase.try_emplace<1>(value).has_value();
  return phase.try_emplace<2>(value).has_value();
}

static m::uint64_t random_state = 0x9e3779b97f4a7c15ULL;

static m::uint64_t random_next() noexcept {
  random_state ^= random_state << 7;
  random_state ^= random_state >> 9;
  random_state ^= random_state << 8;
  return random_state;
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
  CHECK(phase.try_bind(*region_a).has_value());
  bool using_a = true;
  for (m::size_t iteration = 0; iteration < 10000; ++iteration) {
    auto prefix = static_cast<m::size_t>(random_next() % 7);
    for (m::size_t index = 0; index < prefix; ++index)
      CHECK(emplace_prefix(phase, index,
                           static_cast<int>(iteration * 8 + index)));
    CHECK(phase.constructed_size() == prefix);
    auto action = random_next() & 3;
    if (action == 0) {
      auto view = phase.try_view<0>();
      CHECK(view.has_value());
      CHECK(phase.try_recycle().has_value());
      CHECK(!static_cast<bool>(*view));
    } else if (action == 1) {
      auto view = phase.try_view<2>();
      layout_phase moved{static_cast<layout_phase&&>(phase)};
      CHECK(!phase.bound() && moved.bound());
      CHECK(!static_cast<bool>(*view));
      CHECK(moved.try_recycle().has_value());
      phase = static_cast<layout_phase&&>(moved);
      CHECK(phase.bound() && !moved.bound());
    } else {
      auto view = phase.try_view<1>();
      CHECK(phase.try_unbind().has_value());
      CHECK(!static_cast<bool>(*view));
      using_a = action == 2 ? !using_a : using_a;
      CHECK(phase.try_bind(using_a ? *region_a : *region_b).has_value());
    }
    CHECK(phase.constructed_size() == 0);
    check_guards_and_gap(storage_a);
    check_guards_and_gap(storage_b);
  }
  CHECK(phase.try_unbind().has_value());
  CHECK(constructors == destructors && copies == 0);
}

}  // namespace

int main() {
  test_layout_contract();
  test_binding_failures();
  test_lifetime_replay_and_guards();
  test_empty_duplicate_move_and_rebind();
  test_destructor_and_over_alignment();
  test_slices_and_alignment_matrix();
  test_randomized_transitions();
  puts("compiled storage phase tests passed");
}

#else

int main() { return 0; }

#endif
