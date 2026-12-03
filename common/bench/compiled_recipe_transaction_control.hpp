#pragma once

#include <ogi/expected.hpp>
#include <ogi/index_sequence.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>

namespace ogi::experimental::motif_transaction_control {

enum class compiled_recipe_transaction_errc : uint8_t {
  none,
  arithmetic_overflow,
  invalid_state,
  insufficient_storage,
  misaligned_storage,
};

struct compiled_recipe_transaction_layout {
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

namespace compiled_recipe_transaction_detail {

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

}  // namespace compiled_recipe_transaction_detail

// A caller-owned, allocator-agnostic lifetime transaction over borrowed
// contiguous storage. Construction is an advanced contract: one noexcept
// closure must establish every declared object lifetime before returning. The
// transaction then publishes one active-state commit and owns exact reverse
// destruction. The caller owns allocation, storage lifetime, exclusivity,
// provenance, and synchronization.
template <class... Groups>
class compiled_recipe_transaction {
 public:
  static constexpr size_t group_count = sizeof...(Groups);

  template <size_t Index>
  using group_type = typename compiled_recipe_transaction_detail::group_at<
      Index, Groups...>::type;

  template <size_t Index>
  using group_value_type =
      typename compiled_recipe_transaction_detail::group_traits<
          group_type<Index>>::value_type;

 private:
  static constexpr size_t stored_group_count = group_count == 0 ? 1 : group_count;

  struct compiled_layout {
    compiled_recipe_transaction_layout value{};
    compiled_recipe_transaction_errc error{
        compiled_recipe_transaction_errc::none};
    size_t offsets[stored_group_count]{};
    size_t prefixes[stored_group_count]{};
    bool valid{};
  };

