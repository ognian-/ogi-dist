#pragma once

#include <ogi/expected.hpp>
#include <ogi/index_sequence.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>

namespace ogi::experimental::recipe_transaction_control {

enum class compiled_group_phase_errc : uint8_t {
  none,
  arithmetic_overflow,
  invalid_state,
  insufficient_storage,
  misaligned_storage,
  construction_out_of_order,
  group_capacity_exhausted,
};

struct compiled_group_phase_layout {
  size_t group_count{};
  size_t object_count{};
  size_t object_bytes{};
  size_t required_bytes{};
  size_t alignment_padding_bytes{};
  size_t alignment{1};
};

template <class T, size_t Count>
struct storage_phase_group {
  using value_type = T;
  static constexpr size_t count = Count;
};

namespace compiled_group_phase_detail {

template <size_t Index, class... Items>
struct group_at;

template <size_t Index, class Head, class... Tail>
struct group_at<Index, Head, Tail...> : group_at<Index - 1, Tail...> {};

template <class Head, class... Tail>
struct group_at<0, Head, Tail...> {
  using type = Head;
};

template <class Group>
struct group_traits;

template <class T, size_t Count>
struct group_traits<storage_phase_group<T, Count>> {
  using value_type = T;
  static constexpr size_t count = Count;
};

}  // namespace compiled_group_phase_detail

// A caller-owned heterogeneous lifetime program over borrowed contiguous
// storage. The caller owns allocation, storage lifetime, exclusivity,
// provenance, and synchronization. A construction factory is an advanced
// contract: for each noexcept call it must establish exactly count value_type
// lifetimes in the supplied typed range and leave those lifetimes active. The
// phase invokes it and commits once per successful non-empty batch, then owns
// reverse destruction.
template <class... Groups>
class compiled_group_phase {
 public:
  static constexpr size_t group_count = sizeof...(Groups);

  template <size_t Index>
  using group_type =
      typename compiled_group_phase_detail::group_at<Index, Groups...>::type;

  template <size_t Index>
  using group_value_type = typename compiled_group_phase_detail::group_traits<
      group_type<Index>>::value_type;

 private:
  static constexpr size_t stored_group_count = group_count == 0 ? 1 : group_count;

  struct compiled_layout {
    compiled_group_phase_layout value{};
    compiled_group_phase_errc error{compiled_group_phase_errc::none};
    size_t offsets[stored_group_count]{};
    size_t prefixes[stored_group_count]{};
    bool valid{};
  };

  template <class Group>
  static constexpr void compile_group(compiled_layout& out, size_t index,
                                      size_t& cursor) noexcept {
    if (!out.valid) return;
    using traits = compiled_group_phase_detail::group_traits<Group>;
    using value_type = typename traits::value_type;
    constexpr size_t count = traits::count;
    out.offsets[index] = cursor;
    out.prefixes[index] = out.value.object_count;
    if constexpr (count == 0) return;

    constexpr size_t alignment = alignof(value_type);
    size_t aligned{};
    size_t bytes{};
    size_t next{};
    size_t next_objects{};
    size_t next_object_bytes{};
    if (!resource_detail::checked_align_up(cursor, alignment, aligned) ||
        !resource_detail::checked_multiply(sizeof(value_type), count, bytes) ||
        !resource_detail::checked_add(aligned, bytes, next) ||
        !resource_detail::checked_add(out.value.object_count, count,
                                      next_objects) ||
        !resource_detail::checked_add(out.value.object_bytes, bytes,
                                      next_object_bytes)) {
      out.valid = false;
      out.error = compiled_group_phase_errc::arithmetic_overflow;
      return;
    }
    out.offsets[index] = aligned;
    out.value.object_count = next_objects;
    out.value.object_bytes = next_object_bytes;
    if (alignment > out.value.alignment) out.value.alignment = alignment;
    cursor = next;
  }

  static constexpr compiled_layout compile_layout() noexcept {
    compiled_layout out{};
    out.valid = true;
    out.value.group_count = group_count;
    size_t cursor = 0;
    size_t index = 0;
    (compile_group<Groups>(out, index++, cursor), ...);
    if (!out.valid) return out;
    out.value.required_bytes = cursor;
    out.value.alignment_padding_bytes = cursor - out.value.object_bytes;
    return out;
  }

  static inline constexpr compiled_layout compiled_ = compile_layout();

  byte* base_{};
  size_t constructed_{};
  size_t generation_{1};
  bool bound_{};

