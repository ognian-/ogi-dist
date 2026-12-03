#ifndef OGI_COMPILED_MOTIF_TRANSACTION
#define OGI_COMPILED_MOTIF_TRANSACTION 0
#endif

#if OGI_COMPILED_MOTIF_TRANSACTION
#include <ogi/experimental/compiled_motif_transaction.hpp>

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
static int destruction_order[64]{};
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
      destruction_order[destruction_count] = value;
    ++destruction_count;
    ++destructors;
  }
};

using small_value = tracked<8, 8>;
using wide_value = tracked<64, 64>;
using layout_phase = x::compiled_motif_transaction<
    x::storage_group<small_value, 2>,
    x::storage_repeat<3, x::storage_group<small_value, 1>,
                      x::storage_group<wide_value, 1>>,
    x::storage_group<small_value, 3>>;
using duplicate_zero_phase = x::compiled_motif_transaction<
    x::storage_repeat<2, x::storage_group<small_value, 0>,
                      x::storage_group<small_value, 1>>,
    x::storage_group<wide_value, 0>, x::storage_group<small_value, 1>>;
using zero_repeat_phase = x::compiled_motif_transaction<
    x::storage_repeat<0,
                      x::storage_group<small_value,
                                       static_cast<m::size_t>(-1)>>,
    x::storage_group<small_value, 1>>;
using empty_phase = x::compiled_motif_transaction<>;

struct alignas(8192) over_aligned_value {
  int value{};
  explicit over_aligned_value(int input) noexcept : value{input} {
    ++constructors;
  }
  ~over_aligned_value() noexcept { ++destructors; }
};

using over_aligned_phase =
    x::compiled_motif_transaction<x::storage_group<over_aligned_value, 1>>;
using member_overflow_phase = x::compiled_motif_transaction<
    x::storage_repeat<2, x::storage_group<small_value,
                                          static_cast<m::size_t>(-1)>>>;
using group_overflow_phase = x::compiled_motif_transaction<
    x::storage_repeat<static_cast<m::size_t>(-1),
                      x::storage_group<small_value, 0>,
                      x::storage_group<wide_value, 0>>>;
using alignment_overflow_phase = x::compiled_motif_transaction<
    x::storage_group<m::byte, static_cast<m::size_t>(-1) - 31>,
    x::storage_group<wide_value, 1>>;
using add_overflow_phase = x::compiled_motif_transaction<
    x::storage_group<m::byte, static_cast<m::size_t>(-1)>,
    x::storage_group<m::byte, 1>>;

static_assert(sizeof(layout_phase) == 3 * sizeof(void*));
static_assert(sizeof(layout_phase::construction_access) == sizeof(void*));
static_assert(sizeof(layout_phase::group_view<0>) == 2 * sizeof(void*));
static_assert(sizeof(layout_phase::motif_view<1, 0>) == 3 * sizeof(void*));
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

static auto construct_full(layout_phase& phase, int salt = 0) noexcept {
  return phase.try_construct(
      [salt](layout_phase::construction_access access) noexcept {
        ++closure_calls;
        int value = salt;
        auto* prefix = access.template group_data<0>();
        for (m::size_t index = 0; index < 2; ++index)
          ::new (static_cast<void*>(prefix + index)) small_value(value++);
        for (m::size_t block = 0; block < 3; ++block) {
          ::new (static_cast<void*>(access.template motif_data<1, 0>(block)))
              small_value(value++);
          ::new (static_cast<void*>(access.template motif_data<1, 1>(block)))
              wide_value(value++);
        }
        auto* suffix = access.template group_data<2>();
        for (m::size_t index = 0; index < 3; ++index)
          ::new (static_cast<void*>(suffix + index)) small_value(value++);
      });
}

