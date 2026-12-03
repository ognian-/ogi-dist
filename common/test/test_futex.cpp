#include <ogi/coro/detail/futex.hpp>

#include <errno.h>
#include <time.h>

#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/pthread/thread.hpp>

#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      exit(EXIT_FAILURE);                              \
    }                                                  \
  } while (0)

#if defined(__linux__)
namespace m = ogi;

struct wait_result {
  m::size_t entered = 0;
  m::size_t rc_zero = 0;
  int unexpected_err = 0;
};

static void sleep_ms(long ms) noexcept {
  ::timespec ts{.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
  while (::nanosleep(&ts, &ts) != 0) {
  }
}

static void wait_until_started(wait_result* result) noexcept {
  m::detail::bounded_spin_until(
      [&]() noexcept {
        return m::atomic_load(&result->entered, m::memory_order::acquire) != 0;
      },
      m::size_t{1} << 28);
}

static void wait_loop(m::uint32_t* word, m::size_t* stop,
                      wait_result* result) noexcept {
  while (m::atomic_load(stop, m::memory_order::acquire) == 0) {
    m::atomic_fetch_add(&result->entered, m::size_t{1},
                        m::memory_order::release);
    errno = 0;
    int const rc = m::detail::futex_wait_timed(word, 0, 100);
    int const err = errno;
    if (rc == 0) {
      m::atomic_fetch_add(&result->rc_zero, m::size_t{1},
                          m::memory_order::release);
    } else if (err != ETIMEDOUT &&
               !m::detail::futex_wait_errno_is_ordinary(err)) {
      m::atomic_store(&result->unexpected_err, err, m::memory_order::release);
      return;
    }
  }
}

static int wait_for_wake_one(m::uint32_t* word) noexcept {
  for (int attempt = 0; attempt < 5000; ++attempt) {
    int const woken = m::detail::futex_wake_one(word);
    if (woken == 1) return woken;
    if (woken < 0) return woken;
    sleep_ms(1);
  }
  return 0;
}

static int wait_for_wake_all(m::uint32_t* word, int expected) noexcept {
  for (int attempt = 0; attempt < 5000; ++attempt) {
    int const woken = m::detail::futex_wake_all(word);
    if (woken == expected) return woken;
    if (woken < 0) return woken;
    sleep_ms(1);
  }
  return 0;
}

static void test_ordinary_errors() {
  CHECK(m::detail::futex_wait_errno_is_ordinary(EINTR),
        "eintr_is_ordinary");
#ifdef EAGAIN
  CHECK(m::detail::futex_wait_errno_is_ordinary(EAGAIN),
        "eagain_is_ordinary");
#endif

  m::uint32_t word = 1;
  errno = 0;
  CHECK(m::detail::wait_word_equal(&word, 0) == 0,
        "stale_expected_is_ordinary");
  CHECK(word == 1, "stale_expected_keeps_word");
  printf("PASS: futex_ordinary_errors\n");
}

static void test_timeout() {
  m::uint32_t word = 0;
  errno = 0;
  auto const rc = m::detail::futex_wait_timed(&word, 0, 5);
  int const err = errno;
  CHECK(rc < 0, "timed_wait_returns_error");
  CHECK(err == ETIMEDOUT, "timed_wait_times_out");
  CHECK(word == 0, "timed_wait_keeps_word");
  printf("PASS: futex_timed_wait_timeout\n");
}

static void test_wake_one() {
  m::uint32_t word = 0;
  m::size_t stop = 0;
  wait_result result{};
  m::thread waiter{[&] { wait_loop(&word, &stop, &result); }};

  wait_until_started(&result);
  int const woken = wait_for_wake_one(&word);
  m::atomic_store(&stop, m::size_t{1}, m::memory_order::release);
  m::atomic_store(&word, m::uint32_t{1}, m::memory_order::release);
  m::detail::futex_wake_all(&word);
  CHECK(waiter.join<ogi::capi::expected_policy>(), "wake_one_join");

  CHECK(woken == 1, "wake_one_count");
  CHECK(m::atomic_load(&result.rc_zero, m::memory_order::acquire) >= 1,
        "wake_one_wait_rc");
  CHECK(m::atomic_load(&result.unexpected_err, m::memory_order::acquire) == 0,
        "wake_one_no_unexpected_error");
  printf("PASS: futex_wake_one\n");
}

static void test_wake_all() {
  m::uint32_t word = 0;
  m::size_t stop = 0;
  wait_result first{};
  wait_result second{};
  m::thread first_waiter{[&] { wait_loop(&word, &stop, &first); }};
  m::thread second_waiter{[&] { wait_loop(&word, &stop, &second); }};

  wait_until_started(&first);
  wait_until_started(&second);
  int const woken = wait_for_wake_all(&word, 2);
  m::atomic_store(&stop, m::size_t{1}, m::memory_order::release);
  m::atomic_store(&word, m::uint32_t{1}, m::memory_order::release);
  m::detail::futex_wake_all(&word);
  CHECK(first_waiter.join<ogi::capi::expected_policy>(),
        "wake_all_first_join");
  CHECK(second_waiter.join<ogi::capi::expected_policy>(),
        "wake_all_second_join");

  CHECK(woken == 2, "wake_all_count");
  CHECK(m::atomic_load(&first.rc_zero, m::memory_order::acquire) +
            m::atomic_load(&second.rc_zero, m::memory_order::acquire) >=
        2,
        "wake_all_wait_rc");
  CHECK(m::atomic_load(&first.unexpected_err, m::memory_order::acquire) == 0,
        "wake_all_first_no_unexpected_error");
  CHECK(m::atomic_load(&second.unexpected_err, m::memory_order::acquire) == 0,
        "wake_all_second_no_unexpected_error");
  printf("PASS: futex_wake_all\n");
}
#endif

int main() {
#if defined(__linux__)
  test_ordinary_errors();
  test_timeout();
  test_wake_one();
  test_wake_all();
#else
  printf("PASS: futex_skipped_non_linux\n");
#endif

  return EXIT_SUCCESS;
}
