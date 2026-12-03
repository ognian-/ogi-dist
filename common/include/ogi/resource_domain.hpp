#pragma once

#include <ogi/resource.hpp>
#include <ogi/resource_counters.hpp>

namespace ogi {

enum class allocation_domain_policy : uint8_t {
  borrowed_monotonic,
  borrowed_recycling,
  prepared_bounded,
  owned_growable,
};

[[nodiscard]] constexpr bool sealed_safe(
    allocation_domain_policy policy) noexcept {
  return policy != allocation_domain_policy::owned_growable;
}

struct allocation_request {
  size_t bytes{};
  size_t alignment{1};
};

struct allocation_block {
  byte* data{};
  size_t bytes{};
  size_t alignment{1};
  resource_provenance provenance{};

  constexpr bool operator==(const allocation_block&) const noexcept = default;
};

class allocation_domain_ref {
 public:
  using allocate_fn = expected<allocation_block, resource_errc> (*)(
      void*, allocation_request) noexcept;
  using deallocate_fn =
      expected<void, resource_errc> (*)(void*, allocation_block) noexcept;
  using snapshot_fn = resource_snapshot (*)(const void*) noexcept;

 private:
  void* context_{};
  allocate_fn allocate_{};
  deallocate_fn deallocate_{};
  snapshot_fn snapshot_{};
  resource_provenance provenance_{};
  allocation_domain_policy policy_{
      allocation_domain_policy::borrowed_monotonic};

  constexpr allocation_domain_ref(void* context, allocate_fn allocate,
                                  deallocate_fn deallocate,
                                  snapshot_fn snapshot,
                                  resource_provenance provenance,
                                  allocation_domain_policy policy) noexcept
      : context_{context},
        allocate_{allocate},
        deallocate_{deallocate},
        snapshot_{snapshot},
        provenance_{provenance},
        policy_{policy} {}

 public:
  constexpr allocation_domain_ref() noexcept = default;

  template <class Provider>
  [[nodiscard]] static constexpr allocation_domain_ref bind(
      Provider& provider) noexcept {
    return {
        &provider,
        [](void* context, allocation_request request) noexcept
            -> expected<allocation_block, resource_errc> {
          return static_cast<Provider*>(context)->try_allocate(request);
        },
        [](void* context,
           allocation_block block) noexcept -> expected<void, resource_errc> {
          return static_cast<Provider*>(context)->try_deallocate(block);
        },
        [](const void* context) noexcept -> resource_snapshot {
          return static_cast<const Provider*>(context)->snapshot();
        },
        provider.provenance(),
        provider.policy(),
    };
  }

  [[nodiscard]] constexpr bool valid() const noexcept {
    return context_ != nullptr && allocate_ != nullptr &&
           deallocate_ != nullptr && snapshot_ != nullptr;
  }
  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return provenance_;
  }
  [[nodiscard]] constexpr allocation_domain_policy policy() const noexcept {
    return policy_;
  }
  [[nodiscard]] constexpr bool is_sealed_safe() const noexcept {
    return sealed_safe(policy_);
  }

  [[nodiscard]] expected<allocation_block, resource_errc> try_allocate(
      allocation_request request) const noexcept {
    if (!valid()) return unexpected{resource_errc::invalid_region};
    if (!resource_detail::valid_alignment(request.alignment))
      return unexpected{resource_errc::invalid_alignment};
    auto result = allocate_(context_, request);
    if (!result) return result;
    if (result->provenance != provenance_)
      return unexpected{resource_errc::provenance_mismatch};
    return result;
  }

  [[nodiscard]] expected<void, resource_errc> try_deallocate(
      allocation_block block) const noexcept {
    if (!valid()) return unexpected{resource_errc::invalid_region};
    if (block.provenance != provenance_)
      return unexpected{resource_errc::provenance_mismatch};
    return deallocate_(context_, block);
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    if (!valid()) return {};
    return snapshot_(context_);
  }
};

// Caller-backed deterministic preparation arena.  Deallocation validates the
// block but does not reclaim it: the borrowed_monotonic policy makes this cost
// explicit.  Capacity/current therefore mean consumed arena bytes, including
// alignment padding, not live object bytes.
template <class Tag = void>
class monotonic_region_provider {
  borrowed_region<Tag> region_{};
  size_t cursor_{};
  resource_counters counters_;

 public:
  explicit constexpr monotonic_region_provider(
      borrowed_region<Tag> region) noexcept
      : region_{region}, counters_{region.size()} {}

