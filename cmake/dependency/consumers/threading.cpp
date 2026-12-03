#include <ogi/pthread/mutex.hpp>

extern "C" int ogi_dependency_threading_probe() noexcept {
  ogi::mutex mutex;
  mutex.lock();
  mutex.unlock();
  return 0;
}
