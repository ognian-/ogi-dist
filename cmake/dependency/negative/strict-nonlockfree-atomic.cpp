#include <ogi/atomic.hpp>

struct three_bytes {
  unsigned char value[3];
};

int main() {
  three_bytes value{};
  (void)ogi::atomic_load(&value, ogi::memory_order::relaxed);
  return 0;
}
