#include <ogi/memory.hpp>
#include <ogi/chain.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/test.hpp>

using page_alloc_t = ogi::page_allocator<32, 14>;
using default_ca_t = ogi::chain_allocator<page_alloc_t>;
using no_slab_ca_t =
    ogi::chain_allocator<page_alloc_t, ogi::chain_allocator_no_slab_policy>;
using slab_ca_t =
    ogi::chain_allocator<page_alloc_t, ogi::chain_allocator_slab_policy>;

struct align32_slab_policy {
  static constexpr bool enable_slabs = true;
  static constexpr ogi::size_t slot_alignment_bytes = 32;
  static constexpr ogi::size_t max_slot_bytes = 64 * 1024;
  static constexpr ogi::size_t min_slots_per_page = 4;
};
using align32_slab_ca_t =
    ogi::chain_allocator<page_alloc_t, align32_slab_policy>;

struct max1000_slab_policy {
  static constexpr bool enable_slabs = true;
  static constexpr ogi::size_t slot_alignment_bytes = 16;
  static constexpr ogi::size_t max_slot_bytes = 1000;
  static constexpr ogi::size_t min_slots_per_page = 4;
};
using max1000_slab_ca_t =
    ogi::chain_allocator<page_alloc_t, max1000_slab_policy>;

using tiny_page_alloc_t = ogi::page_allocator<16, 6>;
using tiny_slab_ca_t =
    ogi::chain_allocator<tiny_page_alloc_t, ogi::chain_allocator_slab_policy>;

using wrap_page_alloc_t = ogi::page_allocator<16, 7>;
using wrap_slab_ca_t =
    ogi::chain_allocator<wrap_page_alloc_t, ogi::chain_allocator_slab_policy>;

using stress_page_alloc_t = ogi::page_allocator<21, 12>;
using stress_slab_ca_t =
    ogi::chain_allocator<stress_page_alloc_t, ogi::chain_allocator_slab_policy>;
using capacity_page_alloc_t = ogi::page_allocator<19, 12>;
using capacity_slab_ca_t =
    ogi::chain_allocator<capacity_page_alloc_t,
                         ogi::chain_allocator_slab_policy>;
using huge_page_alloc_t = ogi::page_allocator<40, 21>;
using huge_slab_ca_t =
    ogi::chain_allocator<huge_page_alloc_t, ogi::chain_allocator_slab_policy>;

static_assert(ogi::ChainAllocator<default_ca_t>);
static_assert(ogi::ChainAllocator<no_slab_ca_t>);
static_assert(ogi::ChainAllocator<slab_ca_t>);
static_assert(default_ca_t::allocation_granularity == page_alloc_t::page_size);
static_assert(default_ca_t::max_allocation_request_bytes ==
              no_slab_ca_t::max_allocation_request_bytes);
static_assert(default_ca_t::max_allocation_request_bytes ==
              slab_ca_t::max_allocation_request_bytes);

namespace {

constexpr ogi::size_t max_size(ogi::size_t a, ogi::size_t b) noexcept {
  return a > b ? a : b;
}

constexpr ogi::size_t align_up(ogi::size_t v, ogi::size_t alignment) noexcept {
  auto rem = v % alignment;
  return rem == 0 ? v : v + (alignment - rem);
}

template <class CA>
struct ca_env32 {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<page_alloc_t> pa_meta;
  page_alloc_t pa;
  ogi::test::metadata_buffer<CA> ca_meta;
  CA ca;

  ca_env32() noexcept
      : region{ogi::size_t{1} << 32},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

template <class PA, class CA>
struct ca_env {
  ogi::mapped_region<PA::bits> region;
  ogi::test::metadata_buffer<PA> pa_meta;
  PA pa;
  ogi::test::metadata_buffer<CA> ca_meta;
  CA ca;

  ca_env() noexcept
      : region{ogi::size_t{1} << PA::bits},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

static bool child_fails_with_stderr_contains(void (*fn)(), char const* label,
                                             char const* needle) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) {
    fprintf(stderr, "FAIL: %s pipe failed\n", label);
    return false;
  }

  pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    fprintf(stderr, "FAIL: %s fork failed\n", label);
    return false;
  }
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[1]);
    fn();
    _exit(0);
  }

  ::close(pipefd[1]);
  char buf[8192];
  ogi::size_t used = 0;
  bool stderr_truncated = false;
  for (;;) {
    char chunk[1024];
    auto n = ::read(pipefd[0], chunk, sizeof(chunk));
    if (n <= 0) break;
    auto got = static_cast<ogi::size_t>(n);
    auto available = sizeof(buf) - 1 - used;
    auto to_copy = got < available ? got : available;
    if (to_copy != 0) {
      ::memcpy(buf + used, chunk, to_copy);
      used += to_copy;
    }
    if (to_copy != got) stderr_truncated = true;
  }
  ::close(pipefd[0]);
  buf[used] = 0;

  int status = 0;
  pid_t got = ::waitpid(pid, &status, 0);
  if (got != pid) {
    fprintf(stderr, "FAIL: %s waitpid failed\n", label);
    return false;
  }
  bool failed =
      WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0);
  if (!failed) {
    fprintf(stderr, "FAIL: %s child unexpectedly succeeded (status=0x%x)\n",
            label, status);
    return false;
  }
  if (::strstr(buf, needle) == nullptr) {
    fprintf(stderr,
            "FAIL: %s missing diagnostic containing '%s'; stderr%s: %s\n",
            label, needle, stderr_truncated ? " (truncated)" : "", buf);
    return false;
  }
  return true;
}

static bool child_exits_by_signal(void (*fn)(), char const* label) {
  pid_t pid = ::fork();
  if (pid < 0) {
    fprintf(stderr, "FAIL: %s fork failed\n", label);
    return false;
  }
  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  pid_t got = ::waitpid(pid, &status, 0);
  if (got != pid) {
    fprintf(stderr, "FAIL: %s waitpid failed\n", label);
    return false;
  }
  if (WIFSIGNALED(status)) return true;
  fprintf(stderr, "FAIL: %s child did not die by signal (status=0x%x)\n", label,
          status);
  return false;
}

static void child_hard_slab_only_rejects_non_slab_request() {
  ca_env32<slab_ca_t> env;
  (void)env.ca.allocate(
      static_cast<slab_ca_t::size_type>(page_alloc_t::page_size),
      ogi::chain_allocation_policy::slab_only);
}

#if OGI_CHAIN_ALLOCATOR_DEBUG
static void child_double_free_slab_slot() {
  ca_env32<slab_ca_t> env;
  auto a = env.ca.allocate(1);
  auto b = env.ca.allocate(1);
  (void)b;
  env.ca.deallocate(a.data, a.count);
  env.ca.deallocate(a.data, a.count);
}

static void child_free_never_handed_out_slab_slot() {
  ca_env32<slab_ca_t> env;
  auto seg = env.ca.allocate(1);
  env.ca.deallocate(seg.data + seg.count, seg.count);
}

static void child_cross_slot_slab_free() {
  ca_env32<slab_ca_t> env;
  auto a = env.ca.allocate(1);
  auto b = env.ca.allocate(1);
  (void)b;
  env.ca.deallocate(a.data + 16, 32);
}

static void child_overlapping_free_after_promotion() {
  ca_env32<slab_ca_t> env;
  auto seg = env.ca.allocate(1);
  env.ca.deallocate(seg.data + 16, 16);
  env.ca.deallocate(seg.data + 16, 16);
}

static void child_debug_interval_capacity_exhaustion() {
  ca_env<capacity_page_alloc_t, capacity_slab_ca_t> env;
  constexpr auto cap = capacity_slab_ca_t::debug_interval_capacity_limit();
  for (ogi::size_t i = 0; i <= cap; ++i) {
    auto seg = env.ca.allocate(1);
    (void)seg;
  }
}
#endif

