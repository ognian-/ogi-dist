#include <ogi/chain.hpp>
#include <ogi/memory.hpp>

#include <stdio.h>

#include <ogi/test.hpp>

#if OGI_CONTAINER_OBSERVABILITY
#  error "test_alloc_observability_counters_off requires OGI_CONTAINER_OBSERVABILITY=0"
#endif

using page_alloc_t = ogi::page_allocator<21, 12>;
using ca_t = ogi::chain_allocator<page_alloc_t,
                                  ogi::chain_allocator_slab_policy>;
using chain_t = ogi::chain<int, ca_t>;

struct ca_env {
  ogi::mapped_region<page_alloc_t::bits> region;
  ogi::test::metadata_buffer<page_alloc_t> pa_meta;
  page_alloc_t pa;
  ogi::test::metadata_buffer<ca_t> ca_meta;
  ca_t ca;

  ca_env() noexcept
      : region{size_t{1} << page_alloc_t::bits},
        pa_meta{},
        pa{pa_meta.data(), region.as_span().data},
        ca_meta{},
        ca{pa, ca_meta.data()} {}
};

static void check_zero(chain_t::debug_treap_stats const& stats) noexcept {
  CHECK(stats.rebuild_count == 0);
  CHECK(stats.tail_flush_count == 0);
  CHECK(stats.last_rebuild_piece_count == 0);
  CHECK(stats.max_rebuild_piece_count == 0);
  CHECK(stats.total_rebuild_piece_count == 0);
  CHECK(stats.last_rebuild_scratch_bytes == 0);
  CHECK(stats.total_rebuild_scratch_bytes == 0);
}

int main() {
  ca_env env;
  chain_t c{env.ca};

  check_zero(c.debug_treap_stats_snapshot());
  c.reserve(32);
  for (int i = 0; i < 8; ++i) c.push_back(i);
  CHECK(c.at(0) == 0);
  c.push_back(8);
  CHECK(c.at(8) == 8);
  c.emplace(c.iter_at(4), -1);
  CHECK(!(c.iter_at(0) == c.end()));
  check_zero(c.debug_treap_stats_snapshot());

  c.debug_reset_treap_stats();
  check_zero(c.debug_treap_stats_snapshot());

  printf("  counters_off_api_returns_zero: ok\n");
  return ogi::test::report("test_alloc_observability_counters_off");
}
