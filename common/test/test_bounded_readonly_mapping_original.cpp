#include <ogi/io/bounded_readonly_mapping.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using mapping = ogi::io::bounded_readonly_mapping;
using error = ogi::io::readonly_mapping_error;
using step = ogi::io::readonly_mapping_step;
using observation = ogi::io::readonly_mapping_observation;
using limits = ogi::io::readonly_mapping_limits;
using request = ogi::io::readonly_mapping_request;
using release_binding = ogi::io::readonly_mapping_release;
using operation = ogi::io::owned_readonly_file_operation;
using file_status = ogi::io::readonly_file_status;

template<class T> concept assignable_move = requires(T& a, T&& b) { a = static_cast<T&&>(b); };
template<class T> concept assignable_copy = requires(T& a, const T& b) { a = b; };
static_assert(!__is_constructible(mapping, const mapping&));
static_assert(__is_constructible(mapping, mapping&&));
static_assert(!assignable_copy<mapping> && !assignable_move<mapping>);
static_assert(noexcept(mapping{}) && noexcept(mapping(static_cast<mapping&&>(*static_cast<mapping*>(nullptr)))));
static_assert(noexcept(((mapping*)nullptr)->open(nullptr, limits{}, request{}, release_binding{})));
static_assert(noexcept(((mapping*)nullptr)->finish()) && noexcept(((mapping*)nullptr)->reset()));
static_assert(noexcept(((mapping*)nullptr)->swap(*((mapping*)nullptr))));
static_assert(noexcept(((mapping*)nullptr)->view()) && noexcept(((mapping*)nullptr)->status()));
static_assert(noexcept(((mapping*)nullptr)->failure()) && noexcept(((mapping*)nullptr)->has_status()));
static_assert(noexcept(((mapping*)nullptr)->is_mapped()) && noexcept(((mapping*)nullptr)->owns_descriptor()));
static_assert(noexcept(((mapping*)nullptr)->has_charge()) && noexcept(((mapping*)nullptr)->charged_bytes()));

