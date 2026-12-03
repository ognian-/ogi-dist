#include <ogi/resource_counters.hpp>

#include <stdint.h>
#include <stdio.h>
#include <time.h>

namespace {

constexpr ogi::size_t iterations = 50'000'000;
constexpr double pair_budget_ns = 50.0;

uint64_t now_ns() noexcept {
  timespec value{};
  if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
  return static_cast<uint64_t>(value.tv_sec) * UINT64_C(1'000'000'000) +
         static_cast<uint64_t>(value.tv_nsec);
}

template <bool Enabled>
double measure_optional() noexcept {
  ogi::optional_resource_counters<Enabled> counters{1};
  auto start = now_ns();
  for (ogi::size_t i = 0; i < iterations; ++i) {
    if (!counters.try_acquire()) return -1.0;
    counters.release();
    ogi::atomic_signal_fence(ogi::memory_order::seq_cst);
  }
  auto finish = now_ns();
  return static_cast<double>(finish - start) / static_cast<double>(iterations);
}

bool equal(const char* lhs, const char* rhs) noexcept {
  while (*lhs != 0 && *lhs == *rhs) {
    ++lhs;
    ++rhs;
  }
  return *lhs == *rhs;
}

void print_header() noexcept {
  printf("schema\tmode\titerations\tns_per_pair\tbudget_ns_per_pair\n");
}

int report(const char* mode, double measurement, double budget) noexcept {
  print_header();
  printf("1\t%s\t%zu\t%.3f\t%.3f\n", mode, iterations, measurement, budget);
  return measurement < 0.0 || measurement > budget ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && equal(argv[1], "disabled"))
    return report("disabled", measure_optional<false>(), pair_budget_ns);
  if (argc == 2 && equal(argv[1], "mandatory"))
    return report("mandatory", measure_optional<true>(), pair_budget_ns);

  auto disabled = measure_optional<false>();
  auto mandatory = measure_optional<true>();
  printf(
      "schema\titerations\tdisabled_ns_per_pair\tmandatory_ns_per_pair\tbudget_"
      "ns_per_pair\n");
  printf("1\t%zu\t%.3f\t%.3f\t%.3f\n", iterations, disabled, mandatory,
         pair_budget_ns);
  if (disabled < 0.0 || mandatory < 0.0 || mandatory > pair_budget_ns) return 1;
  return 0;
}
