#pragma once

#include <ogi/atomic.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// These stateless operations act on an existing, live uint64_t word. They do
// not own an object or publish its address. The caller controls initialization,
// publication, pointer slots, allocation, and destruction.
struct confined_ref_count_ops {
  // Caller confines every access to this count. Zero or UINT64_MAX rejects
  // without this operation changing the word; otherwise add exactly one.
  [[nodiscard]] static inline bool try_retain(uint64_t& count) noexcept;

  // Precondition: this operation consumes one valid live strong reference.
  // Subtract exactly one; return true exactly for the transition one to zero.
  [[nodiscard]] static inline bool release_last(uint64_t& count) noexcept;
};

struct atomic_ref_count_ops {
  // The word must meet ogi uint64 atomic alignment/support requirements, and
  // every access after publication must use the selected atomic discipline.
  // Relaxed load and relaxed successful/failed CAS. Zero or UINT64_MAX rejects
  // without this operation changing the word; otherwise add exactly one.
  [[nodiscard]] static inline bool try_retain(uint64_t& count) noexcept;

  // Precondition: this operation consumes one valid live strong reference.
  // One acq_rel fetch-sub; true exactly for the transition one to zero.
  [[nodiscard]] static inline bool release_last(uint64_t& count) noexcept;
};

inline bool confined_ref_count_ops::try_retain(uint64_t& count) noexcept {
  if (!count || count == ~uint64_t{0}) return false;
  ++count;
  return true;
}

inline bool confined_ref_count_ops::release_last(uint64_t& count) noexcept {
  return --count == 0;
}

inline bool atomic_ref_count_ops::try_retain(uint64_t& count) noexcept {
  auto observed = atomic_load(&count, memory_order::relaxed);
  for (;;) {
    if (!observed || observed == ~uint64_t{0}) return false;
    if (atomic_compare_exchange_weak(&count, &observed, observed + uint64_t{1},
                                     memory_order::relaxed,
                                     memory_order::relaxed))
      return true;
  }
}

inline bool atomic_ref_count_ops::release_last(uint64_t& count) noexcept {
  return atomic_fetch_sub(&count, uint64_t{1}, memory_order::acq_rel) == 1;
}

} // namespace ogi
