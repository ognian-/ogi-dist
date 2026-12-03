#include <ogi/memory.hpp>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef MINCORE_INCORE
#define MINCORE_INCORE 1
#endif

// page_allocator<16, 6>: 1024 pages, 16 L0 words, ~146 B metadata
using PA = ogi::page_allocator<16, 6>;
using page_t = PA::page_t;

// page_allocator<20, 6>: 16384 pages, 256 L0 words, ~2309 B metadata
using PA_large = ogi::page_allocator<20, 6>;
using page_t_large = PA_large::page_t;

// page_allocator<18, 12>: 64 pages of 4096 bytes for mman integration tests
using PA_mman = ogi::page_allocator<18, 12>;
using page_t_mman = PA_mman::page_t;

int main() {
  // single page allocate/deallocate
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);

    auto p1 = pa.allocate(1);
    if (p1 == PA::nil_page) {
      fprintf(stderr, "FAIL: single page allocation returned nil\n");
      return EXIT_FAILURE;
    }

    pa.deallocate(p1, 1);
    auto p2 = pa.allocate(1);
    // After dealloc + alloc, should get back a valid page (possibly same)
    if (p2 == PA::nil_page) {
      fprintf(stderr, "FAIL: realloc after dealloc returned nil\n");
      return EXIT_FAILURE;
    }
    pa.deallocate(p2, 1);

    printf("PASS: single page allocate/deallocate\n");
  }

  // multi-page single-word: allocate several groups, verify no overlap
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);

    auto p1 = pa.allocate(4);
    auto p2 = pa.allocate(4);
    if (p1 == PA::nil_page || p2 == PA::nil_page) {
      fprintf(stderr, "FAIL: multi-page allocation returned nil\n");
      return EXIT_FAILURE;
    }
    // Must not overlap: ranges [p1, p1+4) and [p2, p2+4) are disjoint
    bool overlap = (p1 < p2 + 4) && (p2 < p1 + 4);
    if (overlap) {
      fprintf(stderr, "FAIL: multi-page allocations overlap: %u and %u\n",
              (unsigned)p1, (unsigned)p2);
      return EXIT_FAILURE;
    }
    pa.deallocate(p1, 4);
    pa.deallocate(p2, 4);

    printf("PASS: multi-page single-word\n");
  }

  // multi-page multi-word (> 64 pages, spans L0 word boundaries)
  {
    alignas(8) char meta[PA_large::metadata_size];
    PA_large pa(meta);

    auto p1 = pa.allocate(100);
    auto p2 = pa.allocate(200);
    if (p1 == PA_large::nil_page || p2 == PA_large::nil_page) {
      fprintf(stderr, "FAIL: multi-word allocation returned nil\n");
      return EXIT_FAILURE;
    }
    bool overlap = (p1 < p2 + 200) && (p2 < p1 + 100);
    if (overlap) {
      fprintf(stderr, "FAIL: multi-word allocations overlap: %u and %u\n",
              (unsigned)p1, (unsigned)p2);
      return EXIT_FAILURE;
    }
    pa.deallocate(p1, 100);
    pa.deallocate(p2, 200);

    // re-allocate after dealloc
    auto p3 = pa.allocate(100);
    if (p3 == PA_large::nil_page) {
      fprintf(stderr, "FAIL: multi-word realloc returned nil\n");
      return EXIT_FAILURE;
    }
    pa.deallocate(p3, 100);

    printf("PASS: multi-page multi-word\n");
  }

  // exhaustion and recovery
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);

    // allocate all 1024 pages in chunks of 64
    page_t blocks[16];
    for (int i = 0; i < 16; ++i) {
      blocks[i] = pa.allocate(64);
      if (blocks[i] == PA::nil_page) {
        fprintf(stderr, "FAIL: exhaustion alloc %d returned nil\n", i);
        return EXIT_FAILURE;
      }
    }

    // next allocation should fail
    auto exhausted = pa.allocate(1);
    if (exhausted != PA::nil_page) {
      fprintf(stderr, "FAIL: expected nil after exhaustion, got %u\n",
              (unsigned)exhausted);
      return EXIT_FAILURE;
    }

    // free some, re-allocate
    pa.deallocate(blocks[5], 64);
    auto recovered = pa.allocate(64);
    if (recovered == PA::nil_page) {
      fprintf(stderr, "FAIL: recovery alloc returned nil\n");
      return EXIT_FAILURE;
    }

    // clean up
    for (int i = 0; i < 16; ++i) {
      if (i == 5)
        pa.deallocate(recovered, 64);
      else
        pa.deallocate(blocks[i], 64);
    }

    printf("PASS: exhaustion and recovery\n");
  }

  // deallocate is idempotent on bits (wait-free property)
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);

    auto p1 = pa.allocate(8);
    pa.deallocate(p1, 8);
    // allocating again after dealloc should succeed
    auto p2 = pa.allocate(8);
    if (p2 == PA::nil_page) {
      fprintf(stderr, "FAIL: alloc after dealloc returned nil\n");
      return EXIT_FAILURE;
    }
    pa.deallocate(p2, 8);

    printf("PASS: dealloc/realloc cycle\n");
  }

  // concurrent: two threads allocating non-overlapping pages
  {
    alignas(8) char meta[PA_large::metadata_size];
    PA_large pa(meta);

    constexpr int per_thread = 200;

    struct ctx {
      PA_large* pa;
      page_t_large results[per_thread];
      int count;
    };
    auto alloc_worker = [](void* arg) -> void* {
      auto* c = static_cast<ctx*>(arg);
      for (int i = 0; i < c->count; ++i) c->results[i] = c->pa->allocate(1);
      return nullptr;
    };
    ctx ca{.pa = &pa, .results = {}, .count = per_thread};
    ctx cb{.pa = &pa, .results = {}, .count = per_thread};
    pthread_t t1, t2;
    pthread_create(&t1, nullptr, alloc_worker, &ca);
    pthread_create(&t2, nullptr, alloc_worker, &cb);
    pthread_join(t1, nullptr);
    pthread_join(t2, nullptr);

    // verify no nil and no duplicates
    bool seen[16384] = {};
    for (int i = 0; i < per_thread; ++i) {
      if (ca.results[i] == PA_large::nil_page ||
          cb.results[i] == PA_large::nil_page) {
        fprintf(stderr, "FAIL: concurrent alloc returned nil at %d\n", i);
        return EXIT_FAILURE;
      }
      if (seen[ca.results[i]] || seen[cb.results[i]]) {
        fprintf(stderr, "FAIL: concurrent alloc duplicate page\n");
        return EXIT_FAILURE;
      }
      seen[ca.results[i]] = true;
      seen[cb.results[i]] = true;
    }

    // clean up
    for (int i = 0; i < per_thread; ++i) {
      pa.deallocate(ca.results[i], 1);
      pa.deallocate(cb.results[i], 1);
    }

    printf("PASS: concurrent allocation\n");
  }

  // concurrent: two threads deallocating disjoint ranges
  {
    alignas(8) char meta[PA_large::metadata_size];
    PA_large pa(meta);

    constexpr int per_thread = 100;
    page_t_large blk_a[per_thread], blk_b[per_thread];
    for (int i = 0; i < per_thread; ++i) blk_a[i] = pa.allocate(1);
    for (int i = 0; i < per_thread; ++i) blk_b[i] = pa.allocate(1);

    struct ctx {
      PA_large* pa;
      page_t_large* pages;
      int count;
    };
    auto dealloc_worker = [](void* arg) -> void* {
      auto* c = static_cast<ctx*>(arg);
      for (int i = 0; i < c->count; ++i) c->pa->deallocate(c->pages[i], 1);
      return nullptr;
    };
    ctx ca{.pa = &pa, .pages = blk_a, .count = per_thread};
    ctx cb{.pa = &pa, .pages = blk_b, .count = per_thread};
    pthread_t t1, t2;
    pthread_create(&t1, nullptr, dealloc_worker, &ca);
    pthread_create(&t2, nullptr, dealloc_worker, &cb);
    pthread_join(t1, nullptr);
    pthread_join(t2, nullptr);

    // verify we can re-allocate all pages
    auto check = pa.allocate(1);
    if (check == PA_large::nil_page) {
      fprintf(stderr, "FAIL: alloc after concurrent dealloc returned nil\n");
      return EXIT_FAILURE;
    }
    pa.deallocate(check, 1);

    printf("PASS: concurrent dealloc\n");
  }

  // concurrent: alloc + dealloc interleaved
  {
    alignas(8) char meta[PA_large::metadata_size];
    PA_large pa(meta);

    constexpr int per_thread = 100;
    struct ctx {
      PA_large* pa;
      int count;
    };
    auto worker = [](void* arg) -> void* {
      auto* c = static_cast<ctx*>(arg);
      for (int i = 0; i < c->count; ++i) {
        auto p = c->pa->allocate(1);
        if (p != PA_large::nil_page) c->pa->deallocate(p, 1);
      }
      return nullptr;
    };
    ctx c{.pa = &pa, .count = per_thread};
    pthread_t t1, t2;
    pthread_create(&t1, nullptr, worker, &c);
    pthread_create(&t2, nullptr, worker, &c);
    pthread_join(t1, nullptr);
    pthread_join(t2, nullptr);

    printf("PASS: concurrent alloc+dealloc\n");
  }

  // mmap-backed allocator with madvise
  {
    constexpr auto region_size = PA_large::page_size * 16384;
    auto* region =
        reinterpret_cast<ogi::byte*>(ogi::mmap<ogi::capi::trap_policy>(
            nullptr, region_size, {ogi::prot::read, ogi::prot::write},
            {ogi::map_flag::private_, ogi::map_flag::anon}, -1, 0));

    alignas(8) char meta[PA_large::metadata_size];
    PA_large pa(meta, region);

    auto p1 = pa.allocate(4);
    if (p1 == PA_large::nil_page) {
      fprintf(stderr, "FAIL: mmap-backed allocation returned nil\n");
      return EXIT_FAILURE;
    }

    // write through the region to verify mapping
    auto* addr = region + (size_t)p1 * PA_large::page_size;
    *reinterpret_cast<char*>(addr) = 42;

    pa.deallocate(p1, 4);  // triggers madvise(MADV_FREE)

    auto p2 = pa.allocate(4);
    if (p2 == PA_large::nil_page) {
      fprintf(stderr, "FAIL: alloc after madvise returned nil\n");
      return EXIT_FAILURE;
    }
    pa.deallocate(p2, 4);

    OGI_UNPOISON(region, region_size);
    ogi::munmap<ogi::capi::trap_policy>(region, region_size);
    printf("PASS: mmap-backed allocator with madvise\n");
  }

  // prefault and incore (4K pages for system page alignment)
  {
    constexpr auto region_size = PA_mman::page_size * 64;
    auto* region =
        reinterpret_cast<ogi::byte*>(ogi::mmap<ogi::capi::trap_policy>(
            nullptr, region_size, {ogi::prot::read, ogi::prot::write},
            {ogi::map_flag::private_, ogi::map_flag::anon}, -1, 0));

    alignas(8) char meta[PA_mman::metadata_size];
    PA_mman pa(meta, region);

    auto p1 = pa.allocate(8);
    if (p1 == PA_mman::nil_page) {
      fprintf(stderr, "FAIL: prefault alloc returned nil\n");
      return EXIT_FAILURE;
    }

    pa.prefault(p1, 8);

    char vec[8];
    pa.incore(p1, 8, vec);
#if defined(OGI_ASAN) || defined(OGI_TSAN)
    // Sanitizer runtimes/interceptors can make mincore residency observations
    // unreliable on these lanes; non-sanitizer builds keep the strict check.
    (void)vec;
#else
    for (int i = 0; i < 8; ++i) {
      if (!(vec[i] & MINCORE_INCORE)) {
        fprintf(stderr, "FAIL: page %d not incore after prefault\n", i);
        return EXIT_FAILURE;
      }
    }
#endif

    pa.deallocate(p1, 8);
    OGI_UNPOISON(region, region_size);
    ogi::munmap<ogi::capi::trap_policy>(region, region_size);
    printf("PASS: prefault and incore\n");
  }

  // null base backward compat
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);  // no base pointer

    auto p1 = pa.allocate(1);
    if (p1 == PA::nil_page) {
      fprintf(stderr, "FAIL: null-base alloc returned nil\n");
      return EXIT_FAILURE;
    }

    pa.deallocate(p1, 1);  // madvise skipped, no crash
    printf("PASS: null base backward compat\n");
  }

  // scatter allocate: basic
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);

    PA::page_run runs[64];
    ogi::size_t count = 10;
    auto nr = pa.allocate(count, runs, 64);
    if (count != 10 || nr == 0) {
      fprintf(stderr, "FAIL: scatter basic: count=%zu nr=%zu\n", (size_t)count,
              (size_t)nr);
      return EXIT_FAILURE;
    }

    // verify total pages matches
    ogi::size_t total = 0;
    for (ogi::size_t i = 0; i < nr; ++i) total += runs[i].count;
    if (total != 10) {
      fprintf(stderr, "FAIL: scatter basic: total=%zu expected 10\n",
              (size_t)total);
      return EXIT_FAILURE;
    }

    // verify no overlapping pages via bitmap
    bool seen[1024] = {};
    for (ogi::size_t i = 0; i < nr; ++i) {
      for (page_t p = runs[i].start; p < runs[i].start + runs[i].count; ++p) {
        if (seen[p]) {
          fprintf(stderr, "FAIL: scatter basic: duplicate page %u\n",
                  (unsigned)p);
          return EXIT_FAILURE;
        }
        seen[p] = true;
      }
    }

    // deallocate using the runs
    for (ogi::size_t i = 0; i < nr; ++i)
      pa.deallocate(runs[i].start, runs[i].count);

    printf("PASS: scatter allocate basic\n");
  }

  // scatter allocate: compressed runs from fragmented state
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);

    // allocate every other page to create fragmentation
    page_t singles[512];
    for (int i = 0; i < 512; ++i) singles[i] = pa.allocate(1);

    // free even-indexed ones → leaves odd-indexed allocated
    for (int i = 0; i < 512; i += 2) pa.deallocate(singles[i], 1);

    // scatter-allocate 100 pages into the fragmented space
    PA::page_run runs[256];
    ogi::size_t count = 100;
    auto nr = pa.allocate(count, runs, 256);
    if (count != 100) {
      fprintf(stderr, "FAIL: scatter frag: got %zu pages, expected 100\n",
              (size_t)count);
      return EXIT_FAILURE;
    }

    // each run should be contiguous within itself
    bool seen[1024] = {};
    for (ogi::size_t i = 0; i < nr; ++i) {
      for (page_t p = runs[i].start; p < runs[i].start + runs[i].count; ++p) {
        if (seen[p]) {
          fprintf(stderr, "FAIL: scatter frag: duplicate page %u\n",
                  (unsigned)p);
          return EXIT_FAILURE;
        }
        seen[p] = true;
      }
    }

    // should have more than 1 run (fragmented), proving compression works
    if (nr < 2) {
      fprintf(stderr, "FAIL: scatter frag: expected multiple runs, got %zu\n",
              (size_t)nr);
      return EXIT_FAILURE;
    }

    for (ogi::size_t i = 0; i < nr; ++i)
      pa.deallocate(runs[i].start, runs[i].count);
    for (int i = 1; i < 512; i += 2) pa.deallocate(singles[i], 1);

    printf("PASS: scatter allocate fragmented\n");
  }

  // scatter allocate: max_runs limits output
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);

    // fragment: allocate every other page
    page_t singles[512];
    for (int i = 0; i < 512; ++i) singles[i] = pa.allocate(1);
    for (int i = 0; i < 512; i += 2) pa.deallocate(singles[i], 1);

    // request 200 pages but only allow 2 output runs
    PA::page_run runs[2];
    ogi::size_t count = 200;
    auto nr = pa.allocate(count, runs, 2);

    // should stop early: nr <= 2, count < 200
    if (nr > 2) {
      fprintf(stderr, "FAIL: scatter limit: nr=%zu exceeds max_runs\n",
              (size_t)nr);
      return EXIT_FAILURE;
    }

    ogi::size_t total = 0;
    for (ogi::size_t i = 0; i < nr; ++i) total += runs[i].count;
    if (total != count) {
      fprintf(stderr, "FAIL: scatter limit: total=%zu != count=%zu\n",
              (size_t)total, (size_t)count);
      return EXIT_FAILURE;
    }

    for (ogi::size_t i = 0; i < nr; ++i)
      pa.deallocate(runs[i].start, runs[i].count);
    for (int i = 1; i < 512; i += 2) pa.deallocate(singles[i], 1);

    printf("PASS: scatter allocate max_runs limit\n");
  }

  // scatter allocate: exhaustion returns partial
  {
    alignas(8) char meta[PA::metadata_size];
    PA pa(meta);

    // exhaust all but 50 pages
    page_t bulk = pa.allocate(static_cast<page_t>(1024 - 50));
    if (bulk == PA::nil_page) {
      fprintf(stderr, "FAIL: scatter exhaust: setup alloc failed\n");
      return EXIT_FAILURE;
    }

    PA::page_run runs[64];
    ogi::size_t count = 100;  // ask for 100, only 50 available
    auto nr = pa.allocate(count, runs, 64);
    if (count != 50) {
      fprintf(stderr, "FAIL: scatter exhaust: got %zu, expected 50\n",
              (size_t)count);
      return EXIT_FAILURE;
    }

    ogi::size_t total = 0;
    for (ogi::size_t i = 0; i < nr; ++i) total += runs[i].count;
    if (total != 50) {
      fprintf(stderr, "FAIL: scatter exhaust: total=%zu != 50\n",
              (size_t)total);
      return EXIT_FAILURE;
    }

    for (ogi::size_t i = 0; i < nr; ++i)
      pa.deallocate(runs[i].start, runs[i].count);
    pa.deallocate(bulk, static_cast<page_t>(1024 - 50));

    printf("PASS: scatter allocate exhaustion\n");
  }

  return EXIT_SUCCESS;
}