#if defined(OGI_ASAN)
static void child_asan_use_after_whole_slot_free() {
  ca_env32<slab_ca_t> env;
  auto freed = env.ca.allocate(1);
  auto live = env.ca.allocate(1);
  (void)live;
  env.ca.deallocate(freed.data, freed.count);
  freed.data[sizeof(slab_ca_t::size_type)] = ogi::byte{0x5a};
}

static void child_asan_use_after_promoted_partial_free() {
  ca_env32<slab_ca_t> env;
  auto seg = env.ca.allocate(33);
  env.ca.deallocate(seg.data + 16, 16);
  seg.data[16] = ogi::byte{0xa5};
}
#endif

template <class CA>
consteval ogi::size_t expected_metadata_size() {
  using PA = page_alloc_t;
  using page_t = typename PA::page_t;
  using size_type = typename CA::size_type;
  using counter_t = decltype(ogi::detail::uint_for_bits<PA::page_shift + 1>());

  enum class page_kind : ogi::uint8_t { empty_page, large_page, slab_page };
  struct page_info_shell {
    page_kind kind;
    ogi::uint16_t class_index;
    page_t prev_partial;
    page_t next_partial;
    size_type free_head;
    size_type next_uninit;
    size_type usable_end;
  };

  constexpr ogi::size_t num_pages = ogi::size_t{1}
                                    << (PA::bits - PA::page_shift);
  auto counter_size = num_pages * sizeof(counter_t);
  auto page_info_offset = align_up(counter_size, alignof(page_info_shell));
  auto page_info_end = page_info_offset + num_pages * sizeof(page_info_shell);

#if OGI_CHAIN_ALLOCATOR_DEBUG
  struct debug_state_shell {
    ogi::size_t interval_count;
    ogi::size_t total_requested_bytes;
    ogi::size_t total_actual_bytes;
    ogi::size_t total_trimmed_bytes;
    ogi::size_t current_live_actual_bytes;
    ogi::size_t current_live_slack_estimate;
  };
  struct debug_interval_shell {
    size_type lo;
    size_type hi;
    size_type requested_bytes;
    size_type slack_bytes;
  };
#ifndef OGI_CHAIN_ALLOCATOR_DEBUG_INTERVALS_PER_PAGE
  constexpr ogi::size_t intervals_per_page = 8;
#else
  constexpr ogi::size_t intervals_per_page =
      OGI_CHAIN_ALLOCATOR_DEBUG_INTERVALS_PER_PAGE;
#endif
#ifndef OGI_CHAIN_ALLOCATOR_DEBUG_MIN_INTERVALS
  constexpr ogi::size_t min_intervals = 4096;
#else
  constexpr ogi::size_t min_intervals = OGI_CHAIN_ALLOCATOR_DEBUG_MIN_INTERVALS;
#endif
#ifndef OGI_CHAIN_ALLOCATOR_DEBUG_INTERVAL_CAPACITY
  constexpr ogi::size_t interval_capacity =
      max_size(num_pages * intervals_per_page, min_intervals);
#else
  constexpr ogi::size_t interval_capacity =
      OGI_CHAIN_ALLOCATOR_DEBUG_INTERVAL_CAPACITY;
#endif
  auto debug_state_offset = align_up(page_info_end, alignof(debug_state_shell));
  auto debug_intervals_offset =
      align_up(debug_state_offset + sizeof(debug_state_shell),
               alignof(debug_interval_shell));
  auto end =
      debug_intervals_offset + interval_capacity * sizeof(debug_interval_shell);
  constexpr auto alignment = max_size(
      max_size(alignof(counter_t), alignof(page_info_shell)),
      max_size(alignof(debug_state_shell), alignof(debug_interval_shell)));
#else
  auto end = page_info_end;
  constexpr auto alignment = max_size(
      max_size(alignof(counter_t), alignof(page_info_shell)), alignof(page_t));
#endif
  return align_up(end, alignment);
}

}  // namespace

static void test_policy_flags() {
  CHECK(default_ca_t::debug_slab_enabled());
  CHECK(default_ca_t::debug_slab_class_count() ==
        slab_ca_t::debug_slab_class_count());
  CHECK(default_ca_t::debug_slab_max_slot_bytes() ==
        slab_ca_t::debug_slab_max_slot_bytes());

  CHECK(!no_slab_ca_t::debug_slab_enabled());
  CHECK(no_slab_ca_t::debug_slab_class_count() == 0);
  CHECK(no_slab_ca_t::debug_slab_max_slot_bytes() == 0);

  CHECK(slab_ca_t::debug_slab_enabled());
  CHECK(slab_ca_t::debug_slab_slot_alignment() == 16);
  CHECK(slab_ca_t::debug_slab_min_slot_bytes() == 32);
  CHECK(slab_ca_t::debug_slab_max_slot_bytes() == 4096);

  CHECK(!tiny_slab_ca_t::debug_slab_enabled());
  CHECK(tiny_slab_ca_t::debug_slab_class_count() == 0);
  CHECK(tiny_slab_ca_t::debug_slab_max_slot_bytes() == 0);

  printf("  policy_flags: ok\n");
}

static void test_class_table() {
  constexpr ogi::size_t expected[] = {32,   48,   64,   96,   128,
                                      192,  256,  384,  512,  768,
                                      1024, 1536, 2048, 3072, 4096};
  constexpr ogi::size_t n = sizeof(expected) / sizeof(expected[0]);

  CHECK(slab_ca_t::debug_slab_class_count() == n);
  for (ogi::size_t i = 0; i < n; ++i)
    CHECK(slab_ca_t::debug_slab_class_size(i) == expected[i]);
  CHECK(slab_ca_t::debug_slab_class_size(n) == 0);

  CHECK(slab_ca_t::debug_slab_class_index_for(0) == 0);
  CHECK(slab_ca_t::debug_slab_class_index_for(1) == 0);
  CHECK(slab_ca_t::debug_slab_class_index_for(slab_ca_t::min_hole_size - 1) ==
        0);
  CHECK(slab_ca_t::debug_slab_class_index_for(32) == 0);
  CHECK(slab_ca_t::debug_slab_class_index_for(33) == 1);
  CHECK(slab_ca_t::debug_slab_class_index_for(4096) == n - 1);
  CHECK(slab_ca_t::debug_slab_class_index_for(4097) == n);

  CHECK(slab_ca_t::debug_floor_to_multiple(page_alloc_t::page_size, 48) ==
        16368);
  CHECK(slab_ca_t::debug_ceil_to_multiple(page_alloc_t::page_size, 48) ==
        16416);

  CHECK(max1000_slab_ca_t::debug_slab_enabled());
  CHECK(max1000_slab_ca_t::debug_slab_max_slot_bytes() == 768);
  CHECK(max1000_slab_ca_t::debug_slab_class_count() == 10);
  CHECK(max1000_slab_ca_t::debug_slab_class_index_for(768) == 9);
  CHECK(max1000_slab_ca_t::debug_slab_class_index_for(769) == 10);

  constexpr ogi::size_t expected32[] = {32,  64,  96,   128,  192,  256,  384,
                                        512, 768, 1024, 1536, 2048, 3072, 4096};
  constexpr ogi::size_t n32 = sizeof(expected32) / sizeof(expected32[0]);
  CHECK(align32_slab_ca_t::debug_slab_enabled());
  CHECK(align32_slab_ca_t::debug_slab_slot_alignment() == 32);
  CHECK(align32_slab_ca_t::debug_slab_class_count() == n32);
  CHECK(align32_slab_ca_t::debug_slab_max_slot_bytes() == 4096);
  for (ogi::size_t i = 0; i < n32; ++i) {
    auto sz = align32_slab_ca_t::debug_slab_class_size(i);
    CHECK(sz == expected32[i]);
    CHECK(sz % align32_slab_ca_t::debug_slab_slot_alignment() == 0);
  }
  CHECK(align32_slab_ca_t::debug_slab_class_index_for(33) == 1);

  printf("  class_table: ok\n");
}

