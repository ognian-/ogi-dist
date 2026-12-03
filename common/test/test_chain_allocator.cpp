#include <ogi/memory.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ogi/test.hpp>

// 4 GiB region with 16 KiB pages — same test config as test_chain.cpp
using alloc_t = ogi::page_allocator<32, 14>;
using CA = ogi::chain_allocator<alloc_t>;

struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<alloc_t> pa_meta;
  alloc_t pa;
  ogi::test::metadata_buffer<CA> ca_meta;
  CA ca;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

// ── basic allocate / deallocate ──────────────────────────────────────

static void test_basic() {
  test_env env;

  auto seg = env.ca.allocate(100);
  CHECK(seg.data != nullptr);
  CHECK(seg.count >= 100);

  // Write to verify the memory is usable
  ::memset(seg.data, 0xAB, seg.count);

  env.ca.deallocate(seg.data, seg.count);

  printf("  basic: ok\n");
}

// ── recycling from free tree ─────────────────────────────────────────

static void test_recycle() {
  test_env env;

  auto seg1 = env.ca.allocate(100);
  CHECK(seg1.data != nullptr);
  auto ptr1 = seg1.data;
  auto sz1 = seg1.count;

  env.ca.deallocate(seg1.data, seg1.count);

  // Allocating the same size should recycle from the free tree
  auto seg2 = env.ca.allocate(100);
  CHECK(seg2.data != nullptr);
  CHECK(seg2.data == ptr1);
  CHECK(seg2.count == sz1);

  env.ca.deallocate(seg2.data, seg2.count);

  printf("  recycle: ok\n");
}

// ── best-fit from free tree ──────────────────────────────────────────

static void test_best_fit() {
  test_env env;

  // Allocate a full page, then split it into non-adjacent chunks.
  // Gaps between holes prevent coalescing.
  auto page = env.ca.allocate(alloc_t::page_size);
  CHECK(page.data != nullptr);

  auto base = page.data;
  auto total = page.count;

  // Layout: [0,200) hole | [200,224) gap | [224,624) hole | [624,648) gap
  //         | [648,1648) hole | [1648,total) user-held
  auto gap = static_cast<CA::size_type>(CA::min_hole_size);
  env.ca.deallocate(base, 200);
  env.ca.deallocate(base + 200 + gap, 400);
  env.ca.deallocate(base + 200 + gap + 400 + gap, 1000);

  // Request 300 — should get the 400-byte chunk (best fit >= 300)
  auto fit = env.ca.allocate(300);
  CHECK(fit.data != nullptr);
  CHECK(fit.count == 400);
  CHECK(fit.data == base + 200 + gap);

  // Clean up: free the gaps and tail — coalescing will merge everything
  env.ca.deallocate(fit.data, fit.count);
  env.ca.deallocate(base + 200, gap);
  env.ca.deallocate(base + 200 + gap + 400, gap);
  env.ca.deallocate(base + 200 + gap + 400 + gap + 1000,
                    total - (200 + gap + 400 + gap + 1000));

  printf("  best_fit: ok\n");
}

// ── page reclamation ─────────────────────────────────────────────────

static void test_page_reclamation() {
  test_env env;

  // Allocate a page, split into multiple user segments
  auto page = env.ca.allocate(alloc_t::page_size);
  CHECK(page.data != nullptr);
  auto base = page.data;
  auto sz = page.count;
  CHECK(sz == alloc_t::page_size);

  // Free the entire page in two halves — page should be reclaimed
  auto half = sz / 2;
  env.ca.deallocate(base, half);
  env.ca.deallocate(base + half, sz - half);

  // Allocating again should get a fresh page (the old one was returned
  // to the backing allocator).  The key check: allocation succeeds.
  auto page2 = env.ca.allocate(alloc_t::page_size);
  CHECK(page2.data != nullptr);

  env.ca.deallocate(page2.data, page2.count);

  printf("  page_reclamation: ok\n");
}

// ── many small allocations and frees ─────────────────────────────────