namespace {
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "bounded mapping original:%d %s\n", __LINE__, #x); abort(); } } while (false)

constexpr uint8_t payload[]{0x13, 0, 0xff, 'q', 0x80, 2, '\n'};
constexpr observation observation_choices[]{observation::inspected, observation::regular};
constexpr bool boolean_choices[]{false, true};
constexpr int raw_error_choices[]{EINTR, 0};

struct fixture_file {
  char path[96]{"/tmp/ogi-bounded-mapping-original-XXXXXX"};
  int fd{mkstemp(path)};
  explicit fixture_file(size_t n = sizeof payload) {
    CHECK(fd >= 0 && n <= sizeof payload);
    if (n) CHECK(write(fd, payload, n) == static_cast<ssize_t>(n));
  }
  ~fixture_file() { CHECK(!close(fd)); CHECK(!unlink(path)); }
};

struct fd_record { int fd{-1}; bool live{}; };
struct map_record { void* data{}; size_t bytes{}; bool live{}, fake_zero{}; };
struct trace {
  bool active{}, fail_open{}, fail_stat{}, fail_map{}, fail_close{}, negative_size{}, force_size{}, irregular{}, zero_address{};
  int open_errno{}, stat_errno{}, map_errno{}, unmap_errno{EBUSY}, close_errno{};
  unsigned unmap_failures{}, opens{}, stats{}, maps{}, unmaps{}, closes{}, retired_closes{}, retired_unmaps{}, allocations{};
  unsigned open_flags{}, fd_count{}, map_count{}, event_count{};
  int reuse_from{-1}, reused{-1};
  off_t size_override{};
  fd_record fds[16]{};
  map_record mappings[16]{};
  file_status last_status{};
  char events[256]{};
} io;

void event(char c) { CHECK(io.event_count < sizeof io.events); io.events[io.event_count++] = c; }
void events_are(const char* expected) {
  CHECK(io.event_count == strlen(expected));
  CHECK(!memcmp(io.events, expected, io.event_count));
}
fd_record* tracked_fd(int fd) {
  for (unsigned i = 0; i < io.fd_count; ++i) if (io.fds[i].fd == fd) return &io.fds[i];
  return nullptr;
}
map_record* tracked_map(void* p) {
  for (unsigned i = 0; i < io.map_count; ++i) if (io.mappings[i].live && io.mappings[i].data == p) return &io.mappings[i];
  return nullptr;
}
unsigned live_fds() { unsigned n{}; for (unsigned i = 0; i < io.fd_count; ++i) n += io.fds[i].live; return n; }
unsigned live_maps() { unsigned n{}; for (unsigned i = 0; i < io.map_count; ++i) n += io.mappings[i].live; return n; }
void arm() { io = {}; io.active = true; }
void stop() {
  CHECK(!live_fds() && !live_maps());
  CHECK(!io.retired_closes && !io.retired_unmaps && !io.allocations);
  io.active = false;
}

struct budget {
  size_t expected{}, outstanding{}, charged{}, released{};
  unsigned charges{}, releases{}, release_after_unmaps{}, expected_release_kind{1}, released_kind{};
  bool accepted{}, refuse{}, require_all_retired{true};
};
struct calls {
  budget* quota{};
  int reject_step{-1}, diagnostic{};
  unsigned progress_count{}, observe_count{};
  file_status observed{};
};
budget* stateless_budget{};

bool charge_budget(budget& b, size_t n) noexcept {
  event('Q');
  CHECK(n == b.expected && !b.accepted && !b.outstanding && b.charges == 0);
  ++b.charges;
  if (b.refuse) return false;
  b.accepted = true;
  b.outstanding = n;
  b.charged = n;
  return true;
}
bool progress(void* p, step checkpoint) noexcept {
  auto& c = *static_cast<calls*>(p);
  const int ordinal = checkpoint == step::open ? 0 : checkpoint == step::inspect ? 1 : checkpoint == step::map ? 2 : -1;
  CHECK(ordinal >= 0 && static_cast<unsigned>(ordinal) == c.progress_count);
  ++c.progress_count;
  event(ordinal == 0 ? 'o' : ordinal == 1 ? 'i' : 'm');
  errno = EDOM;
  if (c.reject_step == ordinal) { c.diagnostic = 101 + ordinal; return false; }
  return true;
}
bool charge(void* p, size_t n) noexcept {
  auto& c = *static_cast<calls*>(p);
  errno = ENOSPC;
  const bool yes = charge_budget(*c.quota, n);
  if (!yes) c.diagnostic = 404;
  return yes;
}
void observe(void* p, file_status s) noexcept {
  auto& c = *static_cast<calls*>(p);
  event('V');
  CHECK(io.stats && c.observe_count == 0);
  CHECK(s.regular == io.last_status.regular && s.negative_size == io.last_status.negative_size && s.bytes == io.last_status.bytes);
  ++c.observe_count;
  c.observed = s;
  errno = ENOTTY;
}
void refund_budget(budget& b, size_t n, unsigned kind = 1) noexcept {
  event('R');
  CHECK(b.accepted && b.releases == 0 && n == b.expected && b.outstanding == n);
  CHECK(b.expected_release_kind == kind);
  CHECK(io.unmaps >= b.release_after_unmaps);
  if (b.require_all_retired) CHECK(!live_fds() && !live_maps());
  ++b.releases;
  b.released_kind = kind;
  b.released = n;
  b.outstanding = 0;
}
void release(void* p, size_t n) noexcept { refund_budget(*static_cast<budget*>(p), n); }
void alternate_release(void* p, size_t n) noexcept { refund_budget(*static_cast<budget*>(p), n, 2); }
bool null_progress(void* p, step s) noexcept {
  CHECK(!p); event(s == step::open ? 'o' : s == step::inspect ? 'i' : 'm'); return true;
}
bool null_charge(void* p, size_t n) noexcept { CHECK(!p && stateless_budget); return charge_budget(*stateless_budget, n); }
void null_observe(void* p, file_status s) noexcept { CHECK(!p && s.regular); event('V'); }
void null_release(void* p, size_t n) noexcept { CHECK(!p && stateless_budget); refund_budget(*stateless_budget, n); }
request callbacks(calls& c, observation when = observation::inspected) {
  return {&c, progress, charge, observe, when};
}
release_binding refunds(budget& b) { return {&b, b.expected_release_kind == 2 ? alternate_release : release}; }
void no_error(const mapping& x) {
  CHECK(x.failure().code == error::none && x.failure().error_number == 0 && x.failure().operation == operation::none);
}
void failure_is(const mapping& x, error e, int n = 0, operation op = operation::none) {
  CHECK(x.failure().code == e && x.failure().error_number == n && x.failure().operation == op);
}
void empty_resources(const mapping& x) {
  CHECK(!x.owns_descriptor() && !x.is_mapped() && !x.view().data && !x.view().size());
}
void default_is(const mapping& x) {
  empty_resources(x); CHECK(!x.has_status() && !x.has_charge() && !x.charged_bytes()); no_error(x);
}
void observed_regular(const mapping& x, size_t n) {
  CHECK(x.has_status()); const auto s = x.status(); CHECK(s.regular && !s.negative_size && s.bytes == n);
}
void binary(const mapping& x) {
  CHECK(x.owns_descriptor() && x.is_mapped() && x.view().size() == sizeof payload);
  CHECK(x.view().data && !memcmp(x.view().data, payload, sizeof payload));
  const auto* record = tracked_map(const_cast<void*>(static_cast<const void*>(x.view().data)));
  CHECK(record && record->bytes == x.view().size());
}
void exact_charge(const mapping& x, const budget& b, size_t n) {
  CHECK(x.has_charge() && x.charged_bytes() == n && b.charges == 1 && b.accepted && b.outstanding == n && !b.releases);
}
unsigned native_calls() { return io.opens + io.stats + io.maps + io.unmaps + io.closes; }
}

