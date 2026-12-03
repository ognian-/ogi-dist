#pragma once

#include <ogi/magic/cstdint.hpp>

namespace ogi::io {

enum class owned_temporary_directory_operation { none,state,create,open,inspect,close,identity,remove };

// Owns one private directory and its inspection descriptor. The caller's
// writable NUL-terminated mkdtemp template is BORROWED through destruction.
// Keep it stable after creation and coordinate external pathname mutation:
// identity inspection and rmdir are not atomic against concurrent rename.
// There is no allocation, path building, child cleanup or recursive removal.
class owned_temporary_directory {
  char* path_{};
  int descriptor_{-1};
  magic::uint64_t device_{},inode_{};
  bool attempted_{},created_{},identified_{},cleaned_{true},retained_{};
  owned_temporary_directory_operation operation_{owned_temporary_directory_operation::none};

  int reject(owned_temporary_directory_operation,int) noexcept;

 public:
  owned_temporary_directory() noexcept;
  ~owned_temporary_directory();
  owned_temporary_directory(const owned_temporary_directory&) = delete;
  owned_temporary_directory& operator=(const owned_temporary_directory&) = delete;
  owned_temporary_directory(owned_temporary_directory&&) = delete;
  owned_temporary_directory& operator=(owned_temporary_directory&&) = delete;

  // Zero or errno; one attempt, including rejected input. Null/empty is
  // EINVAL/state and repeated creation is EALREADY/state. mkdtemp, directory
  // open and fstat each run at most once, without EINTR retries. If identity
  // capture fails, never remove an asserted path or expose its partial fd.
  [[nodiscard]] int create(char* temporary_template) noexcept;
  // Borrowed only after identity capture, until finish/retain/destruction.
  // The borrower never closes or replaces it. No ownership transfer API.
  [[nodiscard]] int descriptor() const noexcept;
  // Permanently suppress pathname cleanup for an uncleaned created directory.
  // No syscall; an internal fd still closes once at finish/destruction.
  void retain() noexcept;
  // Retire/close fd once, then inspect identity and rmdir only the matching
  // empty directory. Continue after close failure, returning the first error.
  // Unidentified creation is EBUSY/identity; retained state skips inspection.
  // No EINTR retries or sticky errors. A later finish may retry path cleanup,
  // but never close a retired fd. Successful cleanup is idempotent. Destruction
  // makes one finish attempt; the borrowed template must still be alive.
  [[nodiscard]] int finish() noexcept;

  // Last create/finish failure's operation, or none on that call's success.
  // retain and observers do not change it. Created/identified are historical;
  // cleaned means no created directory or this owner's successful rmdir.
  [[nodiscard]] owned_temporary_directory_operation error_operation() const noexcept;
  [[nodiscard]] bool directory_created() const noexcept;
  [[nodiscard]] bool directory_identified() const noexcept;
  [[nodiscard]] bool directory_cleaned() const noexcept;
  [[nodiscard]] bool directory_retained() const noexcept;
};

} // namespace ogi::io
