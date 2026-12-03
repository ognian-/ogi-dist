#pragma once

#include <ogi/atomic.hpp>
#include <ogi/expected.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

struct worker_record_storage_tag {};
struct thread_record_storage_tag {};
struct parked_bitmap_storage_tag {};
struct thread_stack_storage_tag {};

template <class Event>
struct event_batch_storage_tag {};

namespace runtime_storage_detail {

constexpr expected<resource_requirements, resource_errc> array_requirements(
    size_t element_size, size_t element_alignment, size_t count,
    resource_memory_kind kind) noexcept {
  if (!resource_detail::valid_alignment(element_alignment))
    return unexpected{resource_errc::invalid_alignment};

  size_t bytes{};
  if (!resource_detail::checked_multiply(element_size, count, bytes))
    return unexpected{resource_errc::arithmetic_overflow};

  resource_requirements result{};
  result.backing_bytes = bytes;
  result.object_count = count;
  result.slot_count = count;
  result.alignment = element_alignment;
  switch (kind) {
    case resource_memory_kind::virtual_address:
      result.virtual_bytes = bytes;
      break;
    case resource_memory_kind::committed:
      result.committed_bytes = bytes;
      break;
    case resource_memory_kind::metadata:
      result.metadata_bytes = bytes;
      break;
    case resource_memory_kind::stack:
      result.stack_bytes = bytes;
      break;
    default:
      return unexpected{resource_errc::unsupported_resource};
  }
  return result;
}

template <class T, class Tag>
constexpr expected<void, resource_errc> validate_array_region(
    borrowed_region<Tag> region, size_t count,
    resource_memory_kind kind) noexcept {
  auto required = array_requirements(sizeof(T), alignof(T), count, kind);
  if (!required) return unexpected{required.error()};
  if (region.size() < required->backing_bytes)
    return unexpected{resource_errc::insufficient_bytes};
  if (region.alignment() < alignof(T) ||
      (reinterpret_cast<uintptr_t>(region.data()) & (alignof(T) - 1)) != 0)
    return unexpected{resource_errc::invalid_alignment};
  return {};
}

}  // namespace runtime_storage_detail

// A typed view over raw caller-owned object slots. The view neither starts nor
// ends T lifetimes; the component using the records does so only after the
// complete plan has validated.
template <class T, class Tag>
class borrowed_record_storage {
  borrowed_region<Tag> region_{};
  T* data_{};
  size_t count_{};

  constexpr borrowed_record_storage(borrowed_region<Tag> region,
                                    size_t count) noexcept
      : region_{region},
        data_{reinterpret_cast<T*>(region.data())},
        count_{count} {}

 public:
  using value_type = T;

  constexpr borrowed_record_storage() noexcept = default;

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t count) noexcept {
    return runtime_storage_detail::array_requirements(
        sizeof(T), alignof(T), count, resource_memory_kind::metadata);
  }

  [[nodiscard]] static constexpr expected<borrowed_record_storage,
                                          resource_errc>
  try_prepare(borrowed_region<Tag> region, size_t count) noexcept {
    auto valid = runtime_storage_detail::validate_array_region<T>(
        region, count, resource_memory_kind::metadata);
    if (!valid) return unexpected{valid.error()};
    return borrowed_record_storage{region, count};
  }

  [[nodiscard]] constexpr T* data() const noexcept { return data_; }
  [[nodiscard]] constexpr size_t capacity() const noexcept { return count_; }
  [[nodiscard]] constexpr borrowed_region<Tag> region() const noexcept {
    return region_;
  }
  [[nodiscard]] constexpr T* slot(size_t index) const noexcept {
    if (index >= count_) trap();
    return data_ + index;
  }
};

template <class Record>
using worker_record_storage =
    borrowed_record_storage<Record, worker_record_storage_tag>;

template <class Record>
using thread_record_storage =
    borrowed_record_storage<Record, thread_record_storage_tag>;

// Preparation validates the complete borrowed region before zeroing a word.
class parked_bitmap_storage {
  static constexpr size_t word_bits = sizeof(uint64_t) * 8;

