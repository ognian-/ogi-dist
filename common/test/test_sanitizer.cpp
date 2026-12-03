#include <ogi/sanitizer.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

namespace m = ogi;

#if defined(OGI_ASAN)
static bool asan_options_contain_detect_leaks_zero() noexcept {
  auto const* options = getenv("ASAN_OPTIONS");
  return options && strstr(options, "detect_leaks=0");
}

static int sanitizer_linuxulator_env_probe() {
  rlimit limit{};
  constexpr rlim_t expected_data_limit = rlim_t{1048576} * rlim_t{1024};
  CHECK(getrlimit(RLIMIT_DATA, &limit) == 0, "rlimit_data_read");
  if (limit.rlim_cur != expected_data_limit) {
    fprintf(stderr,
            "FAIL: rlimit_data_lowered (rlim_cur=%llu expected=%llu)\n",
            static_cast<unsigned long long>(limit.rlim_cur),
            static_cast<unsigned long long>(expected_data_limit));
    return EXIT_FAILURE;
  }
  CHECK(asan_options_contain_detect_leaks_zero(),
        "asan_options_detect_leaks_zero");
  printf("PASS: sanitizer_linuxulator_env_probe rlim_cur=%llu\n",
         static_cast<unsigned long long>(limit.rlim_cur));
  return EXIT_SUCCESS;
}

static int sanitizer_intentional_heap_overflow() {
  auto* data = static_cast<unsigned char*>(malloc(8));
  CHECK(data != nullptr, "asan_overflow_alloc");
  data[8] = 1;
  free(data);
  return EXIT_SUCCESS;
}
#endif

static int sanitizer_macro_state() {
  alignas(16) unsigned char buf[64]{};

  CHECK(!m::sanitizer::address_is_poisoned(buf), "initial_unpoisoned");
  CHECK(!m::sanitizer::range_is_poisoned(buf, sizeof(buf)),
        "initial_range_unpoisoned");

  OGI_POISON(buf, sizeof(buf));

#if defined(OGI_ASAN)
  CHECK(m::sanitizer::address_is_poisoned(buf), "asan_poison_first");
  CHECK(m::sanitizer::address_is_poisoned(buf + sizeof(buf) - 1),
        "asan_poison_last");
  CHECK(m::sanitizer::range_is_poisoned(buf, sizeof(buf)),
        "asan_poison_range");
#else
  CHECK(!m::sanitizer::address_is_poisoned(buf), "no_asan_poison_noop");
  CHECK(!m::sanitizer::range_is_poisoned(buf, sizeof(buf)),
        "no_asan_range_noop");
#endif

  OGI_UNPOISON(buf, sizeof(buf));

  CHECK(!m::sanitizer::address_is_poisoned(buf), "unpoison_first");
  CHECK(!m::sanitizer::address_is_poisoned(buf + sizeof(buf) - 1),
        "unpoison_last");
  CHECK(!m::sanitizer::range_is_poisoned(buf, sizeof(buf)),
        "unpoison_range");

  printf("PASS: sanitizer_macros\n");
  return EXIT_SUCCESS;
}

int main(int argc, char** argv) {
  if (argc > 1) {
#if defined(OGI_ASAN)
    if (strcmp(argv[1], "--linuxulator-env-probe") == 0)
      return sanitizer_linuxulator_env_probe();
    if (strcmp(argv[1], "--intentional-overflow") == 0)
      return sanitizer_intentional_heap_overflow();
#endif
    fprintf(stderr, "FAIL: unsupported sanitizer test mode: %s\n", argv[1]);
    return EXIT_FAILURE;
  }
  return sanitizer_macro_state();
}