static void test_metadata_layout_constants() {
  CHECK(slab_ca_t::metadata_alignment >= alignof(slab_ca_t::size_type));
  CHECK((slab_ca_t::metadata_alignment & (slab_ca_t::metadata_alignment - 1)) ==
        0);
  CHECK(slab_ca_t::metadata_size % slab_ca_t::metadata_alignment == 0);
  CHECK(slab_ca_t::metadata_size == expected_metadata_size<slab_ca_t>());
  CHECK(no_slab_ca_t::metadata_size == expected_metadata_size<no_slab_ca_t>());

  printf("  metadata_layout_constants: ok\n");
}

static void test_dynamic_metadata_construction() {
  ca_env32<slab_ca_t> env;

  CHECK(reinterpret_cast<ogi::uintptr_t>(env.ca_meta.data()) %
            slab_ca_t::metadata_alignment ==
        0);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_promoted_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_total_requested_bytes() == 0);
  CHECK(env.ca.debug_total_actual_bytes() == 0);
  CHECK(env.ca.debug_current_live_slack_estimate() == 0);

  auto seg = env.ca.allocate(1);
  CHECK(seg.data != nullptr);
  CHECK(seg.count == 32);
  CHECK(env.ca.debug_active_slab_pages() == 1);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == seg.count);
#if OGI_CHAIN_ALLOCATOR_DEBUG
  CHECK(env.ca.debug_total_requested_bytes() == 1);
  CHECK(env.ca.debug_total_actual_bytes() == seg.count);
  CHECK(env.ca.debug_current_live_slack_estimate() == seg.count - 1);
#endif
  env.ca.deallocate(seg.data, seg.count);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_current_live_slack_estimate() == 0);

  printf("  dynamic_metadata_construction: ok\n");
}

static void test_small_stack_metadata_construction() {
  using small_pa_t = ogi::page_allocator<19, 12>;
  using small_ca_t =
      ogi::chain_allocator<small_pa_t, ogi::chain_allocator_slab_policy>;

  alignas(
      small_pa_t::metadata_alignment) char pa_meta[small_pa_t::metadata_size];
  alignas(
      small_ca_t::metadata_alignment) char ca_meta[small_ca_t::metadata_size];
  ogi::mapped_region<19> region{ogi::size_t{1} << 19};
  small_pa_t pa{pa_meta, region.as_span().data};
  small_ca_t ca{pa, ca_meta};

  CHECK(small_ca_t::debug_slab_enabled());
  CHECK(ca.debug_active_slab_pages() == 0);
  CHECK(ca.debug_promoted_slab_pages() == 0);
  CHECK(ca.debug_large_page_count() == 0);
  CHECK(ca.debug_current_live_actual_bytes() == 0);
  CHECK(ca.debug_current_live_slack_estimate() == 0);

  printf("  small_stack_metadata_construction: ok\n");
}

static void test_default_slab_and_no_slab_policy_legacy_page_rounding() {
  ca_env32<default_ca_t> default_env;
  auto default_seg = default_env.ca.allocate(1);
  CHECK(default_seg.data != nullptr);
  CHECK(default_seg.count == 32);
  CHECK(default_env.ca.debug_active_slab_pages() == 1);
  CHECK(default_env.ca.debug_large_page_count() == 0);
  default_env.ca.deallocate(default_seg.data, default_seg.count);
  CHECK(default_env.ca.debug_active_slab_pages() == 0);

  ca_env32<no_slab_ca_t> env;
  auto seg = env.ca.allocate(1);
  CHECK(seg.data != nullptr);
  CHECK(seg.count == page_alloc_t::page_size);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 1);
  CHECK(env.ca.debug_current_live_actual_bytes() == page_alloc_t::page_size);
  env.ca.deallocate(seg.data, seg.count);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);

  printf("  default_slab_and_no_slab_policy_legacy_page_rounding: ok\n");
}

static void test_many_small_slots_share_pages_reverse() {
  ca_env32<slab_ca_t> env;
  constexpr ogi::size_t N = 900;
  ogi::byte* ptrs[N];
  slab_ca_t::size_type sizes[N];
  ogi::size_t requested = 0;

  for (ogi::size_t i = 0; i < N; ++i) {
    auto req = static_cast<slab_ca_t::size_type>(
        (i & 1) ? slab_ca_t::min_hole_size : 1);
    auto seg = env.ca.allocate(req);
    CHECK(seg.data != nullptr);
    CHECK(seg.count == 32);
    ::memset(seg.data, static_cast<int>(0x40 + (i & 0x3f)), seg.count);
    ptrs[i] = seg.data;
    sizes[i] = seg.count;
    requested += req;
  }

  auto expected_pages =
      (N * 32 + page_alloc_t::page_size - 1) / page_alloc_t::page_size;
  CHECK(env.ca.debug_active_slab_pages() == expected_pages);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == N * 32);
#if OGI_CHAIN_ALLOCATOR_DEBUG
  CHECK(env.ca.debug_total_requested_bytes() == requested);
  CHECK(env.ca.debug_total_actual_bytes() == N * 32);
  CHECK(env.ca.debug_current_live_slack_estimate() == N * 32 - requested);
#endif

  for (ogi::size_t i = N; i > 0; --i)
    env.ca.deallocate(ptrs[i - 1], sizes[i - 1]);

  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_current_live_slack_estimate() == 0);

  printf("  many_small_slots_share_pages_reverse: ok\n");
}

static void test_many_small_slots_random_free() {
  ca_env32<slab_ca_t> env;
  constexpr ogi::size_t N = 777;
  ogi::byte* ptrs[N];
  slab_ca_t::size_type sizes[N];
  ogi::size_t order[N];

  for (ogi::size_t i = 0; i < N; ++i) {
    auto seg = env.ca.allocate(slab_ca_t::min_hole_size);
    CHECK(seg.data != nullptr);
    CHECK(seg.count == 32);
    ::memset(seg.data, static_cast<int>(0x80 + (i & 0x3f)), seg.count);
    ptrs[i] = seg.data;
    sizes[i] = seg.count;
    order[i] = i;
  }

  auto expected_pages =
      (N * 32 + page_alloc_t::page_size - 1) / page_alloc_t::page_size;
  CHECK(env.ca.debug_active_slab_pages() == expected_pages);

  ogi::uint32_t seed = 0xC0FFEEu;
  for (ogi::size_t i = N; i > 1; --i) {
    seed = seed * 1664525u + 1013904223u;
    auto j = static_cast<ogi::size_t>(seed % i);
    auto tmp = order[i - 1];
    order[i - 1] = order[j];
    order[j] = tmp;
  }

  for (ogi::size_t i = 0; i < N; ++i) {
    auto idx = order[i];
    env.ca.deallocate(ptrs[idx], sizes[idx]);
  }

  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_current_live_slack_estimate() == 0);

  printf("  many_small_slots_random_free: ok\n");
}

static void test_non_power_of_two_class_tail_is_not_handed_out() {
  ca_env32<slab_ca_t> env;
  constexpr ogi::size_t slot_size = 48;
  constexpr ogi::size_t usable =
      slab_ca_t::debug_floor_to_multiple(page_alloc_t::page_size, slot_size);
  constexpr ogi::size_t per_page = usable / slot_size;
  slab_ca_t::segment segs[per_page + 1];

  CHECK(usable == 16368);
  CHECK(page_alloc_t::page_size - usable == 16);

  for (ogi::size_t i = 0; i < per_page + 1; ++i) {
    segs[i] = env.ca.allocate(33);
    CHECK(segs[i].data != nullptr);
    CHECK(segs[i].count == slot_size);
    ::memset(segs[i].data, static_cast<int>(0x20 + (i & 0x7f)), segs[i].count);
  }

  auto base = env.pa.base();
  auto first_page =
      static_cast<ogi::size_t>(segs[0].data - base) >> page_alloc_t::page_shift;
  for (ogi::size_t i = 0; i < per_page; ++i) {
    auto page = static_cast<ogi::size_t>(segs[i].data - base) >>
                page_alloc_t::page_shift;
    auto off = static_cast<ogi::size_t>(segs[i].data - base) &
               (page_alloc_t::page_size - 1);
    CHECK(page == first_page);
    CHECK(off == i * slot_size);
    CHECK(off + slot_size <= usable);
  }
  auto next_page = static_cast<ogi::size_t>(segs[per_page].data - base) >>
                   page_alloc_t::page_shift;
  CHECK(next_page != first_page);
  CHECK(env.ca.debug_active_slab_pages() == 2);

  for (ogi::size_t i = 0; i < per_page + 1; ++i)
    env.ca.deallocate(segs[i].data, segs[i].count);
  CHECK(env.ca.debug_active_slab_pages() == 0);

  printf("  non_power_of_two_class_tail_is_not_handed_out: ok\n");
}