extern "C" int __real_open(const char*, int, ...);
extern "C" int __real_fstat(int, struct stat*);
extern "C" void* __real_mmap(void*, size_t, int, int, int, off_t);
extern "C" int __real_munmap(void*, size_t);
extern "C" int __real_close(int);
extern "C" void* __real_malloc(size_t);
extern "C" void* __real_calloc(size_t, size_t);
extern "C" void* __real_realloc(void*, size_t);
extern "C" void* __real_aligned_alloc(size_t, size_t);
extern "C" int __real_posix_memalign(void**, size_t, size_t);

extern "C" void* __wrap_malloc(size_t n) { if (io.active) ++io.allocations; return __real_malloc(n); }
extern "C" void* __wrap_calloc(size_t n, size_t w) { if (io.active) ++io.allocations; return __real_calloc(n, w); }
extern "C" void* __wrap_realloc(void* p, size_t n) { if (io.active) ++io.allocations; return __real_realloc(p, n); }
extern "C" void* __wrap_aligned_alloc(size_t a, size_t n) { if (io.active) ++io.allocations; return __real_aligned_alloc(a, n); }
extern "C" int __wrap_posix_memalign(void** p, size_t a, size_t n) { if (io.active) ++io.allocations; return __real_posix_memalign(p, a, n); }
extern "C" int __wrap_open(const char* path, int flags, ...) {
  mode_t mode{};
  if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = static_cast<mode_t>(va_arg(args, int)); va_end(args); }
  if (io.active) {
    ++io.opens; event('O'); io.open_flags = static_cast<unsigned>(flags);
    CHECK((flags & O_ACCMODE) == O_RDONLY && (flags & O_CLOEXEC) && (flags & O_NONBLOCK));
    if (io.fail_open) { errno = io.open_errno; return -1; }
  }
  const int fd = (flags & O_CREAT) ? __real_open(path, flags, mode) : __real_open(path, flags);
  if (io.active && fd >= 0) {
    CHECK(io.fd_count < sizeof io.fds / sizeof *io.fds);
    // FD integers may be reused after a completed epoch. Retire the old record.
    if (auto* old = tracked_fd(fd)) { CHECK(!old->live); old->fd = -1; }
    io.fds[io.fd_count++] = {fd, true};
  }
  return fd;
}
extern "C" int __wrap_fstat(int fd, struct stat* s) {
  auto* record = io.active ? tracked_fd(fd) : nullptr;
  if (!record || !record->live) return __real_fstat(fd, s);
  ++io.stats; event('S');
  if (io.fail_stat) { errno = io.stat_errno; return -1; }
  const int result = __real_fstat(fd, s);
  if (!result) {
    if (io.negative_size) s->st_size = -1;
    if (io.force_size) s->st_size = io.size_override;
    if (io.irregular) s->st_mode = (s->st_mode & ~S_IFMT) | S_IFIFO;
    io.last_status = {S_ISREG(s->st_mode), s->st_size < 0, s->st_size < 0 ? 0 : static_cast<uint64_t>(s->st_size)};
  }
  return result;
}
extern "C" void* __wrap_mmap(void* at, size_t n, int prot, int flags, int fd, off_t offset) {
  auto* record = io.active ? tracked_fd(fd) : nullptr;
  if (!record || !record->live) return __real_mmap(at, n, prot, flags, fd, offset);
  ++io.maps; event('M');
  CHECK(!at && n && prot == PROT_READ && flags == MAP_PRIVATE && !offset);
  if (io.fail_map) { errno = io.map_errno; return MAP_FAILED; }
  void* p = io.zero_address ? nullptr : __real_mmap(at, n, prot, flags, fd, offset);
  if (p != MAP_FAILED) {
    CHECK(io.map_count < sizeof io.mappings / sizeof *io.mappings);
    io.mappings[io.map_count++] = {p, n, true, io.zero_address};
  }
  return p;
}
extern "C" int __wrap_munmap(void* p, size_t n) {
  auto* record = io.active ? tracked_map(p) : nullptr;
  if (!record) {
    if (io.active) { ++io.retired_unmaps; event('X'); }
    return __real_munmap(p, n);
  }
  ++io.unmaps; event('U'); CHECK(record->bytes == n);
  if (io.unmap_failures) { --io.unmap_failures; errno = io.unmap_errno; return -1; }
  const int result = record->fake_zero ? 0 : __real_munmap(p, n);
  if (!result) record->live = false;
  return result;
}
extern "C" int __wrap_close(int fd) {
  auto* record = io.active ? tracked_fd(fd) : nullptr;
  if (!record) return __real_close(fd);
  if (!record->live) { ++io.retired_closes; event('X'); return __real_close(fd); }
  ++io.closes; event('C'); record->live = false;
  const int result = __real_close(fd);
  if (io.fail_close) {
    CHECK(!result);
    if (io.reuse_from >= 0) { io.reused = dup2(io.reuse_from, fd); CHECK(io.reused == fd); }
    errno = io.close_errno; return -1;
  }
  return result;
}