  borrowed_region<parked_bitmap_storage_tag> region_{};
  uint64_t* words_{};
  size_t worker_count_{};
  size_t word_count_{};

  constexpr parked_bitmap_storage(
      borrowed_region<parked_bitmap_storage_tag> region, size_t workers,
      size_t words) noexcept
      : region_{region},
        words_{reinterpret_cast<uint64_t*>(region.data())},
        worker_count_{workers},
        word_count_{words} {}

  [[nodiscard]] static constexpr expected<size_t, resource_errc> words_for(
      size_t workers) noexcept {
    size_t rounded{};
    if (!resource_detail::checked_add(workers, word_bits - 1, rounded))
      return unexpected{resource_errc::arithmetic_overflow};
    return rounded / word_bits;
  }

 public:
  constexpr parked_bitmap_storage() noexcept = default;

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t workers) noexcept {
    auto words = words_for(workers);
    if (!words) return unexpected{words.error()};
    auto result = runtime_storage_detail::array_requirements(
        sizeof(uint64_t), alignof(uint64_t), *words,
        resource_memory_kind::metadata);
    if (!result) return result;
    result->object_count = 1;
    result->slot_count = workers;
    return result;
  }

  [[nodiscard]] static expected<parked_bitmap_storage, resource_errc>
  try_prepare(borrowed_region<parked_bitmap_storage_tag> region,
              size_t workers) noexcept {
    auto words = words_for(workers);
    if (!words) return unexpected{words.error()};
    auto valid = runtime_storage_detail::validate_array_region<uint64_t>(
        region, *words, resource_memory_kind::metadata);
    if (!valid) return unexpected{valid.error()};

    parked_bitmap_storage result{region, workers, *words};
    for (size_t i = 0; i < result.word_count_; ++i) {
      ::new (static_cast<void*>(result.words_ + i)) uint64_t{};
      atomic_store(&result.words_[i], uint64_t{0}, memory_order::relaxed);
    }
    return result;
  }

  [[nodiscard]] expected<void, resource_errc> try_mark(size_t worker) noexcept {
    if (worker >= worker_count_)
      return unexpected{resource_errc::insufficient_slots};
    atomic_fetch_or(&words_[worker / word_bits],
                    uint64_t{1} << (worker % word_bits), memory_order::release);
    return {};
  }

  [[nodiscard]] expected<void, resource_errc> try_clear(
      size_t worker) noexcept {
    if (worker >= worker_count_)
      return unexpected{resource_errc::insufficient_slots};
    atomic_fetch_and(&words_[worker / word_bits],
                     ~(uint64_t{1} << (worker % word_bits)),
                     memory_order::acq_rel);
    return {};
  }

  [[nodiscard]] bool marked(size_t worker) const noexcept {
    if (worker >= worker_count_) trap();
    auto word = atomic_load(&words_[worker / word_bits], memory_order::acquire);
    return (word & (uint64_t{1} << (worker % word_bits))) != 0;
  }

  [[nodiscard]] constexpr uint64_t* data() const noexcept { return words_; }
  [[nodiscard]] constexpr size_t worker_count() const noexcept {
    return worker_count_;
  }
  [[nodiscard]] constexpr size_t word_count() const noexcept {
    return word_count_;
  }
  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return region_.provenance();
  }
};

struct thread_stack_options {
  size_t thread_count{};
  size_t bytes_per_stack{};
  size_t stack_alignment{4096};
};

// A fixed-stride set of caller-owned thread stacks. Guard pages and pthread
// registration belong to executor preparation; this type proves the byte and
// alignment partition without creating a thread.
class thread_stack_storage {
  borrowed_region<thread_stack_storage_tag> region_{};
  size_t count_{};
  size_t bytes_per_stack_{};
  size_t stride_{};
  size_t alignment_{1};

  constexpr thread_stack_storage(
      borrowed_region<thread_stack_storage_tag> region,
      thread_stack_options options, size_t stride) noexcept
      : region_{region},
        count_{options.thread_count},
        bytes_per_stack_{options.bytes_per_stack},
        stride_{stride},
        alignment_{options.stack_alignment} {}