static void test_bounded_small_reuse_from_large_free_tree() {
  ca_env32<slab_ca_t> env;

  auto large = env.ca.allocate(page_alloc_t::page_size);
  CHECK(large.data != nullptr);
  CHECK(large.count == page_alloc_t::page_size);
  env.ca.deallocate(large.data, 48);

  auto reused = env.ca.allocate(1);
  CHECK(reused.data == large.data);
  CHECK(reused.count == 48);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 1);

  env.ca.deallocate(reused.data, reused.count);
  env.ca.deallocate(large.data + 48, large.count - 48);
  CHECK(env.ca.debug_large_page_count() == 0);

  large = env.ca.allocate(page_alloc_t::page_size);
  CHECK(large.data != nullptr);
  env.ca.deallocate(large.data, 4096);

  auto slab = env.ca.allocate(1);
  CHECK(slab.data != large.data);
  CHECK(slab.count == 32);
  CHECK(env.ca.debug_active_slab_pages() == 1);
  CHECK(env.ca.debug_large_page_count() == 1);

  env.ca.deallocate(slab.data, slab.count);
  env.ca.deallocate(large.data + 4096, large.count - 4096);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);

  printf("  bounded_small_reuse_from_large_free_tree: ok\n");
}

static void test_promote_suffix_and_large_reuse() {
  ca_env32<slab_ca_t> env;

  auto slot = env.ca.allocate(1);
  CHECK(slot.data != nullptr);
  CHECK(slot.count == 32);
  ::memset(slot.data, 0x5a, slot.count);

  env.ca.deallocate(slot.data + 16, 16);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 1);
  CHECK(env.ca.debug_promoted_slab_pages() == 1);
  CHECK(env.ca.debug_current_live_actual_bytes() == 16);

  auto large = env.ca.allocate(page_alloc_t::page_size / 2);
  CHECK(large.data == slot.data + 16);
  CHECK(large.count == page_alloc_t::page_size - 16);
  CHECK(env.ca.debug_large_page_count() == 1);
  CHECK(env.ca.debug_current_live_actual_bytes() == page_alloc_t::page_size);

  env.ca.deallocate(large.data, large.count);
  env.ca.deallocate(slot.data, 16);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);

  printf("  promote_suffix_and_large_reuse: ok\n");
}

static void test_promote_reuses_bounded_hole_and_skips_large_tail() {
  ca_env32<slab_ca_t> env;

  auto a = env.ca.allocate(1);
  auto b = env.ca.allocate(1);
  auto c = env.ca.allocate(1);
  CHECK(a.count == 32);
  CHECK(b.count == 32);
  CHECK(c.count == 32);
  env.ca.deallocate(b.data, b.count);

  env.ca.deallocate(a.data + 8, 16);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 1);
  CHECK(env.ca.debug_promoted_slab_pages() == 1);

  auto reused = env.ca.allocate(1);
  CHECK(reused.data == b.data);
  CHECK(reused.count == 32);
  CHECK(env.ca.debug_active_slab_pages() == 0);

  auto slab = env.ca.allocate(1);
  CHECK(slab.count == 32);
  auto base = env.pa.base();
  auto promoted_page =
      static_cast<ogi::size_t>(a.data - base) >> page_alloc_t::page_shift;
  auto slab_page =
      static_cast<ogi::size_t>(slab.data - base) >> page_alloc_t::page_shift;
  CHECK(slab_page != promoted_page);
  CHECK(env.ca.debug_active_slab_pages() == 1);
  CHECK(env.ca.debug_large_page_count() == 1);

  env.ca.deallocate(slab.data, slab.count);
  env.ca.deallocate(reused.data, reused.count);
  env.ca.deallocate(c.data, c.count);
  env.ca.deallocate(a.data, 8);
  env.ca.deallocate(a.data + 24, 8);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);

  printf("  promote_reuses_bounded_hole_and_skips_large_tail: ok\n");
}

static void test_promote_prefix_cleanup() {
  ca_env32<slab_ca_t> env;

  auto slot = env.ca.allocate(1);
  CHECK(slot.count == 32);
  env.ca.deallocate(slot.data, 16);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 1);
  CHECK(env.ca.debug_promoted_slab_pages() == 1);
  CHECK(env.ca.debug_current_live_actual_bytes() == 16);

  auto other = env.ca.allocate(1);
  CHECK(other.count == 32);
  CHECK(env.ca.debug_active_slab_pages() == 1);
  env.ca.deallocate(other.data, other.count);

  env.ca.deallocate(slot.data + 16, 16);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);

  printf("  promote_prefix_cleanup: ok\n");
}

static void test_promote_non_divisible_class_page_tail() {
  ca_env32<slab_ca_t> env;

  auto slot = env.ca.allocate(2049);
  CHECK(slot.count == 3072);
  env.ca.deallocate(slot.data + 1024, 2048);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 1);
  CHECK(env.ca.debug_promoted_slab_pages() == 1);

  auto large = env.ca.allocate(12000);
  CHECK(large.data == slot.data + 1024);
  CHECK(large.count == page_alloc_t::page_size - 1024);

  env.ca.deallocate(large.data, large.count);
  env.ca.deallocate(slot.data, 1024);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);

  printf("  promote_non_divisible_class_page_tail: ok\n");
}

static void test_final_page_promotion_does_not_coalesce_offset_zero() {
  constexpr ogi::size_t page_count = ogi::size_t{1}
                                     << (wrap_page_alloc_t::bits -
                                         wrap_page_alloc_t::page_shift);
  using page_t = wrap_page_alloc_t::page_t;

  ogi::mapped_region<16> region{ogi::size_t{1} << 16};
  ogi::test::metadata_buffer<wrap_page_alloc_t> pa_meta;
  wrap_page_alloc_t pa{pa_meta.data(), region.as_span().data};

  auto all_pages = pa.allocate(static_cast<page_t>(page_count));
  CHECK(all_pages == 0);
  pa.deallocate(static_cast<page_t>(0), static_cast<page_t>(1));

  ogi::test::metadata_buffer<wrap_slab_ca_t> ca_meta;
  wrap_slab_ca_t ca{pa, ca_meta.data()};
  CHECK(wrap_slab_ca_t::debug_slab_enabled());
  CHECK(wrap_slab_ca_t::debug_slab_max_slot_bytes() == 32);

  auto first = ca.allocate(wrap_page_alloc_t::page_size);
  CHECK(first.data == pa.base());
  CHECK(first.count == wrap_page_alloc_t::page_size);
  ca.deallocate(first.data, 64);
  CHECK(ca.debug_large_page_count() == 1);
  CHECK(ca.debug_current_live_actual_bytes() == 64);

  pa.deallocate(static_cast<page_t>(page_count - 1), static_cast<page_t>(1));
  auto slot = ca.allocate(1);
  CHECK(slot.data ==
        pa.base() + ((page_count - 1) << wrap_page_alloc_t::page_shift));
  CHECK(slot.count == 32);

  ca.deallocate(slot.data + 16, 16);
  CHECK(ca.debug_active_slab_pages() == 0);
  CHECK(ca.debug_large_page_count() == 2);
  CHECK(ca.debug_promoted_slab_pages() == 1);
  CHECK(ca.debug_current_live_actual_bytes() == 80);

  auto zero = ca.allocate(64);
  CHECK(zero.data == pa.base());
  CHECK(zero.count == 64);
  auto tail = ca.allocate(96);
  CHECK(tail.data == slot.data + 16);
  CHECK(tail.count == wrap_page_alloc_t::page_size - 16);

  ca.deallocate(tail.data, tail.count);
  ca.deallocate(slot.data, 16);
  ca.deallocate(zero.data, zero.count);
  ca.deallocate(first.data + 64, 64);
  CHECK(ca.debug_large_page_count() == 0);
  CHECK(ca.debug_current_live_actual_bytes() == 0);

  pa.deallocate(static_cast<page_t>(1), static_cast<page_t>(page_count - 2));

  printf("  final_page_promotion_does_not_coalesce_offset_zero: ok\n");
}

