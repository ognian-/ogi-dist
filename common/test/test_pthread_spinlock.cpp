#include <ogi/pthread/spinlock.hpp>

#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

int main() {
  ogi::pthread::spinlock lock;
  CHECK(lock.native() != nullptr, "native_non_null");

  lock.lock();
  auto busy = lock.trylock<ogi::capi::expected_policy>();
  CHECK(busy && !*busy,
        "trylock_reports_busy_while_locked");
  lock.unlock();

  auto acquired = lock.trylock<ogi::capi::expected_policy>();
  CHECK(acquired && *acquired,
        "trylock_reports_success_when_unlocked");
  lock.unlock();

  printf("PASS: pthread_spinlock\n");
  return EXIT_SUCCESS;
}