template <m::size_t Small, m::size_t Wide, m::size_t Repetitions>
static constexpr bool check_small_motif() noexcept {
  using phase = x::compiled_motif_transaction<x::storage_repeat<
      Repetitions, x::storage_group<m::uint8_t, Small>,
      x::storage_group<m::uint32_t, Wide>>>;
  constexpr auto actual = phase::describe();
  if (!actual) return false;
  if constexpr (Repetitions == 0) {
    return actual->segment_count == 1 && actual->group_count == 0 &&
           actual->repeat_block_count == 0 && actual->object_count == 0 &&
           actual->required_bytes == 0 && actual->alignment == 1;
  } else {
    m::size_t cursor = Small;
    m::size_t wide_offset = cursor;
    if constexpr (Wide != 0) {
      cursor = (cursor + 3) & ~m::size_t{3};
      wide_offset = cursor;
      cursor += Wide * 4;
    }
    auto alignment = Wide != 0 ? 4 : (Small != 0 ? 1 : 1);
    auto stride = (cursor + alignment - 1) & ~(alignment - 1);
    auto required = cursor + (Repetitions - 1) * stride;
    return phase::template motif_member_offset<0, 0>() == 0 &&
           phase::template motif_member_offset<0, 1>() == wide_offset &&
           phase::template motif_stride<0>() == stride &&
           actual->group_count == 2 * Repetitions &&
           actual->repeat_block_count == Repetitions &&
           actual->object_count == (Small + Wide) * Repetitions &&
           actual->object_bytes == (Small + Wide * 4) * Repetitions &&
           actual->required_bytes == required &&
           actual->alignment_padding_bytes ==
               required - actual->object_bytes &&
           actual->alignment == alignment;
  }
}

template <m::size_t... Indices>
static constexpr bool check_small_motifs(m::index_sequence<Indices...>) {
  return (check_small_motif<Indices & 3, (Indices >> 2) & 3,
                            (Indices >> 4) & 3>() &&
          ...);
}
static_assert(check_small_motifs(m::make_index_sequence<64>{}));

static void test_layout_contract() {
  constexpr auto layout = layout_phase::describe();
  static_assert(layout.has_value());
  static_assert(layout->segment_count == 3);
  static_assert(layout->group_count == 8);
  static_assert(layout->repeat_block_count == 3);
  static_assert(layout->object_count == 11);
  static_assert(layout->object_bytes == 256);
  static_assert(layout->required_bytes == 472);
  static_assert(layout->alignment_padding_bytes == 216);
  static_assert(layout->alignment == 64);
  static_assert(layout_phase::segment_offset<0>() == 0);
  static_assert(layout_phase::segment_offset<1>() == 64);
  static_assert(layout_phase::segment_offset<2>() == 448);
  static_assert(layout_phase::group_capacity<0>() == 2);
  static_assert(layout_phase::repeat_count<1>() == 3);
  static_assert(layout_phase::motif_member_count<1>() == 2);
  static_assert(layout_phase::motif_member_capacity<1, 0>() == 1);
  static_assert(layout_phase::motif_member_capacity<1, 1>() == 1);
  static_assert(layout_phase::motif_member_offset<1, 0>() == 0);
  static_assert(layout_phase::motif_member_offset<1, 1>() == 64);
  static_assert(layout_phase::motif_stride<1>() == 128);

  constexpr auto duplicate = duplicate_zero_phase::describe();
  static_assert(duplicate.has_value());
  static_assert(duplicate->segment_count == 3);
  static_assert(duplicate->group_count == 6);
  static_assert(duplicate->repeat_block_count == 2);
  static_assert(duplicate->object_count == 3);
  static_assert(duplicate->required_bytes == 24);
  static_assert(duplicate->alignment == 8);

  constexpr auto zero_repeat = zero_repeat_phase::describe();
  static_assert(zero_repeat.has_value());
  static_assert(zero_repeat->segment_count == 2);
  static_assert(zero_repeat->group_count == 1);
  static_assert(zero_repeat->repeat_block_count == 0);
  static_assert(zero_repeat->object_count == 1);
  static_assert(zero_repeat->required_bytes == 8);

  constexpr auto empty = empty_phase::describe();
  static_assert(empty.has_value());
  static_assert(empty->segment_count == 0 && empty->group_count == 0);
  static_assert(empty->required_bytes == 0 && empty->alignment == 1);

  constexpr auto over = over_aligned_phase::describe();
  static_assert(over.has_value());
  static_assert(over->required_bytes == 8192 && over->alignment == 8192);

  static_assert(!member_overflow_phase::describe().has_value());
  static_assert(!group_overflow_phase::describe().has_value());
  static_assert(!alignment_overflow_phase::describe().has_value());
  static_assert(!add_overflow_phase::describe().has_value());
  static_assert(member_overflow_phase::describe().error() ==
                x::compiled_motif_transaction_errc::arithmetic_overflow);
}