  void invalidate_generation() noexcept {
    ++generation_;
    if (generation_ == 0) ++generation_;
  }

  template <size_t Index>
  [[nodiscard]] size_t constructed_in_unchecked() const noexcept {
    constexpr auto prefix = compiled_.prefixes[Index];
    constexpr auto capacity =
        compiled_group_phase_detail::group_traits<group_type<Index>>::count;
    if (constructed_ <= prefix) return 0;
    auto count = constructed_ - prefix;
    return count < capacity ? count : capacity;
  }

  template <size_t Index>
  void destroy_group_reverse() noexcept {
    using value_type = group_value_type<Index>;
    static_assert(noexcept(static_cast<value_type*>(nullptr)->~value_type()),
                  "compiled group phase destructors must be noexcept");
    if constexpr (!is_trivially_destructible_v<value_type>) {
      auto count = constructed_in_unchecked<Index>();
      auto* values = reinterpret_cast<value_type*>(
          base_ + compiled_.offsets[Index]);
      while (count != 0) values[--count].~value_type();
    }
    if constexpr (Index != 0) destroy_group_reverse<Index - 1>();
  }

  void destroy_constructed_reverse() noexcept {
    if (constructed_ == 0) return;
    if constexpr (group_count != 0)
      destroy_group_reverse<group_count - 1>();
    constructed_ = 0;
  }

  void clear_bound_state() noexcept {
    base_ = nullptr;
    constructed_ = 0;
    bound_ = false;
    invalidate_generation();
  }

  void cleanup_bound() noexcept {
    if (!bound_) return;
    destroy_constructed_reverse();
    clear_bound_state();
  }

  void transfer_from(compiled_group_phase& other) noexcept {
    base_ = other.base_;
    constructed_ = other.constructed_;
    bound_ = other.bound_;
    other.base_ = nullptr;
    other.constructed_ = 0;
    other.bound_ = false;
    other.invalidate_generation();
  }

  template <size_t Index, class Factory>
  [[nodiscard]] expected<group_value_type<Index>*, compiled_group_phase_errc>
  construct_batch(size_t count, Factory& factory) noexcept {
    using value_type = group_value_type<Index>;
    static_assert(
        is_nothrow_invocable_r_v<void, Factory&, value_type*, size_t, size_t>,
        "compiled group phase factories must accept (T*, count, first) noexcept");
    static_assert(noexcept(static_cast<value_type*>(nullptr)->~value_type()),
                  "compiled group phase destructors must be noexcept");
    if (!bound_) return unexpected{compiled_group_phase_errc::invalid_state};
    constexpr auto prefix = compiled_.prefixes[Index];
    constexpr auto capacity = group_capacity<Index>();
    if (constructed_ < prefix)
      return unexpected{compiled_group_phase_errc::construction_out_of_order};
    auto local = constructed_ - prefix;
    if (local > capacity || count > capacity - local)
      return unexpected{compiled_group_phase_errc::group_capacity_exhausted};
    value_type* destination = nullptr;
    if constexpr (capacity != 0)
      destination = reinterpret_cast<value_type*>(
                        base_ + compiled_.offsets[Index]) +
                    local;
    if (count != 0) factory(destination, count, local);
    constructed_ += count;
    return destination;
  }

 public:
  template <size_t Index>
  class group_view {
    friend class compiled_group_phase;

    compiled_group_phase* owner_{};
    size_t generation_{};

    constexpr explicit group_view(compiled_group_phase& owner) noexcept
        : owner_{&owner}, generation_{owner.generation_} {}

    [[nodiscard]] bool owner_matches() const noexcept {
      return owner_ != nullptr && owner_->bound_ &&
             generation_ == owner_->generation_;
    }

   public:
    using value_type = group_value_type<Index>;

    constexpr group_view() noexcept = default;

    [[nodiscard]] explicit operator bool() const noexcept {
      return owner_matches();
    }

    [[nodiscard]] size_t size() const noexcept {
      return owner_matches() ? owner_->template constructed_in_unchecked<Index>()
                             : 0;
    }

    [[nodiscard]] value_type* data() const noexcept {
      if (!owner_matches() ||
          owner_->template constructed_in_unchecked<Index>() == 0)
        return nullptr;
      return reinterpret_cast<value_type*>(
          owner_->base_ + compiled_.offsets[Index]);
    }

    [[nodiscard]] value_type* operator[](size_t index) const noexcept {
      auto count = size();
      return index < count ? data() + index : nullptr;
    }
  };