static void test_many_small() {
  test_env env;

  constexpr int N = 100;
  ogi::byte* ptrs[N];
  CA::size_type sizes[N];

  // Allocate N segments from the same underlying page(s)
  for (int i = 0; i < N; ++i) {
    auto seg = env.ca.allocate(CA::min_hole_size);
    CHECK(seg.data != nullptr);
    CHECK(seg.count >= CA::min_hole_size);
    ptrs[i] = seg.data;
    sizes[i] = seg.count;
  }

  // Free all — after all are freed, the pages should be reclaimed
  for (int i = 0; i < N; ++i) {
    env.ca.deallocate(ptrs[i], sizes[i]);
  }

  // Allocating again should work (pages were reclaimed and can be
  // re-obtained from the backing allocator)
  auto seg = env.ca.allocate(1000);
  CHECK(seg.data != nullptr);
  env.ca.deallocate(seg.data, seg.count);

  printf("  many_small: ok\n");
}

// ── cross-page segment ───────────────────────────────────────────────

static void test_cross_page() {
  test_env env;

  // Allocate two contiguous pages worth
  auto seg = env.ca.allocate(alloc_t::page_size * 2);
  CHECK(seg.data != nullptr);
  CHECK(seg.count >= alloc_t::page_size * 2);

  // Write across the page boundary
  ::memset(seg.data, 0xCD, seg.count);

  // Free the entire multi-page segment
  env.ca.deallocate(seg.data, seg.count);

  // Verify we can allocate again
  auto seg2 = env.ca.allocate(alloc_t::page_size);
  CHECK(seg2.data != nullptr);
  env.ca.deallocate(seg2.data, seg2.count);

  printf("  cross_page: ok\n");
}

// ── scatter allocation ───────────────────────────────────────────────

static void test_scatter() {
  test_env env;

  CA::size_type want = alloc_t::page_size * 3;
  CA::segment out[8];
  auto n = env.ca.allocate(want, out, 8);

  CHECK(n > 0);
  CHECK(want == 0);

  // Verify total bytes >= original request
  CA::size_type total = 0;
  for (ogi::size_t i = 0; i < n; ++i) {
    CHECK(out[i].data != nullptr);
    CHECK(out[i].count > 0);
    ::memset(out[i].data, 0xEF, out[i].count);
    total += out[i].count;
  }
  CHECK(total >= alloc_t::page_size * 3);

  // Free all segments
  for (ogi::size_t i = 0; i < n; ++i) {
    env.ca.deallocate(out[i].data, out[i].count);
  }

  printf("  scatter: ok\n");
}

// ── scatter from free tree + fresh pages ─────────────────────────────

static void test_scatter_mixed() {
  test_env env;

  // Seed the free tree with two segments
  auto seg1 = env.ca.allocate(500);
  auto seg2 = env.ca.allocate(800);
  CHECK(seg1.data && seg2.data);
  env.ca.deallocate(seg1.data, seg1.count);
  env.ca.deallocate(seg2.data, seg2.count);

  // Now scatter-allocate more than the free tree has — should use free
  // tree segments first, then fall back to fresh pages
  CA::size_type want = alloc_t::page_size + 500;
  CA::segment out[8];
  auto n = env.ca.allocate(want, out, 8);

  CHECK(n > 0);
  CHECK(want == 0);

  for (ogi::size_t i = 0; i < n; ++i)
    env.ca.deallocate(out[i].data, out[i].count);

  printf("  scatter_mixed: ok\n");
}

// ── trim (deallocate excess) ─────────────────────────────────────────

static void test_trim() {
  test_env env;

  auto seg = env.ca.allocate(100);
  CHECK(seg.data != nullptr);
  CHECK(seg.count >= 100);

  // User keeps the first 100 bytes, returns the rest
  if (seg.count > 100 && seg.count - 100 >= CA::min_hole_size) {
    auto used = static_cast<CA::size_type>(100);
    auto excess = seg.count - used;
    env.ca.deallocate(seg.data + used, excess);

    // The returned excess should be reusable
    auto seg2 = env.ca.allocate(CA::min_hole_size);
    CHECK(seg2.data != nullptr);
    env.ca.deallocate(seg2.data, seg2.count);

    env.ca.deallocate(seg.data, used);
  } else {
    env.ca.deallocate(seg.data, seg.count);
  }

  printf("  trim: ok\n");
}

// ── sub-min deallocate ───────────────────────────────────────────────

