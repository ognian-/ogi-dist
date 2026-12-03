#include <ogi/pthread/thread.hpp>

#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

#if OGI_PLATFORM_LINUX
namespace m = ogi;

static int first_allowed_cpu(const ogi::cpu_set& cpus) noexcept {
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (cpus.test(cpu)) return cpu;
  }
  return -1;
}

static ogi::cpu_set single_cpu_set(int cpu) noexcept {
  auto cpus = ogi::cpu_set::empty();
  cpus.set(cpu);
  return cpus;
}

static void wait_until_set(m::size_t* value) noexcept {
  while (m::atomic_load(value, m::memory_order::acquire) == 0) {
  }
}

static bool check_live_thread_affinity(ogi::cpu_set* observed) {
  m::size_t stop = 0;
  ogi::thread worker{[&] { wait_until_set(&stop); }};
  bool ok = true;

  do {
    auto affinity = worker.get_affinity<ogi::capi::expected_policy>();
    if (!affinity) {
      fprintf(stderr, "FAIL: thread_get_affinity\n");
      ok = false;
      break;
    }
    int const cpu = first_allowed_cpu(*affinity);
    if (cpu < 0) {
      fprintf(stderr, "FAIL: affinity_has_allowed_cpu\n");
      ok = false;
      break;
    }

    auto single = ogi::cpu_set::empty();
    single.set(cpu);
    if (!single.test(cpu)) {
      fprintf(stderr, "FAIL: cpu_set_set\n");
      ok = false;
      break;
    }
    single.clear(cpu);
    if (single.test(cpu)) {
      fprintf(stderr, "FAIL: cpu_set_clear\n");
      ok = false;
      break;
    }
    single.set(cpu);

    auto same = ogi::cpu_set::empty();
    same.set(cpu);
    if (!(single == same)) {
      fprintf(stderr, "FAIL: cpu_set_equal\n");
      ok = false;
      break;
    }

    if (!worker.set_affinity<ogi::capi::expected_policy>(*affinity)) {
      fprintf(stderr, "FAIL: thread_set_affinity_same_mask\n");
      ok = false;
      break;
    }
    auto after = worker.get_affinity<ogi::capi::expected_policy>();
    if (!after || !(*after == *affinity)) {
      fprintf(stderr, "FAIL: thread_affinity_roundtrip\n");
      ok = false;
      break;
    }
    *observed = *affinity;

    if (auto name =
            worker.set_name<ogi::capi::expected_policy>("ogi-affinity")) {
      printf("PASS: pthread_setname_capability\n");
    } else {
      printf("PASS: pthread_setname_capability_runtime_error_%d\n",
             name.error());
    }
  } while (false);

  m::atomic_store(&stop, m::size_t{1}, m::memory_order::release);
  if (!worker.join<ogi::capi::expected_policy>()) {
    fprintf(stderr, "FAIL: thread_join\n");
    worker.detach<ogi::capi::ignore_policy>();
    ok = false;
  }
  return ok;
}

static bool check_thread_attr_affinity(const ogi::cpu_set& affinity) {
  ogi::thread_attr attr;
  auto configured = attr.set_affinity<ogi::capi::expected_policy>(affinity);
  if (!ogi::thread_attr::supports_affinity()) {
    if (configured || configured.error() != ENOTSUP) {
      fprintf(stderr, "FAIL: thread_attr_affinity_ENOTSUP\n");
      return false;
    }
    printf("PASS: pthread_thread_attr_affinity_unsupported_ENOTSUP\n");
    return true;
  }
  if (!configured) {
    fprintf(stderr, "FAIL: thread_attr_set_affinity\n");
    return false;
  }
  m::size_t started = 0;
  m::size_t stop = 0;
  ogi::thread attr_worker{attr, [&] {
                            m::atomic_store(&started, m::size_t{1},
                                            m::memory_order::release);
                            wait_until_set(&stop);
                          }};
  bool ok = true;

  wait_until_set(&started);
  auto actual = attr_worker.get_affinity<ogi::capi::expected_policy>();
  if (!actual) {
    fprintf(stderr, "FAIL: thread_attr_worker_get_affinity\n");
    ok = false;
  } else if (!(*actual == affinity)) {
    fprintf(stderr, "FAIL: thread_attr_worker_affinity_match\n");
    ok = false;
  }

  m::atomic_store(&stop, m::size_t{1}, m::memory_order::release);
  if (!attr_worker.join<ogi::capi::expected_policy>()) {
    fprintf(stderr, "FAIL: thread_attr_affinity_join\n");
    attr_worker.detach<ogi::capi::ignore_policy>();
    ok = false;
  }
  return ok;
}
#endif

int main() {
#if OGI_PLATFORM_LINUX
  auto affinity = ogi::cpu_set::empty();
  CHECK(check_live_thread_affinity(&affinity), "pthread_thread_affinity");
  printf("PASS: pthread_thread_affinity\n");
  int const cpu = first_allowed_cpu(affinity);
  CHECK(cpu >= 0, "thread_attr_affinity_cpu");
  CHECK(check_thread_attr_affinity(single_cpu_set(cpu)),
        "pthread_thread_attr_affinity");
  printf("PASS: pthread_thread_attr_affinity\n");
#else
  printf("PASS: pthread_thread_affinity_skipped_non_linux\n");
#endif

  return EXIT_SUCCESS;
}