  constexpr compiled_group_phase() noexcept = default;
  compiled_group_phase(const compiled_group_phase&) = delete;
  compiled_group_phase& operator=(const compiled_group_phase&) = delete;

  compiled_group_phase(compiled_group_phase&& other) noexcept {
    transfer_from(other);
  }

  compiled_group_phase& operator=(compiled_group_phase&& other) noexcept {
    if (this == &other) return *this;
    cleanup_bound();
    invalidate_generation();
    transfer_from(other);
    return *this;
  }

  ~compiled_group_phase() noexcept { cleanup_bound(); }

  [[nodiscard]] static constexpr expected<compiled_group_phase_layout,
                                          compiled_group_phase_errc>
  describe() noexcept {
    if (!compiled_.valid) return unexpected{compiled_.error};
    return compiled_.value;
  }

  template <size_t Index>
  [[nodiscard]] static constexpr size_t group_offset() noexcept {
    static_assert(Index < group_count,
                  "compiled group phase index is out of range");
    return compiled_.offsets[Index];
  }

  template <size_t Index>
  [[nodiscard]] static constexpr size_t group_prefix() noexcept {
    static_assert(Index < group_count,
                  "compiled group phase index is out of range");
    return compiled_.prefixes[Index];
  }

  template <size_t Index>
  [[nodiscard]] static constexpr size_t group_capacity() noexcept {
    static_assert(Index < group_count,
                  "compiled group phase index is out of range");
    return compiled_group_phase_detail::group_traits<group_type<Index>>::count;
  }

  template <class Tag>
  [[nodiscard]] expected<void, compiled_group_phase_errc> try_bind(
      borrowed_region<Tag> storage) noexcept {
    if (bound_) return unexpected{compiled_group_phase_errc::invalid_state};
    if (!compiled_.valid) return unexpected{compiled_.error};
    if (storage.size() < compiled_.value.required_bytes)
      return unexpected{compiled_group_phase_errc::insufficient_storage};
    if (compiled_.value.required_bytes != 0) {
      auto address = reinterpret_cast<uintptr_t>(storage.data());
      if ((address & (compiled_.value.alignment - 1)) != 0)
        return unexpected{compiled_group_phase_errc::misaligned_storage};
    }
    base_ = storage.data();
    constructed_ = 0;
    bound_ = true;
    return {};
  }

  template <size_t Index, class Factory>
  [[nodiscard]] expected<group_value_type<Index>*, compiled_group_phase_errc>
  try_construct_group(Factory&& factory) noexcept {
    static_assert(Index < group_count,
                  "compiled group phase index is out of range");
    constexpr auto capacity = group_capacity<Index>();
    return construct_batch<Index>(capacity, factory);
  }

  template <size_t Index, class Factory>
  [[nodiscard]] expected<group_value_type<Index>*, compiled_group_phase_errc>
  try_construct_batch(size_t count, Factory&& factory) noexcept {
    static_assert(Index < group_count,
                  "compiled group phase index is out of range");
    return construct_batch<Index>(count, factory);
  }

  template <size_t Index>
  [[nodiscard]] expected<group_view<Index>, compiled_group_phase_errc> try_view()
      noexcept {
    static_assert(Index < group_count,
                  "compiled group phase index is out of range");
    if (!bound_) return unexpected{compiled_group_phase_errc::invalid_state};
    return group_view<Index>{*this};
  }

  [[nodiscard]] expected<void, compiled_group_phase_errc> try_recycle() noexcept {
    if (!bound_) return unexpected{compiled_group_phase_errc::invalid_state};
    destroy_constructed_reverse();
    invalidate_generation();
    return {};
  }

  [[nodiscard]] expected<void, compiled_group_phase_errc> try_unbind() noexcept {
    if (!bound_) return unexpected{compiled_group_phase_errc::invalid_state};
    destroy_constructed_reverse();
    clear_bound_state();
    return {};
  }

  [[nodiscard]] bool bound() const noexcept { return bound_; }
  [[nodiscard]] size_t constructed_size() const noexcept { return constructed_; }

  template <size_t Index>
  [[nodiscard]] size_t constructed_in() const noexcept {
    static_assert(Index < group_count,
                  "compiled group phase index is out of range");
    return bound_ ? constructed_in_unchecked<Index>() : 0;
  }

  [[nodiscard]] byte* data() const noexcept { return bound_ ? base_ : nullptr; }
};

}  // namespace ogi::experimental::recipe_transaction_control
