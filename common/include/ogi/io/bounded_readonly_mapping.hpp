#pragma once
#include <ogi/io/owned_readonly_file.hpp>

namespace ogi::io {
enum class readonly_mapping_step : magic::uint8_t { open,inspect,map };
enum class readonly_mapping_observation : magic::uint8_t { inspected,regular };
enum class readonly_mapping_error : magic::uint8_t {
  none,state,progress,file,invalid_file,byte_limit,address_space,truncated,charge
};
struct readonly_mapping_limits {
  magic::uint64_t minimum_bytes{};
  magic::uint64_t maximum_bytes{static_cast<magic::uint64_t>(-1)};
};
struct readonly_mapping_request {
  void* context{};
  bool (*progress)(void*,readonly_mapping_step) noexcept{};
  bool (*charge)(void*,size_t) noexcept{};
  void (*observe)(void*,readonly_file_status) noexcept{};
  readonly_mapping_observation observe_at{readonly_mapping_observation::inspected};
};
struct readonly_mapping_release {
  void* context{};
  void (*release)(void*,size_t) noexcept{};
};
struct readonly_mapping_failure {
  readonly_mapping_error code{};
  int error_number{};
  owned_readonly_file_operation operation{};
  readonly_mapping_step checkpoint{};
};

// Exact charged regular-file input, composed over the existing file owner.
// No allocation, path retention, buffering, format or work policy. Request
// callbacks last only through open(); release context must outlive the owner.
// Callbacks may use independent budget/report state, never access this owner.
class bounded_readonly_mapping {
  struct charge_owner {
    readonly_mapping_release binding{};
    size_t bytes{};
    ~charge_owner();
    void release() noexcept;
    void swap(charge_owner&) noexcept;
  } charge_{};
  // Reverse destruction keeps the charge through file/unmap fallback.
  owned_readonly_file file_{};
  readonly_file_status status_{};
  int failure_number_{};
  readonly_mapping_error failure_{};
  readonly_mapping_step checkpoint_{};
  bool attempted_{},inspected_{};
  readonly_mapping_error reject(readonly_mapping_error,int=0,
      readonly_mapping_step=readonly_mapping_step::open) noexcept;
  readonly_mapping_error file_failure() noexcept;
 public:
  bounded_readonly_mapping() noexcept;
  ~bounded_readonly_mapping();
  bounded_readonly_mapping(const bounded_readonly_mapping&)=delete;
  bounded_readonly_mapping& operator=(const bounded_readonly_mapping&)=delete;
  bounded_readonly_mapping(bounded_readonly_mapping&&) noexcept;
  bounded_readonly_mapping& operator=(bounded_readonly_mapping&&)=delete;
  void swap(bounded_readonly_mapping&) noexcept;
  // Validate bindings/path, then progress/open, progress/fstat, selected status
  // observation, regular/sign/max/SIZE_MAX/min checks, charge, progress/map.
  // A zero-length admitted file still charge(0), retains FD, and makes no mmap.
  [[nodiscard]] readonly_mapping_error open(const char*,readonly_mapping_limits,
      readonly_mapping_request,readonly_mapping_release) noexcept;
  // Always clean up; first failure stays sticky. Refund after successful file
  // finish, otherwise retain charge through file destructor fallback.
  [[nodiscard]] readonly_mapping_error finish() noexcept;
  // No file syscalls. Busy FD/map keeps state. Otherwise acknowledge retirement,
  // refund deferred logical charge, reset the file owner and clear the epoch.
  [[nodiscard]] readonly_mapping_error reset() noexcept;
  [[nodiscard]] span<const magic::uint8_t> view() const noexcept;
  [[nodiscard]] bool has_status() const noexcept;
  [[nodiscard]] readonly_file_status status() const noexcept;
  [[nodiscard]] readonly_mapping_failure failure() const noexcept;
  [[nodiscard]] bool is_mapped() const noexcept;
  [[nodiscard]] bool owns_descriptor() const noexcept;
  [[nodiscard]] bool has_charge() const noexcept;
  [[nodiscard]] size_t charged_bytes() const noexcept;
};
}