static void test_chain_uint8_trim_promotes_and_destroys() {
  ca_env32<slab_ca_t> env;

  {
    ogi::chain<ogi::uint8_t, slab_ca_t> c{env.ca};
    for (ogi::uint8_t i = 0; i < 10; ++i) c.push_back(i);
    CHECK(env.ca.debug_active_slab_pages() == 1);
    c.trim();
    CHECK(env.ca.debug_active_slab_pages() == 0);
    CHECK(env.ca.debug_large_page_count() == 1);
    CHECK(env.ca.debug_promoted_slab_pages() == 1);
  }

  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);

  printf("  chain_uint8_trim_promotes_and_destroys: ok\n");
}

static void test_debug_invalid_slab_frees_trap() {
#if OGI_CHAIN_ALLOCATOR_DEBUG
  CHECK(child_exits_by_signal(child_double_free_slab_slot,
                              "double_free_slab_slot"));
  CHECK(child_exits_by_signal(child_free_never_handed_out_slab_slot,
                              "free_never_handed_out_slab_slot"));
  CHECK(child_exits_by_signal(child_cross_slot_slab_free,
                              "cross_slot_slab_free"));
  CHECK(child_exits_by_signal(child_overlapping_free_after_promotion,
                              "overlapping_free_after_promotion"));
#else
  printf("  debug_invalid_slab_frees_trap: skipped (debug disabled)\n");
  return;
#endif

  printf("  debug_invalid_slab_frees_trap: ok\n");
}

static void test_small_scatter_uses_one_slab_slot() {
  ca_env32<slab_ca_t> env;

  slab_ca_t::size_type want = 1;
  slab_ca_t::segment out[2]{};
  auto n = env.ca.allocate(want, out, 2);

  CHECK(n == 1);
  CHECK(want == 0);
  CHECK(out[0].data != nullptr);
  CHECK(out[0].count == 32);
  CHECK(env.ca.debug_active_slab_pages() == 1);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_validate_state());

  ::memset(out[0].data, 0xa5, out[0].count);
  env.ca.deallocate(out[0].data, out[0].count);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  small_scatter_uses_one_slab_slot: ok\n");
}

static void test_typed_routing_policy_and_sources() {
  ca_env32<slab_ca_t> env;

  auto slab = env.ca.try_allocate(1, ogi::chain_allocation_policy::slab_only);
  CHECK(slab.status == ogi::chain_allocation_status::success);
  CHECK(slab.source == ogi::chain_allocation_source::slab);
  CHECK(slab.memory.data != nullptr);
  CHECK(slab.memory.count == 32);

  auto extent = env.ca.try_allocate(
      static_cast<slab_ca_t::size_type>(page_alloc_t::page_size),
      ogi::chain_allocation_policy::prefer_slab_then_extent);
  CHECK(extent.status == ogi::chain_allocation_status::success);
  CHECK(extent.source == ogi::chain_allocation_source::extent);
  CHECK(extent.memory.data != nullptr);
  CHECK(extent.memory.count == page_alloc_t::page_size);

  auto before_reject = env.ca.debug_memory_stats_snapshot();
  auto rejected_large = env.ca.try_allocate(
      static_cast<slab_ca_t::size_type>(page_alloc_t::page_size),
      ogi::chain_allocation_policy::slab_only);
  CHECK(rejected_large.status == ogi::chain_allocation_status::exhausted);
  CHECK(rejected_large.source == ogi::chain_allocation_source::none);
  CHECK(rejected_large.memory.data == nullptr);
  CHECK(rejected_large.memory.count == 0);
  auto after_reject = env.ca.debug_memory_stats_snapshot();
  CHECK(after_reject.current_live_actual_bytes ==
        before_reject.current_live_actual_bytes);
  CHECK(after_reject.free_hole_bytes == before_reject.free_hole_bytes);

  auto routes = env.ca.routing_statistics_snapshot();
  CHECK(routes.slab_only_requests == 2);
  CHECK(routes.prefer_slab_then_extent_requests == 1);
  CHECK(routes.slab_route_successes == 1);
  CHECK(routes.extent_route_successes == 1);
  CHECK(routes.slab_to_extent_fallback_successes == 0);
  CHECK(routes.slab_only_exhaustions == 1);
  CHECK(routes.prefer_slab_then_extent_exhaustions == 0);

  CHECK(child_exits_by_signal(child_hard_slab_only_rejects_non_slab_request,
                              "hard_slab_only_rejects_non_slab_request"));

  env.ca.deallocate(slab.memory.data, slab.memory.count);
  env.ca.deallocate(extent.memory.data, extent.memory.count);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  typed_routing_policy_and_sources: ok\n");
}

