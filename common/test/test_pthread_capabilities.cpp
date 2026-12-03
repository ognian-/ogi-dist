#include <ogi/config.hpp>
#include <ogi/pthread/thread.hpp>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

namespace m = ogi;

static int check_stack_capabilities() {
  CHECK(m::thread_attr::supports_stack_size() ==
            (OGI_HAVE_PTHREAD_ATTR_SETSTACKSIZE != 0),
        "stack_size_capability_matches_config");
  CHECK(m::thread_attr::supports_stack() ==
            (OGI_HAVE_PTHREAD_ATTR_SETSTACK != 0),
        "stack_capability_matches_config");
  CHECK(m::thread_attr::supports_stack_address() ==
            (OGI_HAVE_PTHREAD_ATTR_SETSTACKADDR != 0),
        "stack_address_capability_matches_config");
  CHECK(m::thread_attr::supports_guard_size() ==
            (OGI_HAVE_PTHREAD_ATTR_SETGUARDSIZE != 0),
        "guard_size_capability_matches_config");

  m::thread_attr attr;
  if (!m::thread_attr::supports_stack_address()) {
    auto result =
        attr.set_stack_addr<m::capi::expected_policy>(nullptr);
    CHECK(!result, "unsupported_stack_address_rejected");
    CHECK(result.error() == ENOTSUP, "unsupported_stack_address_ENOTSUP");
  }

  if (!m::thread_attr::supports_stack()) {
    auto result = attr.set_stack<m::capi::expected_policy>(nullptr, 0);
    CHECK(!result, "unsupported_stack_rejected");
    CHECK(result.error() == ENOTSUP, "unsupported_stack_ENOTSUP");
    return EXIT_SUCCESS;
  }

  constexpr size_t stack_size = size_t{1} << 20;
  void* stack = ::mmap(nullptr, stack_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON | MAP_STACK, -1, 0);
  CHECK(stack != MAP_FAILED, "custom_stack_mmap");

  m::thread_attr custom;
  auto configured =
      custom.set_stack<m::capi::expected_policy>(stack, stack_size);
  if (!configured) {
    ::munmap(stack, stack_size);
    CHECK(false, "custom_stack_configured");
  }

  m::size_t ran = 0;
  auto worker = m::thread::create<m::capi::expected_policy>(custom, [&] {
    m::atomic_store(&ran, m::size_t{1}, m::memory_order::release);
  });
  if (!worker) {
    ::munmap(stack, stack_size);
    CHECK(false, "custom_stack_thread_created");
  }
  auto joined = worker->join<m::capi::expected_policy>();
  if (!joined) {
    worker->detach<m::capi::ignore_policy>();
    ::munmap(stack, stack_size);
    CHECK(false, "custom_stack_thread_joined");
  }
  CHECK(m::atomic_load(&ran, m::memory_order::acquire) == 1,
        "custom_stack_thread_ran");
  CHECK(::munmap(stack, stack_size) == 0, "custom_stack_munmap");
  return EXIT_SUCCESS;
}

int main() {
  static_assert(OGI_PLATFORM_LINUX + OGI_PLATFORM_FREEBSD == 1);
#if OGI_PLATFORM_LINUX
  static_assert(OGI_LIBC_GLIBC + OGI_LIBC_MUSL == 1);
#else
  static_assert(OGI_LIBC_GLIBC == 0 && OGI_LIBC_MUSL == 0);
#endif

  CHECK(m::thread_attr::supports_affinity() ==
            (OGI_HAVE_PTHREAD_ATTR_SETAFFINITY_NP != 0),
        "attr_affinity_capability_matches_config");
  CHECK(m::thread::supports_affinity() ==
            (OGI_HAVE_PTHREAD_SETAFFINITY_NP != 0 &&
             OGI_HAVE_PTHREAD_GETAFFINITY_NP != 0),
        "thread_affinity_capability_matches_config");
  CHECK(m::thread::supports_naming() ==
            (OGI_HAVE_PTHREAD_SETNAME_NP_2 != 0 ||
             OGI_HAVE_PTHREAD_SET_NAME_NP_2 != 0),
        "thread_naming_capability_matches_config");

  CHECK(check_stack_capabilities() == EXIT_SUCCESS,
        "stack_capabilities");

  printf("target_triple=%s\n", OGI_TARGET_TRIPLE);
  printf("linux_libc=%s\n", OGI_LINUX_LIBC);
  printf("pthread_attr_stack=%d\n", OGI_HAVE_PTHREAD_ATTR_SETSTACK);
  printf("pthread_attr_stackaddr=%d\n",
         OGI_HAVE_PTHREAD_ATTR_SETSTACKADDR);
  printf("pthread_attr_affinity=%d\n",
         OGI_HAVE_PTHREAD_ATTR_SETAFFINITY_NP);
  printf("pthread_thread_affinity=%d/%d\n",
         OGI_HAVE_PTHREAD_SETAFFINITY_NP,
         OGI_HAVE_PTHREAD_GETAFFINITY_NP);
  printf("pthread_naming=%d/%d\n", OGI_HAVE_PTHREAD_SETNAME_NP_2,
         OGI_HAVE_PTHREAD_SET_NAME_NP_2);
  printf("PASS: pthread_capabilities\n");
  return EXIT_SUCCESS;
}