static void test_sub_min_dealloc() {
  test_env env;

  // Allocate a page and carve out a piece smaller than min_hole_size
  auto page = env.ca.allocate(alloc_t::page_size);
  CHECK(page.data != nullptr);

  // Keep first min_hole_size-1 bytes, free the rest
  auto keep = static_cast<CA::size_type>(CA::min_hole_size - 1);
  auto rest = page.count - keep;
  env.ca.deallocate(page.data + keep, rest);

  // Now free the tiny piece — too small for the free tree
  env.ca.deallocate(page.data, keep);

  // The page should still be reclaimable eventually via fresh alloc
  auto seg = env.ca.allocate(alloc_t::page_size);
  CHECK(seg.data != nullptr);
  env.ca.deallocate(seg.data, seg.count);

  printf("  sub_min_dealloc: ok\n");
}

// ── final page reclamation ───────────────────────────────────────────

static void test_final_page_reclaim() {
  test_env env;

  constexpr ogi::size_t page_count =
      (ogi::size_t{1} << 32) / alloc_t::page_size;

  // Force the chain allocator's next fresh page to be the final addressable
  // page.  Its one-past address is 2^32, which does not fit in CA::size_type.
  auto held = env.pa.allocate(static_cast<alloc_t::page_t>(page_count - 1));
  CHECK(held != static_cast<alloc_t::page_t>(~alloc_t::page_t{0}));

  auto seg = env.ca.allocate(alloc_t::page_size);
  CHECK(seg.data != nullptr);
  CHECK(seg.count == alloc_t::page_size);

  env.ca.deallocate(seg.data, seg.count);

  // Reclaiming the final page must remove its free-node from both allocator
  // trees before the backing page is poisoned.  A stale size-tree node used to
  // make this allocation read poisoned final-page metadata under ASan.
  auto seg2 = env.ca.allocate(alloc_t::page_size);
  CHECK(seg2.data != nullptr);
  env.ca.deallocate(seg2.data, seg2.count);

  env.pa.deallocate(held, static_cast<alloc_t::page_t>(page_count - 1));

  printf("  final_page_reclaim: ok\n");
}

// ── cross-page hole during reclamation ───────────────────────────────

static void test_cross_page_reclaim() {
  test_env env;

  // Allocate two contiguous pages
  auto seg = env.ca.allocate(alloc_t::page_size * 2);
  CHECK(seg.data != nullptr);

  auto base = seg.data;
  auto pg = alloc_t::page_size;

  // Create a hole that crosses the page boundary:
  // Keep first 100 bytes and last 100 bytes, free the middle
  auto used_front = static_cast<CA::size_type>(100);
  auto used_back = static_cast<CA::size_type>(100);
  auto mid_start = used_front;
  auto mid_len = seg.count - used_front - used_back;

  env.ca.deallocate(base + mid_start, mid_len);

  // Now free the front — first page might become reclaimable
  // (if the cross-page hole is properly split)
  env.ca.deallocate(base, used_front);

  // Free the back — second page might become reclaimable
  env.ca.deallocate(base + seg.count - used_back, used_back);

  // Both pages should have been reclaimed; allocate to verify
  auto check = env.ca.allocate(pg);
  CHECK(check.data != nullptr);
  env.ca.deallocate(check.data, check.count);

  printf("  cross_page_reclaim: ok\n");
}

// ── coalescing: free right neighbor merges ───────────────────────────

static void test_coalesce_right() {
  test_env env;

  auto page = env.ca.allocate(alloc_t::page_size);
  CHECK(page.data != nullptr);
  auto base = page.data;
  auto total = page.count;

  // Free A=[0,200) then B=[200,400) — B is right neighbor, should merge
  env.ca.deallocate(base, 200);
  env.ca.deallocate(base + 200, 200);

  // The merged hole should be [0,400) — allocating 300 should get it
  auto seg = env.ca.allocate(300);
  CHECK(seg.data != nullptr);
  CHECK(seg.data == base);
  CHECK(seg.count == 400);

  env.ca.deallocate(seg.data, seg.count);
  env.ca.deallocate(base + 400, total - 400);

  printf("  coalesce_right: ok\n");
}

// ── coalescing: free left neighbor merges ────────────────────────────

