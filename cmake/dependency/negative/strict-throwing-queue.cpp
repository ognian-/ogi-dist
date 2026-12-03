#include <ogi/queue.hpp>

struct throwing_value {
  explicit throwing_value(int);
  throwing_value(throwing_value&&) noexcept = default;
  throwing_value& operator=(throwing_value&&) noexcept = default;
};

void instantiate(ogi::queue<throwing_value, 12>& queue) {
  (void)queue.try_emplace(7);
}

int main() { return 0; }