namespace {
void successful_files_and_optional_bindings() {
  fixture_file f, zero{0};
  for (observation when : observation_choices) {
    budget b{sizeof payload}; calls c{&b}; arm(); {
      mapping x; default_is(x);
      char path[sizeof f.path]; memcpy(path, f.path, sizeof path);
      auto q = callbacks(c, when); auto r = refunds(b);
      CHECK(x.open(path, {sizeof payload, sizeof payload}, q, r) == error::none);
      memset(path, '?', strlen(path)); q = {}; r = {};
      binary(x); observed_regular(x, sizeof payload); exact_charge(x, b, sizeof payload); no_error(x);
      CHECK(c.progress_count == 3 && c.observe_count == 1 && !c.diagnostic);
      CHECK(io.opens == 1 && io.stats == 1 && io.maps == 1); events_are("oOiSVQmM");
      const auto* borrow = x.view().data; CHECK(!memcmp(borrow, payload, sizeof payload));
      CHECK(x.finish() == error::none); empty_resources(x);
      CHECK(!x.has_charge() && !x.charged_bytes() && b.releases == 1 && b.released == sizeof payload);
      observed_regular(x, sizeof payload); events_are("oOiSVQmMUCR");
      const unsigned before = native_calls(); CHECK(x.finish() == error::state && native_calls() == before);
      failure_is(x, error::state, EALREADY, operation::state);
      CHECK(x.reset() == error::none); default_is(x);
    } stop();
  }
  budget b{0}; calls c{&b}; arm(); {
    mapping x; CHECK(x.open(zero.path, {0, 0}, callbacks(c), refunds(b)) == error::none);
    observed_regular(x, 0); exact_charge(x, b, 0);
    CHECK(x.owns_descriptor() && !x.is_mapped() && !x.view().data && !x.view().size() && !io.maps);
    events_are("oOiSVQm"); CHECK(x.finish() == error::none); empty_resources(x);
    CHECK(b.charges == 1 && b.releases == 1 && !b.released && !x.has_charge()); events_are("oOiSVQmCR");
  } stop();
  budget null_b{sizeof payload}; stateless_budget = &null_b; arm(); {
    mapping x; request q{nullptr, null_progress, null_charge, null_observe, observation::regular};
    CHECK(x.open(f.path, {}, q, {nullptr, null_release}) == error::none); binary(x);
    CHECK(x.finish() == error::none); events_are("oOiSVQmMUCR");
  } stop(); stateless_budget = nullptr;
  budget plain{sizeof payload}; calls pc{&plain}; arm(); {
    mapping x; request q{&pc, nullptr, charge, nullptr, observation::inspected};
    CHECK(x.open(f.path, {}, q, refunds(plain)) == error::none); binary(x);
    CHECK(!pc.progress_count && !pc.observe_count); CHECK(x.finish() == error::none); events_are("OSQMUCR");
  } stop();
}

void admission_and_observation() {
  fixture_file f, zero{0};
  struct admission { const char* path; limits bounds; error expected; };
  const admission cases[]{
    {f.path, {0, sizeof payload - 1}, error::byte_limit},
    {f.path, {sizeof payload + 1, sizeof payload + 3}, error::truncated},
    {zero.path, {1, sizeof payload}, error::truncated},
    {f.path, {sizeof payload + 9, sizeof payload - 1}, error::byte_limit},
    {f.path, {sizeof payload + 9, sizeof payload}, error::truncated}
  };
  for (const auto& test : cases) {
    budget b{}; calls c{&b}; arm(); {
      mapping x; CHECK(x.open(test.path, test.bounds, callbacks(c), refunds(b)) == test.expected);
      failure_is(x, test.expected); CHECK(x.has_status() && c.observe_count == 1 && c.progress_count == 2);
      CHECK(x.owns_descriptor() && !x.is_mapped() && !x.has_charge() && !b.charges && !io.maps);
      events_are("oOiSV"); CHECK(x.finish() == test.expected); events_are("oOiSVC");
      CHECK(x.reset() == error::none); default_is(x);
    } stop();
  }
  for (bool negative : boolean_choices) for (observation when : observation_choices) {
    budget b{}; calls c{&b}; arm(); io.negative_size = negative; io.irregular = !negative; {
      mapping x;
      CHECK(x.open(f.path, {999, 0}, callbacks(c, when), refunds(b)) == error::invalid_file);
      failure_is(x, error::invalid_file); CHECK(x.has_status() && x.owns_descriptor());
      const auto s = x.status(); CHECK(s.regular == negative && s.negative_size == negative && s.bytes == (negative ? 0 : sizeof payload));
      CHECK(c.observe_count == (when == observation::inspected ? 1u : 0u));
      CHECK(!b.charges && !io.maps && c.progress_count == 2);
      events_are(when == observation::inspected ? "oOiSV" : "oOiS");
      CHECK(x.finish() == error::invalid_file); events_are(when == observation::inspected ? "oOiSVC" : "oOiSC");
    } stop();
  }
  budget directory_b{}; calls directory_c{&directory_b}; arm(); {
    mapping x; CHECK(x.open("/", {}, callbacks(directory_c), refunds(directory_b)) == error::invalid_file);
    CHECK(x.has_status() && !x.status().regular && !directory_b.charges && !io.maps);
    CHECK(x.finish() == error::invalid_file); events_are("oOiSVC");
  } stop();
  if constexpr (sizeof(size_t) < sizeof(uint64_t)) {
    const uint64_t oversized = static_cast<uint64_t>(SIZE_MAX) + 1;
    const off_t extent = static_cast<off_t>(oversized);
    if (extent > 0 && static_cast<uint64_t>(extent) == oversized) {
      for (bool clipped : boolean_choices) {
        budget b{}; calls c{&b}; arm(); io.force_size = true; io.size_override = extent; {
          mapping x; const error wanted = clipped ? error::byte_limit : error::address_space;
          CHECK(x.open(f.path, {oversized + 1, clipped ? oversized - 1 : oversized}, callbacks(c), refunds(b)) == wanted);
          failure_is(x, wanted); CHECK(x.has_status() && x.status().bytes == oversized && !b.charges && !io.maps);
          CHECK(x.finish() == wanted); events_are("oOiSVC");
        } stop();
      }
    }
  }
}

void preflight_epochs_and_busy_reset() {
  fixture_file f;
  for (unsigned variant = 0; variant < 5; ++variant) {
    budget b{sizeof payload}; calls c{&b}; arm(); {
      mapping x; auto q = callbacks(c); auto r = refunds(b); const char* path = f.path;
      if (variant == 0) path = nullptr;
      if (variant == 1) path = "";
      if (variant == 2) q.charge = nullptr;
      if (variant == 3) r.release = nullptr;
      if (variant == 4) q.observe_at = static_cast<observation>(99);
      CHECK(x.open(path, {}, q, r) == error::state); failure_is(x, error::state, EINVAL, operation::state);
      CHECK(!x.has_status() && !x.has_charge()); empty_resources(x); events_are("");
      CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::state); failure_is(x, error::state, EINVAL, operation::state);
      CHECK(x.finish() == error::state && x.finish() == error::state); events_are("");
      CHECK(x.reset() == error::none); default_is(x);
      CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::none);
      CHECK(x.finish() == error::none); events_are("oOiSVQmMUCR");
    } stop();
  }
  budget b{sizeof payload}; calls c{&b}; arm(); {
    mapping x; CHECK(x.finish() == error::none); default_is(x);
    CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::state); failure_is(x, error::state, EALREADY, operation::state);
    CHECK(x.finish() == error::state && x.reset() == error::none); default_is(x); events_are("");
    CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::none); const auto* borrow = x.view().data;
    CHECK(x.reset() == error::state); failure_is(x, error::state, EBUSY, operation::state);
    binary(x); CHECK(x.view().data == borrow); exact_charge(x, b, sizeof payload); events_are("oOiSVQmM");
    CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::state); failure_is(x, error::state, EBUSY, operation::state);
    CHECK(x.finish() == error::state); empty_resources(x); CHECK(b.releases == 1); events_are("oOiSVQmMUCR");
    CHECK(x.reset() == error::none); default_is(x);
  } stop();
  budget repeated_b{sizeof payload}; calls repeated_c{&repeated_b}; arm(); {
    mapping x; CHECK(x.open(f.path, {}, callbacks(repeated_c), refunds(repeated_b)) == error::none);
    CHECK(x.open(f.path, {}, callbacks(repeated_c), refunds(repeated_b)) == error::state);
    failure_is(x, error::state, EALREADY, operation::state); events_are("oOiSVQmM");
    CHECK(x.finish() == error::state); events_are("oOiSVQmMUCR");
  } stop();
}

