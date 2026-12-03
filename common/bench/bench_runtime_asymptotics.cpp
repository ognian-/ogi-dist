#include <new>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ogi/atomic.hpp>
#include <ogi/chain.hpp>
#include <ogi/hash_map.hpp>
#include <ogi/memory.hpp>

namespace m = ogi;

struct counted_key {
  m::uint64_t value{};
  friend bool operator==(counted_key lhs, counted_key rhs) noexcept {
    return lhs.value == rhs.value;
  }
};

struct low_bit_key {
  m::uint64_t value{};
  friend bool operator==(low_bit_key lhs, low_bit_key rhs) noexcept {
    return lhs.value == rhs.value;
  }
};

static m::size_t counted_key_hash_calls = 0;
static m::size_t low_bit_key_hash_calls = 0;

namespace ogi {

template <>
struct hash<::counted_key> {
  uint64_t operator()(::counted_key key) const noexcept {
    ++::counted_key_hash_calls;
    return hash<uint64_t>{}(key.value);
  }
};

template <>
struct hash_is_avalanching<::counted_key> {
  static constexpr bool value = true;
};

template <>
struct hash<::low_bit_key> {
  uint64_t operator()(::low_bit_key key) const noexcept {
    ++::low_bit_key_hash_calls;
    return key.value << 32;
  }
};

}  // namespace ogi

namespace {

using page_alloc_t = m::page_allocator<26, 12>;
using base_chain_alloc_t = m::chain_allocator<page_alloc_t>;

template <class Inner>
struct counting_chain_allocator {
  using size_type = typename Inner::size_type;
  using segment = typename Inner::segment;

  static constexpr m::size_t min_hole_size = Inner::min_hole_size;
  static constexpr m::size_t allocation_granularity =
      Inner::allocation_granularity;
  static constexpr m::size_t max_allocation_request_bytes =
      Inner::max_allocation_request_bytes;
  static constexpr m::size_t metadata_alignment = Inner::metadata_alignment;
  static constexpr m::size_t metadata_size = Inner::metadata_size;

  Inner inner;
  m::size_t allocate_calls{};
  m::size_t deallocate_calls{};
  m::size_t deallocated_bytes{};

  template <class PageAlloc>
  counting_chain_allocator(PageAlloc& alloc, char* metadata) noexcept
      : inner{alloc, metadata} {}

  segment allocate(size_type bytes) noexcept {
    ++allocate_calls;
    return inner.allocate(bytes);
  }

  void deallocate(m::byte* pointer, size_type bytes) noexcept {
    ++deallocate_calls;
    deallocated_bytes += static_cast<m::size_t>(bytes);
    inner.deallocate(pointer, bytes);
  }

  bool backing_may_overlap(const void* pointer,
                           m::size_t bytes) const noexcept {
    return inner.backing_may_overlap(pointer, bytes);
  }

  void reset_counts() noexcept {
    allocate_calls = 0;
    deallocate_calls = 0;
    deallocated_bytes = 0;
  }
};

using chain_alloc_t = counting_chain_allocator<base_chain_alloc_t>;
static_assert(m::ChainAllocator<chain_alloc_t>);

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

struct chain_env {
  m::mapped_region<page_alloc_t::bits> region;
  aligned_metadata<page_alloc_t> page_metadata;
  page_alloc_t page_allocator;
  aligned_metadata<chain_alloc_t> chain_metadata;
  chain_alloc_t chain_allocator;

  chain_env() noexcept
      : region{m::size_t{1} << page_alloc_t::bits},
        page_metadata{},
        page_allocator{page_metadata.data(), region.as_span().data},
        chain_metadata{},
        chain_allocator{page_allocator, chain_metadata.data()} {}
};

struct large_value {
  m::uint64_t words[24]{};
  static inline m::size_t destructions = 0;

