#pragma once

#include <ogi/new.hpp>
#include <ogi/expected.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// Planning errors are values.  They describe invalid plans, insufficient
// caller-provided resources, or bounded-provider rejection before mutation.
enum class resource_errc : uint8_t {
  none,
  arithmetic_overflow,
  invalid_alignment,
  invalid_region,
  region_overlap,
  insufficient_bytes,
  insufficient_slots,
  layout_capacity_exhausted,
  duplicate_resource_id,
  unsupported_resource,
  capacity_exhausted,
  injected_failure,
  provenance_mismatch,
  policy_mismatch,
  invalid_deallocation,
  closed,
  base_rejected,
};

enum class resource_bound : uint8_t {
  exact,
  conservative_upper_bound,
};

enum class resource_memory_kind : uint8_t {
  virtual_address,
  committed,
  metadata,
  stack,
  // A logical nested plan whose own requirement record retains the precise
  // virtual/committed/metadata/stack split.
  aggregate,
};

struct resource_provenance {
  uintptr_t value{};

  constexpr bool operator==(const resource_provenance&) const noexcept =
      default;
};

namespace resource_detail {

inline constexpr size_t max_size = static_cast<size_t>(-1);

constexpr bool valid_alignment(size_t alignment) noexcept {
  return alignment != 0 && (alignment & (alignment - 1)) == 0;
}

constexpr bool checked_add(size_t lhs, size_t rhs, size_t& out) noexcept {
  if (lhs > max_size - rhs) return false;
  out = lhs + rhs;
  return true;
}

constexpr bool checked_multiply(size_t lhs, size_t rhs, size_t& out) noexcept {
  if (lhs != 0 && rhs > max_size / lhs) return false;
  out = lhs * rhs;
  return true;
}

constexpr bool checked_align_up(size_t value, size_t alignment,
                                size_t& out) noexcept {
  if (!valid_alignment(alignment)) return false;
  auto mask = alignment - 1;
  if (value > max_size - mask) return false;
  out = (value + mask) & ~mask;
  return true;
}

constexpr resource_bound compose_bound(resource_bound lhs,
                                       resource_bound rhs) noexcept {
  return lhs == resource_bound::conservative_upper_bound ||
                 rhs == resource_bound::conservative_upper_bound
             ? resource_bound::conservative_upper_bound
             : resource_bound::exact;
}

}  // namespace resource_detail

struct resource_requirements {
  // Total caller-provided backing, including alignment padding between
  // composed subplans.
  size_t backing_bytes{};
  size_t virtual_bytes{};
  size_t committed_bytes{};
  size_t metadata_bytes{};
  size_t stack_bytes{};
  size_t object_count{};
  size_t slot_count{};
  size_t internal_kernel_handles{};
  size_t external_kernel_admissions{};
  size_t alignment{1};
  resource_bound bound{resource_bound::exact};

  [[nodiscard]] constexpr expected<void, resource_errc> validate()
      const noexcept {
    if (!resource_detail::valid_alignment(alignment))
      return unexpected{resource_errc::invalid_alignment};
    if (bound != resource_bound::exact &&
        bound != resource_bound::conservative_upper_bound)
      return unexpected{resource_errc::unsupported_resource};
    return {};
  }

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  try_compose(const resource_requirements& rhs) const noexcept {
    auto lhs_valid = validate();
    if (!lhs_valid) return unexpected{lhs_valid.error()};
    auto rhs_valid = rhs.validate();
    if (!rhs_valid) return unexpected{rhs_valid.error()};

    resource_requirements out{};
    out.alignment = alignment > rhs.alignment ? alignment : rhs.alignment;
    out.bound = resource_detail::compose_bound(bound, rhs.bound);

    size_t aligned_lhs{};
    if (!resource_detail::checked_align_up(backing_bytes, rhs.alignment,
                                           aligned_lhs) ||
        !resource_detail::checked_add(aligned_lhs, rhs.backing_bytes,
                                      out.backing_bytes) ||
        !resource_detail::checked_add(virtual_bytes, rhs.virtual_bytes,
                                      out.virtual_bytes) ||
        !resource_detail::checked_add(committed_bytes, rhs.committed_bytes,
                                      out.committed_bytes) ||
        !resource_detail::checked_add(metadata_bytes, rhs.metadata_bytes,
                                      out.metadata_bytes) ||
        !resource_detail::checked_add(stack_bytes, rhs.stack_bytes,
                                      out.stack_bytes) ||
        !resource_detail::checked_add(object_count, rhs.object_count,
                                      out.object_count) ||
        !resource_detail::checked_add(slot_count, rhs.slot_count,
                                      out.slot_count) ||
        !resource_detail::checked_add(internal_kernel_handles,
                                      rhs.internal_kernel_handles,
                                      out.internal_kernel_handles) ||
        !resource_detail::checked_add(external_kernel_admissions,
                                      rhs.external_kernel_admissions,
                                      out.external_kernel_admissions))
      return unexpected{resource_errc::arithmetic_overflow};
    return out;
  }

