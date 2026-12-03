#pragma once

#include <ogi/experimental/cdra.hpp>

#include <ogi/new.hpp>
#include <ogi/type_traits.hpp>

namespace ogi::experimental {

enum class cdra_builder_errc : uint8_t {
  none,
  arithmetic_overflow,
  unsupported_element_geometry,
  invalid_state,
  invalid_index,
  declared_capacity_exhausted,
  incomplete_construction,
  allocator_failure,
};

struct cdra_builder_error {
  cdra_builder_errc code{};
  cdra_errc allocator_error{};

  constexpr bool operator==(const cdra_builder_error&) const noexcept = default;
};

struct cdra_builder_layout {
  size_t element_count{};
  size_t element_bytes{};
  size_t leaf_count{};
  size_t allocated_bytes{};
  size_t allocated_element_capacity{};
  size_t unused_element_capacity{};
};

struct cdra_builder_snapshot {
  size_t plan_attempts{};
  size_t plan_successes{};
  size_t constructed_elements{};
  size_t destroyed_elements{};
  size_t full_token_validations{};
  size_t cursor_creations{};
  size_t cursor_segment_transitions{};
  size_t indexed_lookups{};
  size_t indexed_segment_scans{};
  size_t segment_inspections{};
  size_t releases{};
};

template <class T>
struct cdra_builder_segment {
  T* data{};
  size_t constructed_size{};
  size_t planned_size{};
  size_t capacity{};
};

template <class T>
struct cdra_builder_cursor_chunk {
  T* data{};
  size_t size{};
  size_t logical_offset{};
};

template <class T>
struct cdra_builder_construction_chunk {
  T* data{};
  size_t capacity{};
  size_t logical_offset{};
};

// Experimental typed caller layer over composite CDRA. The allocator,
// segment directory, arena, and synchronization all remain caller-owned.
// Cursors and returned addresses are invalidated by release or builder move.
// Release validates the complete composite before ending any object lifetime.
// Trivially destructible objects are accounted as one completion event without
// an element walk; non-trivial objects retain one destroyed-elements update
// after each reverse-order destructor call.
template <class T, class Allocator>
class cdra_planned_builder {
 public:
  using value_type = T;
  using allocator_type = Allocator;
  using segment_type = cdra_builder_segment<T>;
  using cursor_chunk_type = cdra_builder_cursor_chunk<T>;
  using construction_chunk_type = cdra_builder_construction_chunk<T>;

  static constexpr bool supported_element_geometry =
      sizeof(T) <= Allocator::leaf_size &&
      Allocator::leaf_size % sizeof(T) == 0 &&
      Allocator::leaf_size % alignof(T) == 0;
  static constexpr size_t elements_per_leaf =
      supported_element_geometry ? Allocator::leaf_size / sizeof(T) : 0;

  class cursor {
    friend class cdra_planned_builder;

    cdra_planned_builder* owner_{};
    size_t generation_{};
    size_t segment_index_{};
    T* current_{};
    size_t segment_remaining_{};
    size_t total_remaining_{};

    constexpr cursor(cdra_planned_builder& owner, T* current,
                     size_t segment_remaining, size_t total_remaining) noexcept
        : owner_{&owner},
          generation_{owner.generation_},
          current_{current},
          segment_remaining_{segment_remaining},
          total_remaining_{total_remaining} {}

    bool owner_matches() const noexcept {
      return owner_ != nullptr && owner_->active_ && owner_->sealed_ &&
             generation_ == owner_->generation_;
    }

   public:
    constexpr cursor() noexcept = default;

    [[nodiscard]] explicit operator bool() const noexcept {
      return owner_matches() && total_remaining_ != 0;
    }

    [[nodiscard]] T* get() const noexcept {
      return static_cast<bool>(*this) ? current_ : nullptr;
    }

    [[nodiscard]] size_t remaining() const noexcept {
      return owner_matches() ? total_remaining_ : 0;
    }

    [[nodiscard]] expected<cursor_chunk_type, cdra_builder_error>
    chunk() noexcept {
      if (!owner_matches())
        return unexpected{make_error(cdra_builder_errc::invalid_state)};
      if (total_remaining_ == 0)
        return unexpected{make_error(cdra_builder_errc::invalid_index)};
      auto count = segment_remaining_ < total_remaining_ ? segment_remaining_
                                                         : total_remaining_;
      return cursor_chunk_type{current_, count,
                               owner_->size_ - total_remaining_};
    }

