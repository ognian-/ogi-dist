#include <ogi/magic/atomic.hpp>

#include <stdio.h>
#include <stdlib.h>

using namespace ogi::magic;

// static_assert: memory_order values match __ATOMIC_* constants
static_assert(static_cast<int>(memory_order::relaxed) == __ATOMIC_RELAXED);
static_assert(static_cast<int>(memory_order::consume) == __ATOMIC_CONSUME);
static_assert(static_cast<int>(memory_order::acquire) == __ATOMIC_ACQUIRE);
static_assert(static_cast<int>(memory_order::release) == __ATOMIC_RELEASE);
static_assert(static_cast<int>(memory_order::acq_rel) == __ATOMIC_ACQ_REL);
static_assert(static_cast<int>(memory_order::seq_cst) == __ATOMIC_SEQ_CST);

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

int main() {
  constexpr auto seq = memory_order::seq_cst;

  // atomic_store + atomic_load round-trip
  int val = 0;
  atomic_store(&val, 42, seq);
  CHECK(atomic_load(&val, seq) == 42, "store/load");

  // atomic_exchange returns old value
  int old = atomic_exchange(&val, 99, seq);
  CHECK(old == 42, "exchange old");
  CHECK(atomic_load(&val, seq) == 99, "exchange new");

  // atomic_compare_exchange_strong — success
  int expected = 99;
  bool ok = atomic_compare_exchange_strong(&val, &expected, 100, seq, seq);
  CHECK(ok, "cas strong success");
  CHECK(atomic_load(&val, seq) == 100, "cas strong value");

  // atomic_compare_exchange_strong — failure
  expected = 1;
  ok = atomic_compare_exchange_strong(&val, &expected, 200, seq, seq);
  CHECK(!ok, "cas strong fail");
  CHECK(expected == 100, "cas strong expected written");

  // atomic_compare_exchange_weak — success
  expected = 100;
  ok = atomic_compare_exchange_weak(&val, &expected, 50, seq, seq);
  CHECK(ok, "cas weak success");
  CHECK(atomic_load(&val, seq) == 50, "cas weak value");

  // atomic_fetch_add / atomic_fetch_sub
  val = 10;
  CHECK(atomic_fetch_add(&val, 5, seq) == 10, "fetch_add old");
  CHECK(val == 15, "fetch_add result");
  CHECK(atomic_fetch_sub(&val, 3, seq) == 15, "fetch_sub old");
  CHECK(val == 12, "fetch_sub result");

  // atomic_add_fetch / atomic_sub_fetch
  val = 10;
  CHECK(atomic_add_fetch(&val, 5, seq) == 15, "add_fetch");
  CHECK(atomic_sub_fetch(&val, 3, seq) == 12, "sub_fetch");

  // atomic_fetch_and / atomic_fetch_or / atomic_fetch_xor
  val = 0xFF;
  CHECK(atomic_fetch_and(&val, 0x0F, seq) == 0xFF, "fetch_and old");
  CHECK(val == 0x0F, "fetch_and result");

  val = 0x0F;
  CHECK(atomic_fetch_or(&val, 0xF0, seq) == 0x0F, "fetch_or old");
  CHECK(val == 0xFF, "fetch_or result");

  val = 0xFF;
  CHECK(atomic_fetch_xor(&val, 0x0F, seq) == 0xFF, "fetch_xor old");
  CHECK(val == 0xF0, "fetch_xor result");

  // fence smoke tests (just verify they don't crash)
  atomic_thread_fence(seq);
  atomic_signal_fence(seq);

  // atomic_test_and_set / atomic_clear
  char flag = 0;
  CHECK(!atomic_test_and_set(&flag, seq), "test_and_set first");
  CHECK(atomic_test_and_set(&flag, seq), "test_and_set second");
  atomic_clear(&flag, seq);
  CHECK(!atomic_test_and_set(&flag, seq), "test_and_set after clear");

  // Both queries are compile-time/builtin-only and never require libatomic.
  static_assert(atomic_always_lock_free(
      sizeof(int), static_cast<const volatile void*>(nullptr)));
  static_assert(atomic_is_lock_free(sizeof(int), nullptr));
  static_assert(!atomic_is_lock_free(3, nullptr));
  CHECK(atomic_is_lock_free(sizeof(int), &val), "is_lock_free int");

  printf("PASS: atomic\n");
  return EXIT_SUCCESS;
}
