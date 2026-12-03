#include <ogi/config.hpp>
#include <ogi/coro/deadline_stop.hpp>
#include <ogi/platform/affinity.hpp>
#include <ogi/pthread/thread.hpp>

#include <stdio.h>
#include <stdlib.h>

namespace {

#define CHECK(expression)                                                       \
  do {                                                                         \
    if (!(expression)) {                                                       \
      fprintf(stderr, "test_platform_runtime:%d: %s\n", __LINE__, #expression); \
      abort();                                                                 \
    }                                                                          \
  } while (false)

void check_affinity() {
  using namespace ogi::platform;
  cpu_mask boundary;
  CHECK(!boundary.contains(cpu_mask::cpu_limit));
  CHECK(!boundary.set(cpu_mask::cpu_limit));
  CHECK(boundary.set(cpu_mask::cpu_limit - 1));
  CHECK(boundary.contains(cpu_mask::cpu_limit - 1));
  CHECK(!boundary.contains(0));

  cpu_mask baseline;
#if OGI_PLATFORM_LINUX
  CHECK(read_current_affinity(baseline) == 0);
  unsigned cpu = 0;
  while (cpu < cpu_mask::cpu_limit && !baseline.contains(cpu)) ++cpu;
  CHECK(cpu < cpu_mask::cpu_limit);

  cpu_topology unchanged{.package = 37, .core = 93};
  CHECK(read_cpu_topology(cpu_mask::cpu_limit, unchanged) == EINVAL);
  CHECK(unchanged.package == 37 && unchanged.core == 93);
  cpu_topology actual;
  const int topology_status = read_cpu_topology(cpu, actual);
  // A restricted container may withhold sysfs even though affinity works.
  CHECK(topology_status == 0 || topology_status == ENOENT || topology_status == EACCES);

  cpu_mask singleton;
  CHECK(singleton.set(cpu));
  current_affinity_lease lease;
  CHECK(lease.acquire_cpu(cpu_mask::cpu_limit) == EINVAL);
  CHECK(lease.acquire(cpu_mask{}) == EINVAL);
  CHECK(lease.acquire_cpu(cpu) == 0);
  CHECK(lease.acquire_cpu(cpu) == EALREADY);
  cpu_mask selected;
  CHECK(read_current_affinity(selected) == 0 && selected == singleton);

  int wrong_thread_status = 0;
  auto other = ogi::thread::create<ogi::capi::expected_policy>(
      [&]() noexcept { wrong_thread_status = lease.restore(); });
  CHECK(other);
  CHECK(other->join<ogi::capi::expected_policy>());
  CHECK(wrong_thread_status == EPERM);
  CHECK(lease.restore() == 0);
  CHECK(read_current_affinity(selected) == 0 && selected == baseline);
  CHECK(lease.restore() == 0);

  const cpu_mask empty;
  CHECK(set_current_affinity(empty) == EINVAL);
  CHECK(read_current_affinity(selected) == 0 && selected == baseline);
  {
    current_affinity_lease scoped;
    CHECK(scoped.acquire(singleton) == 0);
  }
  CHECK(read_current_affinity(selected) == 0 && selected == baseline);
#else
  CHECK(read_current_affinity(baseline) == ENOTSUP);
#endif
}

void check_deadline() {
  CHECK(ogi::sleep_for({.sec = 0, .nsec = -1}) == EINVAL);
  CHECK(ogi::sleep_for({}) == 0);
  ogi::deadline_stop deadline;
  CHECK(deadline.start({.sec = 0, .nsec = 1'000'000'000}) == EINVAL);
#if OGI_PLATFORM_LINUX || OGI_PLATFORM_FREEBSD
  const auto now = ogi::now<ogi::capi::expected_policy>();
  CHECK(now);
#if OGI_HAVE_PTHREAD_ATTR_SETSTACKSIZE
  CHECK(deadline.start(*now, 1) == EINVAL);
  constexpr size_t stack_bytes = 256 * 1024;
#else
  constexpr size_t stack_bytes = 0;
#endif
  // A passed deadline must request stop even if the watcher starts late.
  CHECK(deadline.start(*now, stack_bytes) == 0);
  CHECK(deadline.start(*now, stack_bytes) == EALREADY);
  const auto cutoff = *now + ogi::timespec::from_ms(2000);
  while (!deadline.token().stop_requested()) {
    const auto current = ogi::now<ogi::capi::expected_policy>();
    CHECK(current && *current < cutoff);
    CHECK(ogi::sleep_for(ogi::timespec::from_ms(1)) == 0);
  }
  // Scope exit must wake and join a watcher before its distant deadline.
  ogi::deadline_stop retired_early;
  CHECK(retired_early.start(*now + ogi::timespec::from_ms(30'000), stack_bytes) == 0);
#else
  CHECK(deadline.start({}, 0) == ENOTSUP);
#endif
}

} // namespace

int main() {
  check_affinity();
  check_deadline();
}
