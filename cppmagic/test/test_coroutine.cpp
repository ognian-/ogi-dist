#include <coroutine>

#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

// Minimal coroutine type for testing
struct Task {
  struct promise_type {
    Task get_return_object() {
      return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() {}
    void unhandled_exception() {}
  };

  std::coroutine_handle<promise_type> handle;

  ~Task() {
    if (handle) handle.destroy();
  }
};

Task simple_coroutine() { co_return; }

int main() {
  // suspend_always / suspend_never
  std::suspend_always sa;
  std::suspend_never sn;
  CHECK(!sa.await_ready(), "suspend_always::await_ready");
  CHECK(sn.await_ready(), "suspend_never::await_ready");

  // coroutine_handle<void> default construction
  std::coroutine_handle<> h;
  CHECK(!h, "default handle is null");

  // noop_coroutine
  auto noop = std::noop_coroutine();
  CHECK(static_cast<bool>(noop), "noop bool");
  CHECK(!noop.done(), "noop done");
  noop.resume();   // no-op
  noop.destroy();  // no-op

  // Minimal coroutine: suspend, resume, done, destroy
  Task t = simple_coroutine();
  CHECK(t.handle, "task handle valid");
  CHECK(!t.handle.done(), "not done before resume");
  t.handle.resume();
  CHECK(t.handle.done(), "done after resume");

  // from_promise / promise round-trip
  Task t2 = simple_coroutine();
  auto& promise = t2.handle.promise();
  auto h2 = std::coroutine_handle<Task::promise_type>::from_promise(promise);
  CHECK(h2.address() == t2.handle.address(), "from_promise round-trip");

  // typed -> void conversion preserves address
  std::coroutine_handle<> vh = t2.handle;
  CHECK(vh.address() == t2.handle.address(), "conversion preserves address");

  // equality comparison
  std::coroutine_handle<> a =
      std::coroutine_handle<>::from_address(t2.handle.address());
  std::coroutine_handle<> b = vh;
  CHECK(a == b, "handle equality");

  t2.handle.resume();  // advance to final suspend so destructor is clean
  t2.handle.destroy();
  t2.handle = nullptr;

  printf("PASS: coroutine\n");
  return EXIT_SUCCESS;
}
