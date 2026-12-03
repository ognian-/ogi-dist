#pragma once

#include <ogi/type_traits.hpp>

namespace ogi::detail {

// Default shared/post-queue virtual reservation used by coroutine executors.
// The mapping is virtual address space; the bounded queue reuses its logical
// ring continuously and commits physical pages lazily as slots are first
// touched. The historical 4 GiB reservation remains available as an explicit
// opt-in and is also the maximum supported by mapped_region<32> storage.
inline constexpr size_t default_executor_queue_capacity = size_t{64} << 20;
inline constexpr size_t legacy_executor_queue_capacity = size_t{1} << 32;
inline constexpr size_t max_executor_queue_capacity =
    legacy_executor_queue_capacity;
inline constexpr size_t minimum_executor_queue_slots = 8;

template <class Queue>
inline size_t minimum_executor_queue_capacity(
    size_t required_slots = minimum_executor_queue_slots) noexcept {
  if (required_slots < minimum_executor_queue_slots)
    required_slots = minimum_executor_queue_slots;
  auto const by_slots = Queue::storage_bytes_for_slots(required_slots);
  return by_slots > Queue::page_bytes ? by_slots : Queue::page_bytes;
}

template <class Queue>
inline size_t validate_executor_queue_capacity(
    size_t capacity,
    size_t required_slots = minimum_executor_queue_slots) noexcept {
  if (capacity > max_executor_queue_capacity) trap();
  if (capacity < minimum_executor_queue_capacity<Queue>(required_slots)) trap();
  if (Queue::slot_capacity_for_bytes(capacity) < required_slots) trap();
  return capacity;
}

}  // namespace ogi::detail
