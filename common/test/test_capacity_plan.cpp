#include <ogi/capacity_plan.hpp>
#include <ogi/capacity_plan.hpp>
#include <ogi/type_traits.hpp>

#include <stdio.h>
#include <stdlib.h>

// Independent contract originals: literal boundaries and finite reachable-set
// enumeration. No allocator, production container or growth-loop oracle.
namespace {
using size_type = ogi::size_t;
using error = ogi::resource_errc;
using result = ogi::expected<size_type, error>;
using operation = result (*)(size_type, size_type, size_type, size_type) noexcept;
static_assert(ogi::is_same_v<decltype(&ogi::try_geometric_capacity), operation>);
constexpr size_type maximum = ~size_type{0};
constexpr size_type half = maximum / 2, upper_half = half + 1;

const char* stage = "setup";
size_type calls{}, literal_calls{}, bounded_calls{}, fixed_points{}, initial_checks{};
size_type case_current{}, case_required{}, case_limit{}, case_initial{};
[[noreturn]] void failed(const char* expression, int line) {
  fprintf(stderr,
      "capacity_plan:%d %s stage=%s current=%llu required=%llu limit=%llu initial=%llu calls=%llu\n",
      line, expression, stage, (unsigned long long)case_current,
      (unsigned long long)case_required, (unsigned long long)case_limit,
      (unsigned long long)case_initial, (unsigned long long)calls);
  abort();
}
#define CHECK(x) do { if (!(x)) failed(#x, __LINE__); } while (false)

constexpr bool is_capacity(size_type current, size_type required, size_type limit,
                           size_type initial, size_type expected) {
  const auto actual = ogi::try_geometric_capacity(current, required, limit, initial);
  return actual && *actual == expected;
}
constexpr bool is_error(size_type current, size_type required, size_type limit,
                        size_type initial, error expected) {
  const auto actual = ogi::try_geometric_capacity(current, required, limit, initial);
  return !actual && actual.error() == expected;
}
static_assert(is_capacity(0, 0, 0, 0, 0));
static_assert(is_capacity(maximum, maximum, 0, 0, maximum));
static_assert(is_capacity(7, 7, 2, 0, 7));
static_assert(is_error(0, 1, 0, 0, error::capacity_exhausted));
static_assert(is_error(0, 1, 1, 0, error::policy_mismatch));
static_assert(is_capacity(5, 11, 19, 0, 19));
static_assert(is_capacity(5, 11, 20, maximum, 20));
static_assert(is_capacity(half, half + 1, maximum, 0, maximum - 1));
static_assert(is_capacity(upper_half, upper_half + 1, maximum, 0, maximum));
static_assert(is_capacity(0, maximum, maximum, 16, maximum));

result invoke(size_type current, size_type required, size_type limit, size_type initial) {
  case_current = current; case_required = required;
  case_limit = limit; case_initial = initial; ++calls;
  return ogi::try_geometric_capacity(current, required, limit, initial);
}
struct accepted { size_type current, required, limit, initial, capacity; };
struct denied { size_type current, required, limit, initial; error code; };
template<size_type Count> void capacities(const accepted (&rows)[Count]) {
  for (const auto& row : rows) {
    ++literal_calls;
    const auto actual = invoke(row.current, row.required, row.limit, row.initial);
    CHECK(actual && *actual == row.capacity);
  }
}

void literal_boundaries() {
  stage = "no growth precedes lowered limit and empty-initial validation";
  const accepted unchanged[]{
    {0,0,0,0,0}, {0,0,0,maximum,0}, {1,0,0,0,1}, {1,1,0,0,1},
    {7,3,2,0,7}, {7,7,2,0,7}, {7,7,maximum,maximum,7},
    {maximum,0,0,0,maximum}, {maximum,maximum,0,0,maximum},
    {maximum,maximum,maximum,0,maximum}, {maximum,maximum-1,0,0,maximum},
    {maximum-1,maximum-1,1,0,maximum-1}
  };
  capacities(unchanged);

  stage = "required above limit precedes initial-zero rejection";
  const denied errors[]{
    {0,1,0,0,error::capacity_exhausted},
    {0,1,0,16,error::capacity_exhausted},
    {0,2,1,0,error::capacity_exhausted},
    {5,6,5,0,error::capacity_exhausted},
    {0,maximum,maximum-1,0,error::capacity_exhausted},
    {maximum-1,maximum,maximum-1,0,error::capacity_exhausted},
    {0,1,1,0,error::policy_mismatch},
    {0,5,9,0,error::policy_mismatch},
    {0,maximum,maximum,0,error::policy_mismatch}
  };
  for (const auto& row : errors) {
    ++literal_calls;
    const auto actual = invoke(row.current, row.required, row.limit, row.initial);
    CHECK(!actual && actual.error() == row.code);
  }

  stage = "empty start uses explicit initial and clamps to small limits";
  const accepted empty[]{
    {0,1,1,16,1}, {0,1,3,16,3}, {0,3,3,16,3},
    {0,1,17,16,16}, {0,16,17,16,16}, {0,17,17,16,17},
    {0,17,31,16,31}, {0,17,32,16,32}, {0,32,32,16,32},
    {0,33,64,16,64}, {0,33,63,16,63},
    {0,1,12,3,3}, {0,4,12,3,6}, {0,7,12,3,12}, {0,7,11,3,11},
    {0,4,99,7,7}, {0,8,99,7,14},
    {0,1,5,maximum,5}, {0,5,5,maximum,5}, {0,1,maximum,maximum,maximum}
  };
  capacities(empty);

  stage = "non-power current retains its geometric sequence and exact thresholds";
  const accepted nonpowers[]{
    {1,2,31,0,2}, {3,4,20,0,6}, {3,6,20,maximum,6},
    {3,7,20,0,12}, {3,13,20,0,20},
    {5,6,19,0,10}, {5,10,19,0,10}, {5,11,19,0,19},
    {5,11,20,0,20}, {5,20,20,0,20},
    {7,8,29,0,14}, {7,15,29,0,28}, {7,28,29,0,28}, {7,29,29,0,29},
    {9,10,18,0,18}, {9,10,17,0,17}, {10,11,19,0,19}, {10,11,20,0,20}
  };
  capacities(nonpowers);

  stage = "size maximum and both sides of the half-limit boundary";
  const accepted extremes[]{
    {0,maximum,maximum,16,maximum}, {0,1,maximum,1,1},
    {0,maximum,maximum,maximum,maximum}, {1,maximum,maximum,0,maximum},
    {half,half+1,maximum,0,maximum-1},
    {half,maximum-1,maximum,0,maximum-1}, {half,maximum,maximum,0,maximum},
    {upper_half,upper_half+1,maximum,0,maximum},
    {maximum-1,maximum,maximum,0,maximum},
    {half-1,half,maximum,0,maximum-3},
    {half-1,maximum-2,maximum,0,maximum},
    {half,half+1,maximum-1,0,maximum-1},
    {half,half+1,maximum-2,0,maximum-2}
  };
  capacities(extremes);
  CHECK(literal_calls == 72);
}

// This oracle enumerates a finite set of eligible capacities, independently of
// the producer's doubling/saturation decisions. Each input is <=24, so powers
// 1,2,4,8,16,32 suffice, and every product is <=768 in unsigned arithmetic.
unsigned reachable_minimum(unsigned current, unsigned required,
                           unsigned limit, unsigned initial) {
  const unsigned base = current ? current : initial < limit ? initial : limit;
  unsigned least = limit;
  for (unsigned exponent = 0; exponent <= 5; ++exponent) {
    const unsigned candidate = base * (1u << exponent);
    if (candidate >= required && candidate <= limit && candidate < least)
      least = candidate;
  }
  return least;
}

void finite_domain_and_properties() {
  stage = "bounded reachable-set oracle and monotonic requirement";
  for (unsigned current = 0; current <= 24; ++current)
    for (unsigned limit = 0; limit <= 24; ++limit)
      for (unsigned initial = 0; initial <= 24; ++initial) {
        bool rejected = false, have_capacity = false;
        size_type previous{};
        for (unsigned required = 0; required <= 24; ++required) {
          ++bounded_calls;
          const auto actual = invoke(current, required, limit, initial);
          if (required > current && required > limit) {
            CHECK(!actual && actual.error() == error::capacity_exhausted);
            rejected = true;
          } else if (required > current && current == 0 && initial == 0) {
            CHECK(!actual && actual.error() == error::policy_mismatch);
            rejected = true;
          } else {
            const size_type expected = required <= current ? current :
                reachable_minimum(current, required, limit, initial);
            CHECK(actual && *actual == expected && !rejected);
            CHECK(!have_capacity || *actual >= previous);
            if (required > current) CHECK(*actual >= required && *actual <= limit);
            previous = *actual; have_capacity = true;
            // A chosen capacity is a fixed point even after limit becomes zero.
            ++fixed_points;
            const auto again = invoke(*actual, required, 0, 0);
            CHECK(again && *again == *actual);
          }
        }
      }
  CHECK(bounded_calls == 390625);

  stage = "initial is irrelevant for every nonzero bounded current";
  for (unsigned current = 1; current <= 24; ++current)
    for (unsigned required = 0; required <= 24; ++required)
      for (unsigned limit = 0; limit <= 24; ++limit) {
        const auto zero = invoke(current, required, limit, 0);
        const auto huge = invoke(current, required, limit, maximum);
        ++initial_checks;
        CHECK(bool(zero) == bool(huge));
        if (zero) CHECK(*zero == *huge);
        else CHECK(zero.error() == huge.error());
      }
  CHECK(initial_checks == 15000);
}
}  // namespace

int main() {
  literal_boundaries();
  finite_domain_and_properties();
  CHECK(calls == literal_calls + bounded_calls + fixed_points + 2 * initial_checks);
  printf("capacity plan: %llu literals, %llu bounded tuples, %llu lowered-limit fixed points, %llu initial-independence pairs: PASS\n",
      (unsigned long long)literal_calls, (unsigned long long)bounded_calls,
      (unsigned long long)fixed_points, (unsigned long long)initial_checks);
}
