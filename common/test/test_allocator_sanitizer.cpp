#include <ogi/coro/detail/frame_page_alloc.hpp>
#include <ogi/coro/detail/recycling_pool.hpp>
#include <ogi/memory.hpp>
#include <ogi/sanitizer.hpp>

#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

namespace m = ogi;

template <class A>
struct metadata_buffer {
  char* ptr{};

  metadata_buffer() noexcept {
    void* p = nullptr;
    m::size_t alignment = A::metadata_alignment;
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    if (posix_memalign(&p, alignment, A::metadata_size) == 0)
      ptr = static_cast<char*>(p);
  }

  ~metadata_buffer() noexcept { free(ptr); }

  char* data() const noexcept { return ptr; }
};

static int page_allocator_poison_state() {
#if defined(OGI_ASAN)
  using PA = m::page_allocator<16, 6>;

  alignas(8) char meta[PA::metadata_size];
  m::mapped_region<16> region{m::size_t{1} << 16};
  PA pa{meta, region.as_span().data};

  auto page = pa.allocate(2);
  CHECK(page != PA::nil_page, "page_alloc_non_nil");
  auto* ptr = region.as_span().data + (static_cast<m::size_t>(page) << 6);
  constexpr m::size_t bytes = PA::page_size * 2;

  CHECK(!m::sanitizer::address_is_poisoned(ptr), "page_alloc_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(ptr + bytes - 1),
        "page_alloc_unpoison_last");

  pa.deallocate(page, 2);
  CHECK(m::sanitizer::address_is_poisoned(ptr), "page_free_poison_first");
  CHECK(m::sanitizer::address_is_poisoned(ptr + bytes - 1),
        "page_free_poison_last");
  CHECK(m::sanitizer::range_is_poisoned(ptr, bytes), "page_free_poison_range");

  auto page2 = pa.allocate(2);
  CHECK(page2 != PA::nil_page, "page_realloc_non_nil");
  auto* ptr2 = region.as_span().data + (static_cast<m::size_t>(page2) << 6);
  CHECK(!m::sanitizer::address_is_poisoned(ptr2),
        "page_realloc_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(ptr2 + bytes - 1),
        "page_realloc_unpoison_last");
  pa.deallocate(page2, 2);

  CHECK(pa.try_allocate_exact(PA::page_t{10}, PA::page_t{2}),
        "page_exact_alloc");
  auto* exact = region.as_span().data + 10 * PA::page_size;
  CHECK(!m::sanitizer::address_is_poisoned(exact),
        "page_exact_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(exact + bytes - 1),
        "page_exact_unpoison_last");
  pa.deallocate(PA::page_t{10}, PA::page_t{2});
  CHECK(m::sanitizer::range_is_poisoned(exact, bytes),
        "page_exact_free_poisoned");

  CHECK(pa.try_allocate_exact(PA::page_t{20}, PA::page_t{2}),
        "page_growth_owner");
  CHECK(pa.try_expand_right(PA::page_t{20}, PA::page_t{2}, PA::page_t{2}),
        "page_growth_suffix");
  auto* grown = region.as_span().data + 20 * PA::page_size;
  CHECK(!m::sanitizer::address_is_poisoned(grown),
        "page_growth_prefix_unpoisoned");
  CHECK(!m::sanitizer::address_is_poisoned(grown + 4 * PA::page_size - 1),
        "page_growth_suffix_unpoisoned");
  pa.deallocate(PA::page_t{20}, PA::page_t{4});

  printf("PASS: page_allocator_poison_state\n");
#else
  printf("SKIP: page_allocator_poison_state (ASan disabled)\n");
#endif
  return EXIT_SUCCESS;
}

