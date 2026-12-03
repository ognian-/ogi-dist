#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ogi/hash_map.hpp>
#include <ogi/memory.hpp>

namespace m = ogi;

struct decision_key {
  m::uint64_t value{};
  friend bool operator==(decision_key lhs, decision_key rhs) noexcept {
    return lhs.value == rhs.value;
  }
};

struct adversarial_key {
  m::uint64_t value{};
  friend bool operator==(adversarial_key lhs, adversarial_key rhs) noexcept {
    return lhs.value == rhs.value;
  }
};

namespace ogi {

template <>
struct hash<::decision_key> {
  uint64_t operator()(::decision_key key) const noexcept {
    return detail::splitmix64(key.value);
  }
};

template <>
struct hash_is_avalanching<::decision_key> {
  static constexpr bool value = true;
};

template <>
struct hash<::adversarial_key> {
  uint64_t operator()(::adversarial_key key) const noexcept {
    return key.value << 32;
  }
};

}  // namespace ogi

namespace {

using allocator_t = m::page_allocator<30, 12>;

template <class Allocator>
class aligned_metadata {
  char* pointer_{};

 public:
  aligned_metadata() noexcept {
    void* pointer = nullptr;
    auto alignment = Allocator::metadata_alignment;
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    if (::posix_memalign(&pointer, alignment, Allocator::metadata_size) != 0)
      ::abort();
    pointer_ = static_cast<char*>(pointer);
  }

  aligned_metadata(aligned_metadata const&) = delete;
  aligned_metadata& operator=(aligned_metadata const&) = delete;
  ~aligned_metadata() noexcept { ::free(pointer_); }
  char* data() const noexcept { return pointer_; }
};

struct environment {
  m::mapped_region<allocator_t::bits> region;
  aligned_metadata<allocator_t> metadata;
  allocator_t allocator;

