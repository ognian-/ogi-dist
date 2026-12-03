#include <ogi/magic/atomic.hpp>

extern "C" int ogi_dependency_cppmagic_probe() noexcept {
  int value = 0;
  ogi::magic::atomic_store(&value, 7, ogi::magic::memory_order::release);
  return ogi::magic::atomic_load(&value, ogi::magic::memory_order::acquire) == 7
             ? 0
             : 1;
}