void callback_refusal_and_stable_release() {
  fixture_file f, zero{0};
  for (int rejected = 0; rejected != 3; ++rejected) {
    budget b{sizeof payload}; calls c{&b, rejected}; arm(); {
      mapping x; CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::progress);
      failure_is(x, error::progress); CHECK(x.failure().checkpoint == (rejected == 0 ? step::open : rejected == 1 ? step::inspect : step::map));
      CHECK(c.diagnostic == 101 + rejected && c.progress_count == static_cast<unsigned>(rejected + 1));
      CHECK(x.has_status() == (rejected == 2) && c.observe_count == (rejected == 2 ? 1u : 0u));
      CHECK(x.owns_descriptor() == (rejected != 0) && !x.is_mapped() && !io.maps);
      CHECK(b.charges == (rejected == 2 ? 1u : 0u));
      if (rejected == 2) exact_charge(x, b, sizeof payload);
      const unsigned before = native_calls();
      CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::progress && native_calls() == before);
      CHECK(x.finish() == error::progress && x.finish() == error::progress);
      CHECK(c.diagnostic == 101 + rejected && b.releases == (rejected == 2 ? 1u : 0u));
      events_are(rejected == 0 ? "o" : rejected == 1 ? "oOiC" : "oOiSVQmCR");
      CHECK(x.reset() == error::none); default_is(x);
    } stop();
  }
  for (bool empty : boolean_choices) {
    budget b{empty ? 0 : sizeof payload}; b.refuse = true; calls c{&b}; arm(); {
      mapping x; CHECK(x.open(empty ? zero.path : f.path, {}, callbacks(c), refunds(b)) == error::charge);
      failure_is(x, error::charge); CHECK(c.diagnostic == 404 && c.progress_count == 2 && c.observe_count == 1);
      CHECK(b.charges == 1 && !b.accepted && !x.has_charge() && !io.maps);
      CHECK(x.finish() == error::charge && !b.releases && c.diagnostic == 404); events_are("oOiSVQC");
    } CHECK(!b.releases); stop();
  }
  // The request/report context ends before destruction; only the separate budget binding survives.
  budget stable{sizeof payload}; arm(); {
    mapping x;
    {
      calls short_lived{&stable}; auto q = callbacks(short_lived); auto r = refunds(stable);
      CHECK(x.open(f.path, {}, q, r) == error::none); q = {}; r = {}; short_lived = {};
    }
    binary(x); exact_charge(x, stable, sizeof payload);
  } CHECK(stable.releases == 1); events_are("oOiSVQmMUCR"); stop();
}

