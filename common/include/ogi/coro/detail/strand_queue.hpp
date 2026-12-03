#pragma once

#include <coroutine>

#include <ogi/expected.hpp>
#include <ogi/mpsc_queue.hpp>
#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>

namespace ogi::detail {

template <unsigned CapShift>
struct strand_queue_storage_tag {};

template <unsigned CapShift = 12>
class strand_queue {
  using handle_type = std::coroutine_handle<>;
  using lane_type = mpsc_queue<handle_type, CapShift>;

  lane_type lane_;

 public:
  struct prepared_storage {
    typename lane_type::prepared_storage lane{};
  };

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements() noexcept {
    return lane_type::requirements();
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(
      borrowed_region<strand_queue_storage_tag<CapShift>> region) noexcept {
    using lane_tag = mpsc_queue_storage_tag<handle_type, CapShift>;
    auto tagged = borrowed_region<lane_tag>::try_make(
        region.data(), region.size(), region.alignment(), region.provenance());
    if (!tagged) return unexpected{tagged.error()};
    auto prepared = lane_type::try_prepare(*tagged);
    if (!prepared) return unexpected{prepared.error()};
    return prepared_storage{*prepared};
  }

  explicit strand_queue(prepared_storage prepared) noexcept
      : lane_{prepared.lane} {}

  [[nodiscard]] expected<void, resource_errc> try_admit(
      handle_type handle) noexcept {
    return lane_.try_push_result(handle);
  }
  bool try_push(handle_type handle) noexcept {
    return static_cast<bool>(try_admit(handle));
  }
  bool try_pop(handle_type& handle) noexcept { return lane_.try_pop(handle); }
  bool empty() const noexcept { return lane_.empty(); }
  uint32_t capacity_epoch() const noexcept { return lane_.capacity_epoch(); }
  void wait_capacity_change(uint32_t epoch) noexcept {
    lane_.wait_capacity_change(epoch);
  }
  void notify_capacity_waiters() noexcept { lane_.notify_capacity_waiters(); }
  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return lane_.snapshot();
  }
  [[nodiscard]] resource_provenance provenance() const noexcept {
    return lane_.provenance();
  }
};

template <unsigned CapShift = 12>
class owned_strand_queue {
  using handle_type = std::coroutine_handle<>;
  owned_mpsc_queue<handle_type, CapShift> lane_;

 public:
  owned_strand_queue() noexcept = default;

  [[nodiscard]] expected<void, resource_errc> try_admit(
      handle_type handle) noexcept {
    return lane_.try_push_result(handle);
  }
  bool try_push(handle_type handle) noexcept {
    return static_cast<bool>(try_admit(handle));
  }
  bool try_pop(handle_type& handle) noexcept { return lane_.try_pop(handle); }
  bool empty() const noexcept { return lane_.empty(); }
  uint32_t capacity_epoch() const noexcept { return lane_.capacity_epoch(); }
  void wait_capacity_change(uint32_t epoch) noexcept {
    lane_.wait_capacity_change(epoch);
  }
  void notify_capacity_waiters() noexcept { lane_.notify_capacity_waiters(); }
  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return lane_.snapshot();
  }
};

}  // namespace ogi::detail
