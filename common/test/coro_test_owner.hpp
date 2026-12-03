#pragma once

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>

namespace ogi::test {

class with_owner_guard {
  detail::current_owner_guard guard_;

 public:
  template <class Executor>
  explicit with_owner_guard(Executor& exec) noexcept
      : guard_{executor_ref{exec}} {}

  with_owner_guard(const with_owner_guard&) = delete;
  with_owner_guard& operator=(const with_owner_guard&) = delete;
};

struct task_completion {
  uint8_t done = 0;

  static void complete(void* object) noexcept {
    auto* self = static_cast<task_completion*>(object);
    atomic_store(&self->done, uint8_t{1}, memory_order::release);
  }

  template <class Task>
  void arm(Task& task) noexcept {
    atomic_store(&done, uint8_t{0}, memory_order::relaxed);
    auto h = task.handle();
    auto& promise = h.promise();
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong(&promise.final_state.word, &expected,
                                        uint32_t{1}, memory_order::acq_rel,
                                        memory_order::acquire)) {
      trap();
    }
    promise.final_completion_ = {this, &task_completion::complete};
  }

  void wait() noexcept {
    while (!atomic_load(&done, memory_order::acquire)) {
    }
  }
};

template <class Task>
void resume_and_wait(Task& task) noexcept {
  task_completion done;
  done.arm(task);
  task.handle().resume();
  done.wait();
}

}  // namespace ogi::test