  [[nodiscard]] constexpr expected<resource_requirements, resource_errc>
  try_scale(size_t count) const noexcept {
    auto valid = validate();
    if (!valid) return unexpected{valid.error()};
    if (count == 0) return resource_requirements{};

    resource_requirements out{};
    out.alignment = alignment;
    out.bound = bound;

    size_t stride{};
    size_t prefix{};
    if (!resource_detail::checked_align_up(backing_bytes, alignment, stride) ||
        !resource_detail::checked_multiply(stride, count - 1, prefix) ||
        !resource_detail::checked_add(prefix, backing_bytes,
                                      out.backing_bytes) ||
        !resource_detail::checked_multiply(virtual_bytes, count,
                                           out.virtual_bytes) ||
        !resource_detail::checked_multiply(committed_bytes, count,
                                           out.committed_bytes) ||
        !resource_detail::checked_multiply(metadata_bytes, count,
                                           out.metadata_bytes) ||
        !resource_detail::checked_multiply(stack_bytes, count,
                                           out.stack_bytes) ||
        !resource_detail::checked_multiply(object_count, count,
                                           out.object_count) ||
        !resource_detail::checked_multiply(slot_count, count, out.slot_count) ||
        !resource_detail::checked_multiply(internal_kernel_handles, count,
                                           out.internal_kernel_handles) ||
        !resource_detail::checked_multiply(external_kernel_admissions, count,
                                           out.external_kernel_admissions))
      return unexpected{resource_errc::arithmetic_overflow};
    return out;
  }

  constexpr bool operator==(const resource_requirements&) const noexcept =
      default;
};

enum class resource_capability : uint32_t {
  virtual_memory = 1u << 0,
  committed_memory = 1u << 1,
  stack_memory = 1u << 2,
  internal_kernel_handles = 1u << 3,
  external_kernel_admission = 1u << 4,
};

struct resource_capabilities {
  uint32_t mask{};
  size_t maximum_alignment{1};

  [[nodiscard]] static constexpr resource_capabilities all(
      size_t maximum_alignment = resource_detail::max_size / 2 + 1) noexcept {
    return {static_cast<uint32_t>(resource_capability::virtual_memory) |
                static_cast<uint32_t>(resource_capability::committed_memory) |
                static_cast<uint32_t>(resource_capability::stack_memory) |
                static_cast<uint32_t>(
                    resource_capability::internal_kernel_handles) |
                static_cast<uint32_t>(
                    resource_capability::external_kernel_admission),
            maximum_alignment};
  }

  [[nodiscard]] constexpr bool supports(
      resource_capability value) const noexcept {
    return (mask & static_cast<uint32_t>(value)) != 0;
  }

  [[nodiscard]] constexpr expected<void, resource_errc> validate(
      const resource_requirements& requirements) const noexcept {
    auto valid = requirements.validate();
    if (!valid) return unexpected{valid.error()};
    if (!resource_detail::valid_alignment(maximum_alignment) ||
        requirements.alignment > maximum_alignment)
      return unexpected{resource_errc::unsupported_resource};
    if ((requirements.virtual_bytes != 0 &&
         !supports(resource_capability::virtual_memory)) ||
        (requirements.committed_bytes != 0 &&
         !supports(resource_capability::committed_memory)) ||
        (requirements.stack_bytes != 0 &&
         !supports(resource_capability::stack_memory)) ||
        (requirements.internal_kernel_handles != 0 &&
         !supports(resource_capability::internal_kernel_handles)) ||
        (requirements.external_kernel_admissions != 0 &&
         !supports(resource_capability::external_kernel_admission)))
      return unexpected{resource_errc::unsupported_resource};
    return {};
  }
};