  large_value() noexcept = default;
  explicit large_value(m::uint64_t value) noexcept { words[0] = value; }
  large_value(large_value const&) noexcept = default;
  large_value(large_value&&) noexcept = default;
  ~large_value() noexcept { ++destructions; }
};

struct measurement {
  char const* family{};
  m::size_t input_count{};
  m::size_t operations{};
  m::uint64_t elapsed_ns{};
  m::size_t final_size{};
  m::size_t pieces{};
  m::size_t blocks{};
  m::size_t allocations{};
  m::size_t deallocations{};
  m::size_t deallocated_bytes{};
  m::size_t tail_walk_steps{};
  m::size_t alias_piece_scans{};
  m::size_t destructions{};
  m::size_t page_start_zones{};
  m::size_t page_words_scanned{};
  m::size_t hash_calls{};
  m::size_t probe_steps{};
  m::size_t capacity_before{};
  m::size_t capacity_after{};
  m::size_t checksum{};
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

int report(measurement const& value) noexcept {
  printf(
      "schema\tfamily\tinput_count\toperations\telapsed_ns\t"
      "ns_per_operation\tfinal_size\tpieces\tblocks\tallocations\t"
      "deallocations\tdeallocated_bytes\ttail_walk_steps\t"
      "alias_piece_scans\tdestructions\tpage_start_zones\t"
      "page_words_scanned\thash_calls\tprobe_steps\tcapacity_before\t"
      "capacity_after\tchecksum\n");
  auto ns_per_operation = value.operations == 0
                              ? 0.0
                              : static_cast<double>(value.elapsed_ns) /
                                    static_cast<double>(value.operations);
  printf(
      "1\t%s\t%zu\t%zu\t%llu\t%.3f\t%zu\t%zu\t%zu\t%zu\t%zu\t"
      "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\n",
      value.family, value.input_count, value.operations,
      static_cast<unsigned long long>(value.elapsed_ns), ns_per_operation,
      value.final_size, value.pieces, value.blocks, value.allocations,
      value.deallocations, value.deallocated_bytes, value.tail_walk_steps,
      value.alias_piece_scans, value.destructions, value.page_start_zones,
      value.page_words_scanned, value.hash_calls, value.probe_steps,
      value.capacity_before, value.capacity_after, value.checksum);
  return 0;
}

measurement measure_chain_append(m::size_t count) noexcept {
  chain_env env;
  m::chain<large_value, chain_alloc_t> values{env.chain_allocator};
  values.debug_reset_block_tail_walk_steps();
  env.chain_allocator.reset_counts();
  auto start = now_ns();
  for (m::size_t i = 0; i < count; ++i) values.emplace_back(i + 1);
  auto finish = now_ns();

  measurement result{};
  result.family = "chain_append";
  result.input_count = count;
  result.operations = count;
  result.elapsed_ns = finish - start;
  result.final_size = values.size();
  result.pieces = values.debug_count_pieces();
  result.blocks = values.debug_block_count();
  result.allocations = env.chain_allocator.allocate_calls;
  result.deallocations = env.chain_allocator.deallocate_calls;
  result.tail_walk_steps = values.debug_block_tail_walk_steps();
  result.checksum = values.front().words[0] ^ values.back().words[0];
  return result;
}

enum class alias_path { checked, noalias, external };

measurement measure_chain_alias(m::size_t count, m::size_t operations,
                                alias_path path) noexcept {
  chain_env env;
  m::chain<large_value, chain_alloc_t> values{env.chain_allocator};
  for (m::size_t i = 0; i < count; ++i) values.emplace_back(i + 1);

  large_value* source = nullptr;
  typename chain_alloc_t::segment source_segment{};
  if (path == alias_path::external) {
    source = static_cast<large_value*>(::malloc(sizeof(large_value)));
    if (!source) ::abort();
  } else {
    source_segment = env.chain_allocator.allocate(sizeof(large_value));
    if (!source_segment.data) ::abort();
    source = reinterpret_cast<large_value*>(source_segment.data);
  }
  ::new (static_cast<void*>(source)) large_value{0x5a5a};

  values.debug_reset_alias_piece_scan_count();
  env.chain_allocator.reset_counts();
  auto start = now_ns();
  for (m::size_t i = 0; i < operations; ++i) {
    if (path == alias_path::noalias)
      values.append_range_noalias(source, 1);
    else
      values.append_range(source, 1);
    values.pop_back();
  }
  auto finish = now_ns();

  measurement result{};
  result.family = path == alias_path::checked   ? "chain_alias_checked"
                  : path == alias_path::noalias ? "chain_alias_noalias"
                                                : "chain_alias_external";
  result.input_count = count;
  result.operations = operations;
  result.elapsed_ns = finish - start;
  result.final_size = values.size();
  result.pieces = values.debug_count_pieces();
  result.blocks = values.debug_block_count();
  result.allocations = env.chain_allocator.allocate_calls;
  result.deallocations = env.chain_allocator.deallocate_calls;
  result.alias_piece_scans = values.debug_alias_piece_scan_count();
  result.checksum = values.front().words[0] ^ values.back().words[0];

  source->~large_value();
  if (path == alias_path::external)
    ::free(source);
  else
    env.chain_allocator.deallocate(source_segment.data, source_segment.count);
  return result;
}

measurement measure_chain_erase(m::size_t count) noexcept {
  chain_env env;
  m::chain<large_value, chain_alloc_t> values{env.chain_allocator};
  for (m::size_t i = 0; i < count + 2; ++i) values.emplace_back(i + 1);
  auto first = values.begin();
  ++first;
  auto last = first;
  for (m::size_t i = 0; i < count; ++i) ++last;

  env.chain_allocator.reset_counts();
  large_value::destructions = 0;
  auto start = now_ns();
  auto next = values.erase_range(
      m::range<typename decltype(values)::const_iterator>{first, last});
  auto finish = now_ns();

  measurement result{};
  result.family = "chain_erase_range";
  result.input_count = count;
  result.operations = count;
  result.elapsed_ns = finish - start;
  result.final_size = values.size();
  result.pieces = values.debug_count_pieces();
  result.blocks = values.debug_block_count();
  result.allocations = env.chain_allocator.allocate_calls;
  result.deallocations = env.chain_allocator.deallocate_calls;
  result.deallocated_bytes = env.chain_allocator.deallocated_bytes;
  result.destructions = large_value::destructions;
  result.checksum = next->words[0] ^ values.front().words[0];
  return result;
}

struct page_measure_state {
  m::uint64_t zones[4]{};
  m::size_t search_count{};
  m::size_t words_scanned{};
};

void note_page_search(void* pointer, m::size_t start_word, m::size_t) noexcept {
  auto* state = static_cast<page_measure_state*>(pointer);
  auto zone_index = (start_word / 64) & 3;
  auto zone_bit = m::uint64_t{1} << (start_word % 64);
  m::atomic_fetch_or(&state->zones[zone_index], zone_bit,
                     m::memory_order::relaxed);
  m::atomic_fetch_add(&state->search_count, m::size_t{1},
                      m::memory_order::relaxed);
}

void note_page_word(void* pointer, m::size_t) noexcept {
  auto* state = static_cast<page_measure_state*>(pointer);
  m::atomic_fetch_add(&state->words_scanned, m::size_t{1},
                      m::memory_order::relaxed);
}

m::size_t popcount64(m::uint64_t value) noexcept {
  m::size_t count = 0;
  while (value != 0) {
    value &= value - 1;
    ++count;
  }
  return count;
}

struct page_thread_args {
  page_alloc_t* allocator{};
  pthread_barrier_t* begin_barrier{};
  pthread_barrier_t* allocated_barrier{};
  page_alloc_t::page_t request{};
  page_alloc_t::page_t result{page_alloc_t::nil_page};
};

void* page_worker(void* pointer) noexcept {
  auto* args = static_cast<page_thread_args*>(pointer);
  (void)::pthread_barrier_wait(args->begin_barrier);
  args->result = args->allocator->allocate(args->request);
  (void)::pthread_barrier_wait(args->allocated_barrier);
  if (args->result != page_alloc_t::nil_page)
    args->allocator->deallocate(args->result, args->request);
  return nullptr;
}

measurement measure_page_distribution(m::size_t thread_count) noexcept {
  constexpr m::size_t maximum_threads = 64;
  constexpr m::size_t page_count =
      m::size_t{1} << (page_alloc_t::bits - page_alloc_t::page_shift);
  if (thread_count == 0 || thread_count > maximum_threads) ::abort();
  aligned_metadata<page_alloc_t> metadata;
  page_alloc_t allocator{metadata.data()};
  pthread_t threads[maximum_threads]{};
  page_thread_args args[maximum_threads]{};
  pthread_barrier_t begin_barrier{};
  pthread_barrier_t allocated_barrier{};
  if (::pthread_barrier_init(&begin_barrier, nullptr, thread_count + 1) != 0 ||
      ::pthread_barrier_init(&allocated_barrier, nullptr, thread_count + 1) !=
          0)
    ::abort();

  page_measure_state state{};
  m::detail::page_allocator_test_hooks hooks{};
  hooks.context = &state;
  hooks.before_multi_search = note_page_search;
  hooks.before_multi_word_scan = note_page_word;
  m::atomic_store(&m::detail::page_allocator_active_test_hooks, &hooks,
                  m::memory_order::release);

  for (m::size_t i = 0; i < thread_count; ++i) {
    args[i] = {&allocator, &begin_barrier, &allocated_barrier,
               page_alloc_t::page_t{129}, page_alloc_t::nil_page};
    if (::pthread_create(&threads[i], nullptr, page_worker, &args[i]) != 0)
      ::abort();
  }
  auto start = now_ns();
  (void)::pthread_barrier_wait(&begin_barrier);
  (void)::pthread_barrier_wait(&allocated_barrier);
  auto finish = now_ns();
  for (m::size_t i = 0; i < thread_count; ++i)
    if (::pthread_join(threads[i], nullptr) != 0) ::abort();
  m::atomic_store(&m::detail::page_allocator_active_test_hooks,
                  static_cast<m::detail::page_allocator_test_hooks*>(nullptr),
                  m::memory_order::release);

  m::size_t checksum = 0;
  for (m::size_t i = 0; i < thread_count; ++i) {
    if (args[i].result == page_alloc_t::nil_page) ::abort();
    checksum ^= static_cast<m::size_t>(args[i].result) * (i + 1);
  }
  auto whole =
      allocator.allocate(static_cast<page_alloc_t::page_t>(page_count));
  if (whole != 0) ::abort();
  allocator.deallocate(whole, static_cast<page_alloc_t::page_t>(page_count));
  if (::pthread_barrier_destroy(&allocated_barrier) != 0 ||
      ::pthread_barrier_destroy(&begin_barrier) != 0)
    ::abort();

  m::size_t unique_zones = 0;
  for (auto word : state.zones) unique_zones += popcount64(word);
  measurement result{};
  result.family = "page_multi_distribution";
  result.input_count = thread_count;
  result.operations = thread_count;
  result.elapsed_ns = finish - start;
  result.final_size = state.search_count;
  result.page_start_zones = unique_zones;
  result.page_words_scanned = state.words_scanned;
  result.checksum = checksum;
  return result;
}

measurement measure_hash_lookup(m::size_t count) noexcept {
  chain_env env;
  m::hash_set<counted_key, page_alloc_t> values{env.page_allocator};
  values.reserve_or_trap(count);
  for (m::size_t i = 0; i < count; ++i)
    values.insert_or_trap(counted_key{static_cast<m::uint64_t>(i)});
  counted_key_hash_calls = 0;
  values.debug_reset_probe_step_count();
  m::size_t checksum = 0;
  auto start = now_ns();
  for (m::size_t i = 0; i < count; ++i)
    checksum += values.contains(counted_key{static_cast<m::uint64_t>(i)});
  auto finish = now_ns();

  measurement result{};
  result.family = "hash_lookup";
  result.input_count = count;
  result.operations = count;
  result.elapsed_ns = finish - start;
  result.final_size = values.size();
  result.hash_calls = counted_key_hash_calls;
  result.probe_steps = values.debug_probe_step_count();
  result.capacity_before = values.capacity();
  result.capacity_after = values.capacity();
  result.checksum = checksum;
  return result;
}

measurement measure_hash_churn(m::size_t count, bool fixed) noexcept {
  chain_env env;
  auto operations = count * 4;
  auto start_key = m::uint64_t{0};
  auto next_key = static_cast<m::uint64_t>(count);
  m::hash_set<counted_key, page_alloc_t> values{env.page_allocator};
  if (fixed) {
    values.reserve_or_trap(count);
    values.seal_capacity();
  } else {
    values.reserve_or_trap(count);
  }
  for (m::size_t i = 0; i < count; ++i)
    values.insert_or_trap(counted_key{static_cast<m::uint64_t>(i)});
  auto capacity_before = values.capacity();
  counted_key_hash_calls = 0;
  values.debug_reset_probe_step_count();
  auto start = now_ns();
  for (m::size_t i = 0; i < operations; ++i) {
    auto erased = values.erase(counted_key{start_key});
    if (!erased) ::abort();
    auto inserted = values.try_insert_no_grow(counted_key{next_key});
    if (!inserted || !inserted->second) ::abort();
    ++start_key;
    ++next_key;
  }
  auto finish = now_ns();

  measurement result{};
  result.family = fixed ? "hash_fixed_churn" : "hash_churn";
  result.input_count = count;
  result.operations = operations * 2;
  result.elapsed_ns = finish - start;
  result.final_size = values.size();
  result.hash_calls = counted_key_hash_calls;
  result.probe_steps = values.debug_probe_step_count();
  result.capacity_before = capacity_before;
  result.capacity_after = values.capacity();
  result.checksum = static_cast<m::size_t>(start_key ^ next_key);
  return result;
}

measurement measure_hash_adversarial(m::size_t count) noexcept {
  chain_env env;
  m::hash_set<low_bit_key, page_alloc_t> values{env.page_allocator};
  values.reserve_or_trap(count);
  auto capacity_before = values.capacity();
  low_bit_key_hash_calls = 0;
  values.debug_reset_probe_step_count();
  auto start = now_ns();
  for (m::size_t i = 0; i < count; ++i)
    values.insert_or_trap(low_bit_key{static_cast<m::uint64_t>(i)});
  auto finish = now_ns();

  measurement result{};
  result.family = "hash_adversarial_low_bits";
  result.input_count = count;
  result.operations = count;
  result.elapsed_ns = finish - start;
  result.final_size = values.size();
  result.hash_calls = low_bit_key_hash_calls;
  result.probe_steps = values.debug_probe_step_count();
  result.capacity_before = capacity_before;
  result.capacity_after = values.capacity();
  result.checksum =
      values.contains(low_bit_key{static_cast<m::uint64_t>(count - 1)});
  return result;
}

void usage(char const* program) noexcept {
  fprintf(stderr,
          "usage: %s MODE [--count=N] [--iterations=N]\n"
          "MODE: chain-append | chain-alias-checked | chain-alias-noalias | "
          "chain-alias-external | chain-erase | page-distribution | "
          "hash-lookup | hash-churn | hash-fixed-churn | hash-adversarial\n",
          program);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage(argv[0]);
    return 2;
  }
  m::size_t count = 0;
  m::size_t iterations = 0;
  for (int i = 2; i < argc; ++i) {
    if (starts_with(argv[i], "--count="))
      count = parse_size(argv[i] + 8);
    else if (starts_with(argv[i], "--iterations="))
      iterations = parse_size(argv[i] + 13);
    else {
      usage(argv[0]);
      return 2;
    }
  }