    [[nodiscard]] expected<void, cdra_builder_error> advance(
        size_t count) noexcept {
      if (!owner_matches())
        return unexpected{make_error(cdra_builder_errc::invalid_state)};
      auto available = segment_remaining_ < total_remaining_
                           ? segment_remaining_
                           : total_remaining_;
      if (count == 0 || count > available)
        return unexpected{make_error(cdra_builder_errc::invalid_index)};

      total_remaining_ -= count;
      current_ += count;
      segment_remaining_ -= count;
      if (total_remaining_ == 0 || segment_remaining_ != 0) return {};

      ++segment_index_;
      if (segment_index_ >= owner_->composite_.segment_count)
        return unexpected{make_error(cdra_builder_errc::invalid_state)};
      current_ = owner_->segment_pointer_unchecked(segment_index_);
      segment_remaining_ = owner_->segment_capacity_unchecked(segment_index_);
      ++owner_->snapshot_.cursor_segment_transitions;
      return {};
    }

    [[nodiscard]] expected<void, cdra_builder_error> next() noexcept {
      return advance(1);
    }
  };

 private:
  Allocator* allocator_{};
  cdra_composite_region composite_{};
  byte* arena_base_{};
  size_t planned_size_{};
  size_t size_{};
  size_t allocated_element_capacity_{};
  size_t write_segment_index_{};
  size_t write_segment_used_{};
  T* write_current_{};
  size_t write_remaining_{};
  size_t generation_{1};
  bool active_{};
  bool sealed_{};
  cdra_builder_snapshot snapshot_{};

  static constexpr cdra_builder_error make_error(
      cdra_builder_errc code) noexcept {
    return cdra_builder_error{code, cdra_errc::none};
  }

  static constexpr cdra_builder_error make_allocator_error(
      cdra_errc error) noexcept {
    return cdra_builder_error{cdra_builder_errc::allocator_failure, error};
  }

  static constexpr size_t segment_leaf_offset(cdra_region_id id) noexcept {
    return id.index << id.order;
  }

  [[nodiscard]] size_t segment_capacity_unchecked(size_t index) const noexcept {
    auto id = composite_.segments[index];
    return (size_t{1} << id.order) * elements_per_leaf;
  }

  [[nodiscard]] T* segment_pointer_unchecked(size_t index) const noexcept {
    auto id = composite_.segments[index];
    auto offset = segment_leaf_offset(id) * Allocator::leaf_size;
    return reinterpret_cast<T*>(arena_base_ + offset);
  }

  [[nodiscard]] expected<void, cdra_builder_error>
  validate_composite() noexcept {
    if (!active_ || allocator_ == nullptr || composite_.segment_count == 0)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    ++snapshot_.full_token_validations;
    auto first = allocator_->composite_segment(composite_, 0);
    if (!first) return unexpected{make_allocator_error(first.error())};
    if (first->data != reinterpret_cast<byte*>(segment_pointer_unchecked(0)) ||
        first->size / sizeof(T) != segment_capacity_unchecked(0))
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    return {};
  }

  void invalidate_generation() noexcept {
    ++generation_;
    if (generation_ == 0) ++generation_;
  }

  void reset_active_state() noexcept {
    allocator_ = nullptr;
    composite_ = {};
    arena_base_ = nullptr;
    planned_size_ = 0;
    size_ = 0;
    allocated_element_capacity_ = 0;
    write_segment_index_ = 0;
    write_segment_used_ = 0;
    write_current_ = nullptr;
    write_remaining_ = 0;
    active_ = false;
    sealed_ = false;
    invalidate_generation();
  }

