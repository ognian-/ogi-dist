#include <coroutine>
#include <stdio.h>
#include <time.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/futex.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/executor.hpp>
#include <ogi/coro/spawn_detached.hpp>
#include <ogi/coro/strand.hpp>
#include <ogi/coro/task.hpp>
#include <ogi/mpsc_queue.hpp>
#include <ogi/queue.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

namespace m = ogi;

namespace {

constexpr m::size_t default_iterations = 1'000'000;
constexpr m::size_t handle_capacity = 64;

m::uint64_t now_ns() noexcept {
  timespec value{};
  if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
  return static_cast<m::uint64_t>(value.tv_sec) *
             m::uint64_t{1'000'000'000} +
         static_cast<m::uint64_t>(value.tv_nsec);
}

bool equal(char const* lhs, char const* rhs) noexcept {
  while (*lhs != 0 && *lhs == *rhs) {
    ++lhs;
    ++rhs;
  }
  return *lhs == *rhs;
}

bool starts_with(char const* value, char const* prefix) noexcept {
  while (*prefix != 0) {
    if (*value != *prefix) return false;
    ++value;
    ++prefix;
  }
  return true;
}

m::size_t parse_size(char const* value) noexcept {
  if (!value || *value == 0) return 0;
  m::size_t result = 0;
  while (*value >= '0' && *value <= '9') {
    auto digit = static_cast<m::size_t>(*value - '0');
    if (result > (~m::size_t{0} - digit) / 10) return 0;
    result = result * 10 + digit;
    ++value;
  }
  return *value == 0 ? result : 0;
}

struct measurement {
  char const* family{};
  m::size_t iterations{};
  m::uint64_t elapsed_ns{};
  m::size_t posts{};
  m::size_t dispatches{};
  m::size_t waits{};
  m::size_t wake_ones{};
  m::size_t wake_alls{};
  m::size_t empty_operation_enters{};
  m::size_t unrelated_after{};
  m::size_t checksum{};
};

int report(measurement const& value) noexcept {
  printf("schema\tfamily\titerations\telapsed_ns\tns_per_operation\tposts\t"
         "dispatches\twaits\twake_ones\twake_alls\t"
         "empty_operation_enters\tunrelated_after\tchecksum\n");
  auto const per_operation =
      value.iterations == 0
          ? 0.0
          : static_cast<double>(value.elapsed_ns) /
                static_cast<double>(value.iterations);
  printf("1\t%s\t%zu\t%llu\t%.3f\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\n",
         value.family, value.iterations,
         static_cast<unsigned long long>(value.elapsed_ns), per_operation,
         value.posts, value.dispatches, value.waits, value.wake_ones,
         value.wake_alls, value.empty_operation_enters,
         value.unrelated_after, value.checksum);
  return 0;
}

// A deterministic single-thread executor keeps scheduler noise out of the
// task-edge and strand measurements. It has the same post/dispatch contract as
// production executors and installs its identity as the current task owner
// while resuming work.
class pump_executor {
  std::coroutine_handle<> work_[handle_capacity]{};
  std::coroutine_handle<> destroy_[handle_capacity]{};
  m::size_t work_head_{};
  m::size_t work_tail_{};
  m::size_t destroy_head_{};
  m::size_t destroy_tail_{};
  bool running_{};

 public:
  m::size_t post_calls{};
  m::size_t dispatch_calls{};

  bool try_post(std::coroutine_handle<> h) noexcept {
    if (work_tail_ - work_head_ == handle_capacity) return false;
    work_[work_tail_ % handle_capacity] = h;
    ++work_tail_;
    ++post_calls;
    return true;
  }

  void post(std::coroutine_handle<> h) noexcept {
    if (!try_post(h)) m::trap();
  }

  std::coroutine_handle<> dispatch(std::coroutine_handle<> h) noexcept {
    ++dispatch_calls;
    if (running_) return h;
    post(h);
    return std::noop_coroutine();
  }

  bool running_in_this_thread() const noexcept { return running_; }

  void enqueue_destroy(std::coroutine_handle<> h) noexcept {
    if (!h) return;
    if (destroy_tail_ - destroy_head_ == handle_capacity) m::trap();
    destroy_[destroy_tail_ % handle_capacity] = h;
    ++destroy_tail_;
  }

  void enqueue_destroy_from_final_suspend(
      std::coroutine_handle<> h) noexcept {
    enqueue_destroy(h);
  }

  m::size_t drain_destroy(m::size_t maximum) noexcept {
    m::size_t count = 0;
    while (count != maximum && destroy_head_ != destroy_tail_) {
      auto h = destroy_[destroy_head_ % handle_capacity];
      ++destroy_head_;
      h.destroy();
      ++count;
    }
    return count;
  }

  bool pump_one() noexcept {
    if (work_head_ == work_tail_) return false;
    auto h = work_[work_head_ % handle_capacity];
    ++work_head_;
    {
      m::detail::current_owner_guard owner{m::executor_ref{*this}};
      running_ = true;
      h.resume();
      running_ = false;
    }
    drain_destroy(handle_capacity);
    return true;
  }

  bool has_work() const noexcept { return work_head_ != work_tail_; }
};

static_assert(m::Executor<pump_executor>);

m::task<void, m::cpu_trait> task_leaf() { co_return; }

m::task<void, m::cpu_trait> task_same_root(m::size_t iterations,
                                            m::size_t* done) {
  for (m::size_t i = 0; i < iterations; ++i) co_await task_leaf();
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

m::task<void, m::cpu_trait> task_cross_root(pump_executor& execution,
                                             m::size_t iterations,
                                             m::size_t* done) {
  for (m::size_t i = 0; i < iterations; ++i) {
    co_await m::schedule_on(execution);
    co_await task_leaf();
  }
  m::atomic_store(done, m::size_t{1}, m::memory_order::release);
}

measurement measure_task_same(m::size_t iterations) noexcept {
  pump_executor executor;
  m::size_t done = 0;
  m::spawn_detached(executor,
                    [&] { return task_same_root(iterations, &done); });
  m::detail::reset_futex_test_counters();
  auto const start = now_ns();
  while (m::atomic_load(&done, m::memory_order::acquire) == 0) {
    if (!executor.pump_one()) m::trap();
  }
  while (executor.pump_one()) {
  }
  auto const finish = now_ns();
  auto const futex = m::detail::read_futex_test_counters();
  return {"task_same", iterations, finish - start,
          executor.post_calls - 1, executor.dispatch_calls, futex.waits,
          futex.wake_ones, futex.wake_alls, 0, 0, done};
}

measurement measure_task_cross(m::size_t iterations) noexcept {
  pump_executor owner;
  pump_executor execution;
  m::size_t done = 0;
  std::coroutine_handle<> root;
  {
    m::detail::current_owner_guard owner_guard{m::executor_ref{owner}};
    auto task = task_cross_root(execution, iterations, &done);
    root = task.release();
  }
  execution.post(root);
  m::detail::reset_futex_test_counters();
  auto const start = now_ns();
  while (m::atomic_load(&done, m::memory_order::acquire) == 0) {
    bool progressed = execution.pump_one();
    progressed = owner.pump_one() || progressed;
    if (!progressed) m::trap();
  }
  while (execution.pump_one() || owner.pump_one()) {
  }
  auto const finish = now_ns();
  auto const futex = m::detail::read_futex_test_counters();
  // Only owner posts are cross-executor continuation posts. Execution posts
  // are the explicit schedule_on policy and remain scheduled by design.
  return {"task_cross", iterations, finish - start, owner.post_calls,
          owner.dispatch_calls + execution.dispatch_calls, futex.waits,
          futex.wake_ones, futex.wake_alls, 0, 0,
          done + execution.post_calls};
}

m::size_t queue_operation_enters = 0;

void count_queue_operation(void*, bool) noexcept {
  m::atomic_fetch_add(&queue_operation_enters, m::size_t{1},
                      m::memory_order::relaxed);
}

template <class Queue>
Queue make_queue(unsigned char* storage, m::size_t bytes) noexcept {
  using tag = m::queue_storage_tag<int, 12>;
  auto region = m::borrowed_region<tag>::try_make(storage, bytes, 4096);
  if (!region) m::trap();
  auto prepared = Queue::try_prepare(*region, 64);
  if (!prepared) m::trap();
  return Queue{*prepared};
}

measurement measure_queue_scalar(m::size_t iterations) noexcept {
  using queue_type = m::queue<int, 12>;
  constexpr auto bytes = queue_type::slot_bytes * 64;
  alignas(4096) unsigned char storage[bytes];
  auto queue = make_queue<queue_type>(storage, bytes);
  m::detail::reset_futex_test_counters();
  auto const start = now_ns();
  m::size_t checksum = 0;
  for (m::size_t i = 0; i < iterations; ++i) {
    int input = static_cast<int>(i);
    int output = 0;
    if (!queue.try_push(input) || !queue.try_pop(output)) m::trap();
    checksum += static_cast<m::size_t>(output);
  }
  auto const finish = now_ns();
  auto const futex = m::detail::read_futex_test_counters();
  return {"queue_scalar", iterations, finish - start, 0, 0, futex.waits,
          futex.wake_ones, futex.wake_alls, 0, 0, checksum};
}

measurement measure_queue_empty(m::size_t iterations) noexcept {
  using queue_type = m::queue<int, 12>;
  constexpr auto bytes = queue_type::slot_bytes * 64;
  alignas(4096) unsigned char storage[bytes];
  auto queue = make_queue<queue_type>(storage, bytes);
  queue_operation_enters = 0;
  queue_type::set_test_operation_enter_hook(&count_queue_operation, nullptr);
  int output = 0;
  m::detail::reset_futex_test_counters();
  auto const start = now_ns();
  for (m::size_t i = 0; i < iterations; ++i)
    if (queue.try_pop(output)) m::trap();
  auto const finish = now_ns();
  queue_type::set_test_operation_enter_hook(nullptr, nullptr);
  auto const futex = m::detail::read_futex_test_counters();
  return {"queue_empty", iterations, finish - start, 0, 0, futex.waits,
          futex.wake_ones, futex.wake_alls, queue_operation_enters, 0,
          static_cast<m::size_t>(output)};
}

measurement measure_queue_batch(m::size_t iterations) noexcept {
  using queue_type = m::queue<int, 12>;
  constexpr auto bytes = queue_type::slot_bytes * 64;
  constexpr m::size_t batch = 16;
  alignas(4096) unsigned char storage[bytes];
  auto queue = make_queue<queue_type>(storage, bytes);
  int input[batch]{};
  int output[batch]{};
  m::detail::reset_futex_test_counters();
  auto const start = now_ns();
  m::size_t checksum = 0;
  m::size_t completed = 0;
  while (completed != iterations) {
    auto const count = iterations - completed < batch
                           ? iterations - completed
                           : batch;
    for (m::size_t i = 0; i < count; ++i)
      input[i] = static_cast<int>(completed + i);
    auto pushed = queue.try_push_batch(input, count);
    if (!pushed || *pushed != count || queue.try_pop_batch(output, count) != count)
      m::trap();
    for (m::size_t i = 0; i < count; ++i)
      checksum += static_cast<m::size_t>(output[i]);
    completed += count;
  }
  auto const finish = now_ns();
  auto const futex = m::detail::read_futex_test_counters();
  return {"queue_batch16", iterations, finish - start, 0, 0, futex.waits,
          futex.wake_ones, futex.wake_alls, 0, 0, checksum};
}

template <class Queue>
Queue make_mpsc_queue(unsigned char* storage, m::size_t bytes) noexcept {
  using tag = m::mpsc_queue_storage_tag<int, 6>;
  auto required = Queue::requirements();
  if (!required || required->backing_bytes != bytes) m::trap();
  auto region = m::borrowed_region<tag>::try_make(
      storage, bytes, required->alignment);
  if (!region) m::trap();
  auto prepared = Queue::try_prepare(*region);
  if (!prepared) m::trap();
  return Queue{*prepared};
}

measurement measure_mpsc(bool batched, m::size_t iterations) noexcept {
  using queue_type = m::mpsc_queue<int, 6>;
  constexpr auto required = queue_type::requirements();
  static_assert(required.has_value());
  constexpr auto bytes = required->backing_bytes;
  constexpr m::size_t batch = 16;
  alignas(64) unsigned char storage[bytes];
  auto queue = make_mpsc_queue<queue_type>(storage, bytes);
  int input[batch]{};
  int output[batch]{};
  m::size_t checksum = 0;
  m::detail::reset_futex_test_counters();
  auto const start = now_ns();
  if (batched) {
    m::size_t completed = 0;
    while (completed != iterations) {
      auto const count = iterations - completed < batch
                             ? iterations - completed
                             : batch;
      for (m::size_t i = 0; i < count; ++i)
        input[i] = static_cast<int>(completed + i);
      auto pushed = queue.try_push_batch(input, count);
      if (!pushed || *pushed != count ||
          queue.try_pop_batch(output, count) != count)
        m::trap();
      for (m::size_t i = 0; i < count; ++i)
        checksum += static_cast<m::size_t>(output[i]);
      completed += count;
    }
  } else {
    for (m::size_t i = 0; i < iterations; ++i) {
      int input_value = static_cast<int>(i);
      int output_value = 0;
      if (!queue.try_push(input_value) || !queue.try_pop(output_value))
        m::trap();
      checksum += static_cast<m::size_t>(output_value);
    }
  }
  auto const finish = now_ns();
  auto const futex = m::detail::read_futex_test_counters();
  return {batched ? "mpsc_batch16" : "mpsc_scalar", iterations,
          finish - start, 0, 0, futex.waits, futex.wake_ones,
          futex.wake_alls, 0, 0, checksum};
}

struct manual_task {
  struct promise_type {
    manual_task get_return_object() noexcept {
      return {std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { m::trap(); }
  };

  std::coroutine_handle<promise_type> handle{};
  std::coroutine_handle<> release() noexcept {
    return m::exchange(handle, {});
  }
  ~manual_task() {
    if (handle) handle.destroy();
  }
};

struct strand_chain_state {
  m::strand<pump_executor>* serial{};
  m::size_t target{};
  m::size_t completed{};
  m::size_t done{};
};

manual_task make_strand_step(strand_chain_state* state) {
  auto const completed =
      m::atomic_fetch_add(&state->completed, m::size_t{1},
                          m::memory_order::acq_rel) +
      1;
  if (completed != state->target) {
    auto next = make_strand_step(state);
    state->serial->post(next.release());
  } else {
    m::atomic_store(&state->done, m::size_t{1}, m::memory_order::release);
  }
  co_return;
}

manual_task make_unrelated(strand_chain_state* state,
                           m::size_t* observed) {
  *observed = m::atomic_load(&state->completed, m::memory_order::acquire);
  co_return;
}

measurement measure_strand(m::size_t iterations) noexcept {
  pump_executor base;
  m::strand<pump_executor> serial{base};
  strand_chain_state state{&serial, iterations, 0, 0};
  m::size_t unrelated_after = ~m::size_t{0};
  auto first = make_strand_step(&state);
  auto unrelated = make_unrelated(&state, &unrelated_after);
  serial.post(first.release());
  base.post(unrelated.release());
  m::detail::reset_futex_test_counters();
  auto const start = now_ns();
  while (m::atomic_load(&state.done, m::memory_order::acquire) == 0 ||
         unrelated_after == ~m::size_t{0}) {
    if (!base.pump_one()) m::trap();
  }
  while (base.pump_one()) {
  }
  auto const finish = now_ns();
  auto const futex = m::detail::read_futex_test_counters();
  return {"strand_contended", iterations, finish - start,
          base.post_calls - 1, base.dispatch_calls, futex.waits,
          futex.wake_ones, futex.wake_alls, 0, unrelated_after,
          state.completed};
}

void usage(char const* program) noexcept {
  fprintf(stderr,
          "usage: %s MODE [--iterations=N]\n"
          "MODE: task-same | task-cross | queue-scalar | queue-empty | "
          "queue-batch | mpsc-scalar | mpsc-batch | strand\n",
          program);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage(argv[0]);
    return 2;
  }
  m::size_t iterations = default_iterations;
  for (int i = 2; i < argc; ++i) {
    if (!starts_with(argv[i], "--iterations=")) {
      usage(argv[0]);
      return 2;
    }
    iterations = parse_size(argv[i] + 13);
    if (iterations == 0) {
      usage(argv[0]);
      return 2;
    }
  }

  if (equal(argv[1], "task-same"))
    return report(measure_task_same(iterations));
  if (equal(argv[1], "task-cross"))
    return report(measure_task_cross(iterations));
  if (equal(argv[1], "queue-scalar"))
    return report(measure_queue_scalar(iterations));
  if (equal(argv[1], "queue-empty"))
    return report(measure_queue_empty(iterations));
  if (equal(argv[1], "queue-batch"))
    return report(measure_queue_batch(iterations));
  if (equal(argv[1], "mpsc-scalar"))
    return report(measure_mpsc(false, iterations));
  if (equal(argv[1], "mpsc-batch"))
    return report(measure_mpsc(true, iterations));
  if (equal(argv[1], "strand"))
    return report(measure_strand(iterations));
  usage(argv[0]);
  return 2;
}
