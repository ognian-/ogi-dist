#include <ogi/byte_callback_allocator.hpp>
#include <ogi/byte_callback_allocator.hpp>
#include <ogi/memory.hpp>
#include <ogi/small_vector.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool byte_callback_allocator_reverse_headers() noexcept;

namespace {
using allocator = ogi::byte_callback_allocator;
using vector = ogi::small_vector<ogi::uint32_t, 0, allocator>;
const char* stage = "setup";
[[noreturn]] void check_failure(const char* expression, int line) {
  fprintf(stderr, "byte callback allocator:%d %s stage=%s\n", line, expression, stage);
  abort();
}
#define CHECK(x) do { if (!(x)) check_failure(#x, __LINE__); } while (false)

struct callback_layout {
  void* context;
  allocator::allocate_callback allocate;
  allocator::release_callback release;
};
static_assert(sizeof(allocator) == sizeof(callback_layout));
static_assert(alignof(allocator) == alignof(callback_layout));
static_assert(ogi::is_trivially_copyable_v<allocator>);
static_assert(ogi::is_trivially_destructible_v<allocator>);
static_assert(ogi::ChainAllocator<allocator> && !ogi::PageAllocator<allocator>);
static_assert(ogi::is_same_v<allocator::size_type, ogi::size_t>);
static_assert(ogi::is_same_v<allocator::allocate_callback,
                           void* (*)(void*, ogi::size_t) noexcept>);
static_assert(ogi::is_same_v<allocator::release_callback,
                           void (*)(void*, void*) noexcept>);
static_assert(ogi::is_same_v<decltype(&allocator::allocate),
                           allocator::segment (allocator::*)(ogi::size_t) noexcept>);
static_assert(ogi::is_same_v<decltype(&allocator::deallocate),
                           void (allocator::*)(ogi::byte*, ogi::size_t) noexcept>);
static_assert(!allocator{}.bound());
static_assert(sizeof(ogi::uint32_t) == 4);

struct provider {
  struct allocation { void* pointer{}; ogi::size_t bytes{}; bool live{}; } blocks[32]{};
  ogi::size_t requests[32]{};
  void* released[32]{};
  ogi::size_t attempts{}, successes{}, releases{}, live{};
  void* allocate_context{};
  void* release_context{};
  bool fail_next{};
};

void* allocate_bytes(void* context, ogi::size_t bytes) noexcept {
  auto& p = *static_cast<provider*>(context);
  CHECK(p.attempts < 32 && bytes != 0);
  p.allocate_context = context;
  p.requests[p.attempts++] = bytes;
  if (p.fail_next) { p.fail_next = false; return nullptr; }
  void* result = malloc(bytes);
  CHECK(result && p.successes < 32);
  for (ogi::size_t i = 0; i < p.successes; ++i)
    CHECK(!p.blocks[i].live || p.blocks[i].pointer != result);
  p.blocks[p.successes++] = {result, bytes, true};
  ++p.live;
  return result;
}

void release_bytes(void* context, void* pointer) noexcept {
  auto& p = *static_cast<provider*>(context);
  CHECK(pointer && p.releases < 32);
  ogi::size_t found = p.successes;
  for (ogi::size_t i = 0; i < p.successes; ++i)
    if (p.blocks[i].live && p.blocks[i].pointer == pointer) { found = i; break; }
  CHECK(found < p.successes && p.live != 0);
  p.blocks[found].live = false;
  --p.live;
  p.release_context = context;
  p.released[p.releases++] = pointer;
  free(pointer);
}

allocator bind(provider& p) { return {&p, allocate_bytes, release_bytes}; }
void empty_segment(allocator::segment s) { CHECK(!s.data && s.count == 0); }
void balanced(const provider& p) { CHECK(!p.live && p.successes == p.releases); }

void unbound_and_noops() {
  stage = "unbound and incomplete pairs never call either callback";
  provider p{};
  allocator invalid[]{allocator{}, {&p, allocate_bytes, nullptr}, {&p, nullptr, release_bytes}};
  for (auto& a : invalid) {
    CHECK(!a.bound());
    empty_segment(a.allocate(0));
    empty_segment(a.allocate(17));
    a.deallocate(nullptr, 0);
  }
  auto a = bind(p);
  CHECK(a.bound());
  empty_segment(a.allocate(0));
  a.deallocate(nullptr, 17);
  CHECK(!p.attempts && !p.successes && !p.releases && !p.live);
  const auto owned = a.allocate(1);
  CHECK(owned.data && owned.count == 1 && p.attempts == 1);
  for (auto& broken : invalid) broken.deallocate(owned.data, owned.count);
  CHECK(p.live == 1 && !p.releases);
  a.deallocate(owned.data, owned.count); // The matching provider still owns retirement.
  balanced(p);
  stage = "a null facade and invalid provider fail vector growth as values";
  vector unbound;
  const auto missing = unbound.try_reserve(1);
  CHECK(!missing && missing.error() == ogi::resource_errc::invalid_region);
  for (auto& broken : invalid) {
    vector values{broken};
    const auto denied = values.try_reserve(1);
    CHECK(!denied && denied.error() == ogi::resource_errc::capacity_exhausted);
    CHECK(!values.data() && !values.size() && !values.capacity());
  }
  CHECK(p.attempts == 1 && p.releases == 1);
}

void exact_requests_failure_and_copy() {
  stage = "exact pointer/count/context, injected failure and recovery";
  provider p{};
  auto a = bind(p);
  const ogi::size_t sizes[]{1, 17, 4097};
  for (const auto bytes : sizes) {
    const auto s = a.allocate(bytes);
    CHECK(s.data == p.blocks[p.successes - 1].pointer && s.count == bytes);
    CHECK(p.allocate_context == &p && p.live == 1);
    ::memset(s.data, 0x5a, bytes);
    CHECK(s.data[0] == ogi::byte{0x5a} && s.data[bytes - 1] == ogi::byte{0x5a});
    a.deallocate(s.data, s.count);
    CHECK(p.release_context == &p && p.released[p.releases - 1] == s.data);
    balanced(p);
  }
  p.fail_next = true;
  empty_segment(a.allocate(~ogi::size_t{0}));
  CHECK(p.attempts == 4 && p.requests[3] == ~ogi::size_t{0});
  CHECK(p.successes == 3 && p.releases == 3 && !p.live);
  const auto recovered = a.allocate(31);
  CHECK(recovered.data && recovered.count == 31 && p.attempts == 5 && p.requests[4] == 31);
  a.deallocate(recovered.data, recovered.count);
  balanced(p);

  stage = "facade destruction owns nothing; value copy retains the borrowed provider";
  allocator copied;
  allocator::segment live{};
  const auto releases = p.releases;
  {
    auto original = bind(p);
    copied = original;
    live = original.allocate(23);
    CHECK(live.data && live.count == 23);
  }
  CHECK(p.live == 1 && p.releases == releases && copied.bound());
  { auto another = copied; CHECK(another.bound()); }
  CHECK(p.live == 1 && p.releases == releases);
  copied.deallocate(live.data, live.count);
  balanced(p);
}

unsigned null_allocations{}, null_releases{};
void* null_pointer{};
void* allocate_null_context(void* context, ogi::size_t bytes) noexcept {
  CHECK(!context && bytes == 7 && null_allocations == 0);
  ++null_allocations;
  null_pointer = malloc(bytes);
  CHECK(null_pointer);
  return null_pointer;
}
void release_null_context(void* context, void* pointer) noexcept {
  CHECK(!context && pointer == null_pointer && null_releases == 0);
  ++null_releases;
  free(pointer);
}
void nullable_context() {
  stage = "binding depends on both callbacks, not a nonnull context";
  constexpr allocator a{nullptr, allocate_null_context, release_null_context};
  static_assert(a.bound());
  auto mutable_copy = a;
  const auto s = mutable_copy.allocate(7);
  CHECK(s.data == null_pointer && s.count == 7 && null_allocations == 1 && !null_releases);
  mutable_copy.deallocate(s.data, s.count);
  CHECK(null_releases == 1);
}

void vector_failure_growth_and_no_grow() {
  stage = "real vector exact reserves, stable failed view and no-grow admission";
  provider p{};
  auto a = bind(p); // Stable lvalue outlives every vector borrowing its address.
  {
    vector values{a};
    CHECK(values.try_reserve(0) && !p.attempts);
    CHECK(values.try_reserve(2) && values.capacity() == 2 && p.requests[0] == 8);
    CHECK(values.try_resize_no_grow(2));
    values[0] = 11; values[1] = 42;
    auto* first = values.data();
    p.fail_next = true;
    const auto denied = values.try_reserve(5);
    CHECK(!denied && denied.error() == ogi::resource_errc::capacity_exhausted);
    CHECK(values.data() == first && values.capacity() == 2 && values.size() == 2);
    CHECK(values[0] == 11 && values[1] == 42 && p.requests[1] == 20 && !p.releases);
    CHECK(values.try_reserve(5));
    CHECK(values.data() != first && values.capacity() == 5 && values.size() == 2);
    CHECK(values[0] == 11 && values[1] == 42 && p.requests[2] == 20);
    CHECK(p.releases == 1 && p.released[0] == first);
    auto* second = values.data();
    values.clear();
    CHECK(values.capacity() == 5 && values.data() == second && p.releases == 1);
    CHECK(values.try_resize_no_grow(5));
    for (ogi::size_t i = 0; i < 5; ++i) CHECK(values[i] == 0);
    const auto no_room = values.try_push_back_no_grow(ogi::uint32_t{73});
    CHECK(!no_room && no_room.error() == ogi::resource_errc::capacity_exhausted);
    CHECK(values.data() == second && values.size() == 5 && p.attempts == 3);
    values.push_back(ogi::uint32_t{73});
    CHECK(values.capacity() == 10 && values.size() == 6 && values[5] == 73);
    for (ogi::size_t i = 0; i < 5; ++i) CHECK(values[i] == 0);
    CHECK(p.attempts == 4 && p.requests[3] == 40 && p.releases == 2 && p.released[1] == second);
  }
  CHECK(p.attempts == 4 && p.successes == 3 && p.releases == 3);
  balanced(p);
}

void transfer_between_providers() {
  stage = "transferred vector retires and grows through its original provider";
  provider first{}, second{};
  auto a = bind(first), b = bind(second);
  {
    vector donor{a}, recipient{b};
    CHECK(donor.try_reserve(3) && donor.try_resize_no_grow(2));
    donor[0] = 13; donor[1] = 42;
    CHECK(recipient.try_reserve(1) && recipient.try_resize_no_grow(1));
    recipient[0] = 99;
    auto* adopted = donor.data();
    auto* retired = recipient.data();
    recipient = static_cast<vector&&>(donor);
    CHECK(!donor.data() && !donor.size() && !donor.capacity());
    CHECK(recipient.data() == adopted && recipient.size() == 2 && recipient.capacity() == 3);
    CHECK(recipient[0] == 13 && recipient[1] == 42);
    CHECK(second.releases == 1 && second.released[0] == retired && !second.live);
    CHECK(first.attempts == 1 && !first.releases && first.requests[0] == 12);
    CHECK(recipient.try_reserve(4));
    CHECK(first.attempts == 2 && first.requests[1] == 16 && first.released[0] == adopted);
    CHECK(recipient[0] == 13 && recipient[1] == 42 && second.attempts == 1);
  }
  CHECK(first.releases == 2 && second.releases == 1);
  CHECK(first.release_context == &first && second.release_context == &second);
  balanced(first); balanced(second);
}
} // namespace

int main() {
  unbound_and_noops(); exact_requests_failure_and_copy(); nullable_context();
  vector_failure_growth_and_no_grow(); transfer_between_providers();
  stage = "strict composition in both header orders";
  CHECK(byte_callback_allocator_reverse_headers());
  puts("PASS: borrowed callback bytes, failure preservation, stable vector providers and strict headers");
}