  void destroy_constructed_reverse() noexcept {
    auto remaining = size_;
    if (remaining == 0) return;

    if constexpr (is_trivially_destructible_v<T>) {
      // There is no lifetime callback and therefore no reason to revisit the
      // directory or individual objects. Addition has the same modulo
      // semantics as one unsigned increment per constructed object.
      snapshot_.destroyed_elements += remaining;
    } else {
      auto segment_index = write_segment_index_;
      auto used = write_segment_used_;
      while (remaining != 0) {
        auto* begin = segment_pointer_unchecked(segment_index);
        while (used != 0 && remaining != 0) {
          --used;
          --remaining;
          begin[used].~T();
          ++snapshot_.destroyed_elements;
        }
        if (remaining == 0) break;
        if (segment_index == 0) __builtin_trap();
        --segment_index;
        used = segment_capacity_unchecked(segment_index);
      }
    }
    size_ = 0;
    write_segment_used_ = 0;
    write_current_ = nullptr;
    write_remaining_ = 0;
  }

  void cleanup_or_trap() noexcept {
    if (!active_) return;
    auto released = try_release();
    if (!released) __builtin_trap();
  }

  void transfer_from(cdra_planned_builder& other) noexcept {
    allocator_ = other.allocator_;
    composite_ = other.composite_;
    arena_base_ = other.arena_base_;
    planned_size_ = other.planned_size_;
    size_ = other.size_;
    allocated_element_capacity_ = other.allocated_element_capacity_;
    write_segment_index_ = other.write_segment_index_;
    write_segment_used_ = other.write_segment_used_;
    write_current_ = other.write_current_;
    write_remaining_ = other.write_remaining_;
    generation_ = other.generation_;
    active_ = other.active_;
    sealed_ = other.sealed_;
    snapshot_ = other.snapshot_;

    other.allocator_ = nullptr;
    other.composite_ = {};
    other.arena_base_ = nullptr;
    other.planned_size_ = 0;
    other.size_ = 0;
    other.allocated_element_capacity_ = 0;
    other.write_segment_index_ = 0;
    other.write_segment_used_ = 0;
    other.write_current_ = nullptr;
    other.write_remaining_ = 0;
    other.active_ = false;
    other.sealed_ = false;
    other.snapshot_ = {};
    other.invalidate_generation();
  }

 public:
  constexpr cdra_planned_builder() noexcept = default;

  cdra_planned_builder(const cdra_planned_builder&) = delete;
  cdra_planned_builder& operator=(const cdra_planned_builder&) = delete;

  cdra_planned_builder(cdra_planned_builder&& other) noexcept {
    transfer_from(other);
  }

  cdra_planned_builder& operator=(cdra_planned_builder&& other) noexcept {
    if (this == &other) return *this;
    cleanup_or_trap();
    transfer_from(other);
    return *this;
  }

  ~cdra_planned_builder() noexcept { cleanup_or_trap(); }

