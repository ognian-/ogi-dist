#include <coroutine>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/chase_lev_deque.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/coro/work_stealing_executor.hpp>
#include <ogi/type_traits.hpp>

namespace m = ogi;

namespace {

struct bench_options {
  m::size_t owner_rounds = 10000;
  m::size_t owner_batch = 256;
  m::size_t steal_count = m::size_t{1} << 18;
  m::size_t steal_threads = 0;
  m::size_t storm_count = m::size_t{1} << 14;
  m::size_t storm_initial_capacity = 64;
};

static m::size_t now_ns() noexcept {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<m::size_t>(ts.tv_sec) * m::size_t{1000000000} +
         static_cast<m::size_t>(ts.tv_nsec);
}

static double ns_to_seconds(m::size_t ns) noexcept {
  return static_cast<double>(ns) / 1000000000.0;
}

static double million_ops_per_second(m::size_t ops, m::size_t ns) noexcept {
  if (ns == 0) return 0.0;
  return static_cast<double>(ops) / ns_to_seconds(ns) / 1000000.0;
}

static bool starts_with(char const* s, char const* prefix) noexcept {
  while (*prefix) {
    if (*s != *prefix) return false;
    ++s;
    ++prefix;
  }
  return true;
}

static m::size_t parse_size(char const* s, m::size_t fallback) noexcept {
  if (!s || *s == 0) return fallback;
  m::size_t value = 0;
  bool saw_digit = false;
  while (*s >= '0' && *s <= '9') {
    saw_digit = true;
    auto digit = static_cast<m::size_t>(*s - '0');
    if (value > (~m::size_t{0} - digit) / 10) return fallback;
    value = value * 10 + digit;
    ++s;
  }
  if (*s != 0 || !saw_digit) return fallback;
  return value;
}

static m::size_t hardware_threads() noexcept {
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  if (n <= 0) return 4;
  return static_cast<m::size_t>(n);
}

static m::size_t next_power_of_two(m::size_t value) noexcept {
  if (value <= 1) return 1;
  m::size_t p = 1;
  while (p < value) {
    if (p > (~m::size_t{0} >> 1)) return 0;
    p <<= 1;
  }
  return p;
}

static void print_usage(char const* argv0) noexcept {
  printf(
      "usage: %s [--owner-rounds=N] [--owner-batch=N] "
      "[--steal-count=N] [--steal-threads=N] "
      "[--storm-count=N] [--storm-initial=N]\n",
      argv0);
  printf(
      "Manual CL13 performance sanity benchmark; not a correctness test and "
      "not registered with CTest.\n");
}

enum class parse_result { run, help, error };

static parse_result parse_args(int argc, char** argv,
                               bench_options& options) noexcept {
  for (int i = 1; i < argc; ++i) {
    char const* arg = argv[i];
    if (starts_with(arg, "--owner-rounds=")) {
      options.owner_rounds = parse_size(arg + 15, options.owner_rounds);
    } else if (starts_with(arg, "--owner-batch=")) {
      options.owner_batch = parse_size(arg + 14, options.owner_batch);
    } else if (starts_with(arg, "--steal-count=")) {
      options.steal_count = parse_size(arg + 14, options.steal_count);
    } else if (starts_with(arg, "--steal-threads=")) {
      options.steal_threads = parse_size(arg + 16, options.steal_threads);
    } else if (starts_with(arg, "--storm-count=")) {
      options.storm_count = parse_size(arg + 14, options.storm_count);
    } else if (starts_with(arg, "--storm-initial=")) {
      options.storm_initial_capacity =
          parse_size(arg + 16, options.storm_initial_capacity);
    } else if (starts_with(arg, "--help")) {
      print_usage(argv[0]);
      return parse_result::help;
    } else {
      fprintf(stderr, "unknown argument: %s\n", arg);
      print_usage(argv[0]);
      return parse_result::error;
    }
  }
  if (options.steal_threads == 0) options.steal_threads = hardware_threads();
  if (options.owner_batch == 0 || options.owner_rounds == 0 ||
      options.steal_count == 0 || options.steal_threads == 0 ||
      options.storm_count == 0 || options.storm_initial_capacity == 0) {
    fprintf(stderr, "all benchmark counts must be non-zero\n");
    return parse_result::error;
  }
  options.storm_initial_capacity =
      next_power_of_two(options.storm_initial_capacity);
  if (options.storm_initial_capacity == 0) {
    fprintf(stderr, "storm initial capacity overflow\n");
    return parse_result::error;
  }
  return parse_result::run;
}

static bool wait_until_at_least(m::size_t* value, m::size_t target,
                                char const* label) noexcept {
  auto const start = now_ns();
  constexpr m::size_t timeout_ns = m::size_t{30} * 1000000000;
  for (;;) {
    auto current = m::atomic_load(value, m::memory_order::acquire);
    if (current >= target) return true;
    if (now_ns() - start > timeout_ns) {
      fprintf(stderr, "timeout waiting for %s: value=%zu target=%zu\n", label,
              current, target);
      return false;
    }
    sched_yield();
  }
}

static bool bench_owner_push_pop(bench_options const& options) noexcept {
  auto const capacity = next_power_of_two(options.owner_batch * 2);
  if (capacity == 0) {
    fprintf(stderr, "owner capacity overflow\n");
    return false;
  }

  ogi::owned_chase_lev_deque deque{capacity, capacity};
  std::coroutine_handle<> handle = std::noop_coroutine();

  for (m::size_t i = 0; i < options.owner_batch; ++i) {
    if (!deque.try_push(handle)) {
      fprintf(stderr, "owner warm-up push failed\n");
      return false;
    }
  }
  for (m::size_t i = 0; i < options.owner_batch; ++i) {
    if (deque.pop() != handle) {
      fprintf(stderr, "owner warm-up pop returned wrong handle\n");
      return false;
    }
  }

  auto const capacity_before = deque.capacity();
  auto const start = now_ns();
  for (m::size_t round = 0; round < options.owner_rounds; ++round) {
    for (m::size_t i = 0; i < options.owner_batch; ++i) {
      if (!deque.try_push(handle)) {
        fprintf(stderr, "owner measured push failed\n");
        return false;
      }
    }
    for (m::size_t i = 0; i < options.owner_batch; ++i) {
      if (deque.pop() != handle) {
        fprintf(stderr, "owner measured pop returned wrong handle\n");
        return false;
      }
    }
  }
  auto const elapsed = now_ns() - start;
  auto const capacity_after = deque.capacity();
  auto const ops = options.owner_rounds * options.owner_batch * 2;

  printf(
      "owner try_push/pop: ops=%zu time=%.6fs rate=%.2f Mops/s "
      "capacity_before=%zu capacity_after=%zu\n",
      ops, ns_to_seconds(elapsed), million_ops_per_second(ops, elapsed),
      capacity_before, capacity_after);
  if (capacity_after != capacity_before) {
    fprintf(stderr, "owner benchmark grew during measured loop\n");
    return false;
  }
  return true;
}

struct steal_args {
  ogi::owned_chase_lev_deque* deque;
  m::size_t total;
  m::size_t* ready;
  m::size_t* start;
  m::size_t* stolen;
};

static void* steal_thread_main(void* p) noexcept {
  auto* args = static_cast<steal_args*>(p);
  m::atomic_fetch_add(args->ready, m::size_t{1}, m::memory_order::release);
  while (m::atomic_load(args->start, m::memory_order::acquire) == 0) {
    sched_yield();
  }

  for (;;) {
    auto h = args->deque->steal();
    if (h) {
      m::atomic_fetch_add(args->stolen, m::size_t{1}, m::memory_order::acq_rel);
      continue;
    }
    if (m::atomic_load(args->stolen, m::memory_order::acquire) >= args->total)
      break;
    sched_yield();
  }
  return nullptr;
}

static bool bench_steal_heavy(bench_options const& options) noexcept {
  auto const capacity = next_power_of_two(options.steal_count);
  if (capacity == 0) {
    fprintf(stderr, "steal capacity overflow\n");
    return false;
  }

  ogi::owned_chase_lev_deque deque{capacity, capacity};
  std::coroutine_handle<> handle = std::noop_coroutine();
  for (m::size_t i = 0; i < options.steal_count; ++i) {
    if (!deque.try_push(handle)) {
      fprintf(stderr, "steal prefill push failed\n");
      return false;
    }
  }

  auto* threads = static_cast<pthread_t*>(
      malloc(sizeof(pthread_t) * options.steal_threads));
  auto* args = static_cast<steal_args*>(
      malloc(sizeof(steal_args) * options.steal_threads));
  if (!threads || !args) {
    fprintf(stderr, "steal benchmark allocation failed\n");
    free(threads);
    free(args);
    return false;
  }

  m::size_t ready = 0;
  m::size_t start_flag = 0;
  m::size_t stolen = 0;
  for (m::size_t i = 0; i < options.steal_threads; ++i) {
    args[i] =
        steal_args{&deque, options.steal_count, &ready, &start_flag, &stolen};
    if (pthread_create(&threads[i], nullptr, steal_thread_main, &args[i]) !=
        0) {
      fprintf(stderr, "pthread_create failed for thief %zu\n", i);
      m::atomic_store(&start_flag, m::size_t{1}, m::memory_order::release);
      for (m::size_t j = 0; j < i; ++j) pthread_join(threads[j], nullptr);
      free(threads);
      free(args);
      return false;
    }
  }

  if (!wait_until_at_least(&ready, options.steal_threads, "thief readiness")) {
    m::atomic_store(&start_flag, m::size_t{1}, m::memory_order::release);
    for (m::size_t i = 0; i < options.steal_threads; ++i)
      pthread_join(threads[i], nullptr);
    free(threads);
    free(args);
    return false;
  }

  auto const begin = now_ns();
  m::atomic_store(&start_flag, m::size_t{1}, m::memory_order::release);
  for (m::size_t i = 0; i < options.steal_threads; ++i)
    pthread_join(threads[i], nullptr);
  auto const elapsed = now_ns() - begin;

  auto const got = m::atomic_load(&stolen, m::memory_order::acquire);
  printf("steal-heavy: steals=%zu thieves=%zu time=%.6fs rate=%.2f Msteals/s\n",
         got, options.steal_threads, ns_to_seconds(elapsed),
         million_ops_per_second(got, elapsed));

  free(threads);
  free(args);
  if (got != options.steal_count) {
    fprintf(stderr, "steal benchmark lost handles: got=%zu expected=%zu\n", got,
            options.steal_count);
    return false;
  }
  return true;
}

struct fire_and_forget_task {
  struct promise_type {
    fire_and_forget_task get_return_object() noexcept {
      return fire_and_forget_task{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { ogi::trap(); }
  };

  std::coroutine_handle<> handle;
};

static fire_and_forget_task counted_child(m::size_t* done) {
  m::atomic_fetch_add(done, m::size_t{1}, m::memory_order::release);
  co_return;
}

static ogi::task<void, ogi::cpu_trait> local_post_storm_coro(
    ogi::work_stealing_executor<>& exec, m::size_t count, m::size_t* done,
    m::size_t* posted, m::size_t* post_loop_ns) {
  co_await exec.schedule();
  auto const begin = now_ns();
  for (m::size_t i = 0; i < count; ++i) {
    auto child = counted_child(done);
    exec.post(child.handle);
  }
  auto const elapsed = now_ns() - begin;
  m::atomic_store(post_loop_ns, elapsed, m::memory_order::release);
  m::atomic_store(posted, m::size_t{1}, m::memory_order::release);
}

static bool bench_local_post_storm_one(m::size_t count, m::size_t initial,
                                       m::size_t max,
                                       char const* label) noexcept {
  ogi::work_stealing_executor_options wse_options{};
  wse_options.local_deque_capacity = initial;
  wse_options.local_deque_max_capacity = max;
  wse_options.spin_count = 0;

  m::size_t done = 0;
  m::size_t posted = 0;
  m::size_t post_loop_ns = 0;
  auto const total_begin = now_ns();
  {
    ogi::work_stealing_executor<> exec{1, wse_options};
    ogi::spawn_detached(exec, [&] {
      return local_post_storm_coro(exec, count, &done, &posted, &post_loop_ns);
    });
    if (!wait_until_at_least(&done, count, label)) return false;
    if (!wait_until_at_least(&posted, 1, label)) return false;
    exec.stop();
  }
  auto const total_elapsed = now_ns() - total_begin;
  auto const post_elapsed =
      m::atomic_load(&post_loop_ns, m::memory_order::acquire);

  printf(
      "local-post storm (%s): posts=%zu initial=%zu max=%zu "
      "post_loop=%.6fs post_rate=%.2f Mposts/s total=%.6fs "
      "total_rate=%.2f Mtasks/s\n",
      label, count, initial, max, ns_to_seconds(post_elapsed),
      million_ops_per_second(count, post_elapsed), ns_to_seconds(total_elapsed),
      million_ops_per_second(count, total_elapsed));
  return true;
}

static bool bench_local_post_storm(bench_options const& options) noexcept {
  if (!bench_local_post_storm_one(options.storm_count,
                                  options.storm_initial_capacity, 0, "grow"))
    return false;
  if (!bench_local_post_storm_one(
          options.storm_count, options.storm_initial_capacity,
          options.storm_initial_capacity, "bounded-spill"))
    return false;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  bench_options options{};
  auto const parsed = parse_args(argc, argv, options);
  if (parsed == parse_result::help) return EXIT_SUCCESS;
  if (parsed == parse_result::error) return EXIT_FAILURE;

  printf("CL13 Chase-Lev/WSE performance sanity benchmark\n");
  printf(
      "owner_rounds=%zu owner_batch=%zu steal_count=%zu steal_threads=%zu "
      "storm_count=%zu storm_initial=%zu\n",
      options.owner_rounds, options.owner_batch, options.steal_count,
      options.steal_threads, options.storm_count,
      options.storm_initial_capacity);

  bool ok = true;
  ok = bench_owner_push_pop(options) && ok;
  ok = bench_steal_heavy(options) && ok;
  ok = bench_local_post_storm(options) && ok;

  if (!ok) return EXIT_FAILURE;
  printf("PASS: CL13 performance sanity benchmark\n");
  return EXIT_SUCCESS;
}