 public:
  constexpr thread_stack_storage() noexcept = default;

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(thread_stack_options options) noexcept {
    if (!resource_detail::valid_alignment(options.stack_alignment))
      return unexpected{resource_errc::invalid_alignment};
    if (options.thread_count != 0 && options.bytes_per_stack == 0)
      return unexpected{resource_errc::insufficient_bytes};

    size_t stride{};
    size_t bytes{};
    if (!resource_detail::checked_align_up(options.bytes_per_stack,
                                           options.stack_alignment, stride) ||
        !resource_detail::checked_multiply(stride, options.thread_count, bytes))
      return unexpected{resource_errc::arithmetic_overflow};

    resource_requirements result{};
    result.backing_bytes = bytes;
    result.stack_bytes = bytes;
    result.object_count = options.thread_count;
    result.slot_count = options.thread_count;
    result.alignment = options.stack_alignment;
    return result;
  }

  [[nodiscard]] static constexpr expected<thread_stack_storage, resource_errc>
  try_prepare(borrowed_region<thread_stack_storage_tag> region,
              thread_stack_options options) noexcept {
    auto required = requirements(options);
    if (!required) return unexpected{required.error()};
    if (region.size() < required->backing_bytes)
      return unexpected{resource_errc::insufficient_bytes};
    if (region.alignment() < required->alignment ||
        (reinterpret_cast<uintptr_t>(region.data()) &
         (required->alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};
    size_t stride{};
    if (!resource_detail::checked_align_up(options.bytes_per_stack,
                                           options.stack_alignment, stride))
      return unexpected{resource_errc::arithmetic_overflow};
    return thread_stack_storage{region, options, stride};
  }

  [[nodiscard]] constexpr expected<borrowed_region<thread_stack_storage_tag>,
                                   resource_errc>
  try_stack(size_t index) const noexcept {
    if (index >= count_) return unexpected{resource_errc::insufficient_slots};
    size_t offset{};
    if (!resource_detail::checked_multiply(index, stride_, offset))
      return unexpected{resource_errc::arithmetic_overflow};
    return region_.try_subregion(offset, bytes_per_stack_, alignment_);
  }

  [[nodiscard]] constexpr size_t capacity() const noexcept { return count_; }
  [[nodiscard]] constexpr size_t bytes_per_stack() const noexcept {
    return bytes_per_stack_;
  }
  [[nodiscard]] constexpr size_t stride() const noexcept { return stride_; }
  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return region_.provenance();
  }
};

template <class Event>
class event_batch_storage {
  static_assert(is_trivial_v<Event>,
                "event batches require trivial kernel event records");

  using tag_type = event_batch_storage_tag<Event>;

  borrowed_region<tag_type> region_{};
  Event* events_{};
  size_t capacity_{};

  constexpr event_batch_storage(borrowed_region<tag_type> region,
                                size_t capacity) noexcept
      : region_{region},
        events_{reinterpret_cast<Event*>(region.data())},
        capacity_{capacity} {}

 public:
  using value_type = Event;

  constexpr event_batch_storage() noexcept = default;

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements(size_t capacity) noexcept {
    return runtime_storage_detail::array_requirements(
        sizeof(Event), alignof(Event), capacity,
        resource_memory_kind::committed);
  }

  [[nodiscard]] static expected<event_batch_storage, resource_errc> try_prepare(
      borrowed_region<tag_type> region, size_t capacity) noexcept {
    auto valid = runtime_storage_detail::validate_array_region<Event>(
        region, capacity, resource_memory_kind::committed);
    if (!valid) return unexpected{valid.error()};
    event_batch_storage result{region, capacity};
    for (size_t i = 0; i < capacity; ++i)
      ::new (static_cast<void*>(result.events_ + i)) Event{};
    return result;
  }

  [[nodiscard]] constexpr Event* data() const noexcept { return events_; }
  [[nodiscard]] constexpr size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] constexpr Event& operator[](size_t index) const noexcept {
    if (index >= capacity_) trap();
    return events_[index];
  }
  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return region_.provenance();
  }
};

}  // namespace ogi