  [[nodiscard]] static constexpr expected<cdra_builder_layout,
                                          cdra_builder_error>
  layout_for(size_t element_count) noexcept {
    if constexpr (!supported_element_geometry) {
      return unexpected{
          make_error(cdra_builder_errc::unsupported_element_geometry)};
    } else {
      if (element_count > static_cast<size_t>(-1) / sizeof(T))
        return unexpected{make_error(cdra_builder_errc::arithmetic_overflow)};
      auto element_bytes = element_count * sizeof(T);
      if (element_count == 0) return cdra_builder_layout{0, 0, 0, 0, 0, 0};
      auto leaves = element_count / elements_per_leaf;
      if (element_count % elements_per_leaf != 0) ++leaves;
      if (leaves > Allocator::leaf_count)
        return unexpected{
            make_error(cdra_builder_errc::declared_capacity_exhausted)};
      auto allocated_elements = leaves * elements_per_leaf;
      return cdra_builder_layout{element_count,
                                 element_bytes,
                                 leaves,
                                 leaves * Allocator::leaf_size,
                                 allocated_elements,
                                 allocated_elements - element_count};
    }
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  directory_requirements(size_t segment_capacity) noexcept {
    return Allocator::composite_directory_requirements(segment_capacity);
  }

  [[nodiscard]] static expected<size_t, cdra_builder_error> try_segment_count(
      Allocator& allocator, size_t element_count) noexcept {
    auto layout = layout_for(element_count);
    if (!layout) return unexpected{layout.error()};
    if (!allocator.initialized())
      return unexpected{make_allocator_error(cdra_errc::invalid_region)};
    if (layout->leaf_count == 0) return size_t{0};
    auto count = allocator.try_composite_segment_count(layout->leaf_count);
    if (!count) return unexpected{make_allocator_error(count.error())};
    return *count;
  }

  [[nodiscard]] expected<void, cdra_builder_error> initialize(
      Allocator& allocator, size_t element_count, cdra_region_id* directory,
      size_t directory_capacity) noexcept {
    if (active_)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    ++snapshot_.plan_attempts;
    auto layout = layout_for(element_count);
    if (!layout) return unexpected{layout.error()};
    if (!allocator.initialized())
      return unexpected{make_allocator_error(cdra_errc::invalid_region)};

    if (layout->leaf_count == 0) {
      allocator_ = &allocator;
      active_ = true;
      planned_size_ = 0;
      allocated_element_capacity_ = 0;
      ++snapshot_.plan_successes;
      return {};
    }

    auto acquired = allocator.try_acquire_composite(
        layout->leaf_count, directory, directory_capacity);
    if (!acquired) return unexpected{make_allocator_error(acquired.error())};
    auto first_address = allocator.address_of(acquired->segments[0]);
    if (!first_address) {
      auto ignored = allocator.release_composite(*acquired);
      (void)ignored;
      return unexpected{make_allocator_error(first_address.error())};
    }

    auto first_offset =
        segment_leaf_offset(acquired->segments[0]) * Allocator::leaf_size;
    allocator_ = &allocator;
    composite_ = *acquired;
    arena_base_ = *first_address - first_offset;
    planned_size_ = element_count;
    allocated_element_capacity_ = layout->allocated_element_capacity;
    write_segment_index_ = 0;
    write_segment_used_ = 0;
    write_current_ = segment_pointer_unchecked(0);
    write_remaining_ = segment_capacity_unchecked(0);
    active_ = true;
    sealed_ = false;
    ++snapshot_.plan_successes;
    return {};
  }

  [[nodiscard]] expected<construction_chunk_type, cdra_builder_error>
  try_construction_chunk() noexcept {
    if (!active_ || sealed_)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    if (size_ >= planned_size_)
      return unexpected{
          make_error(cdra_builder_errc::declared_capacity_exhausted)};
    if (write_remaining_ == 0) {
      ++write_segment_index_;
      if (write_segment_index_ >= composite_.segment_count)
        return unexpected{make_error(cdra_builder_errc::invalid_state)};
      write_segment_used_ = 0;
      write_current_ = segment_pointer_unchecked(write_segment_index_);
      write_remaining_ = segment_capacity_unchecked(write_segment_index_);
    }
    auto remaining_plan = planned_size_ - size_;
    auto available =
        write_remaining_ < remaining_plan ? write_remaining_ : remaining_plan;
    return construction_chunk_type{write_current_, available, size_};
  }

  // The caller must have established the lifetime of exactly `count` objects
  // at the start of the most recently exposed construction chunk.
  [[nodiscard]] expected<void, cdra_builder_error> commit_constructed(
      size_t count) noexcept {
    if (!active_ || sealed_)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    auto remaining_plan = planned_size_ - size_;
    auto available =
        write_remaining_ < remaining_plan ? write_remaining_ : remaining_plan;
    if (count == 0 || count > available)
      return unexpected{make_error(cdra_builder_errc::invalid_index)};
    write_current_ += count;
    write_remaining_ -= count;
    write_segment_used_ += count;
    size_ += count;
    snapshot_.constructed_elements += count;
    return {};
  }

  template <class... Args>
  [[nodiscard]] expected<T*, cdra_builder_error> try_emplace_back(
      Args&&... args) noexcept {
    auto chunk = try_construction_chunk();
    if (!chunk) return unexpected{chunk.error()};
    auto* result = chunk->data;
    ::new (static_cast<void*>(result)) T(static_cast<Args&&>(args)...);
    auto committed = commit_constructed(1);
    if (!committed) __builtin_trap();
    return result;
  }

  [[nodiscard]] expected<void, cdra_builder_error> try_seal() noexcept {
    if (!active_ || sealed_)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    if (size_ != planned_size_)
      return unexpected{make_error(cdra_builder_errc::incomplete_construction)};
    if (composite_.segment_count != 0) {
      auto valid = validate_composite();
      if (!valid) return valid;
    }
    sealed_ = true;
    return {};
  }

  [[nodiscard]] expected<T*, cdra_builder_error> try_at(size_t index) noexcept {
    if (!active_ || !sealed_)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    if (index >= size_)
      return unexpected{make_error(cdra_builder_errc::invalid_index)};
    auto valid = validate_composite();
    if (!valid) return unexpected{valid.error()};
    ++snapshot_.indexed_lookups;

    auto remaining = index;
    for (size_t segment = 0; segment < composite_.segment_count; ++segment) {
      ++snapshot_.indexed_segment_scans;
      auto capacity = segment_capacity_unchecked(segment);
      if (remaining < capacity)
        return segment_pointer_unchecked(segment) + remaining;
      remaining -= capacity;
    }
    return unexpected{make_error(cdra_builder_errc::invalid_state)};
  }

  [[nodiscard]] expected<segment_type, cdra_builder_error> try_segment(
      size_t index) noexcept {
    if (!active_)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    if (index >= composite_.segment_count)
      return unexpected{make_error(cdra_builder_errc::invalid_index)};
    auto valid = validate_composite();
    if (!valid) return unexpected{valid.error()};
    ++snapshot_.segment_inspections;

    size_t prefix = 0;
    for (size_t segment = 0; segment < index; ++segment)
      prefix += segment_capacity_unchecked(segment);
    auto capacity = segment_capacity_unchecked(index);
    auto constructed = size_ > prefix ? size_ - prefix : 0;
    if (constructed > capacity) constructed = capacity;
    auto planned = planned_size_ > prefix ? planned_size_ - prefix : 0;
    if (planned > capacity) planned = capacity;
    return segment_type{segment_pointer_unchecked(index), constructed, planned,
                        capacity};
  }

  [[nodiscard]] expected<cursor, cdra_builder_error> try_cursor() noexcept {
    if (!active_ || !sealed_)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    if (size_ == 0) {
      ++snapshot_.cursor_creations;
      return cursor{*this, nullptr, 0, 0};
    }
    auto valid = validate_composite();
    if (!valid) return unexpected{valid.error()};
    ++snapshot_.cursor_creations;
    return cursor{*this, segment_pointer_unchecked(0),
                  segment_capacity_unchecked(0), size_};
  }

  [[nodiscard]] expected<void, cdra_builder_error> try_release() noexcept {
    if (!active_)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    if (composite_.segment_count == 0) {
      reset_active_state();
      ++snapshot_.releases;
      return {};
    }

    auto valid = validate_composite();
    if (!valid) return valid;
    destroy_constructed_reverse();
    auto released = allocator_->release_composite(composite_);
    if (!released) return unexpected{make_allocator_error(released.error())};
    reset_active_state();
    ++snapshot_.releases;
    return {};
  }

  // Explicitly return a plan for which the caller established no object
  // lifetimes. The allocator's release is the one complete validation and the
  // sole mutation gate; ordinary release retains its pre-destruction barrier.
  [[nodiscard]] expected<void, cdra_builder_error>
  try_abandon_unconstructed() noexcept {
    if (!active_ || size_ != 0)
      return unexpected{make_error(cdra_builder_errc::invalid_state)};
    if (composite_.segment_count == 0) {
      reset_active_state();
      ++snapshot_.releases;
      return {};
    }

    ++snapshot_.full_token_validations;
    auto released = allocator_->release_composite(composite_);
    if (!released) return unexpected{make_allocator_error(released.error())};
    reset_active_state();
    ++snapshot_.releases;
    return {};
  }

  [[nodiscard]] bool active() const noexcept { return active_; }
  [[nodiscard]] bool sealed() const noexcept { return sealed_; }
  [[nodiscard]] size_t planned_size() const noexcept { return planned_size_; }
  [[nodiscard]] size_t size() const noexcept { return size_; }
  [[nodiscard]] size_t capacity() const noexcept {
    return allocated_element_capacity_;
  }
  [[nodiscard]] size_t segment_count() const noexcept {
    return composite_.segment_count;
  }
  [[nodiscard]] const cdra_composite_region& composite_region() const noexcept {
    return composite_;
  }
  [[nodiscard]] cdra_builder_snapshot snapshot() const noexcept {
    return snapshot_;
  }
};

}  // namespace ogi::experimental