void acquisition_raw_errors_and_logical_priority() {
  fixture_file f;
  for (int injected : raw_error_choices) for (unsigned phase = 0; phase < 3; ++phase) {
    budget b{sizeof payload}; calls c{&b}; arm();
    io.fail_open = phase == 0; io.fail_stat = phase == 1; io.fail_map = phase == 2;
    io.open_errno = io.stat_errno = io.map_errno = injected;
    {
      mapping x; const int wanted = injected ? injected : EIO;
      const operation op = phase == 0 ? operation::open : phase == 1 ? operation::inspect : operation::map;
      CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::file); failure_is(x, error::file, wanted, op);
      CHECK(x.has_status() == (phase == 2) && c.observe_count == (phase == 2 ? 1u : 0u));
      CHECK(io.opens == 1 && io.stats == (phase ? 1u : 0u) && io.maps == (phase == 2 ? 1u : 0u));
      CHECK(x.has_charge() == (phase == 2));
      const unsigned before = native_calls();
      CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::file && native_calls() == before);
      CHECK(x.reset() == (phase ? error::file : error::none));
      if (!phase) { default_is(x); c.progress_count = 0; CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::file); }
      CHECK(x.finish() == error::file && x.finish() == error::file); failure_is(x, error::file, wanted, op);
      CHECK(!b.releases);
      if (phase == 2) exact_charge(x, b, sizeof payload);
      events_are(phase == 0 ? "oOoO" : phase == 1 ? "oOiSC" : "oOiSVQmMC");
      CHECK(x.reset() == error::none); default_is(x);
      CHECK(b.releases == (phase == 2 ? 1u : 0u));
      events_are(phase == 0 ? "oOoO" : phase == 1 ? "oOiSC" : "oOiSVQmMCR");
    } stop();
  }
  // A callback's diagnostic remains primary when later cleanup also fails.
  budget b{sizeof payload}; calls c{&b, 2}; arm(); io.fail_close = true; io.close_errno = EINTR; {
    mapping x; CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::progress);
    CHECK(x.finish() == error::progress && c.diagnostic == 103); failure_is(x, error::progress);
    CHECK(!x.owns_descriptor() && x.has_charge() && !b.releases);
    CHECK(x.finish() == error::progress); CHECK(x.reset() == error::none); default_is(x); events_are("oOiSVQmCR");
  } CHECK(io.closes == 1); stop();
  budget stat_b{sizeof payload}; calls stat_c{&stat_b}; arm(); io.fail_stat = true; io.stat_errno = ESTALE; io.fail_close = true; io.close_errno = EINTR; {
    mapping x; CHECK(x.open(f.path, {}, callbacks(stat_c), refunds(stat_b)) == error::file);
    CHECK(x.finish() == error::file); failure_is(x, error::file, ESTALE, operation::inspect);
    CHECK(!x.has_status() && !stat_b.charges); events_are("oOiSC");
  } stop();
}