  template <class Group>
  static constexpr void compile_group(compiled_layout& out, size_t index,
                                      size_t& cursor) noexcept {
    if (!out.valid) return;
    using traits = compiled_recipe_transaction_detail::group_traits<Group>;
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
      out.error = compiled_recipe_transaction_errc::arithmetic_overflow;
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
  size_t generation_{1};
  bool bound_{};
  bool active_{};

  void invalidate_generation() noexcept {
    ++generation_;
    if (generation_ == 0) ++generation_;
  }

  template <size_t Index>
  void destroy_group_reverse() noexcept {
    using value_type = group_value_type<Index>;
    static_assert(noexcept(static_cast<value_type*>(nullptr)->~value_type()),
                  "compiled recipe transaction destructors must be noexcept");
    if constexpr (!is_trivially_destructible_v<value_type>) {
      auto* values = reinterpret_cast<value_type*>(
          base_ + compiled_.offsets[Index]);
      auto count = group_capacity<Index>();
      while (count != 0) values[--count].~value_type();
    }
    if constexpr (Index != 0) destroy_group_reverse<Index - 1>();
  }

  void destroy_active() noexcept {
    if (!active_) return;
    if constexpr (compiled_.valid && group_count != 0)
      destroy_group_reverse<group_count - 1>();
    active_ = false;
  }

  void clear_bound_state() noexcept {
    base_ = nullptr;
    bound_ = false;
    active_ = false;
    invalidate_generation();
  }

  void cleanup_bound() noexcept {
    if (!bound_) return;
    destroy_active();
    clear_bound_state();
  }

  void transfer_from(compiled_recipe_transaction& other) noexcept {
    base_ = other.base_;
    bound_ = other.bound_;
    active_ = other.active_;
    other.base_ = nullptr;
    other.bound_ = false;
    other.active_ = false;
    other.invalidate_generation();
  }

 public:
  class construction_access {
    friend class compiled_recipe_transaction;

    byte* base_{};

    constexpr explicit construction_access(byte* base) noexcept : base_{base} {}

   public:
    construction_access() = delete;

    template <size_t Index>
    [[nodiscard]] group_value_type<Index>* data() const noexcept {
      static_assert(Index < group_count,
                    "compiled recipe transaction index is out of range");
      if constexpr (group_capacity<Index>() == 0) {
        return nullptr;
      } else {
        return reinterpret_cast<group_value_type<Index>*>(
            base_ + compiled_.offsets[Index]);
      }
    }
  };

  template <size_t Index>
  class group_view {
    friend class compiled_recipe_transaction;

    compiled_recipe_transaction* owner_{};
    size_t generation_{};

    constexpr explicit group_view(compiled_recipe_transaction& owner) noexcept
        : owner_{&owner}, generation_{owner.generation_} {}

    [[nodiscard]] bool owner_matches() const noexcept {
      return owner_ != nullptr && owner_->bound_ && owner_->active_ &&
             generation_ == owner_->generation_;
    }

   public:
    using value_type = group_value_type<Index>;

    constexpr group_view() noexcept = default;

    [[nodiscard]] explicit operator bool() const noexcept {
      return owner_matches();
    }

    [[nodiscard]] size_t size() const noexcept {
      return owner_matches() ? group_capacity<Index>() : 0;
    }

    [[nodiscard]] value_type* data() const noexcept {
      if (!owner_matches()) return nullptr;
      if constexpr (group_capacity<Index>() == 0) {
        return nullptr;
      } else {
        return reinterpret_cast<value_type*>(
            owner_->base_ + compiled_.offsets[Index]);
      }
    }

    [[nodiscard]] value_type* operator[](size_t index) const noexcept {
      auto count = size();
      return index < count ? data() + index : nullptr;
    }
  };

  constexpr compiled_recipe_transaction() noexcept = default;
  compiled_recipe_transaction(const compiled_recipe_transaction&) = delete;
  compiled_recipe_transaction& operator=(const compiled_recipe_transaction&) =
      delete;

  compiled_recipe_transaction(compiled_recipe_transaction&& other) noexcept {
    transfer_from(other);
  }

  compiled_recipe_transaction& operator=(
      compiled_recipe_transaction&& other) noexcept {
    if (this == &other) return *this;
    cleanup_bound();
    if (!bound_) invalidate_generation();
    transfer_from(other);
    return *this;
  }

  ~compiled_recipe_transaction() noexcept { cleanup_bound(); }

  [[nodiscard]] static constexpr expected<compiled_recipe_transaction_layout,
                                          compiled_recipe_transaction_errc>
  describe() noexcept {
    if (!compiled_.valid) return unexpected{compiled_.error};
    return compiled_.value;
  }

  template <size_t Index>
  [[nodiscard]] static constexpr size_t group_offset() noexcept {
    static_assert(Index < group_count,
                  "compiled recipe transaction index is out of range");
    return compiled_.offsets[Index];
  }

  template <size_t Index>
  [[nodiscard]] static constexpr size_t group_prefix() noexcept {
    static_assert(Index < group_count,
                  "compiled recipe transaction index is out of range");
    return compiled_.prefixes[Index];
  }

  template <size_t Index>
  [[nodiscard]] static constexpr size_t group_capacity() noexcept {
    static_assert(Index < group_count,
                  "compiled recipe transaction index is out of range");
    return compiled_recipe_transaction_detail::group_traits<
        group_type<Index>>::count;
  }

  template <class Tag>
  [[nodiscard]] expected<void, compiled_recipe_transaction_errc> try_bind(
      borrowed_region<Tag> storage) noexcept {
    if (bound_) return unexpected{compiled_recipe_transaction_errc::invalid_state};
    if (!compiled_.valid) return unexpected{compiled_.error};
    if (storage.size() < compiled_.value.required_bytes)
      return unexpected{
          compiled_recipe_transaction_errc::insufficient_storage};
    if (compiled_.value.required_bytes != 0) {
      auto address = reinterpret_cast<uintptr_t>(storage.data());
      if ((address & (compiled_.value.alignment - 1)) != 0)
        return unexpected{
            compiled_recipe_transaction_errc::misaligned_storage};
    }
    base_ = storage.data();
    bound_ = true;
    active_ = false;
    return {};
  }

  template <class Factory>
  [[nodiscard]] expected<void, compiled_recipe_transaction_errc> try_construct(
      Factory&& factory) noexcept {
    static_assert(
        is_nothrow_invocable_r_v<void, Factory&, construction_access>,
        "compiled recipe transaction closure must accept construction_access "
        "and be noexcept");
    if (!bound_ || active_)
      return unexpected{compiled_recipe_transaction_errc::invalid_state};
    factory(construction_access{base_});
    active_ = true;
    return {};
  }

  template <size_t Index>
  [[nodiscard]] expected<group_view<Index>, compiled_recipe_transaction_errc>
  try_view() noexcept {
    static_assert(Index < group_count,
                  "compiled recipe transaction index is out of range");
    if (!bound_ || !active_)
      return unexpected{compiled_recipe_transaction_errc::invalid_state};
    return group_view<Index>{*this};
  }

  [[nodiscard]] expected<void, compiled_recipe_transaction_errc> try_recycle()
      noexcept {
    if (!bound_ || !active_)
      return unexpected{compiled_recipe_transaction_errc::invalid_state};
    destroy_active();
    invalidate_generation();
    return {};
  }

  [[nodiscard]] expected<void, compiled_recipe_transaction_errc> try_unbind()
      noexcept {
    if (!bound_)
      return unexpected{compiled_recipe_transaction_errc::invalid_state};
    destroy_active();
    clear_bound_state();
    return {};
  }

  [[nodiscard]] bool bound() const noexcept { return bound_; }
  [[nodiscard]] bool active() const noexcept { return bound_ && active_; }
  [[nodiscard]] size_t constructed_size() const noexcept {
    return active() ? compiled_.value.object_count : 0;
  }
  [[nodiscard]] byte* data() const noexcept { return bound_ ? base_ : nullptr; }
};

}  // namespace ogi::experimental::motif_transaction_control