static void test_state_access_views_and_reverse_destruction() {
  alignas(64) m::byte storage[640];
  ::memset(storage, 0xa5, sizeof(storage));
  layout_phase phase{};
  auto rejected = phase.try_construct(
      [](layout_phase::construction_access) noexcept { ++closure_calls; });
  CHECK(!rejected && rejected.error() ==
                         x::compiled_motif_transaction_errc::invalid_state);
  CHECK(closure_calls == 0);

  auto too_small = m::borrowed_region<>::try_make(storage, 471, 64);
  CHECK(too_small);
  CHECK(!phase.try_bind(*too_small));
  auto misaligned = m::borrowed_region<>::try_make(storage + 1, 600, 1);
  CHECK(misaligned);
  auto bad_alignment = phase.try_bind(*misaligned);
  CHECK(!bad_alignment && bad_alignment.error() ==
                            x::compiled_motif_transaction_errc::misaligned_storage);
  CHECK(bytes_are(storage, sizeof(storage), 0xa5));

  auto region = m::borrowed_region<>::try_make(storage, sizeof(storage), 64);
  CHECK(region && phase.try_bind(*region));
  CHECK(phase.bound() && !phase.active() && phase.data() == storage);
  CHECK(!phase.try_bind(*region));
  CHECK((!phase.try_group_view<0>() && !phase.try_motif_view<1, 0>(0)));
  CHECK(!phase.try_recycle());

  reset_lifetimes();
  CHECK(construct_full(phase));
  CHECK(phase.active() && phase.constructed_size() == 11);
  CHECK(closure_calls == 1 && constructors == 11 && copies == 0);
  auto duplicate = phase.try_construct(
      [](layout_phase::construction_access) noexcept { ++closure_calls; });
  CHECK(!duplicate && closure_calls == 1);

  auto prefix = phase.try_group_view<0>();
  auto middle = phase.try_motif_view<1, 1>(2);
  auto suffix = phase.try_group_view<2>();
  CHECK(prefix && middle && suffix);
  CHECK(prefix->size() == 2 && (*prefix)[0]->value == 0 &&
        (*prefix)[1]->value == 1);
  CHECK(middle->block_count() == 3 && middle->block_index() == 2 &&
        middle->size() == 1 && (*middle)[0]->value == 7);
  CHECK(suffix->size() == 3 && (*suffix)[2]->value == 10);
  CHECK(reinterpret_cast<m::byte*>(prefix->data()) == storage);
  CHECK(reinterpret_cast<m::byte*>(middle->data()) == storage + 384);
  CHECK(reinterpret_cast<m::byte*>(suffix->data()) == storage + 448);

  auto first_address = prefix->data();
  CHECK(phase.try_recycle());
  CHECK(!static_cast<bool>(*prefix) && !static_cast<bool>(*middle) &&
        !static_cast<bool>(*suffix));
  CHECK(destructors == 11 && destruction_count == 11);
  for (int index = 0; index < 11; ++index)
    CHECK(destruction_order[index] == 10 - index);
  CHECK(construct_full(phase, 20));
  auto replay = phase.try_group_view<0>();
  CHECK(replay && replay->data() == first_address);
  CHECK(phase.try_unbind());
  CHECK(!phase.bound() && !static_cast<bool>(*replay));
  CHECK(constructors == destructors && copies == 0);
  CHECK(bytes_are(storage + 16, 48, 0xa5));
  CHECK(bytes_are(storage + 72, 56, 0xa5));
  CHECK(bytes_are(storage + 200, 56, 0xa5));
  CHECK(bytes_are(storage + 328, 56, 0xa5));
  CHECK(bytes_are(storage + 472, sizeof(storage) - 472, 0xa5));
}