void cleanup_errors_and_retained_borrows() {
  fixture_file f, foreign;
  for (int injected : raw_error_choices) {
    budget b{sizeof payload}; b.release_after_unmaps = 2; calls c{&b}; arm();
    io.unmap_failures = 1; io.unmap_errno = injected; io.fail_close = true; io.close_errno = EINTR; io.reuse_from = foreign.fd;
    int reused = -1;
    {
      mapping x; CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::none); const auto* borrow = x.view().data;
      CHECK(x.finish() == error::file); failure_is(x, error::file, injected ? injected : EIO, operation::unmap);
      CHECK(!x.owns_descriptor() && x.is_mapped() && x.view().data == borrow && x.view().size() == sizeof payload);
      CHECK(!memcmp(borrow, payload, sizeof payload)); exact_charge(x, b, sizeof payload);
      reused = io.reused; CHECK(reused >= 0 && fcntl(reused, F_GETFD) >= 0);
      CHECK(io.unmaps == 1 && io.closes == 1 && live_maps() == 1 && !live_fds()); events_are("oOiSVQmMUC");
      CHECK(x.finish() == error::file && x.reset() == error::file); failure_is(x, error::file, injected ? injected : EIO, operation::unmap);
      CHECK(io.unmaps == 1 && io.closes == 1 && !b.releases && !memcmp(borrow, payload, sizeof payload));
    }
    CHECK(b.releases == 1 && io.unmaps == 2 && io.closes == 1); events_are("oOiSVQmMUCUR");
    stop(); CHECK(!close(reused));
  }
  for (int injected : raw_error_choices) {
    budget b{sizeof payload}; calls c{&b}; arm(); io.fail_close = true; io.close_errno = injected;
    {
      mapping x; CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::none);
      CHECK(x.finish() == error::file); failure_is(x, error::file, injected ? injected : EIO, operation::close);
      empty_resources(x); exact_charge(x, b, sizeof payload); CHECK(io.closes == 1 && io.unmaps == 1);
      events_are("oOiSVQmMUC");
      CHECK(x.finish() == error::file); CHECK(x.reset() == error::none); default_is(x); events_are("oOiSVQmMUCR");
    } stop();
  }
  // A public state error remains primary over both cleanup errors, including fallback.
  budget b{sizeof payload}; b.release_after_unmaps = 2; calls c{&b}; arm(); io.unmap_failures = 1; io.fail_close = true; io.close_errno = EINTR; {
    mapping x; CHECK(x.open(f.path, {}, callbacks(c), refunds(b)) == error::none);
    CHECK(x.reset() == error::state); failure_is(x, error::state, EBUSY, operation::state);
    CHECK(x.finish() == error::state && x.is_mapped() && !x.owns_descriptor()); exact_charge(x, b, sizeof payload);
    CHECK(x.reset() == error::state); failure_is(x, error::state, EBUSY, operation::state);
  } CHECK(b.releases == 1); events_are("oOiSVQmMUCUR"); stop();
  budget z{sizeof payload}; calls zc{&z}; arm(); io.zero_address = true; {
    mapping x; CHECK(x.open(f.path, {}, callbacks(zc), refunds(z)) == error::none);
    CHECK(x.is_mapped() && !x.view().data && x.view().size() == sizeof payload && x.owns_descriptor());
    exact_charge(x, z, sizeof payload); CHECK(x.finish() == error::none); empty_resources(x); events_are("oOiSVQmMUCR");
  } stop();
}