  if (equal(argv[1], "chain-append"))
    return report(measure_chain_append(count == 0 ? 32768 : count));
  if (equal(argv[1], "chain-alias-checked"))
    return report(measure_chain_alias(count == 0 ? 4096 : count,
                                      iterations == 0 ? 256 : iterations,
                                      alias_path::checked));
  if (equal(argv[1], "chain-alias-noalias"))
    return report(measure_chain_alias(count == 0 ? 4096 : count,
                                      iterations == 0 ? 256 : iterations,
                                      alias_path::noalias));
  if (equal(argv[1], "chain-alias-external"))
    return report(measure_chain_alias(count == 0 ? 4096 : count,
                                      iterations == 0 ? 256 : iterations,
                                      alias_path::external));
  if (equal(argv[1], "chain-erase"))
    return report(measure_chain_erase(count == 0 ? 16384 : count));
  if (equal(argv[1], "page-distribution"))
    return report(measure_page_distribution(count == 0 ? 8 : count));
  if (equal(argv[1], "hash-lookup"))
    return report(measure_hash_lookup(count == 0 ? 32768 : count));
  if (equal(argv[1], "hash-churn"))
    return report(measure_hash_churn(count == 0 ? 4096 : count, false));
  if (equal(argv[1], "hash-fixed-churn"))
    return report(measure_hash_churn(count == 0 ? 4096 : count, true));
  if (equal(argv[1], "hash-adversarial"))
    return report(measure_hash_adversarial(count == 0 ? 2048 : count));

  usage(argv[0]);
  return 2;
}
