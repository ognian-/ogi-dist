#include <stdio.h>
#include <stdlib.h>

#include <ogi/atomic.hpp>
#include <ogi/coro/detail/owner_lookup.hpp>
#include <ogi/coro/task.hpp>

namespace m = ogi;

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

using ogi::inline_trait;
using ogi::task;

static task<int, inline_trait> leaf() { co_return 1; }

static task<int, inline_trait> chain(int depth) {
  if (depth == 0) co_return co_await leaf();
  int value = co_await chain(depth - 1);
  co_return value + 1;
}

static task<void, inline_trait> void_chain(int depth, m::size_t* counter) {
  if (depth != 0) co_await void_chain(depth - 1, counter);
  m::atomic_fetch_add(counter, m::size_t{1}, m::memory_order::release);
}

int main() {
  // Inline promises carry the synchronous destroy owner; there is no scheduler.
  {
    auto t = leaf();
    CHECK(t.handle().promise().owner, "inline owner present");
    CHECK(t.handle().promise().owner.running_in_this_thread(),
          "inline owner identity");
  }
  printf("PASS: inline_owner_identity\n");

  // Deep nested inline awaits keep symmetric transfer and destroy child frames
  // synchronously from final_awaiter before transferring back to the parent.
  {
    constexpr int DEPTH = 2048;
    auto& owner = ogi::detail::inline_owner();
    owner.reset_destroyed_count();
    auto t = chain(DEPTH);
    t.handle().resume();
    CHECK(t.handle().done(), "deep chain done");
    CHECK(t.handle().promise().result() == DEPTH + 1, "deep chain value");
    CHECK(owner.destroyed_count() == static_cast<m::size_t>(DEPTH + 1),
          "child frames destroyed before root destruction");
  }
  printf("PASS: deep_nested_inline_awaits\n");

  // Void awaiters also have their child handle cleared by the final_awaiter
  // destroy path, so awaiter teardown does not double-destroy.
  {
    constexpr int DEPTH = 512;
    m::size_t counter = 0;
    auto& owner = ogi::detail::inline_owner();
    owner.reset_destroyed_count();
    auto t = void_chain(DEPTH, &counter);
    t.handle().resume();
    CHECK(t.handle().done(), "void chain done");
    CHECK(m::atomic_load(&counter, m::memory_order::acquire) ==
              static_cast<m::size_t>(DEPTH + 1),
          "void chain counter");
    CHECK(owner.destroyed_count() == static_cast<m::size_t>(DEPTH),
          "void child frames destroyed");
  }
  printf("PASS: void_inline_destroy\n");

  return EXIT_SUCCESS;
}