static void test_large_hole_fallback_with_no_free_pages() {
  constexpr ogi::size_t page_count = ogi::size_t{1}
                                     << (wrap_page_alloc_t::bits -
                                         wrap_page_alloc_t::page_shift);
  using page_t = wrap_page_alloc_t::page_t;

  ogi::mapped_region<16> region{ogi::size_t{1} << 16};
  ogi::test::metadata_buffer<wrap_page_alloc_t> pa_meta;
  wrap_page_alloc_t pa{pa_meta.data(), region.as_span().data};

  // Hold the full backing address space, lend exactly page zero to the chain
  // allocator, then keep every other page unavailable.  This is deterministic
  // backing-allocation failure injection, not a probabilistic pressure test.
  auto held = pa.allocate(static_cast<page_t>(page_count));
  CHECK(held == 0);
  pa.deallocate(static_cast<page_t>(0), static_cast<page_t>(1));

  ogi::test::metadata_buffer<wrap_slab_ca_t> ca_meta;
  wrap_slab_ca_t ca{pa, ca_meta.data()};
  auto seed = ca.allocate(
      static_cast<wrap_slab_ca_t::size_type>(wrap_page_alloc_t::page_size),
      ogi::chain_allocation_policy::prefer_slab_then_extent);
  CHECK(seed.data == pa.base());
  CHECK(seed.count == wrap_page_alloc_t::page_size);

  // With no hole and no free page, the full preference path is typed and
  // non-mutating rather than trapping.
  auto before_full = ca.debug_memory_stats_snapshot();
  auto no_storage =
      ca.try_allocate(1, ogi::chain_allocation_policy::prefer_slab_then_extent);
  CHECK(no_storage.status == ogi::chain_allocation_status::exhausted);
  CHECK(no_storage.source == ogi::chain_allocation_source::none);
  CHECK(no_storage.memory.data == nullptr);
  auto after_full = ca.debug_memory_stats_snapshot();
  CHECK(after_full.current_live_actual_bytes ==
        before_full.current_live_actual_bytes);
  CHECK(after_full.free_hole_bytes == before_full.free_hole_bytes);

  // Return the upper half while keeping the page live.  The 64-byte hole is
  // deliberately larger than the only 32-byte slab class, so the bounded slab
  // reuse rule rejects it while the extent route can use it.
  ca.deallocate(seed.data + 64, 64);
  auto hole_state = ca.debug_memory_stats_snapshot();
  CHECK(hole_state.free_hole_count == 1);
  CHECK(hole_state.free_hole_bytes == 64);
  CHECK(hole_state.largest_free_hole_bytes == 64);
  CHECK(hole_state.current_live_actual_bytes == 64);

  auto slab_only = ca.try_allocate(1, ogi::chain_allocation_policy::slab_only);
  CHECK(slab_only.status == ogi::chain_allocation_status::exhausted);
  CHECK(slab_only.source == ogi::chain_allocation_source::none);
  auto after_slab_only = ca.debug_memory_stats_snapshot();
  CHECK(after_slab_only.free_hole_count == hole_state.free_hole_count);
  CHECK(after_slab_only.free_hole_bytes == hole_state.free_hole_bytes);
  CHECK(after_slab_only.current_live_actual_bytes ==
        hole_state.current_live_actual_bytes);

  auto fallback =
      ca.try_allocate(1, ogi::chain_allocation_policy::prefer_slab_then_extent);
  CHECK(fallback.status == ogi::chain_allocation_status::success);
  CHECK(fallback.source == ogi::chain_allocation_source::extent);
  CHECK(fallback.memory.data == seed.data + 64);
  CHECK(fallback.memory.count == 64);
  ca.deallocate(fallback.memory.data, fallback.memory.count);

  // Scatter uses the identical policy: slab_only preserves both remainder and
  // output, while the preferred route consumes the allowed large hole.
  wrap_slab_ca_t::size_type remainder = 1;
  wrap_slab_ca_t::segment out[1]{{seed.data, 7}};
  auto scatter_reject = ca.try_allocate_scatter(
      remainder, out, 1, ogi::chain_allocation_policy::slab_only);
  CHECK(scatter_reject.status == ogi::chain_allocation_status::exhausted);
  CHECK(scatter_reject.source == ogi::chain_allocation_source::none);
  CHECK(scatter_reject.segment_count == 0);
  CHECK(remainder == 1);
  CHECK(out[0].data == seed.data && out[0].count == 7);

  auto scatter_fallback = ca.try_allocate_scatter(
      remainder, out, 1, ogi::chain_allocation_policy::prefer_slab_then_extent);
  CHECK(scatter_fallback.status == ogi::chain_allocation_status::success);
  CHECK(scatter_fallback.source == ogi::chain_allocation_source::extent);
  CHECK(scatter_fallback.segment_count == 1);
  CHECK(remainder == 0);
  CHECK(out[0].data == seed.data + 64 && out[0].count == 64);
  ca.deallocate(out[0].data, out[0].count);

  // The hard/default surface is only a trap wrapper over the same preferred
  // route and therefore succeeds from the same hole.
  auto hard = ca.allocate(1);
  CHECK(hard.data == seed.data + 64);
  CHECK(hard.count == 64);
  ca.deallocate(hard.data, hard.count);

  auto routes = ca.routing_statistics_snapshot();
  CHECK(routes.slab_only_requests == 2);
  CHECK(routes.prefer_slab_then_extent_requests == 5);
  CHECK(routes.slab_route_successes == 0);
  CHECK(routes.extent_route_successes == 4);  // seed + 3 fallbacks
  CHECK(routes.slab_to_extent_fallback_successes == 3);
  CHECK(routes.slab_only_exhaustions == 2);
  CHECK(routes.prefer_slab_then_extent_exhaustions == 1);
  CHECK(ca.debug_validate_state());

  ca.deallocate(seed.data, 64);
  CHECK(ca.debug_current_live_actual_bytes() == 0);
  CHECK(ca.debug_validate_state());
  pa.deallocate(static_cast<page_t>(1), static_cast<page_t>(page_count - 1));

  printf("  large_hole_fallback_with_no_free_pages: ok\n");
}

static void test_small_scatter_exhaustion_is_soft() {
  constexpr ogi::size_t page_count = ogi::size_t{1}
                                     << (wrap_page_alloc_t::bits -
                                         wrap_page_alloc_t::page_shift);
  using page_t = wrap_page_alloc_t::page_t;

  ogi::mapped_region<16> region{ogi::size_t{1} << 16};
  ogi::test::metadata_buffer<wrap_page_alloc_t> pa_meta;
  wrap_page_alloc_t pa{pa_meta.data(), region.as_span().data};

  auto held = pa.allocate(static_cast<page_t>(page_count));
  CHECK(held == 0);

  ogi::test::metadata_buffer<wrap_slab_ca_t> ca_meta;
  wrap_slab_ca_t ca{pa, ca_meta.data()};
  CHECK(wrap_slab_ca_t::debug_slab_enabled());

  wrap_slab_ca_t::size_type want = 1;
  wrap_slab_ca_t::segment out[1]{};
  auto n = ca.allocate(want, out, 1);

  CHECK(n == 0);
  CHECK(want == 1);
  CHECK(out[0].data == nullptr);
  CHECK(out[0].count == 0);
  CHECK(ca.debug_active_slab_pages() == 0);
  CHECK(ca.debug_current_live_actual_bytes() == 0);
  CHECK(ca.debug_validate_state());

  pa.deallocate(held, static_cast<page_t>(page_count));

  printf("  small_scatter_exhaustion_is_soft: ok\n");
}

static void test_large_scatter_stays_large_only() {
  ca_env32<slab_ca_t> env;

  slab_ca_t::size_type want = page_alloc_t::page_size * 3;
  slab_ca_t::segment out[8]{};
  auto n = env.ca.allocate(want, out, 8);

  CHECK(n == 1);
  CHECK(want == 0);
  CHECK(out[0].data != nullptr);
  CHECK(out[0].count == page_alloc_t::page_size * 3);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 3);
  CHECK(env.ca.debug_validate_state());

  ::memset(out[0].data, 0x6c, out[0].count);
  env.ca.deallocate(out[0].data, out[0].count);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  large_scatter_stays_large_only: ok\n");
}

static void test_large_scatter_final_remainder_stays_large() {
  ca_env32<slab_ca_t> env;

  auto page = env.ca.allocate(page_alloc_t::page_size);
  CHECK(page.data != nullptr);
  CHECK(page.count == page_alloc_t::page_size);
  env.ca.deallocate(page.data, 5000);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 1);

  slab_ca_t::size_type want = 5001;
  slab_ca_t::segment out[4]{};
  auto n = env.ca.allocate(want, out, 4);

  CHECK(n == 2);
  CHECK(want == 0);
  CHECK(out[0].data == page.data);
  CHECK(out[0].count == 5000);
  CHECK(out[1].data != nullptr);
  CHECK(out[1].count == page_alloc_t::page_size);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 2);
  CHECK(env.ca.debug_validate_state());

  env.ca.deallocate(out[1].data, out[1].count);
  env.ca.deallocate(out[0].data, out[0].count);
  env.ca.deallocate(page.data + 5000, page.count - 5000);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  large_scatter_final_remainder_stays_large: ok\n");
}

static void test_promoted_page_reclaim_clears_metadata() {
  ca_env32<slab_ca_t> env;

  auto a = env.ca.allocate(1);
  auto b = env.ca.allocate(1);
  CHECK(a.count == 32);
  CHECK(b.count == 32);
  env.ca.deallocate(b.data, b.count);
  CHECK(env.ca.debug_active_slab_pages() == 1);
  CHECK(env.ca.debug_validate_state());

  env.ca.deallocate(a.data + 16, 16);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 1);
  CHECK(env.ca.debug_promoted_slab_pages() == 1);
  CHECK(env.ca.debug_current_live_actual_bytes() == 16);
  CHECK(env.ca.debug_validate_state());

  env.ca.deallocate(a.data, 16);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  promoted_page_reclaim_clears_metadata: ok\n");
}

