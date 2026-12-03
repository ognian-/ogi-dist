#include <ogi/fallible_sort_u64.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
const char* stage = "setup";
[[noreturn]] void failed(const char* expression, int line) {
  fprintf(stderr, "fallible u64 sort:%d %s stage=%s\n", line, expression, stage);
  abort();
}
#define CHECK(x) do { if (!(x)) failed(#x, __LINE__); } while (false)
constexpr ogi::size_t capacity = 16;
constexpr unsigned untouched = 0xb17e;
enum class stop_reason { quota, cancellation, preserve_error };
struct problem { unsigned code{untouched}; ogi::size_t offset{991}; };
struct comparison {
  ogi::uint64_t* input{};
  ogi::size_t size{}, calls{}, fail_at{};
  stop_reason reason{stop_reason::quota};
  bool failed{}, cancelled{}, descending{};
  const ogi::uint64_t* keys{};
  ogi::size_t key_count{};
  ogi::uint64_t at_failure[capacity]{};
  problem error{};
};

bool compare(void* opaque, ogi::uint64_t a, ogi::uint64_t b, int& order) noexcept {
  auto& state = *static_cast<comparison*>(opaque);
  CHECK(!state.failed);
  ++state.calls;
  if (state.fail_at && state.calls == state.fail_at) {
    CHECK(state.size <= capacity);
    memcpy(state.at_failure, state.input, state.size * sizeof(ogi::uint64_t));
    state.failed = true;
    if (state.reason == stop_reason::quota) state.error = {17, state.calls};
    if (state.reason == stop_reason::cancellation) {
      state.cancelled = true; state.error = {29, state.calls};
    }
    return false;
  }
  if (state.keys) {
    CHECK(a < state.key_count && b < state.key_count);
    a = state.keys[ogi::size_t(a)]; b = state.keys[ogi::size_t(b)];
  }
  order = a < b ? -1 : a > b ? 1 : 0;
  if (state.descending) order = -order;
  return true;
}
bool unexpected_comparison(void*, ogi::uint64_t, ogi::uint64_t, int&) noexcept {
  CHECK(false); return false;
}
void permutation(const ogi::uint64_t* original, const ogi::uint64_t* actual, ogi::size_t count) {
  // Direct equal-value counts, not a second sorting algorithm.
  for (ogi::size_t i = 0; i < count; ++i) {
    ogi::size_t before{}, after{};
    for (ogi::size_t j = 0; j < count; ++j) {
      before += original[j] == original[i]; after += actual[j] == original[i];
    }
    CHECK(before == after);
  }
}
void success(const ogi::uint64_t* input, const ogi::uint64_t* expected, ogi::size_t count, bool descending = false) {
  CHECK(count <= capacity);
  ogi::uint64_t actual[capacity]{}; memcpy(actual, input, count * sizeof(ogi::uint64_t));
  comparison state{actual, count}; state.descending = descending;
  CHECK(ogi::fallible_sort_u64(actual, count, compare, &state));
  CHECK(!memcmp(actual, expected, count * sizeof(ogi::uint64_t)));
  permutation(input, actual, count);
  CHECK(!state.failed && !state.cancelled && state.error.code == untouched && state.error.offset == 991);
}
void empty_single_and_orders() {
  stage = "empty and single do not read or compare";
  CHECK(ogi::fallible_sort_u64(nullptr, 0, nullptr, nullptr));
  CHECK(ogi::fallible_sort_u64(nullptr, 1, nullptr, nullptr));
  ogi::uint64_t single = 42;
  CHECK(ogi::fallible_sort_u64(&single, 1, unexpected_comparison, nullptr) && single == 42);
  stage = "ordered, reverse, descending and duplicate values";
  const ogi::uint64_t ordered[]{0, 1, 2, 3, 4, 5, 6, 7};
  const ogi::uint64_t reverse[]{7, 6, 5, 4, 3, 2, 1, 0};
  success(ordered, ordered, 8); success(reverse, ordered, 8); success(ordered, reverse, 8, true);
  const ogi::uint64_t mixed[]{(~ogi::uint64_t{0}), 0, 9, 9, 1, (~ogi::uint64_t{0}), 0, 42};
  const ogi::uint64_t sorted[]{0, 0, 1, 9, 9, 42, (~ogi::uint64_t{0}), (~ogi::uint64_t{0})};
  success(mixed, sorted, 8);
  const ogi::uint64_t equal[]{5, 5, 5, 5, 5, 5, 5, 5}; success(equal, equal, 8);
  const ogi::uint64_t pair[]{9, 1}, sorted_pair[]{1, 9}; success(pair, sorted_pair, 2);
}
void equal_keys_keep_identity() {
  stage = "equal external keys preserve IDs without a stability promise";
  const ogi::uint64_t original[]{0, 1, 2, 3, 4, 5}, keys[]{3, 1, 2, 1, 3, 0};
  ogi::uint64_t actual[6]; memcpy(actual, original, sizeof(actual));
  comparison state{actual, 6}; state.keys = keys; state.key_count = 6;
  CHECK(ogi::fallible_sort_u64(actual, 6, compare, &state));
  permutation(original, actual, 6);
  for (ogi::size_t i = 1; i < 6; ++i) CHECK(keys[actual[i - 1]] <= keys[actual[i]]);
  CHECK(state.error.code == untouched && state.error.offset == 991);
}
void every_comparison_can_stop() {
  stage = "bounded comparison cuts preserve error, permutation and failure snapshot";
  const ogi::uint64_t original[]{9, 1, 7, 3, 8, 2, 6, 4, 5};
  ogi::uint64_t completed[9]; memcpy(completed, original, sizeof(completed));
  comparison full{completed, 9}; CHECK(ogi::fallible_sort_u64(completed, 9, compare, &full));
  CHECK(full.calls && full.calls < 128);
  for (ogi::size_t i = 0; i < 9; ++i) CHECK(completed[i] == i + 1);
  const stop_reason reasons[]{stop_reason::quota, stop_reason::cancellation, stop_reason::preserve_error};
  for (const auto reason : reasons) for (ogi::size_t cut = 1; cut <= full.calls; ++cut) {
    ogi::uint64_t guarded[11]{};
    guarded[0] = 0x123456789abcdef0ULL; guarded[10] = 0xfedcba9876543210ULL;
    memcpy(guarded + 1, original, sizeof(original));
    comparison state{guarded + 1, 9}; state.fail_at = cut; state.reason = reason;
    CHECK(!ogi::fallible_sort_u64(guarded + 1, 9, compare, &state));
    CHECK(state.failed && state.calls == cut);
    // Captured inside the failing callback: mutation without another callback
    // after false would also violate this exact snapshot assertion.
    CHECK(!memcmp(guarded + 1, state.at_failure, sizeof(original)));
    permutation(original, guarded + 1, 9);
    CHECK(guarded[0] == 0x123456789abcdef0ULL && guarded[10] == 0xfedcba9876543210ULL);
    CHECK(state.cancelled == (reason == stop_reason::cancellation));
    if (reason == stop_reason::preserve_error) CHECK(state.error.code == untouched && state.error.offset == 991);
    else CHECK(state.error.code == (reason == stop_reason::quota ? 17u : 29u) && state.error.offset == cut);
  }
  printf("fallible_sort_u64 comparisons=%zu failure_cuts=%zu\n", full.calls, full.calls * 3);
}
} // namespace

int main() {
  empty_single_and_orders(); equal_keys_keep_identity(); every_comparison_can_stop();
  puts("PASS: fallible u64 order, caller errors and immediate partial-permutation stop");
}
