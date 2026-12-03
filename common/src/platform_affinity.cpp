#include <ogi/platform/affinity.hpp>

#include <errno.h>
#include <ogi/config.hpp>

#if OGI_PLATFORM_LINUX
#include <sched.h>

#include <ogi/c_string_build.hpp>
#include <ogi/format.hpp>
#include <ogi/io/owned_readonly_file.hpp>
#include <ogi/io/read_fd.hpp>
#include <ogi/parse_decimal_u64.hpp>
#endif

namespace ogi::platform {
namespace {

thread_local unsigned char affinity_owner;

#if OGI_PLATFORM_LINUX
int system_error() noexcept { return errno ? errno : EIO; }

int read_topology_field(string_view cpu, string_view field, int& value) noexcept {
  char path[128];
  const string_view parts[]{"/sys/devices/system/cpu/cpu", cpu, "/topology/", field};
  if (!try_build_c_string(path, sizeof(path), parts, sizeof(parts) / sizeof(*parts)))
    return ENAMETOOLONG;

  io::owned_readonly_file file;
  if (const int error = file.open_readonly(path)) return error;
  uint8_t bytes[32];
  size_t used{};
  while (used < sizeof(bytes)) {
    const auto read = io::read_fd_some(file.descriptor(), {bytes + used, sizeof(bytes) - used});
    if (read.error_number) return read.error_number;
    if (!read.bytes_read) break;
    used += read.bytes_read;
  }
  if (used == sizeof(bytes)) return ERANGE;
  if (const int error = file.finish()) return error;
  if (used && bytes[used - 1] == '\n') --used;
  const bool negative = used && bytes[0] == '-';
  const size_t sign = negative ? 1 : 0;
  uint64_t magnitude{};
  if (!parse_decimal_u64({reinterpret_cast<const char*>(bytes) + sign, used - sign}, magnitude))
    return EINVAL;
  if (magnitude > uint64_t(INT_MAX) + sign) return ERANGE;
  value = int(negative ? -int64_t(magnitude) : int64_t(magnitude));
  return 0;
}
#endif

} // namespace

bool cpu_mask::set(unsigned cpu) noexcept {
  if (cpu >= cpu_limit) return false;
  words_[cpu / bits_per_word] |= 1UL << (cpu % bits_per_word);
  return true;
}

bool cpu_mask::contains(unsigned cpu) const noexcept {
  return cpu < cpu_limit && (words_[cpu / bits_per_word] & (1UL << (cpu % bits_per_word)));
}

int read_current_affinity(cpu_mask& result) noexcept {
#if OGI_PLATFORM_LINUX
  static_assert(alignof(cpu_set_t) <= alignof(cpu_mask));
  cpu_mask current;
  if (::sched_getaffinity(0, sizeof(current.words_), reinterpret_cast<cpu_set_t*>(current.words_)))
    return system_error();
  result = current;
  return 0;
#else
  (void)result;
  return ENOTSUP;
#endif
}

int set_current_affinity(const cpu_mask& requested) noexcept {
#if OGI_PLATFORM_LINUX
  cpu_mask previous;
  if (const int error = read_current_affinity(previous)) return error;
  if (previous == requested) return 0;
  const auto set = [](const cpu_mask& mask) noexcept {
    return ::sched_setaffinity(0, sizeof(mask.words_), reinterpret_cast<const cpu_set_t*>(mask.words_))
        ? system_error() : 0;
  };
  if (const int error = set(requested)) return error;
  cpu_mask applied;
  const int status = read_current_affinity(applied);
  if (!status && applied == requested) return 0;
  if (const int error = set(previous)) return error;
  return status ? status : EINVAL;
#else
  (void)requested;
  return ENOTSUP;
#endif
}

int read_cpu_topology(unsigned cpu, cpu_topology& result) noexcept {
#if OGI_PLATFORM_LINUX
  if (cpu >= cpu_mask::cpu_limit) return EINVAL;
  char number[20];
  const auto formatted = try_format_decimal_u64(number, sizeof(number), cpu);
  if (!formatted) return ERANGE;
  const string_view index{number, *formatted};
  cpu_topology topology;
  if (const int error = read_topology_field(index, "physical_package_id", topology.package)) return error;
  if (const int error = read_topology_field(index, "core_id", topology.core)) return error;
  result = topology;
  return 0;
#else
  (void)cpu;
  (void)result;
  return ENOTSUP;
#endif
}

current_affinity_lease::~current_affinity_lease() { (void)restore(); }

int current_affinity_lease::acquire(const cpu_mask& requested) noexcept {
  if (owner_) return EALREADY;
  if (const int error = read_current_affinity(saved_)) return error;
  owner_ = &affinity_owner;
  const int status = set_current_affinity(requested);
  if (status != 0) {
    cpu_mask applied;
    if (read_current_affinity(applied) == 0 && applied == saved_) owner_ = nullptr;
  }
  return status;
}

int current_affinity_lease::acquire_cpu(unsigned cpu) noexcept {
  cpu_mask requested;
  if (!requested.set(cpu)) return EINVAL;
  return acquire(requested);
}

int current_affinity_lease::restore() noexcept {
  if (!owner_) return 0;
  if (owner_ != &affinity_owner) return EPERM;
  if (const int error = set_current_affinity(saved_)) return error;
  owner_ = nullptr;
  return 0;
}

} // namespace ogi::platform