static void test_asan_slab_whole_slot_poisoning() {
#if defined(OGI_ASAN)
  ca_env32<slab_ca_t> env;
  auto a = env.ca.allocate(1);
  auto b = env.ca.allocate(1);
  CHECK(a.count == 32);
  CHECK(b.count == 32);
  env.ca.deallocate(a.data, a.count);
  CHECK(!ogi::sanitizer::address_is_poisoned(a.data));
  CHECK(ogi::sanitizer::range_is_poisoned(
      a.data + sizeof(slab_ca_t::size_type),
      a.count - sizeof(slab_ca_t::size_type)));
  env.ca.deallocate(b.data, b.count);
#else
  printf("  asan_slab_whole_slot_poisoning: skipped (ASan disabled)\n");
  return;
#endif

  printf("  asan_slab_whole_slot_poisoning: ok\n");
}

static void test_metrics_small_slots_page_bound_and_reclaim() {
  ca_env32<slab_ca_t> env;
  constexpr ogi::size_t slot_size = 48;
  constexpr ogi::size_t usable =
      slab_ca_t::debug_floor_to_multiple(page_alloc_t::page_size, slot_size);
  constexpr ogi::size_t per_page = usable / slot_size;
  constexpr ogi::size_t N = per_page * 2 + 17;
  slab_ca_t::segment segs[N];

  for (ogi::size_t i = 0; i < N; ++i) {
    segs[i] = env.ca.allocate(33);
    CHECK(segs[i].data != nullptr);
    CHECK(segs[i].count == slot_size);
    ::memset(segs[i].data, static_cast<int>(i & 0xff), segs[i].count);
  }

  auto expected_pages =
      (N * slot_size + page_alloc_t::page_size - 1) / page_alloc_t::page_size;
  CHECK(env.ca.debug_active_slab_pages() <= expected_pages + 1);
  CHECK(env.ca.debug_active_slab_pages() == expected_pages);
  CHECK(env.ca.debug_promoted_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_free_hole_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == N * slot_size);
#if OGI_CHAIN_ALLOCATOR_DEBUG
  CHECK(env.ca.debug_current_live_requested_bytes() == N * 33);
  CHECK(env.ca.debug_current_live_slack_estimate() == N * (slot_size - 33));
#endif
  CHECK(env.ca.debug_validate_state());

  auto active_before_free = env.ca.debug_active_slab_pages();
  for (ogi::size_t i = 0; i < N; ++i)
    env.ca.deallocate(segs[i].data, segs[i].count);

  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_free_hole_count() == 0);
  CHECK(env.ca.debug_reclaimed_page_count() == active_before_free);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  metrics_small_slots_page_bound_and_reclaim: ok\n");
}

static void test_metrics_large_allocations_do_not_touch_slabs() {
  ca_env32<slab_ca_t> env;

  auto large = env.ca.allocate(page_alloc_t::page_size * 2);
  CHECK(large.data != nullptr);
  CHECK(large.count == page_alloc_t::page_size * 2);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_promoted_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 2);
  CHECK(env.ca.debug_free_hole_count() == 0);

  env.ca.deallocate(large.data, 48);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_promoted_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 2);
  CHECK(env.ca.debug_free_hole_count() == 1);

  auto reused = env.ca.allocate(33);
  CHECK(reused.data == large.data);
  CHECK(reused.count == 48);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_promoted_slab_pages() == 0);
  CHECK(env.ca.debug_free_hole_count() == 0);

  env.ca.deallocate(reused.data, reused.count);
  CHECK(env.ca.debug_free_hole_count() == 1);
  env.ca.deallocate(large.data + 48, large.count - 48);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_promoted_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_free_hole_count() == 0);
  CHECK(env.ca.debug_reclaimed_page_count() == 2);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_validate_state());

  printf("  metrics_large_allocations_do_not_touch_slabs: ok\n");
}

static void test_randomized_mixed_stress() {
  ca_env<stress_page_alloc_t, stress_slab_ca_t> env;
  struct live_segment {
    ogi::byte* data;
    stress_slab_ca_t::size_type count;
  };

  constexpr ogi::size_t max_live = 512;
  live_segment live[max_live];
  ogi::size_t live_n = 0;
  ogi::uint32_t seed = 0x51ab600du;

  auto rnd = [&]() noexcept -> ogi::uint32_t {
    seed = seed * 1664525u + 1013904223u;
    return seed;
  };

  auto add_live = [&](stress_slab_ca_t::segment seg) noexcept {
    if (seg.data == nullptr || seg.count == 0) return;
    if (live_n >= max_live) {
      env.ca.deallocate(seg.data, seg.count);
      return;
    }
    ::memset(seg.data, static_cast<int>(rnd() & 0xff), seg.count);
    live[live_n++] = {seg.data, seg.count};
  };

  auto remove_live = [&](ogi::size_t idx) noexcept {
    CHECK(idx < live_n);
    live[idx] = live[--live_n];
  };

  auto whole_free = [&]() noexcept {
    if (live_n == 0) return;
    auto idx = static_cast<ogi::size_t>(rnd() % live_n);
    auto seg = live[idx];
    env.ca.deallocate(seg.data, seg.count);
    remove_live(idx);
  };

  auto partial_free = [&]() noexcept {
    if (live_n == 0) return;
    auto idx = static_cast<ogi::size_t>(rnd() % live_n);
    auto seg = live[idx];
    if (seg.count < 2) {
      env.ca.deallocate(seg.data, seg.count);
      remove_live(idx);
      return;
    }

    ogi::size_t start = 0;
    ogi::size_t len = 0;
    switch (rnd() % 3) {
      case 0:
        start = 0;
        len = static_cast<ogi::size_t>(seg.count) / 2;
        break;
      case 1:
        start = static_cast<ogi::size_t>(seg.count) / 2;
        len = static_cast<ogi::size_t>(seg.count) - start;
        break;
      default:
        start = static_cast<ogi::size_t>(seg.count) / 4;
        len = static_cast<ogi::size_t>(seg.count) / 2;
        if (len == 0) len = 1;
        if (start + len >= static_cast<ogi::size_t>(seg.count))
          len = static_cast<ogi::size_t>(seg.count) - start;
        break;
    }
    if (len == 0) len = 1;
    CHECK(start + len <= static_cast<ogi::size_t>(seg.count));

    env.ca.deallocate(seg.data + start,
                      static_cast<stress_slab_ca_t::size_type>(len));
    remove_live(idx);
    if (start > 0)
      add_live({seg.data, static_cast<stress_slab_ca_t::size_type>(start)});
    auto right_start = start + len;
    if (right_start < static_cast<ogi::size_t>(seg.count)) {
      add_live({seg.data + right_start,
                static_cast<stress_slab_ca_t::size_type>(
                    static_cast<ogi::size_t>(seg.count) - right_start)});
    }
  };

  for (ogi::size_t step = 0; step < 700; ++step) {
    auto before_promoted = env.ca.debug_promoted_slab_pages();
    bool did_partial = false;
    auto live_bytes = env.ca.debug_current_live_actual_bytes();
    auto pages_in_use =
        env.ca.debug_active_slab_pages() + env.ca.debug_large_page_count();
    bool force_free =
        live_n > 0 && (live_n > max_live - 8 || pages_in_use > 180 ||
                       live_bytes > (ogi::size_t{512} << 10));
    auto op = rnd() % 100;

    if (force_free || op < 25) {
      whole_free();
    } else if (op < 42) {
      did_partial = true;
      partial_free();
    } else if (op < 68) {
      constexpr stress_slab_ca_t::size_type requests[] = {
          1,
          static_cast<stress_slab_ca_t::size_type>(
              stress_slab_ca_t::min_hole_size - 1),
          static_cast<stress_slab_ca_t::size_type>(
              stress_slab_ca_t::min_hole_size),
          33,
          97,
          700};
      auto req = requests[rnd() % (sizeof(requests) / sizeof(requests[0]))];
      auto seg = env.ca.allocate(req);
      CHECK(seg.count >= req);
      CHECK(static_cast<ogi::size_t>(seg.count) <=
            stress_slab_ca_t::debug_slab_max_slot_bytes());
      add_live(seg);
    } else if (op < 84) {
      auto req = static_cast<stress_slab_ca_t::size_type>(
          stress_page_alloc_t::page_size +
          (rnd() % stress_page_alloc_t::page_size));
      auto seg = env.ca.allocate(req);
      CHECK(seg.count >= req);
      CHECK(static_cast<ogi::size_t>(seg.count) >=
            stress_page_alloc_t::page_size);
      add_live(seg);
    } else {
      stress_slab_ca_t::segment out[4]{};
      stress_slab_ca_t::size_type want =
          (rnd() & 1) ? static_cast<stress_slab_ca_t::size_type>(1)
                      : static_cast<stress_slab_ca_t::size_type>(
                            stress_page_alloc_t::page_size * 2 + 1);
      auto n = env.ca.allocate(want, out, 4);
      CHECK(n <= 4);
      for (ogi::size_t i = 0; i < n; ++i) add_live(out[i]);
    }

    auto after_promoted = env.ca.debug_promoted_slab_pages();
    if (!did_partial)
      CHECK(after_promoted == before_promoted);
    else
      CHECK(after_promoted >= before_promoted);
    if ((step % 13) == 0) CHECK(env.ca.debug_validate_state());
  }

  while (live_n > 0) whole_free();
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_free_hole_count() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_reclaimed_page_count() > 0);
  CHECK(env.ca.debug_validate_state());

  printf("  randomized_mixed_stress: ok\n");
}

