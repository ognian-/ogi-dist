#include <ogi/lock_guard.hpp>
#include <ogi/lock_guard.hpp>
#include <ogi/spinlock.hpp>
#include <ogi/type_traits.hpp>

#include <stdio.h>
#include <stdlib.h>

bool lock_guard_pthread_headers() noexcept;

namespace {
const char* stage = "setup";
[[noreturn]] void failed(const char* expression, int line) {
  fprintf(stderr, "lock_guard:%d %s stage=%s\n", line, expression, stage);
  abort();
}
#define CHECK(value) do { if (!(value)) failed(#value, __LINE__); } while (false)

struct trace {
  unsigned events[16]{};
  unsigned count{};
  void append(unsigned event) noexcept {
    CHECK(count < 16);
    events[count++] = event;
  }
};
struct traced_mutex {
  trace& observed;
  unsigned identity;
  bool held{};
  unsigned locks{}, unlocks{};
  void lock() noexcept {
    CHECK(!held);
    held = true;
    ++locks;
    observed.append(identity * 10 + 1);
  }
  void unlock() noexcept {
    CHECK(held);
    held = false;
    ++unlocks;
    observed.append(identity * 10 + 2);
  }
};
using guard = ogi::lock_guard<traced_mutex>;
template<class T>
concept copy_assignable = requires(T& target, const T& source) { target = source; };
template<class T>
concept move_assignable = requires(T& target, T&& source) { target = static_cast<T&&>(source); };
static_assert(ogi::is_constructible_v<guard, traced_mutex&>);
static_assert(ogi::is_nothrow_constructible_v<guard, traced_mutex&>);
static_assert(!ogi::is_constructible_v<guard, const guard&>);
static_assert(!ogi::is_constructible_v<guard, guard&&>);
static_assert(!copy_assignable<guard> && !move_assignable<guard>);
static_assert(noexcept(static_cast<guard*>(nullptr)->~guard()));

void nested_order_and_borrowed_identity() {
  stage = "one lock/unlock per lexical guard, nested order";
  trace observed{};
  traced_mutex outer{observed, 1}, inner{observed, 2};
  {
    const ogi::lock_guard outer_guard{outer};
    CHECK(outer.held && !inner.held && outer.locks == 1 && outer.unlocks == 0);
    {
      const guard inner_guard{inner};
      CHECK(outer.held && inner.held && inner.locks == 1 && inner.unlocks == 0);
    }
    CHECK(outer.held && !inner.held && inner.unlocks == 1);
  }
  constexpr unsigned expected[]{11, 21, 22, 12};
  CHECK(observed.count == 4 && !outer.held && !inner.held);
  CHECK(outer.locks == 1 && outer.unlocks == 1 && inner.locks == 1 && inner.unlocks == 1);
  for (unsigned i = 0; i < observed.count; ++i) CHECK(observed.events[i] == expected[i]);
}

int return_while_guarded(traced_mutex& mutex) {
  const guard held{mutex};
  CHECK(mutex.held);
  return 42;
}
void all_lexical_exits_unlock() {
  stage = "return, continue and break retain lexical unlock";
  trace observed{};
  traced_mutex mutex{observed, 3};
  CHECK(return_while_guarded(mutex) == 42);
  CHECK(!mutex.held && mutex.locks == 1 && mutex.unlocks == 1);
  for (unsigned i = 0; i < 3; ++i) {
    const guard held{mutex};
    CHECK(mutex.held);
    if (i == 0) continue;
    break;
  }
  CHECK(!mutex.held && mutex.locks == 3 && mutex.unlocks == 3 && observed.count == 6);
  for (unsigned i = 0; i < observed.count; ++i) CHECK(observed.events[i] == (i % 2 ? 32u : 31u));
}

int spinlocked_return(ogi::spinlock& mutex, int& value) {
  const ogi::lock_guard held{mutex};
  return ++value;
}
void real_spinlock_sequential_reacquisition() {
  stage = "actual lightweight spinlock after lexical returns";
  ogi::spinlock mutex;
  int value{};
  CHECK(spinlocked_return(mutex, value) == 1);
  CHECK(spinlocked_return(mutex, value) == 2);
  {
    const ogi::lock_guard held{mutex};
    CHECK(value == 2);
  }
  mutex.lock();
  ++value;
  mutex.unlock();
  CHECK(value == 3);
}
}  // namespace

int main() {
  nested_order_and_borrowed_identity();
  all_lexical_exits_unlock();
  real_spinlock_sequential_reacquisition();
  stage = "old pthread header retains the same guard API";
  CHECK(lock_guard_pthread_headers());
  puts("PASS: lightweight lock_guard lexical exits, borrowed locks and old pthread header composition");
}