static int chain_allocator_poison_state() {
#if defined(OGI_ASAN)
  using PA = m::page_allocator<32, 14>;
  using CA = m::chain_allocator<PA>;

  metadata_buffer<PA> pa_meta;
  metadata_buffer<CA> ca_meta;
  CHECK(pa_meta.data() != nullptr, "chain_pa_metadata_alloc");
  CHECK(ca_meta.data() != nullptr, "chain_ca_metadata_alloc");
  m::mapped_region<32> region{m::size_t{1} << 32};
  PA pa{pa_meta.data(), region.as_span().data};
  CA ca{pa, ca_meta.data()};

  auto large_request =
      static_cast<CA::size_type>(CA::debug_slab_max_slot_bytes() + 1);
  auto seg = ca.allocate(large_request);
  CHECK(seg.data != nullptr, "chain_alloc_nonnull");
  CHECK(!m::sanitizer::address_is_poisoned(seg.data),
        "chain_alloc_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(seg.data + seg.count - 1),
        "chain_alloc_unpoison_last");

  auto used = static_cast<CA::size_type>(CA::min_hole_size);
  auto suffix = static_cast<CA::size_type>(seg.count - used);
  CHECK(suffix > CA::min_hole_size, "chain_suffix_large_enough");
  ca.deallocate(seg.data + used, suffix);
  CHECK(!m::sanitizer::address_is_poisoned(seg.data + used),
        "chain_hole_header_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(seg.data + used + CA::min_hole_size -
                                           1),
        "chain_hole_header_unpoison_last");
  CHECK(m::sanitizer::address_is_poisoned(seg.data + used + CA::min_hole_size),
        "chain_suffix_interior_poisoned");
  CHECK(m::sanitizer::address_is_poisoned(seg.data + seg.count - 1),
        "chain_suffix_last_poisoned");

  // Stay on the large-allocation path: a min_hole_size request is served by
  // the slab frontend and intentionally need not consume this large suffix.
  auto recycled = ca.allocate(large_request);
  CHECK(recycled.data == seg.data + used, "chain_recycle_suffix_ptr");
  CHECK(recycled.count == suffix, "chain_recycle_suffix_size");
  CHECK(!m::sanitizer::address_is_poisoned(recycled.data),
        "chain_recycle_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(recycled.data + recycled.count - 1),
        "chain_recycle_unpoison_last");
  ca.deallocate(recycled.data, recycled.count);
  ca.deallocate(seg.data, used);
  CHECK(m::sanitizer::address_is_poisoned(seg.data),
        "chain_reclaim_poison_first");
  CHECK(m::sanitizer::address_is_poisoned(seg.data + seg.count - 1),
        "chain_reclaim_poison_last");

  auto coalesce = ca.allocate(large_request);
  CHECK(coalesce.data != nullptr, "chain_coalesce_alloc_nonnull");
  auto h = static_cast<CA::size_type>(CA::min_hole_size);
  CHECK(coalesce.count > h * 2, "chain_coalesce_room");
  ca.deallocate(coalesce.data, h);
  ca.deallocate(coalesce.data + h, h);
  CHECK(!m::sanitizer::address_is_poisoned(coalesce.data),
        "chain_coalesce_header_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(coalesce.data + h - 1),
        "chain_coalesce_header_unpoison_last");
  CHECK(m::sanitizer::address_is_poisoned(coalesce.data + h),
        "chain_coalesce_old_header_poisoned");
  CHECK(!m::sanitizer::address_is_poisoned(coalesce.data + h * 2),
        "chain_coalesce_live_tail_unpoisoned");
  ca.deallocate(coalesce.data + h * 2,
                static_cast<CA::size_type>(coalesce.count - h * 2));
  CHECK(m::sanitizer::address_is_poisoned(coalesce.data),
        "chain_coalesce_reclaim_poison_first");

  CA::size_type want = static_cast<CA::size_type>(PA::page_size * 2 + h);
  CA::segment out[4];
  auto n = ca.allocate(want, out, 4);
  CHECK(n > 0, "chain_scatter_segments");
  CHECK(want == 0, "chain_scatter_satisfied");
  for (m::size_t i = 0; i < n; ++i) {
    CHECK(!m::sanitizer::address_is_poisoned(out[i].data),
          "chain_scatter_unpoison_first");
    CHECK(!m::sanitizer::address_is_poisoned(out[i].data + out[i].count - 1),
          "chain_scatter_unpoison_last");
    ca.deallocate(out[i].data, out[i].count);
  }

  printf("PASS: chain_allocator_poison_state\n");
#else
  printf("SKIP: chain_allocator_poison_state (ASan disabled)\n");
#endif
  return EXIT_SUCCESS;
}