static void test_zero_empty_moves_scope_and_slices() {
  alignas(64) m::byte storage[1024];
  ::memset(storage, 0xa5, sizeof(storage));
  auto root = make_region<sizeof(storage), 64>(storage);
  auto left = root.try_subregion(0, 472, 64);
  auto right = root.try_subregion(512, 472, 64);
  CHECK(left && right);
  m::borrowed_region<storage_tag> regions[2]{*left, *right};
  CHECK(m::validate_non_overlapping_regions(regions, 2));
  regions[1] = *left;
  CHECK(!m::validate_non_overlapping_regions(regions, 2));

  reset_lifetimes();
  layout_phase source{};
  CHECK(source.try_bind(*left) && construct_full(source, 30));
  auto stale = source.try_motif_view<1, 0>(1);
  CHECK(stale && (*stale)[0]->value == 34);
  layout_phase moved{static_cast<layout_phase&&>(source)};
  CHECK(!source.bound() && moved.active() && !static_cast<bool>(*stale));

  layout_phase target{};
  CHECK(target.try_bind(*right) && construct_full(target, 50));
  auto target_stale = target.try_group_view<2>();
  target = static_cast<layout_phase&&>(moved);
  CHECK(!moved.bound() && target.active() && !static_cast<bool>(*target_stale));
  CHECK(target.try_unbind());
  CHECK(constructors == destructors && copies == 0);

  {
    layout_phase scoped{};
    CHECK(scoped.try_bind(*left));
    CHECK(construct_full(scoped, 70));
  }
  CHECK(constructors == destructors);

  duplicate_zero_phase duplicate{};
  auto duplicate_region = m::borrowed_region<>::try_make(storage, 24, 8);
  CHECK(duplicate_region && duplicate.try_bind(*duplicate_region));
  CHECK((duplicate.try_construct(
      [](duplicate_zero_phase::construction_access access) noexcept {
        CHECK((access.template motif_data<0, 0>(0) == nullptr));
        for (m::size_t block = 0; block < 2; ++block)
          ::new (static_cast<void*>(access.template motif_data<0, 1>(block)))
              small_value(static_cast<int>(block));
        CHECK(access.template group_data<1>() == nullptr);
        ::new (static_cast<void*>(access.template group_data<2>()))
            small_value(2);
      })));
  CHECK(duplicate.try_unbind());

  zero_repeat_phase zero{};
  auto zero_region = m::borrowed_region<>::try_make(storage, 8, 8);
  CHECK(zero_region && zero.try_bind(*zero_region));
  CHECK((zero.try_construct(
      [](zero_repeat_phase::construction_access access) noexcept {
        CHECK((access.template motif_data<0, 0>(0) == nullptr));
        ::new (static_cast<void*>(access.template group_data<1>()))
            small_value(9);
      })));
  CHECK(zero.try_unbind());

  empty_phase empty{};
  CHECK(empty.try_bind(root));
  CHECK(empty.try_construct([](empty_phase::construction_access) noexcept {
    ++closure_calls;
  }));
  CHECK(empty.active() && empty.constructed_size() == 0);
  CHECK(empty.try_recycle() && empty.try_unbind());
}

static void test_overalignment_and_randomized_lifecycles() {
  alignas(8192) m::byte over_storage[8192];
  auto over_region = m::borrowed_region<>::try_make(
      over_storage, sizeof(over_storage), 8192);
  CHECK(over_region);
  reset_lifetimes();
  {
    over_aligned_phase phase{};
    CHECK(phase.try_bind(*over_region));
    CHECK(phase.try_construct(
        [](over_aligned_phase::construction_access access) noexcept {
          ::new (static_cast<void*>(access.template group_data<0>()))
              over_aligned_value(7);
        }));
  }
  CHECK(constructors == 1 && destructors == 1);

  alignas(64) m::byte storage_a[512];
  alignas(64) m::byte storage_b[512];
  auto region_a = m::borrowed_region<>::try_make(storage_a, sizeof(storage_a), 64);
  auto region_b = m::borrowed_region<>::try_make(storage_b, sizeof(storage_b), 64);
  CHECK(region_a && region_b);
  reset_lifetimes();
  layout_phase phase{};
  CHECK(phase.try_bind(*region_a));
  bool using_a = true;
  m::uint64_t state = 0x9e3779b97f4a7c15ULL;
  for (m::size_t iteration = 0; iteration < 10000; ++iteration) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    CHECK(construct_full(phase, static_cast<int>(iteration & 0x3fff)));
    auto view = phase.try_motif_view<1, 1>(state % 3);
    CHECK(view && view->data() != nullptr);
    auto action = static_cast<unsigned>((state >> 32) & 3);
    if (action == 0) {
      CHECK(phase.try_recycle());
    } else if (action == 1) {
      layout_phase moved{static_cast<layout_phase&&>(phase)};
      CHECK(!phase.bound() && moved.active() && !static_cast<bool>(*view));
      CHECK(moved.try_recycle());
      phase = static_cast<layout_phase&&>(moved);
    } else {
      CHECK(phase.try_unbind());
      if (action == 2) using_a = !using_a;
      CHECK(phase.try_bind(using_a ? *region_a : *region_b));
    }
    CHECK(!static_cast<bool>(*view));
    CHECK(phase.bound() && !phase.active() && phase.constructed_size() == 0);
  }
  CHECK(phase.try_unbind());
  CHECK(constructors == destructors && copies == 0);
}

}  // namespace

int main() {
  test_layout_contract();
  test_state_access_views_and_reverse_destruction();
  test_zero_empty_moves_scope_and_slices();
  test_overalignment_and_randomized_lifecycles();
  return ogi::test::report("compiled motif transaction");
}

#else

int main() { return 0; }

#endif