static void test_asan_allocated_slots_and_promoted_poisoning() {
#if defined(OGI_ASAN)
  ca_env32<slab_ca_t> env;
  auto seg = env.ca.allocate(33);
  CHECK(seg.count == 48);
  CHECK(!ogi::sanitizer::range_is_poisoned(seg.data, seg.count));
  ::memset(seg.data, 0x3c, seg.count);

  auto* next_slot = seg.data + seg.count;
  CHECK(ogi::sanitizer::range_is_poisoned(next_slot, seg.count));

  env.ca.deallocate(seg.data + 16, 16);
  CHECK(ogi::sanitizer::range_is_poisoned(seg.data + 16, 16));
  env.ca.deallocate(seg.data, 16);
  env.ca.deallocate(seg.data + 32, 16);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
#else
  printf(
      "  asan_allocated_slots_and_promoted_poisoning: skipped (ASan "
      "disabled)\n");
  return;
#endif

  printf("  asan_allocated_slots_and_promoted_poisoning: ok\n");
}

static void test_asan_use_after_free_death_paths() {
#if defined(OGI_ASAN)
  CHECK(child_fails_with_stderr_contains(child_asan_use_after_whole_slot_free,
                                         "asan_use_after_whole_slot_free",
                                         "AddressSanitizer: use-after-poison"));
  CHECK(child_fails_with_stderr_contains(
      child_asan_use_after_promoted_partial_free,
      "asan_use_after_promoted_partial_free",
      "AddressSanitizer: use-after-poison"));
#else
  printf("  asan_use_after_free_death_paths: skipped (ASan disabled)\n");
  return;
#endif

  printf("  asan_use_after_free_death_paths: ok\n");
}

static void test_slow_large_page_sparse_slab_metrics() {
  if (!ogi::test::slow()) {
    printf("  slow_large_page_sparse_slab_metrics: skipped (--slow not set)\n");
    return;
  }

  ca_env<huge_page_alloc_t, huge_slab_ca_t> env;
  CHECK(huge_slab_ca_t::debug_slab_enabled());
  CHECK(huge_slab_ca_t::debug_slab_max_slot_bytes() == 65536);

  constexpr ogi::size_t N = 10000;
  constexpr ogi::size_t slot_size = huge_slab_ca_t::debug_slab_min_slot_bytes();
  huge_slab_ca_t::segment segs[N];
  for (ogi::size_t i = 0; i < N; ++i) {
    segs[i] = env.ca.allocate(1);
    CHECK(segs[i].data != nullptr);
    CHECK(segs[i].count == slot_size);
    ::memset(segs[i].data, static_cast<int>(i & 0xff), segs[i].count);
  }

  auto expected_pages = (N * slot_size + huge_page_alloc_t::page_size - 1) /
                        huge_page_alloc_t::page_size;
  CHECK(expected_pages == 1);
  CHECK(env.ca.debug_active_slab_pages() <= expected_pages + 1);
  CHECK(env.ca.debug_active_slab_pages() == expected_pages);
  CHECK(env.ca.debug_large_page_count() == 0);
  CHECK(env.ca.debug_promoted_slab_pages() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == N * slot_size);
  CHECK(env.ca.debug_validate_state());

  for (ogi::size_t i = 0; i < N; ++i)
    env.ca.deallocate(segs[i].data, segs[i].count);
  CHECK(env.ca.debug_active_slab_pages() == 0);
  CHECK(env.ca.debug_current_live_actual_bytes() == 0);
  CHECK(env.ca.debug_reclaimed_page_count() == expected_pages);
  CHECK(env.ca.debug_validate_state());

  printf("  slow_large_page_sparse_slab_metrics: ok\n");
}

static void test_debug_interval_capacity_exhaustion_traps() {
#if OGI_CHAIN_ALLOCATOR_DEBUG
  constexpr auto cap = capacity_slab_ca_t::debug_interval_capacity_limit();
  if constexpr (cap <= 8192) {
    CHECK(child_fails_with_stderr_contains(
        child_debug_interval_capacity_exhaustion,
        "debug_interval_capacity_exhaustion",
        "debug interval capacity exhausted"));
  } else {
    printf(
        "  debug_interval_capacity_exhaustion_traps: skipped "
        "(capacity=%zu)\n",
        static_cast<ogi::size_t>(cap));
    return;
  }
#else
  printf(
      "  debug_interval_capacity_exhaustion_traps: skipped "
      "(debug disabled)\n");
  return;
#endif

  printf("  debug_interval_capacity_exhaustion_traps: ok\n");
}

int main(int argc, char** argv) {
  ogi::test::parse_args(argc, argv);

  test_policy_flags();
  test_class_table();
  test_metadata_layout_constants();
  test_dynamic_metadata_construction();
  test_small_stack_metadata_construction();
  test_default_slab_and_no_slab_policy_legacy_page_rounding();
  test_many_small_slots_share_pages_reverse();
  test_many_small_slots_random_free();
  test_non_power_of_two_class_tail_is_not_handed_out();
  test_bounded_small_reuse_from_large_free_tree();
  test_promote_suffix_and_large_reuse();
  test_promote_reuses_bounded_hole_and_skips_large_tail();
  test_promote_prefix_cleanup();
  test_promote_non_divisible_class_page_tail();
  test_final_page_promotion_does_not_coalesce_offset_zero();
  test_chain_uint8_trim_promotes_and_destroys();
  test_debug_invalid_slab_frees_trap();
  test_small_scatter_uses_one_slab_slot();
  test_typed_routing_policy_and_sources();
  test_large_hole_fallback_with_no_free_pages();
  test_small_scatter_exhaustion_is_soft();
  test_large_scatter_stays_large_only();
  test_large_scatter_final_remainder_stays_large();
  test_promoted_page_reclaim_clears_metadata();
  test_asan_slab_whole_slot_poisoning();
  test_metrics_small_slots_page_bound_and_reclaim();
  test_metrics_large_allocations_do_not_touch_slabs();
  test_randomized_mixed_stress();
  test_asan_allocated_slots_and_promoted_poisoning();
  test_asan_use_after_free_death_paths();
  test_slow_large_page_sparse_slab_metrics();
  test_debug_interval_capacity_exhaustion_traps();

  return ogi::test::report("test_chain_allocator_slab");
}