static int recycling_pool_poison_state() {
#if defined(OGI_ASAN)
  static constexpr m::frame_class_options classes[] = {{64, 2, 64}};
  static constexpr m::frame_domain_options options{
      classes, 1, m::frame_oversize_policy::reject, m::no_frame_class, {}};
  static constexpr auto required = m::frame_domain::requirements(options);
  static_assert(required.has_value());
  alignas(64) static unsigned char storage[required->backing_bytes];
  auto region = m::borrowed_region<m::frame_domain_storage_tag>::try_make(
      storage, sizeof(storage), required->alignment,
      m::resource_provenance{0xa51});
  CHECK(region.has_value(), "pool_region");
  auto domain = m::frame_domain::try_prepare(*region, options);
  CHECK(domain.has_value(), "pool_domain");
  m::recycling_pool pool{*domain};
  constexpr m::size_t request = 64;
  constexpr m::size_t cls = 64;
  constexpr m::size_t header = sizeof(void*);

  auto* ptr = static_cast<m::byte*>(pool.allocate(request));
  CHECK(ptr != nullptr, "pool_alloc_nonnull");
  CHECK(!m::sanitizer::address_is_poisoned(ptr), "pool_alloc_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(ptr + cls - 1),
        "pool_alloc_unpoison_last");

  pool.deallocate(ptr, request);
  CHECK(!m::sanitizer::address_is_poisoned(ptr),
        "pool_free_next_header_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(ptr + header - 1),
        "pool_free_next_header_unpoison_last");
  CHECK(m::sanitizer::address_is_poisoned(ptr + header),
        "pool_free_payload_poisoned");
  CHECK(m::sanitizer::address_is_poisoned(ptr + cls - 1),
        "pool_free_last_poisoned");

  auto* ptr2 = static_cast<m::byte*>(pool.allocate(request));
  CHECK(ptr2 == ptr, "pool_class_reuse_ptr");
  CHECK(!m::sanitizer::address_is_poisoned(ptr2),
        "pool_realloc_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(ptr2 + cls - 1),
        "pool_realloc_unpoison_last");
  pool.deallocate(ptr2, request);

  printf("PASS: recycling_pool_poison_state\n");
#else
  printf("SKIP: recycling_pool_poison_state (ASan disabled)\n");
#endif
  return EXIT_SUCCESS;
}

static int frame_page_alloc_poison_state() {
#if defined(OGI_ASAN)
  static constexpr m::frame_class_options classes[] = {{4096, 2, 4096}};
  static constexpr m::frame_domain_options options{
      classes, 1, m::frame_oversize_policy::planned_page_class, 0, {}};
  static constexpr auto required = m::frame_domain::requirements(options);
  static_assert(required.has_value());
  alignas(4096) static unsigned char storage[required->backing_bytes];
  auto region = m::borrowed_region<m::frame_domain_storage_tag>::try_make(
      storage, sizeof(storage), required->alignment,
      m::resource_provenance{0xa52});
  CHECK(region.has_value(), "frame_region");
  auto domain = m::frame_domain::try_prepare(*region, options);
  CHECK(domain.has_value(), "frame_domain");
  m::frame_page_alloc alloc{*domain};
  constexpr m::size_t request = 200;
  constexpr m::size_t rounded = 4096;

  auto* ptr = static_cast<m::byte*>(alloc.allocate(request));
  CHECK(ptr != nullptr, "frame_alloc_nonnull");
  CHECK(!m::sanitizer::address_is_poisoned(ptr), "frame_alloc_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(ptr + rounded - 1),
        "frame_alloc_unpoison_last");

  alloc.deallocate(ptr, request);
  CHECK(!m::sanitizer::address_is_poisoned(ptr),
        "frame_free_next_header_unpoisoned");
  CHECK(m::sanitizer::address_is_poisoned(ptr + sizeof(void*)),
        "frame_free_payload_poisoned");
  CHECK(m::sanitizer::address_is_poisoned(ptr + rounded - 1),
        "frame_free_poison_last");

  auto* ptr2 = static_cast<m::byte*>(alloc.allocate(request));
  CHECK(ptr2 != nullptr, "frame_realloc_nonnull");
  CHECK(!m::sanitizer::address_is_poisoned(ptr2),
        "frame_realloc_unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(ptr2 + rounded - 1),
        "frame_realloc_unpoison_last");
  alloc.deallocate(ptr2, request);

  printf("PASS: frame_page_alloc_poison_state\n");
#else
  printf("SKIP: frame_page_alloc_poison_state (ASan disabled)\n");
#endif
  return EXIT_SUCCESS;
}

int main() {
  if (page_allocator_poison_state() != EXIT_SUCCESS) return EXIT_FAILURE;
  if (chain_allocator_poison_state() != EXIT_SUCCESS) return EXIT_FAILURE;
  if (recycling_pool_poison_state() != EXIT_SUCCESS) return EXIT_FAILURE;
  if (frame_page_alloc_poison_state() != EXIT_SUCCESS) return EXIT_FAILURE;
  return EXIT_SUCCESS;
}