static void test_coalesce_left() {
  test_env env;

  auto page = env.ca.allocate(alloc_t::page_size);
  CHECK(page.data != nullptr);
  auto base = page.data;
  auto total = page.count;

  // Free B=[200,400) then A=[0,200) — A's right neighbor B exists
  env.ca.deallocate(base + 200, 200);
  env.ca.deallocate(base, 200);

  // The merged hole should be [0,400)
  auto seg = env.ca.allocate(300);
  CHECK(seg.data != nullptr);
  CHECK(seg.data == base);
  CHECK(seg.count == 400);

  env.ca.deallocate(seg.data, seg.count);
  env.ca.deallocate(base + 400, total - 400);

  printf("  coalesce_left: ok\n");
}

// ── coalescing: three-way merge ─────────────────────────────────────

static void test_coalesce_both() {
  test_env env;

  auto page = env.ca.allocate(alloc_t::page_size);
  CHECK(page.data != nullptr);
  auto base = page.data;
  auto total = page.count;

  // Free A=[0,200) and C=[400,600), leaving B=[200,400) user-held
  env.ca.deallocate(base, 200);
  env.ca.deallocate(base + 400, 200);

  // Now free B — should merge A+B+C into [0,600)
  env.ca.deallocate(base + 200, 200);

  auto seg = env.ca.allocate(500);
  CHECK(seg.data != nullptr);
  CHECK(seg.data == base);
  CHECK(seg.count == 600);

  env.ca.deallocate(seg.data, seg.count);
  env.ca.deallocate(base + 600, total - 600);

  printf("  coalesce_both: ok\n");
}

// ── coalescing: sub-minimum free absorbed by neighbor ────────────────

static void test_sub_min_coalesce() {
  test_env env;

  auto page = env.ca.allocate(alloc_t::page_size);
  CHECK(page.data != nullptr);
  auto base = page.data;
  auto total = page.count;

  // Free a large chunk, then free a tiny adjacent piece (< min_hole_size).
  // With slabs enabled, make the merged hole land exactly on a size class so
  // the small-allocation bounded-reuse rule can take it from the free tree.
  auto tiny = static_cast<CA::size_type>(CA::min_hole_size - 1);
  CA::size_type merged;
  if constexpr (CA::debug_slab_enabled()) {
    merged = static_cast<CA::size_type>(CA::debug_slab_class_size(
        CA::debug_slab_class_index_for(200)));
  } else {
    merged = static_cast<CA::size_type>(200 + tiny);
  }
  auto big = static_cast<CA::size_type>(merged - tiny);
  env.ca.deallocate(base, big);
  env.ca.deallocate(base + big, tiny);

  // The tiny piece should be absorbed — merged hole is `merged` bytes.
  auto seg = env.ca.allocate(merged);
  CHECK(seg.data != nullptr);
  CHECK(seg.data == base);
  CHECK(seg.count == merged);

  env.ca.deallocate(seg.data, seg.count);
  env.ca.deallocate(base + merged, total - merged);

  printf("  sub_min_coalesce: ok\n");
}

// ── multiple alloc/dealloc cycles ────────────────────────────────────

static void test_stress() {
  test_env env;

  constexpr int ROUNDS = 50;
  constexpr int PER_ROUND = 20;

  for (int r = 0; r < ROUNDS; ++r) {
    ogi::byte* ptrs[PER_ROUND];
    CA::size_type sizes[PER_ROUND];

    for (int i = 0; i < PER_ROUND; ++i) {
      auto sz = static_cast<CA::size_type>((i + 1) * CA::min_hole_size);
      auto seg = env.ca.allocate(sz);
      CHECK(seg.data != nullptr);
      CHECK(seg.count >= sz);
      ::memset(seg.data, (unsigned char)(r ^ i), seg.count);
      ptrs[i] = seg.data;
      sizes[i] = seg.count;
    }

    // Free in reverse order
    for (int i = PER_ROUND - 1; i >= 0; --i) {
      env.ca.deallocate(ptrs[i], sizes[i]);
    }
  }

  printf("  stress: ok\n");
}

int main() {
  test_basic();
  test_recycle();
  test_best_fit();
  test_page_reclamation();
  test_many_small();
  test_cross_page();
  test_scatter();
  test_scatter_mixed();
  test_trim();
  test_sub_min_dealloc();
  test_final_page_reclaim();
  test_cross_page_reclaim();
  test_coalesce_right();
  test_coalesce_left();
  test_coalesce_both();
  test_sub_min_coalesce();
  test_stress();

  return ::ogi::test::report("test_chain_allocator");
}