template <class Tag = void>
class borrowed_region {
  byte* data_{};
  size_t size_{};
  size_t alignment_{1};
  resource_provenance provenance_{};

  constexpr borrowed_region(byte* data, size_t size, size_t alignment,
                            resource_provenance provenance) noexcept
      : data_{data},
        size_{size},
        alignment_{alignment},
        provenance_{provenance} {}

 public:
  constexpr borrowed_region() noexcept = default;

  [[nodiscard]] static constexpr expected<borrowed_region, resource_errc>
  try_make(void* data, size_t size, size_t alignment = 1,
           resource_provenance provenance = {}) noexcept {
    if (!resource_detail::valid_alignment(alignment))
      return unexpected{resource_errc::invalid_alignment};
    if (size != 0 && data == nullptr)
      return unexpected{resource_errc::invalid_region};
    auto address = reinterpret_cast<uintptr_t>(data);
    if ((address & (alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_alignment};
    size_t ignored{};
    if (!resource_detail::checked_add(static_cast<size_t>(address), size,
                                      ignored))
      return unexpected{resource_errc::arithmetic_overflow};
    return borrowed_region{static_cast<byte*>(data), size, alignment,
                           provenance};
  }

  [[nodiscard]] constexpr byte* data() const noexcept { return data_; }
  [[nodiscard]] constexpr size_t size() const noexcept { return size_; }
  [[nodiscard]] constexpr size_t alignment() const noexcept {
    return alignment_;
  }
  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return provenance_;
  }
  [[nodiscard]] constexpr bool empty() const noexcept { return size_ == 0; }

  [[nodiscard]] constexpr expected<borrowed_region, resource_errc>
  try_subregion(size_t offset, size_t size,
                size_t alignment = 1) const noexcept {
    if (!resource_detail::valid_alignment(alignment))
      return unexpected{resource_errc::invalid_alignment};
    size_t end{};
    if (!resource_detail::checked_add(offset, size, end))
      return unexpected{resource_errc::arithmetic_overflow};
    if (end > size_) return unexpected{resource_errc::insufficient_bytes};
    byte* child = data_;
    if (offset != 0) child += offset;
    return try_make(child, size, alignment, provenance_);
  }

  constexpr bool operator==(const borrowed_region&) const noexcept = default;
};

template <class Tag>
[[nodiscard]] constexpr expected<void, resource_errc>
validate_non_overlapping_regions(const borrowed_region<Tag>* regions,
                                 size_t count) noexcept {
  if (count != 0 && regions == nullptr)
    return unexpected{resource_errc::invalid_region};
  for (size_t i = 0; i < count; ++i) {
    if (regions[i].empty()) continue;
    auto lhs_begin = reinterpret_cast<uintptr_t>(regions[i].data());
    size_t lhs_end{};
    if (!resource_detail::checked_add(static_cast<size_t>(lhs_begin),
                                      regions[i].size(), lhs_end))
      return unexpected{resource_errc::arithmetic_overflow};
    for (size_t j = i + 1; j < count; ++j) {
      if (regions[j].empty()) continue;
      auto rhs_begin = reinterpret_cast<uintptr_t>(regions[j].data());
      size_t rhs_end{};
      if (!resource_detail::checked_add(static_cast<size_t>(rhs_begin),
                                        regions[j].size(), rhs_end))
        return unexpected{resource_errc::arithmetic_overflow};
      if (static_cast<size_t>(lhs_begin) < rhs_end &&
          static_cast<size_t>(rhs_begin) < lhs_end)
        return unexpected{resource_errc::region_overlap};
    }
  }
  return {};
}

struct resource_layout_entry {
  uint32_t id{};
  resource_memory_kind kind{resource_memory_kind::metadata};
  size_t offset{};
  size_t bytes{};
  size_t alignment{1};
  resource_bound bound{resource_bound::exact};
  resource_provenance provenance{};