  monotonic_region_provider(const monotonic_region_provider&) = delete;
  monotonic_region_provider& operator=(const monotonic_region_provider&) =
      delete;

  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return region_.provenance();
  }
  [[nodiscard]] static constexpr allocation_domain_policy policy() noexcept {
    return allocation_domain_policy::borrowed_monotonic;
  }
  [[nodiscard]] constexpr size_t consumed_bytes() const noexcept {
    return cursor_;
  }

  [[nodiscard]] expected<allocation_block, resource_errc> try_allocate(
      allocation_request request) noexcept {
    if (!resource_detail::valid_alignment(request.alignment)) {
      counters_.record_failure();
      return unexpected{resource_errc::invalid_alignment};
    }

    auto base = reinterpret_cast<uintptr_t>(region_.data());
    size_t current_address{};
    size_t aligned_address{};
    size_t end_address{};
    if (!resource_detail::checked_add(static_cast<size_t>(base), cursor_,
                                      current_address) ||
        !resource_detail::checked_align_up(current_address, request.alignment,
                                           aligned_address) ||
        !resource_detail::checked_add(aligned_address, request.bytes,
                                      end_address)) {
      counters_.record_failure();
      return unexpected{resource_errc::arithmetic_overflow};
    }

    size_t region_end{};
    if (!resource_detail::checked_add(static_cast<size_t>(base), region_.size(),
                                      region_end)) {
      counters_.record_failure();
      return unexpected{resource_errc::arithmetic_overflow};
    }
    if (end_address > region_end) {
      counters_.record_rejection();
      return unexpected{resource_errc::capacity_exhausted};
    }
    auto consumed = end_address - current_address;
    if (!counters_.try_acquire(consumed)) trap();
    cursor_ = end_address - static_cast<size_t>(base);
    return allocation_block{
        reinterpret_cast<byte*>(static_cast<uintptr_t>(aligned_address)),
        request.bytes,
        request.alignment,
        region_.provenance(),
    };
  }

  [[nodiscard]] expected<void, resource_errc> try_deallocate(
      allocation_block block) noexcept {
    if (block.provenance != region_.provenance())
      return unexpected{resource_errc::provenance_mismatch};
    if (!resource_detail::valid_alignment(block.alignment) ||
        (reinterpret_cast<uintptr_t>(block.data) & (block.alignment - 1)) != 0)
      return unexpected{resource_errc::invalid_deallocation};
    auto base = reinterpret_cast<uintptr_t>(region_.data());
    size_t region_end{};
    size_t block_end{};
    if (!resource_detail::checked_add(static_cast<size_t>(base), region_.size(),
                                      region_end) ||
        !resource_detail::checked_add(
            static_cast<size_t>(reinterpret_cast<uintptr_t>(block.data)),
            block.bytes, block_end))
      return unexpected{resource_errc::arithmetic_overflow};
    auto block_begin =
        static_cast<size_t>(reinterpret_cast<uintptr_t>(block.data));
    if (block_begin < static_cast<size_t>(base) || block_end > region_end)
      return unexpected{resource_errc::invalid_deallocation};
    return {};
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    return counters_.snapshot();
  }
};

// Nonowning wrapper that deterministically rejects one configured allocation
// attempt before invoking its upstream domain.  Attempt zero is the first
// allocation.  Deallocation and all policy/provenance facts are forwarded.
class failure_injection_provider {
  allocation_domain_ref upstream_{};
  size_t fail_on_attempt_{};
  size_t attempts_{};
  size_t injected_failures_{};
  bool injected_{};

 public:
  constexpr failure_injection_provider(allocation_domain_ref upstream,
                                       size_t fail_on_attempt) noexcept
      : upstream_{upstream}, fail_on_attempt_{fail_on_attempt} {}

  [[nodiscard]] constexpr resource_provenance provenance() const noexcept {
    return upstream_.provenance();
  }
  [[nodiscard]] constexpr allocation_domain_policy policy() const noexcept {
    return upstream_.policy();
  }
  [[nodiscard]] constexpr size_t attempts() const noexcept { return attempts_; }

  [[nodiscard]] expected<allocation_block, resource_errc> try_allocate(
      allocation_request request) noexcept {
    auto attempt = attempts_;
    if (attempts_ != static_cast<size_t>(-1)) ++attempts_;
    if (attempt == fail_on_attempt_ && !injected_) {
      injected_ = true;
      if (injected_failures_ != static_cast<size_t>(-1)) ++injected_failures_;
      return unexpected{resource_errc::injected_failure};
    }
    return upstream_.try_allocate(request);
  }

  [[nodiscard]] expected<void, resource_errc> try_deallocate(
      allocation_block block) noexcept {
    return upstream_.try_deallocate(block);
  }

  [[nodiscard]] resource_snapshot snapshot() const noexcept {
    auto result = upstream_.snapshot();
    if (injected_failures_ > static_cast<size_t>(-1) - result.failures)
      result.failures = static_cast<size_t>(-1);
    else
      result.failures += injected_failures_;
    return result;
  }
};

}  // namespace ogi