void moves_swaps_and_stable_budget_identity() {
  fixture_file a, b, zero{0};
  budget left{sizeof payload}, right{0}; left.require_all_retired = right.require_all_retired = false; right.expected_release_kind = 2;
  calls lc{&left}, rc{&right}; arm(); {
    mapping source; CHECK(source.open(a.path, {}, callbacks(lc), refunds(left)) == error::none);
    const auto* borrow = source.view().data; const unsigned before = native_calls();
    mapping moved{static_cast<mapping&&>(source)}; default_is(source); binary(moved);
    CHECK(moved.view().data == borrow && native_calls() == before); exact_charge(moved, left, sizeof payload);
    mapping target; CHECK(target.open(zero.path, {}, callbacks(rc), refunds(right)) == error::none);
    exact_charge(target, right, 0); const unsigned both = native_calls();
    target.swap(moved); target.swap(target); CHECK(native_calls() == both);
    binary(target); CHECK(target.view().data == borrow); observed_regular(target, sizeof payload); exact_charge(target, left, sizeof payload);
    CHECK(moved.owns_descriptor() && !moved.is_mapped()); observed_regular(moved, 0); exact_charge(moved, right, 0);
    CHECK(moved.finish() == error::none && right.releases == 1 && !left.releases);
    CHECK(!memcmp(borrow, payload, sizeof payload)); CHECK(target.finish() == error::none && left.releases == 1);
    CHECK(source.reset() == error::none); default_is(source);
    events_are("oOiSVQmMoOiSVQmCRUCR");
  } stop();
  budget first{sizeof payload}, second{sizeof payload}, reused{sizeof payload};
  first.require_all_retired = second.require_all_retired = reused.require_all_retired = false;
  second.expected_release_kind = 2;
  calls fc{&first}, sc{&second}, uc{&reused}; arm(); {
    mapping one, two;
    CHECK(one.open(a.path, {}, callbacks(fc), refunds(first)) == error::none);
    CHECK(two.open(b.path, {}, callbacks(sc), refunds(second)) == error::none);
    const auto* first_borrow = one.view().data; const auto* second_borrow = two.view().data;
    CHECK(first_borrow != second_borrow); const unsigned before = native_calls();
    one.swap(two); CHECK(native_calls() == before);
    CHECK(one.view().data == second_borrow && two.view().data == first_borrow); binary(one); binary(two);
    mapping third{static_cast<mapping&&>(one)}; default_is(one); CHECK(third.view().data == second_borrow);
    CHECK(one.open(a.path, {}, callbacks(uc), refunds(reused)) == error::none); binary(one);
    CHECK(one.view().data != first_borrow && one.view().data != second_borrow);
    CHECK(third.finish() == error::none && second.releases == 1 && !first.releases && !reused.releases);
    CHECK(!memcmp(first_borrow, payload, sizeof payload));
    CHECK(two.finish() == error::none && first.releases == 1 && !reused.releases);
    CHECK(one.finish() == error::none && reused.releases == 1);
    events_are("oOiSVQmMoOiSVQmMoOiSVQmMUCRUCRUCR");
  } stop();
  // A first failure and retained mapping move together, preserving a live borrow until fallback.
  budget retained{sizeof payload}; retained.release_after_unmaps = 2; retained.expected_release_kind = 2; calls c{&retained}; arm(); io.unmap_failures = 1; {
    mapping source; CHECK(source.open(b.path, {}, callbacks(c), refunds(retained)) == error::none);
    const auto* borrow = source.view().data; CHECK(source.finish() == error::file);
    const unsigned before = native_calls(); mapping moved{static_cast<mapping&&>(source)}; default_is(source);
    CHECK(native_calls() == before && moved.is_mapped() && !moved.owns_descriptor() && moved.view().data == borrow);
    failure_is(moved, error::file, EBUSY, operation::unmap); exact_charge(moved, retained, sizeof payload);
    mapping target; target.swap(moved); default_is(moved); CHECK(target.view().data == borrow && !memcmp(borrow, payload, sizeof payload));
    CHECK(target.finish() == error::file && target.reset() == error::file && native_calls() == before);
  } CHECK(retained.releases == 1); events_are("oOiSVQmMUCUR"); stop();
}
}

int main() {
  successful_files_and_optional_bindings();
  admission_and_observation();
  preflight_epochs_and_busy_reset();
  callback_refusal_and_stable_release();
  acquisition_raw_errors_and_logical_priority();
  cleanup_errors_and_retained_borrows();
  moves_swaps_and_stable_budget_identity();
  puts("PASS bounded readonly mapping original: admission/order, callbacks/charge/status, raw errors, epochs, real borrows, retirement, move/swap and no allocation");
}
