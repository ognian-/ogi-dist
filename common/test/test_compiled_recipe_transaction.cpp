#ifndef OGI_COMPILED_RECIPE_TRANSACTION
#define OGI_COMPILED_RECIPE_TRANSACTION 0
#endif

#if OGI_COMPILED_RECIPE_TRANSACTION
#include <ogi/experimental/compiled_recipe_transaction.hpp>

#include <stdio.h>
#include <string.h>

#include <ogi/test.hpp>

namespace m = ogi;
namespace x = ogi::experimental;

namespace {

static m::size_t constructors{};
static m::size_t copies{};
static m::size_t destructors{};
static m::size_t closure_calls{};
static int destruction_order[256]{};
static m::size_t destruction_count{};

static void reset_lifetimes() noexcept {
  constructors = 0;
  copies = 0;
  destructors = 0;
  closure_calls = 0;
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
using layout_phase = x::compiled_recipe_transaction<
    x::storage_phase_group<small_value, 2>,
    x::storage_phase_group<wide_value, 1>,
    x::storage_phase_group<small_value, 3>>;
using duplicate_zero_phase = x::compiled_recipe_transaction<
    x::storage_phase_group<small_value, 0>,
    x::storage_phase_group<small_value, 2>,
    x::storage_phase_group<wide_value, 0>,
    x::storage_phase_group<small_value, 1>>;
using empty_phase = x::compiled_recipe_transaction<>;

struct alignas(8192) over_aligned_value {
  int value{};
  explicit over_aligned_value(int input) noexcept : value{input} {
    ++constructors;
  }
  ~over_aligned_value() noexcept { ++destructors; }
};

using over_aligned_phase = x::compiled_recipe_transaction<
    x::storage_phase_group<over_aligned_value, 1>>;
using multiply_overflow_phase = x::compiled_recipe_transaction<
    x::storage_phase_group<small_value, static_cast<m::size_t>(-1)>>;
using align_overflow_phase = x::compiled_recipe_transaction<
    x::storage_phase_group<small_value,
                           static_cast<m::size_t>(-1) / sizeof(small_value)>,
    x::storage_phase_group<wide_value, 1>>;
using add_overflow_phase = x::compiled_recipe_transaction<
    x::storage_phase_group<m::byte, static_cast<m::size_t>(-1)>,
    x::storage_phase_group<m::byte, 1>>;

static_assert(sizeof(layout_phase) == 3 * sizeof(void*));
static_assert(sizeof(layout_phase::construction_access) == sizeof(void*));
static_assert(sizeof(layout_phase::group_view<0>) == 2 * sizeof(void*));
static_assert(sizeof(duplicate_zero_phase) == sizeof(layout_phase));
static_assert(!m::is_constructible_v<layout_phase, const layout_phase&>);
static_assert(m::is_nothrow_constructible_v<layout_phase, layout_phase&&>);

struct throwing_transaction {
  void operator()(layout_phase::construction_access);
};
struct nothrow_transaction {
  void operator()(layout_phase::construction_access) noexcept;
};
static_assert(!m::is_nothrow_invocable_r_v<void, throwing_transaction&,
                                            layout_phase::construction_access>);
static_assert(m::is_nothrow_invocable_r_v<void, nothrow_transaction&,
                                           layout_phase::construction_access>);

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
  CHECK(bytes_are(storage + 80, 48, 0xa5));
  CHECK(bytes_are(storage + 216, 40, 0xa5));
}

template <class Phase>
static auto construct_full(Phase& phase, int salt = 0) noexcept {
  return phase.try_construct(
      [salt](typename Phase::construction_access access) noexcept {
        ++closure_calls;
        auto* first = access.template data<0>();
        auto* middle = access.template data<1>();
        auto* last = access.template data<2>();
        for (m::size_t index = 0; index < Phase::template group_capacity<0>();
             ++index)
          ::new (static_cast<void*>(first + index))
              small_value(salt + static_cast<int>(index));
        for (m::size_t index = 0; index < Phase::template group_capacity<1>();
             ++index)
          ::new (static_cast<void*>(middle + index))
              wide_value(salt + 2 + static_cast<int>(index));
        for (m::size_t index = 0; index < Phase::template group_capacity<2>();
             ++index)
          ::new (static_cast<void*>(last + index))
              small_value(salt + 3 + static_cast<int>(index));
      });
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
                x::compiled_recipe_transaction_errc::arithmetic_overflow);
  constexpr auto align = align_overflow_phase::describe();
  static_assert(!align.has_value());
  constexpr auto add = add_overflow_phase::describe();
  static_assert(!add.has_value());
}