  constexpr bool operator==(const resource_layout_entry&) const noexcept =
      default;
};

template <class Tag, size_t MaximumEntries>
class prepared_resource_layout;

template <size_t MaximumEntries>
class resource_layout {
  resource_layout_entry entries_[MaximumEntries == 0 ? 1 : MaximumEntries]{};
  size_t count_{};
  resource_requirements requirements_{};

  [[nodiscard]] static constexpr resource_requirements entry_requirements(
      resource_memory_kind kind, size_t bytes, size_t alignment,
      resource_bound bound) noexcept {
    resource_requirements out{};
    out.backing_bytes = bytes;
    out.alignment = alignment;
    out.bound = bound;
    switch (kind) {
      case resource_memory_kind::virtual_address:
        out.virtual_bytes = bytes;
        break;
      case resource_memory_kind::committed:
        out.committed_bytes = bytes;
        break;
      case resource_memory_kind::metadata:
        out.metadata_bytes = bytes;
        break;
      case resource_memory_kind::stack:
        out.stack_bytes = bytes;
        break;
      case resource_memory_kind::aggregate:
        break;
    }
    return out;
  }

 public:
  constexpr resource_layout() noexcept = default;

  [[nodiscard]] constexpr expected<size_t, resource_errc> try_append(
      uint32_t id, resource_memory_kind kind, size_t bytes, size_t alignment,
      resource_bound bound = resource_bound::exact,
      resource_provenance provenance = {}) noexcept {
    if (count_ == MaximumEntries)
      return unexpected{resource_errc::layout_capacity_exhausted};
    if (!resource_detail::valid_alignment(alignment))
      return unexpected{resource_errc::invalid_alignment};
    if (kind != resource_memory_kind::virtual_address &&
        kind != resource_memory_kind::committed &&
        kind != resource_memory_kind::metadata &&
        kind != resource_memory_kind::stack &&
        kind != resource_memory_kind::aggregate)
      return unexpected{resource_errc::unsupported_resource};
    if (kind == resource_memory_kind::aggregate)
      return unexpected{resource_errc::policy_mismatch};
    if (bound != resource_bound::exact &&
        bound != resource_bound::conservative_upper_bound)
      return unexpected{resource_errc::unsupported_resource};
    for (size_t i = 0; i < count_; ++i)
      if (entries_[i].id == id)
        return unexpected{resource_errc::duplicate_resource_id};

    auto delta = entry_requirements(kind, bytes, alignment, bound);
    auto composed = requirements_.try_compose(delta);
    if (!composed) return unexpected{composed.error()};
    size_t offset{};
    if (!resource_detail::checked_align_up(requirements_.backing_bytes,
                                           alignment, offset))
      return unexpected{resource_errc::arithmetic_overflow};

    auto index = count_;
    entries_[index] = {id, kind, offset, bytes, alignment, bound, provenance};
    requirements_ = *composed;
    ++count_;
    return index;
  }

  // Append one already-composed component as a stable logical segment. Unlike
  // try_append(), this preserves the component's complete memory-kind and
  // object/admission accounting instead of attributing all backing to one
  // leaf kind. The prepared layout still exposes one exact child region.
  [[nodiscard]] constexpr expected<size_t, resource_errc> try_append_subplan(
      uint32_t id, const resource_requirements& requirements,
      resource_provenance provenance = {}) noexcept {
    if (count_ == MaximumEntries)
      return unexpected{resource_errc::layout_capacity_exhausted};
    auto valid = requirements.validate();
    if (!valid) return unexpected{valid.error()};
    for (size_t i = 0; i < count_; ++i)
      if (entries_[i].id == id)
        return unexpected{resource_errc::duplicate_resource_id};

    size_t offset{};
    if (!resource_detail::checked_align_up(
            requirements_.backing_bytes, requirements.alignment, offset))
      return unexpected{resource_errc::arithmetic_overflow};
    auto composed = requirements_.try_compose(requirements);
    if (!composed) return unexpected{composed.error()};

    auto index = count_;
    entries_[index] = {id,
                       resource_memory_kind::aggregate,
                       offset,
                       requirements.backing_bytes,
                       requirements.alignment,
                       requirements.bound,
                       provenance};
    requirements_ = *composed;
    ++count_;
    return index;
  }

