#pragma once

#include <ogi/interval.hpp>

namespace ogi::io {

enum class owned_readonly_file_operation { none,state,open,inspect,map,unmap,close,duplicate };

struct readonly_file_status {
  bool regular{};
  bool negative_size{};
  magic::uint64_t bytes{};
};

// Owns a descriptor and an optional whole-file, read-only private mapping.
// No allocation, path retention, file-size policy, read buffering, work charge
// or implicit inspection is provided. The caller keeps the file unchanged and
// sufficiently long for the supplied mapping extent while bytes are borrowed.
// Borrowers must not close/replace the descriptor or unmap the storage.
//
// Operations return zero or errno. The first error and operation are sticky
// until reset; ordinary operations then do no syscall. finish still cleans up,
// and a rejected adopt still consumes a distinct incoming descriptor. Failed
// syscalls capture errno immediately (EIO if it was zero); none retries EINTR.
class owned_readonly_file {
  int descriptor_{-1};
  const magic::uint8_t* data_{};
  size_t size_{};
  bool attempted_{},mapping_attempted_{},mapped_{},finished_{};
  int failure_{};
  owned_readonly_file_operation operation_{owned_readonly_file_operation::none};

  int reject(owned_readonly_file_operation,int) noexcept;

 public:
  owned_readonly_file() noexcept = default;
  ~owned_readonly_file();
  owned_readonly_file(const owned_readonly_file&) = delete;
  owned_readonly_file& operator=(const owned_readonly_file&) = delete;
  // Shallow transfer; the source becomes default. Existing byte/FD borrows
  // follow the resource to its new owner. No mapped bytes are copied/moved.
  owned_readonly_file(owned_readonly_file&&) noexcept;
  // Replacement cannot silently discard a target's failed-unmap ownership.
  owned_readonly_file& operator=(owned_readonly_file&&) = delete;
  void swap(owned_readonly_file&) noexcept;

  // One acquisition attempt until reset. O_RDONLY|O_CLOEXEC, with O_NONBLOCK
  // only when requested. Null/empty paths are EINVAL/state before any syscall;
  // repeated acquisition is EALREADY/state. Path is borrowed only for the call.
  [[nodiscard]] int open_readonly(const char* path,bool nonblocking=false) noexcept;
  // Consumes a fresh exclusively owned nonnegative descriptor even on rejection:
  // a distinct rejected descriptor closes once, ignoring close errors. Rejecting
  // the currently owned integer never closes it. Fresh negative adopt is
  // EBADF/state. Adoption preserves the descriptor's existing access mode.
  [[nodiscard]] int adopt(int descriptor) noexcept;
  // Open a CLOEXEC duplicate of a borrowed descriptor without consuming it.
  [[nodiscard]] int adopt_duplicate(int descriptor) noexcept;
  // Own a private writable anonymous spool. The caller budgets writes and
  // chooses the exact extent for its subsequent read-only mapping.
  [[nodiscard]] int open_anonymous_spool() noexcept;
  // Exactly one fstat on an admitted call; no regular-file/cap policy. Negative
  // sizes report negative_size=true,bytes=0. Output is unchanged on failure.
  // The supported POSIX off_t domain fits uint64_t. Missing FD is EBADF/state.
  [[nodiscard]] int inspect(readonly_file_status&) noexcept;
  // No fstat: the caller checks the supplied extent. One attempt per acquisition
  // (including zero/failure); repetition is EALREADY/map. Zero succeeds with an
  // empty null view, no mmap and the FD retained. Positive size uses
  // mmap(nullptr,bytes,PROT_READ,MAP_PRIVATE,fd,0); only MAP_FAILED is failure.
  // An explicit mapped flag owns a successful mapping even at address zero.
  [[nodiscard]] int map_readonly(size_t bytes) noexcept;
  // Best-effort advice for a successful nonempty mapping. Errors have no
  // effect on descriptor/mapping ownership or on the recorded operation.
  void advise_sequential() const noexcept;
  // First call unmaps then retires the FD before one close, even after an
  // earlier failure or failed unmap. Unmap-before-close captures the first
  // cleanup error. Failed unmap retains its mapping/view for destructor fallback.
  // Repeated finish performs no cleanup: return sticky error or EALREADY/state.
  // Default/empty finish succeeds and ends the epoch until reset. No close retry,
  // including EINTR.
  [[nodiscard]] int finish() noexcept;
  // No syscalls. If any FD/mapping is owned, retain it and report EBUSY/state
  // (or the earlier error). Otherwise clear all state/errors for a new acquisition.
  [[nodiscard]] int reset() noexcept;

  [[nodiscard]] int descriptor() const noexcept { return descriptor_; }
  [[nodiscard]] bool owns_descriptor() const noexcept { return descriptor_>=0; }
  [[nodiscard]] bool is_mapped() const noexcept { return mapped_; }
  [[nodiscard]] span<const magic::uint8_t> view() const noexcept { return {data_,size_}; }
  [[nodiscard]] int error_number() const noexcept { return failure_; }
  [[nodiscard]] owned_readonly_file_operation error_operation() const noexcept {
    return operation_;
  }
  // Destruction attempts any retained unmap, then retires/closes any retained FD
  // once, ignoring errors. It provides one fallback after a failed finish unmap,
  // never retries close and never flushes or outputs anything.
};

} // namespace ogi::io