template <m::size_t First, m::size_t Second, m::size_t Third>
static constexpr bool check_small_layout() noexcept {
  using phase = x::compiled_recipe_transaction<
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

static void test_preflight_and_state_machine() {
  alignas(64) m::byte storage[256];
  ::memset(storage, 0xa5, sizeof(storage));
  layout_phase phase{};
  auto rejected = phase.try_construct(
      [](layout_phase::construction_access) noexcept { ++closure_calls; });
  CHECK(!rejected && rejected.error() ==
                         x::compiled_recipe_transaction_errc::invalid_state);
  CHECK(closure_calls == 0);

  auto too_small = m::borrowed_region<>::try_make(storage, 151, 64);
  CHECK(too_small);
  auto insufficient = phase.try_bind(*too_small);
  CHECK(!insufficient && insufficient.error() ==
                           x::compiled_recipe_transaction_errc::insufficient_storage);
  auto misaligned = m::borrowed_region<>::try_make(storage + 1, 200, 1);
  CHECK(misaligned);
  auto bad_alignment = phase.try_bind(*misaligned);
  CHECK(!bad_alignment && bad_alignment.error() ==
                            x::compiled_recipe_transaction_errc::misaligned_storage);
  CHECK(bytes_are(storage, sizeof(storage), 0xa5));

  auto good = m::borrowed_region<>::try_make(storage, sizeof(storage), 64);
  CHECK(good && phase.try_bind(*good));
  CHECK(phase.bound() && !phase.active() && phase.data() == storage);
  CHECK(!phase.try_bind(*good));
  CHECK(!phase.try_view<0>());
  CHECK(!phase.try_recycle());
  reset_lifetimes();
  CHECK(construct_full(phase));
  CHECK(phase.active() && phase.constructed_size() == 6 && closure_calls == 1);
  auto duplicate = phase.try_construct(
      [](layout_phase::construction_access) noexcept { ++closure_calls; });
  CHECK(!duplicate && duplicate.error() ==
                          x::compiled_recipe_transaction_errc::invalid_state);
  CHECK(closure_calls == 1);
  CHECK(phase.try_recycle());
  CHECK(!phase.active() && phase.constructed_size() == 0);
  CHECK(!phase.try_recycle());
  CHECK(phase.try_unbind());
  CHECK(!phase.try_unbind());

  multiply_overflow_phase overflow{};
  CHECK(!overflow.try_bind(*good) && !overflow.bound());
}

static void test_transaction_replay_views_and_guards() {
  alignas(64) m::byte storage[256];
  ::memset(storage, 0xa5, sizeof(storage));
  auto outer = make_region<sizeof(storage), 64>(storage);
  auto slice = outer.try_subregion(64, 152, 64);
  CHECK(slice);
  reset_lifetimes();
  layout_phase phase{};
  CHECK(phase.try_bind(*slice));
  small_value* first_address{};
  auto made = phase.try_construct(
      [&](layout_phase::construction_access access) noexcept {
        ++closure_calls;
        auto* first = access.template data<0>();
        auto* middle = access.template data<1>();
        auto* last = access.template data<2>();
        first_address = first;
        CHECK(reinterpret_cast<m::byte*>(first) == storage + 64);
        CHECK(reinterpret_cast<m::byte*>(middle) == storage + 128);
        CHECK(reinterpret_cast<m::byte*>(last) == storage + 192);
        for (m::size_t index = 0; index < 2; ++index)
          ::new (static_cast<void*>(first + index))
              small_value(static_cast<int>(index));
        ::new (static_cast<void*>(middle)) wide_value(2);
        for (m::size_t index = 0; index < 3; ++index)
          ::new (static_cast<void*>(last + index))
              small_value(static_cast<int>(index + 3));
      });
  CHECK(made && closure_calls == 1 && constructors == 6 && copies == 0);
  auto first_view = phase.try_view<0>();
  auto last_view = phase.try_view<2>();
  CHECK(first_view && first_view->size() == 2 && (*first_view)[1]->value == 1);
  CHECK(last_view && last_view->size() == 3 && (*last_view)[2]->value == 5);
  check_guards_and_gap(storage);

  CHECK(phase.try_recycle());
  CHECK(!static_cast<bool>(*first_view) && !static_cast<bool>(*last_view));
  CHECK(destruction_count == 6 && destructors == 6);
  for (m::size_t index = 0; index < 6; ++index)
    CHECK(destruction_order[index] == static_cast<int>(5 - index));
  check_guards_and_gap(storage);

  CHECK(construct_full(phase, 10));
  auto replay = phase.try_view<0>();
  CHECK(replay && replay->data() == first_address);
  CHECK(phase.try_unbind());
  CHECK(!static_cast<bool>(*replay));
  CHECK(constructors == destructors && copies == 0);
  check_guards_and_gap(storage);
}

static void test_empty_zero_move_and_rebind() {
  empty_phase empty{};
  m::borrowed_region<> empty_region{};
  CHECK(empty.try_bind(empty_region));
  m::size_t empty_calls{};
  CHECK(empty.try_construct(
      [&](empty_phase::construction_access access) noexcept {
        ++empty_calls;
        CHECK(sizeof(access) == sizeof(void*));
      }));
  CHECK(empty_calls == 1 && empty.active() && empty.constructed_size() == 0);
  CHECK(empty.try_recycle() && empty.try_unbind());

  alignas(64) m::byte first_storage[128]{};
  alignas(64) m::byte second_storage[128]{};
  auto first_region = make_region<sizeof(first_storage), 64>(first_storage);
  auto second_region = make_region<sizeof(second_storage), 64>(second_storage);
  reset_lifetimes();
  duplicate_zero_phase phase{};
  CHECK(phase.try_bind(first_region));
  CHECK(phase.try_construct(
      [](duplicate_zero_phase::construction_access access) noexcept {
        ++closure_calls;
        CHECK(access.template data<0>() == nullptr);
        CHECK(access.template data<2>() == nullptr);
        auto* first = access.template data<1>();
        auto* last = access.template data<3>();
        CHECK(reinterpret_cast<m::byte*>(last) ==
              reinterpret_cast<m::byte*>(first) + 16);
        ::new (static_cast<void*>(first)) small_value(1);
        ::new (static_cast<void*>(first + 1)) small_value(2);
        ::new (static_cast<void*>(last)) small_value(3);
      }));
  auto stale = phase.try_view<1>();
  auto zero = phase.try_view<0>();
  CHECK(zero && zero->size() == 0 && zero->data() == nullptr);
  duplicate_zero_phase moved{static_cast<duplicate_zero_phase&&>(phase)};
  CHECK(!phase.bound() && moved.bound() && moved.active());
  CHECK(!static_cast<bool>(*stale) && !static_cast<bool>(*zero));
  auto moved_view = moved.try_view<3>();

  duplicate_zero_phase destination{};
  CHECK(destination.try_bind(second_region));
  CHECK(destination.try_construct(
      [](duplicate_zero_phase::construction_access access) noexcept {
        auto* first = access.template data<1>();
        auto* last = access.template data<3>();
        ::new (static_cast<void*>(first)) small_value(40);
        ::new (static_cast<void*>(first + 1)) small_value(41);
        ::new (static_cast<void*>(last)) small_value(42);
      }));
  auto destination_view = destination.try_view<1>();
  destination = static_cast<duplicate_zero_phase&&>(moved);
  CHECK(!moved.bound() && destination.bound() && destination.active());
  CHECK(!static_cast<bool>(*moved_view));
  CHECK(!static_cast<bool>(*destination_view));
  CHECK(destination.try_unbind());
  CHECK(destination.try_bind(second_region));
  small_value* rebound{};
  CHECK(destination.try_construct(
      [&](duplicate_zero_phase::construction_access access) noexcept {
        rebound = access.template data<1>();
        auto* last = access.template data<3>();
        ::new (static_cast<void*>(rebound)) small_value(50);
        ::new (static_cast<void*>(rebound + 1)) small_value(51);
        ::new (static_cast<void*>(last)) small_value(52);
      }));
  CHECK(reinterpret_cast<m::byte*>(rebound) == second_storage);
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
    CHECK(construct_full(phase));
  }
  CHECK(constructors == 6 && destructors == 6 && copies == 0);

  alignas(8192) m::byte wide_storage[8192]{};
  auto wide_region = m::borrowed_region<>::try_make(
      wide_storage, sizeof(wide_storage), 8192);
  CHECK(wide_region);
  over_aligned_phase over{};
  CHECK(over.try_bind(*wide_region));
  over_aligned_value* value{};
  CHECK(over.try_construct(
      [&](over_aligned_phase::construction_access access) noexcept {
        value = access.template data<0>();
        ::new (static_cast<void*>(value)) over_aligned_value(17);
      }));
  CHECK(value->value == 17 && reinterpret_cast<m::uintptr_t>(value) % 8192 == 0);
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
  layout_phase first{};
  layout_phase second{};
  CHECK(first.try_bind(*left) && second.try_bind(*right));
  CHECK(construct_full(first, 20) && construct_full(second, 30));
  auto a = first.try_view<0>();
  auto b = second.try_view<0>();
  CHECK(a && b && a->data() != b->data());
  CHECK(first.try_unbind() && second.try_unbind());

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

static void test_randomized_full_lifecycles() {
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
    CHECK(construct_full(phase, static_cast<int>(iteration * 8)));
    auto view = phase.try_view<static_cast<m::size_t>(2)>();
    CHECK(view && view->size() == 3);
    auto action = random_next() & 3;
    if (action == 0) {
      CHECK(phase.try_recycle());
    } else if (action == 1) {
      layout_phase moved{static_cast<layout_phase&&>(phase)};
      CHECK(!phase.bound() && moved.bound() && moved.active());
      CHECK(!static_cast<bool>(*view));
      CHECK(moved.try_recycle());
      phase = static_cast<layout_phase&&>(moved);
      CHECK(phase.bound() && !phase.active() && !moved.bound());
    } else {
      CHECK(phase.try_unbind());
      if (action == 2) using_a = !using_a;
      CHECK(phase.try_bind(using_a ? *region_a : *region_b));
    }
    CHECK(!static_cast<bool>(*view));
    CHECK(phase.bound() && !phase.active() && phase.constructed_size() == 0);
    check_guards_and_gap(storage_a);
    check_guards_and_gap(storage_b);
  }
  CHECK(phase.try_unbind());
  CHECK(constructors == destructors && copies == 0);
}

}  // namespace

int main() {
  test_layout_contract();
  test_preflight_and_state_machine();
  test_transaction_replay_views_and_guards();
  test_empty_zero_move_and_rebind();
  test_scope_overalignment_and_slices();
  test_randomized_full_lifecycles();
  return ogi::test::report("compiled recipe transaction");
}

#else

int main() { return 0; }

#endif