  [[nodiscard]] constexpr size_t size() const noexcept { return count_; }
  [[nodiscard]] static constexpr size_t capacity() noexcept {
    return MaximumEntries;
  }
  [[nodiscard]] constexpr bool empty() const noexcept { return count_ == 0; }
  [[nodiscard]] constexpr const resource_layout_entry& operator[](
      size_t index) const noexcept {
    if (index >= count_) trap();
    return entries_[index];
  }
  [[nodiscard]] constexpr const resource_requirements& requirements()
      const noexcept {
    return requirements_;
  }

  [[nodiscard]] constexpr expected<void, resource_errc> try_add_counts(
      size_t objects, size_t slots, size_t internal_kernel_handles,
      size_t external_kernel_admissions,
      resource_bound bound = resource_bound::exact) noexcept {
    if (bound != resource_bound::exact &&
        bound != resource_bound::conservative_upper_bound)
      return unexpected{resource_errc::unsupported_resource};
    resource_requirements delta{};
    delta.object_count = objects;
    delta.slot_count = slots;
    delta.internal_kernel_handles = internal_kernel_handles;
    delta.external_kernel_admissions = external_kernel_admissions;
    delta.bound = bound;
    auto composed = requirements_.try_compose(delta);
    if (!composed) return unexpected{composed.error()};
    requirements_ = *composed;
    return {};
  }

  template <class Tag>
  [[nodiscard]] constexpr expected<
      prepared_resource_layout<Tag, MaximumEntries>, resource_errc>
  try_bind(borrowed_region<Tag> region) const noexcept;
};

template <class Tag, size_t MaximumEntries>
class prepared_resource_layout {
  borrowed_region<Tag> regions_[MaximumEntries == 0 ? 1 : MaximumEntries]{};
  size_t count_{};
  size_t unused_bytes_{};
  resource_bound bound_{resource_bound::exact};

  friend class resource_layout<MaximumEntries>;

 public:
  constexpr prepared_resource_layout() noexcept = default;

  [[nodiscard]] constexpr size_t size() const noexcept { return count_; }
  [[nodiscard]] constexpr size_t unused_bytes() const noexcept {
    return unused_bytes_;
  }
  [[nodiscard]] constexpr resource_bound bound() const noexcept {
    return bound_;
  }
  [[nodiscard]] constexpr const borrowed_region<Tag>& operator[](
      size_t index) const noexcept {
    if (index >= count_) trap();
    return regions_[index];
  }
};

template <size_t MaximumEntries>
template <class Tag>
constexpr expected<prepared_resource_layout<Tag, MaximumEntries>, resource_errc>
resource_layout<MaximumEntries>::try_bind(
    borrowed_region<Tag> region) const noexcept {
  if (region.size() < requirements_.backing_bytes)
    return unexpected{resource_errc::insufficient_bytes};
  if (region.alignment() < requirements_.alignment)
    return unexpected{resource_errc::invalid_alignment};

  prepared_resource_layout<Tag, MaximumEntries> out{};
  out.count_ = count_;
  out.unused_bytes_ = region.size() - requirements_.backing_bytes;
  out.bound_ = requirements_.bound;
  for (size_t i = 0; i < count_; ++i) {
    if (entries_[i].provenance.value != 0 &&
        entries_[i].provenance != region.provenance())
      return unexpected{resource_errc::provenance_mismatch};
    auto child = region.try_subregion(entries_[i].offset, entries_[i].bytes,
                                      entries_[i].alignment);
    if (!child) return unexpected{child.error()};
    out.regions_[i] = *child;
  }
  return out;
}

template <class Tag>
[[nodiscard]] constexpr expected<borrowed_region<Tag>, resource_errc>
one_byte_short(borrowed_region<Tag> region) noexcept {
  if (region.size() == 0) return unexpected{resource_errc::insufficient_bytes};
  return region.try_subregion(0, region.size() - 1, region.alignment());
}

[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
one_slot_short(resource_requirements requirements) noexcept {
  if (requirements.slot_count == 0)
    return unexpected{resource_errc::insufficient_slots};
  --requirements.slot_count;
  return requirements;
}

}  // namespace ogi
