#include <ogi/pthread/mutex.hpp>
#include <ogi/lock_guard.hpp>
#include <ogi/pthread/mutex.hpp>

bool lock_guard_pthread_headers() noexcept {
  ogi::mutex mutex;
  {
    const ogi::lock_guard held{mutex};
    const auto busy = mutex.trylock<ogi::capi::expected_policy>();
    if (!busy || *busy) return false;
  }
  const auto acquired = mutex.trylock<ogi::capi::expected_policy>();
  if (!acquired || !*acquired) return false;
  mutex.unlock();
  return true;
}
