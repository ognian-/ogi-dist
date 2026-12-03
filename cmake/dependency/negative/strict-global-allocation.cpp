#include <ogi/unique_ptr.hpp>

int main() {
  auto value = ogi::make_unique<int>(7);
  return *value;
}
