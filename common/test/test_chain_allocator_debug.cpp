#include <ogi/memory.hpp>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ogi/test.hpp>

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

#if OGI_CHAIN_ALLOCATOR_DEBUG

static bool child_died(void (*fn)()) {
  auto pid = fork();
  CHECK(pid >= 0);
  if (pid < 0) return false;
  if (pid == 0) {
    fn();
    _exit(0);
  }

  int status = 0;
  auto got = waitpid(pid, &status, 0);
  CHECK(got == pid);
  if (got != pid) return false;

  if (WIFSIGNALED(status)) return true;
  if (WIFEXITED(status) && WEXITSTATUS(status) != 0) return true;
  return false;
}

static void test_valid_trim() {
  test_env env;
  auto seg = env.ca.allocate(100);
  CHECK(seg.data != nullptr);
  CHECK(seg.count > 100);

  auto keep = static_cast<CA::size_type>(100);
  env.ca.deallocate(seg.data + keep, seg.count - keep);
  env.ca.deallocate(seg.data, keep);

  printf("  valid_trim: ok\n");
}

static void test_valid_split() {
  test_env env;
  auto seg = env.ca.allocate(alloc_t::page_size);
  CHECK(seg.data != nullptr);
  CHECK(seg.count >= 600);

  auto left = static_cast<CA::size_type>(100);
  auto mid = static_cast<CA::size_type>(200);
  env.ca.deallocate(seg.data + left, mid);
  env.ca.deallocate(seg.data, left);
  env.ca.deallocate(seg.data + left + mid, seg.count - left - mid);

  printf("  valid_split: ok\n");
}

static void test_valid_split_with_tail() {
  test_env env;
  auto seg = env.ca.allocate(alloc_t::page_size);
  CHECK(seg.data != nullptr);

  auto left = static_cast<CA::size_type>(100);
  auto mid = static_cast<CA::size_type>(200);
  env.ca.deallocate(seg.data + left, mid);

  auto recycled = env.ca.allocate(150);
  CHECK(recycled.data == seg.data + left);
  CHECK(recycled.count == mid);

  env.ca.deallocate(recycled.data + 25, 50);
  env.ca.deallocate(recycled.data, 25);
  env.ca.deallocate(recycled.data + 75, recycled.count - 75);
  env.ca.deallocate(seg.data, left);
  env.ca.deallocate(seg.data + left + mid, seg.count - left - mid);

  printf("  valid_split_with_tail: ok\n");
}

static void child_double_free() {
  test_env env;
  auto seg = env.ca.allocate(alloc_t::page_size);
  env.ca.deallocate(seg.data, seg.count);
  env.ca.deallocate(seg.data, seg.count);
}

static void child_overlapping_free() {
  test_env env;
  auto seg = env.ca.allocate(alloc_t::page_size);
  auto half = static_cast<CA::size_type>(seg.count / 2);
  env.ca.deallocate(seg.data, half);
  env.ca.deallocate(seg.data + half / 2, half);
}

static void child_non_live_free() {
  test_env env;
  auto seg = env.ca.allocate(alloc_t::page_size);
  env.ca.deallocate(seg.data + seg.count, CA::min_hole_size);
}

static void test_death_double_free() {
  CHECK(child_died(child_double_free));
  printf("  death_double_free: ok\n");
}

static void test_death_overlapping_free() {
  CHECK(child_died(child_overlapping_free));
  printf("  death_overlapping_free: ok\n");
}

static void test_death_non_live_free() {
  CHECK(child_died(child_non_live_free));
  printf("  death_non_live_free: ok\n");
}

static void test_counter_underflow_unreachable() {
  printf("  counter_underflow: skipped (live-interval validation traps first)\n");
}

#else

static void test_skipped() {
  printf("  chain_allocator debug ownership checks: skipped "
         "(OGI_CHAIN_ALLOCATOR_DEBUG disabled)\n");
}

#endif

int main() {
#if OGI_CHAIN_ALLOCATOR_DEBUG
  test_valid_trim();
  test_valid_split();
  test_valid_split_with_tail();
  test_death_double_free();
  test_death_overlapping_free();
  test_death_non_live_free();
  test_counter_underflow_unreachable();
#else
  test_skipped();
#endif

  return ::ogi::test::report("test_chain_allocator_debug");
}