  environment() noexcept
      : region{m::size_t{1} << allocator_t::bits},
        metadata{},
        allocator{metadata.data(), region.as_span().data} {}
};

struct measurement {
  char const* family{};
  m::size_t requested_capacity{};
  m::size_t live_entries{};
  m::size_t operations{};
  m::uint64_t elapsed_ns{};
  m::size_t final_size{};
  m::size_t actual_capacity{};
  m::size_t required_backing_bytes{};
  m::size_t map_object_bytes{};
  m::uint64_t checksum{};
};

m::uint64_t now_ns() noexcept {
  timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
  return static_cast<m::uint64_t>(value.tv_sec) * m::uint64_t{1'000'000'000} +
         static_cast<m::uint64_t>(value.tv_nsec);
}

bool equal(char const* lhs, char const* rhs) noexcept {
  while (*lhs != 0 && *lhs == *rhs) {
    ++lhs;
    ++rhs;
  }
  return *lhs == *rhs;
}

bool starts_with(char const* value, char const* prefix) noexcept {
  while (*prefix != 0) {
    if (*value != *prefix) return false;
    ++value;
    ++prefix;
  }
  return true;
}

m::size_t parse_size(char const* value) noexcept {
  if (!value || *value == 0) return 0;
  m::size_t result = 0;
  while (*value >= '0' && *value <= '9') {
    auto digit = static_cast<m::size_t>(*value - '0');
    if (result > (~m::size_t{0} - digit) / 10) return 0;
    result = result * 10 + digit;
    ++value;
  }
  return *value == 0 ? result : 0;
}

bool valid_capacity(m::size_t capacity) noexcept {
  return capacity >= 16 && (capacity & (capacity - 1)) == 0 &&
         capacity <= (m::size_t{1} << 24);
}

m::size_t live_for_capacity(m::size_t capacity) noexcept {
  return capacity / 4 * 3 - 1;
}

m::size_t default_operations(m::size_t live_entries) noexcept {
  return live_entries < 262144 ? 262144 : live_entries;
}

template <class Set>
void set_common_fields(measurement& result, Set const& values,
                       m::size_t requested_capacity,
                       m::size_t live_entries) noexcept {
  result.requested_capacity = requested_capacity;
  result.live_entries = live_entries;
  result.final_size = values.size();
  result.actual_capacity = values.capacity();
  auto required = Set::requirements_for_entries(live_entries);
  if (!required) ::abort();
  result.required_backing_bytes = required->backing_bytes;
  result.map_object_bytes = sizeof(Set);
}

void require_capacity(m::size_t actual, m::size_t requested) noexcept {
  if (actual != requested) ::abort();
}

measurement measure_lookup(m::size_t requested_capacity,
                           m::size_t operation_count, bool missing,
                           bool cold) noexcept {
  environment env;
  using set_t = m::hash_set<decision_key, allocator_t>;
  set_t values{env.allocator};
  auto live_entries = live_for_capacity(requested_capacity);
  values.reserve_or_trap(live_entries);
  require_capacity(values.capacity(), requested_capacity);
  for (m::size_t i = 0; i < live_entries; ++i)
    values.insert_or_trap(decision_key{static_cast<m::uint64_t>(i)});

  auto operations =
      operation_count == 0
          ? (cold ? live_entries : default_operations(live_entries))
          : operation_count;
  m::uint64_t checksum = 0;
  m::size_t index = 0;
  auto start = now_ns();
  for (m::size_t i = 0; i < operations; ++i) {
    auto key = missing ? m::uint64_t{0x8000000000000000ULL} + i
                       : static_cast<m::uint64_t>(index);
    checksum += values.contains(decision_key{key});
    if (!missing) {
      ++index;
      if (index == live_entries) index = 0;
    }
  }
  auto finish = now_ns();
  if ((!missing && checksum != operations) || (missing && checksum != 0))
    ::abort();

  measurement result{};
  result.family = cold ? "cold_lookup" : missing ? "lookup_miss" : "lookup_hit";
  result.operations = operations;
  result.elapsed_ns = finish - start;
  result.checksum = checksum ^ values.capacity();
  set_common_fields(result, values, requested_capacity, live_entries);
  return result;
}

template <class Key>
measurement measure_insert_impl(m::size_t requested_capacity,
                                m::size_t operation_count,
                                char const* family) noexcept {
  environment env;
  using set_t = m::hash_set<Key, allocator_t>;
  set_t values{env.allocator};
  auto live_entries = live_for_capacity(requested_capacity);
  values.reserve_or_trap(live_entries);
  require_capacity(values.capacity(), requested_capacity);
  auto target =
      operation_count == 0 ? default_operations(live_entries) : operation_count;
  auto rounds = (target + live_entries - 1) / live_entries;
  m::uint64_t elapsed = 0;
  m::uint64_t checksum = 0;
  for (m::size_t round = 0; round < rounds; ++round) {
    values.clear();
    auto base = static_cast<m::uint64_t>(round) * live_entries;
    auto start = now_ns();
    for (m::size_t i = 0; i < live_entries; ++i)
      values.insert_or_trap(Key{base + i});
    auto finish = now_ns();
    elapsed += finish - start;
    checksum ^= values.size() + base;
  }

  measurement result{};
  result.family = family;
  result.operations = rounds * live_entries;
  result.elapsed_ns = elapsed;
  result.checksum = checksum;
  set_common_fields(result, values, requested_capacity, live_entries);
  return result;
}

measurement measure_erase(m::size_t requested_capacity,
                          m::size_t operation_count) noexcept {
  environment env;
  using set_t = m::hash_set<decision_key, allocator_t>;
  set_t values{env.allocator};
  auto live_entries = live_for_capacity(requested_capacity);
  values.reserve_or_trap(live_entries);
  require_capacity(values.capacity(), requested_capacity);
  auto target =
      operation_count == 0 ? default_operations(live_entries) : operation_count;
  auto rounds = (target + live_entries - 1) / live_entries;
  m::uint64_t elapsed = 0;
  m::uint64_t checksum = 0;
  for (m::size_t round = 0; round < rounds; ++round) {
    values.clear();
    auto base = static_cast<m::uint64_t>(round) * live_entries;
    for (m::size_t i = 0; i < live_entries; ++i)
      values.insert_or_trap(decision_key{base + i});
    auto start = now_ns();
    for (m::size_t i = 0; i < live_entries; ++i)
      checksum += values.erase(decision_key{base + i});
    auto finish = now_ns();
    elapsed += finish - start;
    if (!values.empty()) ::abort();
  }

  measurement result{};
  result.family = "erase";
  result.operations = rounds * live_entries;
  result.elapsed_ns = elapsed;
  result.checksum = checksum;
  set_common_fields(result, values, requested_capacity, live_entries);
  return result;
}

measurement measure_churn(m::size_t requested_capacity,
                          m::size_t operation_count) noexcept {
  environment env;
  using set_t = m::hash_set<decision_key, allocator_t>;
  set_t values{env.allocator};
  auto live_entries = live_for_capacity(requested_capacity);
  values.reserve_or_trap(live_entries);
  require_capacity(values.capacity(), requested_capacity);
  for (m::size_t i = 0; i < live_entries; ++i)
    values.insert_or_trap(decision_key{static_cast<m::uint64_t>(i)});
  auto cycles =
      operation_count == 0 ? default_operations(live_entries) : operation_count;
  m::uint64_t first = 0;
  m::uint64_t next = live_entries;
  auto start = now_ns();
  for (m::size_t i = 0; i < cycles; ++i) {
    if (!values.erase(decision_key{first})) ::abort();
    auto inserted = values.try_insert_no_grow(decision_key{next});
    if (!inserted || !inserted->second) ::abort();
    ++first;
    ++next;
  }
  auto finish = now_ns();
  if (values.size() != live_entries || values.capacity() != requested_capacity)
    ::abort();

  measurement result{};
  result.family = "churn";
  result.operations = cycles * 2;
  result.elapsed_ns = finish - start;
  result.checksum = first ^ next;
  set_common_fields(result, values, requested_capacity, live_entries);
  return result;
}

int report(measurement const& value) noexcept {
  printf(
      "schema\tfamily\trequested_capacity\tlive_entries\toperations\t"
      "elapsed_ns\tns_per_operation\tfinal_size\tactual_capacity\t"
      "required_backing_bytes\tmap_object_bytes\tchecksum\n");
  auto ns_per_operation = value.operations == 0
                              ? 0.0
                              : static_cast<double>(value.elapsed_ns) /
                                    static_cast<double>(value.operations);
  printf("1\t%s\t%zu\t%zu\t%zu\t%llu\t%.3f\t%zu\t%zu\t%zu\t%zu\t%llu\n",
         value.family, value.requested_capacity, value.live_entries,
         value.operations, static_cast<unsigned long long>(value.elapsed_ns),
         ns_per_operation, value.final_size, value.actual_capacity,
         value.required_backing_bytes, value.map_object_bytes,
         static_cast<unsigned long long>(value.checksum));
  return 0;
}

void usage(char const* program) noexcept {
  fprintf(stderr,
          "usage: %s MODE [--capacity=N] [--operations=N]\n"
          "MODE: lookup-hit | lookup-miss | insert | erase | churn | "
          "adversarial | cold-lookup\n",
          program);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage(argv[0]);
    return 2;
  }
  m::size_t capacity = 0;
  m::size_t operations = 0;
  for (int i = 2; i < argc; ++i) {
    if (starts_with(argv[i], "--capacity="))
      capacity = parse_size(argv[i] + 11);
    else if (starts_with(argv[i], "--operations="))
      operations = parse_size(argv[i] + 13);
    else {
      usage(argv[0]);
      return 2;
    }
  }

  auto cold = equal(argv[1], "cold-lookup");
  if (capacity == 0) capacity = cold ? m::size_t{1} << 22 : m::size_t{1} << 16;
  if (!valid_capacity(capacity)) {
    fprintf(stderr, "capacity must be a power of two in [16, 16777216]\n");
    return 2;
  }

  if (equal(argv[1], "lookup-hit"))
    return report(measure_lookup(capacity, operations, false, false));
  if (equal(argv[1], "lookup-miss"))
    return report(measure_lookup(capacity, operations, true, false));
  if (equal(argv[1], "insert"))
    return report(
        measure_insert_impl<decision_key>(capacity, operations, "insert"));
  if (equal(argv[1], "erase"))
    return report(measure_erase(capacity, operations));
  if (equal(argv[1], "churn"))
    return report(measure_churn(capacity, operations));
  if (equal(argv[1], "adversarial"))
    return report(measure_insert_impl<adversarial_key>(capacity, operations,
                                                       "adversarial_insert"));
  if (cold) return report(measure_lookup(capacity, operations, false, true));

  usage(argv[0]);
  return 2;
}
