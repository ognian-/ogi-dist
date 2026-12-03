#pragma once

#include <ogi/magic/cstdint.hpp>

namespace ogi::io {

enum class owned_temporary_operation { none,state,create,inspect,protect,publish };

// One exclusive temporary and a no-replace link() publication. Both paths are
// BORROWED NUL-terminated storage that outlives this object. The destination
// stays unchanged; the distinct writable temporary template is prepared by the
// caller as a sibling path ending in XXXXXX and is modified by mkstemp().
// There is no allocation, path construction, buffering or durability policy.
//
// Coordinate any temporary-path mutation with this object: identity checks
// reject an already replaced entry, but checking and link()/unlink() are not
// atomic against concurrent pathname mutation. Cleanup touches only an entry
// whose identity matches the created temporary at inspection.
class owned_temporary_file {
  const char* destination_{};
  char* temporary_{};
  int descriptor_{-1};
  magic::uint64_t device_{},inode_{};
  bool attempted_{},owned_{},created_{},published_{},cleaned_{true};
  owned_temporary_operation error_operation_{owned_temporary_operation::none};

  int reject(owned_temporary_operation,int) noexcept;
  bool matches_owned() const noexcept;
  void cleanup() noexcept;

 public:
  owned_temporary_file() noexcept = default;
  ~owned_temporary_file();
  owned_temporary_file(const owned_temporary_file&) = delete;
  owned_temporary_file& operator=(const owned_temporary_file&) = delete;
  owned_temporary_file(owned_temporary_file&&) = delete;
  owned_temporary_file& operator=(owned_temporary_file&&) = delete;

  // Operations return zero or an errno value. One creation attempt per object,
  // including rejected attempts. State errors are EALREADY for repeated
  // creation or already successful publication, EINVAL for empty/null paths,
  // or EBUSY for unready publication. Failed publication may be retried.
  [[nodiscard]] int create(const char* destination,char* temporary_template) noexcept;
  // Transfers descriptor ownership, or returns -1 when none is retained. The
  // receiver must explicitly finish/close it before publication; transfer alone
  // cannot establish that the receiver has finished writing.
  [[nodiscard]] int release_descriptor() noexcept;
  [[nodiscard]] const char* path() const noexcept { return temporary_; }
  // link() is the commit point. Once it succeeds, later temporary-cleanup
  // failure cannot withdraw success; destruction may retry that cleanup.
  [[nodiscard]] int publish_no_replace() noexcept;

  // Apply the existing owned-path cleanup while this observation owner is
  // live. This neither closes/transfers the descriptor nor publishes/resets.
  void cleanup_temporary() noexcept { cleanup(); }

  // The last create/publication failure's operation, or none when that call
  // succeeded. Descriptor transfer does not change this observation.
  [[nodiscard]] owned_temporary_operation error_operation() const noexcept {
    return error_operation_;
  }
  [[nodiscard]] bool temporary_created() const noexcept { return created_; }
  [[nodiscard]] bool published() const noexcept { return published_; }
  // True when this object has no remaining owned temporary to remove. A
  // replaced entry is left untouched; failed identity capture stays incomplete.
  [[nodiscard]] bool temporary_cleaned() const noexcept { return cleaned_; }
};

} // namespace ogi::io
