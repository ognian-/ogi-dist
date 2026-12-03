#pragma once

#include <ogi/expected.hpp>
#include <ogi/resource.hpp>

#ifndef OGI_CDRA_OBSERVABILITY
#define OGI_CDRA_OBSERVABILITY 1
#endif

namespace ogi::experimental {

enum class cdra_errc : uint8_t {
  none,
  arithmetic_overflow,
  invalid_alignment,
  invalid_region,
  region_overlap,
  insufficient_metadata,
  insufficient_directory,
  invalid_request,
  invalid_node,
  capacity_exhausted,
  topology_unavailable,
  invalid_release,
  cannot_expand,
  corrupt_state,
  insufficient_frontier,
  frontier_unavailable,
};

enum class cdra_placement : uint8_t {
  pack_for_coalescing,
  preserve_right_growth,
  reserve_declared_right_growth,
};

inline constexpr unsigned cdra_no_growth_order = ~unsigned{0};

struct cdra_region_id {
  unsigned order{};
  size_t index{};

  constexpr bool operator==(const cdra_region_id&) const noexcept = default;
};

struct cdra_region {
  cdra_region_id id{};
  byte* data{};
  size_t size{};
  cdra_region_id reservation{};
  size_t reserved_size{};
  bool has_growth_reservation{};

  constexpr cdra_region() noexcept = default;
  constexpr cdra_region(cdra_region_id current, byte* address,
                        size_t bytes) noexcept
      : id{current},
        data{address},
        size{bytes},
        reservation{current},
        reserved_size{bytes} {}
  constexpr cdra_region(cdra_region_id current, byte* address, size_t bytes,
                        cdra_region_id reserved, size_t reserved_bytes,
                        bool has_reservation) noexcept
      : id{current},
        data{address},
        size{bytes},
        reservation{reserved},
        reserved_size{reserved_bytes},
        has_growth_reservation{has_reservation} {}

  constexpr explicit operator bool() const noexcept { return data != nullptr; }
};

// Caller-owned description of an exact, potentially non-contiguous logical
// region.  The allocator never retains this object or its segment directory.
// Segment addresses remain stable until the complete token is released.
struct cdra_composite_region {
  cdra_region_id* segments{};
  size_t segment_count{};
  size_t segment_capacity{};
  size_t leaf_count{};
  size_t size{};

  constexpr explicit operator bool() const noexcept {
    return segments != nullptr && segment_count != 0;
  }
};

struct cdra_request {
  unsigned min_order{};
  unsigned preferred_order{};
  unsigned max_order{};
  cdra_placement placement{cdra_placement::pack_for_coalescing};
  unsigned growth_order{cdra_no_growth_order};
};

struct cdra_snapshot {
  size_t arena_bytes{};
  size_t leaf_bytes{};
  size_t metadata_bytes{};
  size_t free_bytes{};
  size_t unavailable_bytes{};
  size_t free_nodes{};
  size_t full_nodes{};
  size_t split_nodes{};
  unsigned largest_free_order{};
  bool has_free_region{};
  size_t acquire_searches{};
  size_t visited_nodes{};
  size_t split_operations{};
  size_t coalesce_operations{};
  size_t exact_claim_attempts{};
  size_t exact_claim_successes{};
  size_t expansion_attempts{};
  size_t expansion_successes{};
  size_t composite_attempts{};
  size_t composite_successes{};
  size_t composite_visited_nodes{};
  size_t composite_segments{};
  size_t composite_rollbacks{};
  size_t composite_plan_attempts{};
  size_t composite_envelope_visited_nodes{};
  size_t composite_fallback_visited_nodes{};
  size_t claim_preflight_nodes{};
  size_t claim_commit_nodes{};
  size_t release_parent_nodes{};
  size_t ownership_validation_nodes{};
  size_t full_validation_state_reads{};
  size_t frontier_bytes{};
  size_t frontier_queries{};
  size_t frontier_order_reads{};
  size_t frontier_skipped_orders{};
  size_t frontier_capacity_rejections{};
  bool frontier_consistent{true};
};

struct cdra_frontier_snapshot {
  size_t free_bytes{};
  size_t free_nodes{};
  unsigned largest_free_order{};
  bool has_free_region{};
  size_t order_reads{};
};

// Experimental, externally serialized, coarse region allocator. Metadata uses
// two bits per logical binary-tree node. FREE/FULL nodes have recursively FREE
// stored descendants; SPLIT nodes delegate authority to their two children.
template <size_t Bits, size_t LeafShift>
class cooperative_dyadic_region_allocator {
  static constexpr size_t size_bits = sizeof(size_t) * 8;

 public:
  static_assert(Bits > LeafShift, "CDRA needs at least two leaves");
  static_assert(Bits < size_bits, "CDRA arena must fit in size_t");
  static constexpr unsigned height = static_cast<unsigned>(Bits - LeafShift);
  static_assert(height + 1 < size_bits,
                "CDRA complete tree must be representable in size_t");

  static constexpr size_t arena_size = size_t{1} << Bits;
  static constexpr size_t leaf_size = size_t{1} << LeafShift;
  static constexpr size_t leaf_count = size_t{1} << height;
  static constexpr size_t node_count = (leaf_count << 1) - 1;
  static constexpr size_t metadata_alignment = alignof(uint64_t);
  static constexpr size_t frontier_count = height + 1;
  static constexpr size_t frontier_size = frontier_count * sizeof(size_t);
  static constexpr size_t frontier_alignment = alignof(size_t);

 private:
  // Four two-bit nodes fit in one byte.  This equivalent form avoids the
  // otherwise unnecessary `node_count * 2 + 7` overflow near size_t limits.
  static_assert(node_count <= static_cast<size_t>(-1) - 3,
                "CDRA metadata byte count must fit in size_t");
  static constexpr size_t raw_metadata_bytes = (node_count + 3) / 4;
  static constexpr size_t align_up(size_t value, size_t alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
  }

 public:
  static_assert(raw_metadata_bytes <=
                    static_cast<size_t>(-1) - (metadata_alignment - 1),
                "CDRA aligned metadata size must fit in size_t");
  static constexpr size_t metadata_size =
      align_up(raw_metadata_bytes, metadata_alignment);

  [[nodiscard]] static constexpr resource_requirements requirements() noexcept {
    return resource_requirements{
        .backing_bytes = metadata_size,
        .metadata_bytes = metadata_size,
        .object_count = node_count,
        .slot_count = node_count,
        .alignment = metadata_alignment,
    };
  }

  [[nodiscard]] static constexpr resource_requirements
  frontier_requirements() noexcept {
    return resource_requirements{
        .backing_bytes = frontier_size,
        .metadata_bytes = frontier_size,
        .object_count = frontier_count,
        .slot_count = frontier_count,
        .alignment = frontier_alignment,
    };
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  composite_directory_requirements(size_t segment_capacity) noexcept {
    resource_requirements entry{
        .backing_bytes = sizeof(cdra_region_id),
        .metadata_bytes = sizeof(cdra_region_id),
        .object_count = 1,
        .slot_count = 1,
        .alignment = alignof(cdra_region_id),
    };
    return entry.try_scale(segment_capacity);
  }

  // A topology-independent upper bound.  Live callers can use
  // try_composite_segment_count() to obtain the exact current requirement.
  [[nodiscard]] static constexpr expected<size_t, cdra_errc>
  composite_worst_case_segments(size_t leaves) noexcept {
    if (leaves == 0 || leaves > leaf_count)
      return unexpected{cdra_errc::invalid_request};
    return leaves;
  }

 private:
  enum class node_state : uint8_t { free = 0, full = 1, split = 2 };

  struct envelope_candidate {
    bool found{};
    unsigned order{};
    size_t index{};
  };

  struct composite_plan_work {
    size_t envelope_visited{};
    size_t fallback_visited{};
    size_t frontier_reads{};
    size_t skipped_orders{};
    bool capacity_rejected{};

    [[nodiscard]] size_t visited() const noexcept {
      auto maximum = static_cast<size_t>(-1);
      return fallback_visited > maximum - envelope_visited
                 ? maximum
                 : envelope_visited + fallback_visited;
    }
  };

  byte* arena_{};
  uint8_t* metadata_{};
  size_t* frontier_{};
  bool initialized_{};

  size_t acquire_searches_{};
  size_t visited_nodes_{};
  size_t split_operations_{};
  size_t coalesce_operations_{};
  size_t exact_claim_attempts_{};
  size_t exact_claim_successes_{};
  size_t expansion_attempts_{};
  size_t expansion_successes_{};
  size_t composite_attempts_{};
  size_t composite_successes_{};
  size_t composite_visited_nodes_{};
  size_t composite_segments_{};
  size_t composite_rollbacks_{};
  mutable size_t composite_plan_attempts_{};
  mutable size_t composite_envelope_visited_nodes_{};
  mutable size_t composite_fallback_visited_nodes_{};
  size_t claim_preflight_nodes_{};
  size_t claim_commit_nodes_{};
  size_t release_parent_nodes_{};
  mutable size_t ownership_validation_nodes_{};
  mutable size_t frontier_queries_{};
  mutable size_t frontier_order_reads_{};
  mutable size_t frontier_skipped_orders_{};
  mutable size_t frontier_capacity_rejections_{};

  static constexpr bool valid_placement(cdra_placement placement) noexcept {
    return placement == cdra_placement::pack_for_coalescing ||
           placement == cdra_placement::preserve_right_growth ||
           placement == cdra_placement::reserve_declared_right_growth;
  }

  static constexpr size_t nodes_at_order(unsigned order) noexcept {
    return size_t{1} << (height - order);
  }

  static constexpr size_t level_start_for_order(unsigned order) noexcept {
    return (size_t{1} << (height - order)) - 1;
  }

  static constexpr size_t tree_index(cdra_region_id id) noexcept {
    return level_start_for_order(id.order) + id.index;
  }

  static constexpr size_t base_leaf(cdra_region_id id) noexcept {
    return id.index << id.order;
  }

  node_state state_at(size_t node) const noexcept {
    auto packed = metadata_[node >> 2];
    auto shift = static_cast<unsigned>((node & 3) * 2);
    return static_cast<node_state>((packed >> shift) & uint8_t{3});
  }

  void set_state(size_t node, node_state state) noexcept {
    auto byte_index = node >> 2;
    auto shift = static_cast<unsigned>((node & 3) * 2);
    auto mask = static_cast<uint8_t>(uint8_t{3} << shift);
    metadata_[byte_index] = static_cast<uint8_t>(
        (metadata_[byte_index] & static_cast<uint8_t>(~mask)) |
        (static_cast<uint8_t>(state) << shift));
  }

  static void saturating_increment(size_t& value) noexcept {
#if OGI_CDRA_OBSERVABILITY
    if (value != static_cast<size_t>(-1)) ++value;
#else
    (void)value;
#endif
  }

  static void saturating_add(size_t& value, size_t amount) noexcept {
#if OGI_CDRA_OBSERVABILITY
    auto maximum = static_cast<size_t>(-1);
    value = amount > maximum - value ? maximum : value + amount;
#else
    (void)value;
    (void)amount;
#endif
  }

  void frontier_record_split(unsigned order) noexcept {
    if (frontier_ == nullptr) return;
    --frontier_[order];
    frontier_[order - 1] += 2;
  }

  void frontier_record_claim(unsigned order) noexcept {
    if (frontier_ != nullptr) --frontier_[order];
  }

  void frontier_record_release(unsigned order) noexcept {
    if (frontier_ != nullptr) ++frontier_[order];
  }

  void frontier_record_coalesce(unsigned parent_order) noexcept {
    if (frontier_ == nullptr) return;
    frontier_[parent_order - 1] -= 2;
    ++frontier_[parent_order];
  }

  void frontier_record_promotion(unsigned child_order) noexcept {
    if (frontier_ != nullptr) --frontier_[child_order];
  }

  void record_composite_plan_work(
      const composite_plan_work& work) const noexcept {
    saturating_increment(composite_plan_attempts_);
    saturating_add(composite_envelope_visited_nodes_, work.envelope_visited);
    saturating_add(composite_fallback_visited_nodes_, work.fallback_visited);
    saturating_add(frontier_order_reads_, work.frontier_reads);
    saturating_add(frontier_skipped_orders_, work.skipped_orders);
    if (work.capacity_rejected)
      saturating_increment(frontier_capacity_rejections_);
  }

  bool frontier_has_envelope(unsigned target_order) noexcept {
    if (frontier_ == nullptr) return true;
    for (unsigned cursor = height + 1; cursor > target_order;) {
      auto order = --cursor;
      saturating_increment(frontier_order_reads_);
      if (frontier_[order] != 0) return true;
    }
    saturating_increment(frontier_capacity_rejections_);
    return false;
  }

  static bool pointer_range(uintptr_t start, size_t bytes,
                            uintptr_t& end) noexcept {
    if (bytes > static_cast<uintptr_t>(-1) - start) return false;
    end = start + bytes;
    return true;
  }

  bool operation_ready() const noexcept {
    return initialized_ && arena_ != nullptr && metadata_ != nullptr;
  }

  static constexpr unsigned floor_log2(size_t value) noexcept {
    unsigned order = 0;
    while (value > 1) {
      value >>= 1;
      ++order;
    }
    return order;
  }

  expected<void, cdra_errc> emit_composite_id(
      cdra_region_id id, cdra_region_id* directory, size_t directory_capacity,
      size_t& segment_count) const noexcept {
    if (directory != nullptr) {
      if (segment_count >= directory_capacity)
        return unexpected{cdra_errc::insufficient_directory};
      directory[segment_count] = id;
    }
    ++segment_count;
    return {};
  }

  expected<void, cdra_errc> plan_free_envelopes_at_order(
      size_t node, unsigned order, size_t index, unsigned envelope_order,
      size_t& remaining, cdra_region_id* directory, size_t directory_capacity,
      size_t& segment_count, size_t& visited) const noexcept {
    if (visited != static_cast<size_t>(-1)) ++visited;
    auto state = state_at(node);
    if (state == node_state::full) return {};
    if (state == node_state::free) {
      // A FREE node is a canonical envelope: its stored descendants are not
      // independently available.  It is considered only in its own order
      // pass, which gives smallest-envelope/lowest-base pack ordering.
      if (order != envelope_order || remaining == 0) return {};
      auto envelope_leaves = size_t{1} << order;
      if (remaining >= envelope_leaves) {
        auto emitted = emit_composite_id({order, index}, directory,
                                         directory_capacity, segment_count);
        if (!emitted) return emitted;
        remaining -= envelope_leaves;
        return {};
      }

      // Only the final envelope can be partial.  Split its left prefix into
      // maximal aligned powers of two without mutating allocator metadata.
      auto cursor = index << order;
      while (remaining != 0) {
        auto piece_order = floor_log2(remaining);
        auto emitted =
            emit_composite_id({piece_order, cursor >> piece_order}, directory,
                              directory_capacity, segment_count);
        if (!emitted) return emitted;
        auto piece_leaves = size_t{1} << piece_order;
        cursor += piece_leaves;
        remaining -= piece_leaves;
      }
      return {};
    }
    if (state != node_state::split || order == 0)
      return unexpected{cdra_errc::corrupt_state};
    if (order <= envelope_order) return {};

    auto left = plan_free_envelopes_at_order(
        node * 2 + 1, order - 1, index * 2, envelope_order, remaining,
        directory, directory_capacity, segment_count, visited);
    if (!left || remaining == 0) return left;
    return plan_free_envelopes_at_order(
        node * 2 + 2, order - 1, index * 2 + 1, envelope_order, remaining,
        directory, directory_capacity, segment_count, visited);
  }

  expected<void, cdra_errc> find_composite_envelope(
      size_t node, unsigned order, size_t index, unsigned target_order,
      envelope_candidate& best, size_t& visited,
      bool& optimal_found) const noexcept {
    if (visited != static_cast<size_t>(-1)) ++visited;
    auto state = state_at(node);
    if (state == node_state::full) return {};
    if (state == node_state::free) {
      if (order >= target_order) {
        consider_envelope(best, order, index,
                          cdra_placement::pack_for_coalescing);
        // Left-first traversal makes the first target-order envelope the
        // globally optimal order/base pair, so no remaining subtree can
        // improve it.
        if (order == target_order) optimal_found = true;
      }
      return {};
    }
    if (state != node_state::split || order == 0)
      return unexpected{cdra_errc::corrupt_state};
    if (order == target_order) return {};

    auto left =
        find_composite_envelope(node * 2 + 1, order - 1, index * 2,
                                target_order, best, visited, optimal_found);
    if (!left || optimal_found) return left;
    return find_composite_envelope(node * 2 + 2, order - 1, index * 2 + 1,
                                   target_order, best, visited, optimal_found);
  }

  expected<size_t, cdra_errc> plan_composite_within_envelope(
      size_t leaves, envelope_candidate envelope, cdra_region_id* directory,
      size_t directory_capacity) const noexcept {
    size_t remaining = leaves;
    size_t segment_count = 0;
    auto cursor = envelope.index << envelope.order;
    while (remaining != 0) {
      auto piece_order = floor_log2(remaining);
      auto emitted =
          emit_composite_id({piece_order, cursor >> piece_order}, directory,
                            directory_capacity, segment_count);
      if (!emitted) return unexpected{emitted.error()};
      auto piece_leaves = size_t{1} << piece_order;
      cursor += piece_leaves;
      remaining -= piece_leaves;
    }
    return segment_count;
  }

  expected<size_t, cdra_errc> plan_composite(
      size_t leaves, cdra_region_id* directory, size_t directory_capacity,
      composite_plan_work& work,
      envelope_candidate* containing_envelope = nullptr) const noexcept {
    size_t remaining = leaves;
    size_t segment_count = 0;
    work = {};
    if (containing_envelope != nullptr) *containing_envelope = {};

    // Prefer the smallest canonical envelope that can contain the complete
    // request.  This bounds the common-case directory to the population count
    // of `leaves` while retaining best-fit locality; unlike a largest-first
    // policy it does not scatter small requests through untouched large
    // envelopes.  Only genuinely fragmented topologies need the fallback
    // multi-envelope pack below.
    auto target_order = floor_log2(leaves);
    if ((size_t{1} << target_order) != leaves) ++target_order;
    bool containing_envelope_possible = true;
    if (frontier_ != nullptr) {
      containing_envelope_possible = false;
      for (unsigned cursor = height + 1; cursor > target_order;) {
        auto order = --cursor;
        ++work.frontier_reads;
        auto count = frontier_[order];
        if (count > nodes_at_order(order))
          return unexpected{cdra_errc::corrupt_state};
        if (count != 0) {
          containing_envelope_possible = true;
          break;
        }
      }
      if (!containing_envelope_possible) {
        size_t available_leaves = 0;
        for (unsigned order = 0; order < target_order; ++order) {
          ++work.frontier_reads;
          auto count = frontier_[order];
          if (count > nodes_at_order(order))
            return unexpected{cdra_errc::corrupt_state};
          auto order_leaves = count << order;
          if (order_leaves > leaf_count - available_leaves)
            return unexpected{cdra_errc::corrupt_state};
          available_leaves += order_leaves;
        }
        if (leaves > available_leaves) {
          work.capacity_rejected = true;
          return unexpected{cdra_errc::capacity_exhausted};
        }
      }
    }

    envelope_candidate envelope{};
    bool optimal_found = false;
    if (containing_envelope_possible) {
      auto found =
          find_composite_envelope(0, height, 0, target_order, envelope,
                                  work.envelope_visited, optimal_found);
      if (!found) return unexpected{found.error()};
    }
    if (envelope.found) {
      if (containing_envelope != nullptr) *containing_envelope = envelope;
      return plan_composite_within_envelope(leaves, envelope, directory,
                                            directory_capacity);
    }

    for (unsigned order = 0; order <= height && remaining != 0; ++order) {
      if (frontier_ != nullptr) {
        ++work.frontier_reads;
        if (frontier_[order] == 0) {
          ++work.skipped_orders;
          continue;
        }
      }
      size_t pass_visited = 0;
      auto planned = plan_free_envelopes_at_order(
          0, height, 0, order, remaining, directory, directory_capacity,
          segment_count, pass_visited);
      if (pass_visited > static_cast<size_t>(-1) - work.fallback_visited)
        work.fallback_visited = static_cast<size_t>(-1);
      else
        work.fallback_visited += pass_visited;
      if (!planned) return unexpected{planned.error()};
    }
    if (remaining != 0) return unexpected{cdra_errc::capacity_exhausted};
    return segment_count;
  }

  expected<void, cdra_errc> validate_composite_directory(
      cdra_region_id* directory, size_t directory_capacity) const noexcept {
    if (directory == nullptr)
      return unexpected{cdra_errc::insufficient_directory};
    auto start = reinterpret_cast<uintptr_t>(directory);
    if ((start & (alignof(cdra_region_id) - 1)) != 0)
      return unexpected{cdra_errc::invalid_alignment};
    if (directory_capacity > static_cast<size_t>(-1) / sizeof(cdra_region_id))
      return unexpected{cdra_errc::arithmetic_overflow};
    auto bytes = directory_capacity * sizeof(cdra_region_id);
    uintptr_t end{};
    if (!pointer_range(start, bytes, end))
      return unexpected{cdra_errc::arithmetic_overflow};

    auto arena_start = reinterpret_cast<uintptr_t>(arena_);
    auto metadata_start = reinterpret_cast<uintptr_t>(metadata_);
    uintptr_t arena_end{};
    uintptr_t metadata_end{};
    if (!pointer_range(arena_start, arena_size, arena_end) ||
        !pointer_range(metadata_start, metadata_size, metadata_end))
      return unexpected{cdra_errc::arithmetic_overflow};
    if ((start < arena_end && arena_start < end) ||
        (start < metadata_end && metadata_start < end))
      return unexpected{cdra_errc::region_overlap};
    if (frontier_ != nullptr) {
      auto frontier_start = reinterpret_cast<uintptr_t>(frontier_);
      uintptr_t frontier_end{};
      if (!pointer_range(frontier_start, frontier_size, frontier_end))
        return unexpected{cdra_errc::arithmetic_overflow};
      if (start < frontier_end && frontier_start < end)
        return unexpected{cdra_errc::region_overlap};
    }
    return {};
  }

  bool composite_shape_matches(const cdra_composite_region& composite,
                               bool require_owned) const noexcept {
    if (composite.segment_count == 0 ||
        composite.segment_count > composite.segment_capacity ||
        composite.leaf_count == 0 || composite.leaf_count > leaf_count ||
        composite.leaf_count > static_cast<size_t>(-1) / leaf_size ||
        composite.size != composite.leaf_count * leaf_size)
      return false;
    if (!validate_composite_directory(composite.segments,
                                      composite.segment_capacity))
      return false;

    size_t total_leaves = 0;
    for (size_t i = 0; i < composite.segment_count; ++i) {
      auto id = composite.segments[i];
      if (!valid_node(id) ||
          (require_owned && !path_reaches(id, node_state::full)))
        return false;
      auto leaves = size_t{1} << id.order;
      if (leaves > composite.leaf_count - total_leaves) return false;
      auto begin = base_leaf(id);
      auto end = begin + leaves;
      for (size_t j = 0; j < i; ++j) {
        auto prior = composite.segments[j];
        if (!valid_node(prior)) return false;
        auto prior_begin = base_leaf(prior);
        auto prior_end = prior_begin + (size_t{1} << prior.order);
        if (begin < prior_end && prior_begin < end) return false;
      }
      total_leaves += leaves;
    }
    return total_leaves == composite.leaf_count;
  }

  void release_composite_id_unobserved(cdra_region_id id) noexcept {
    auto node = tree_index(id);
    set_state(node, node_state::free);
    frontier_record_release(id.order);
    auto order = id.order;
    while (node != 0) {
      saturating_increment(release_parent_nodes_);
      auto parent = (node - 1) >> 1;
      auto left = parent * 2 + 1;
      auto right = left + 1;
      if (state_at(parent) != node_state::split ||
          state_at(left) != node_state::free ||
          state_at(right) != node_state::free)
        break;
      set_state(parent, node_state::free);
      ++order;
      frontier_record_coalesce(order);
      saturating_increment(coalesce_operations_);
      node = parent;
    }
  }

  bool path_reaches(cdra_region_id id, node_state wanted) const noexcept {
    size_t node = 0;
    unsigned order = height;
    while (order > id.order) {
      saturating_increment(ownership_validation_nodes_);
      if (state_at(node) != node_state::split) return false;
      auto child_shift = order - id.order - 1;
      auto right = (id.index >> child_shift) & size_t{1};
      node = node * 2 + 1 + right;
      --order;
    }
    saturating_increment(ownership_validation_nodes_);
    return state_at(node) == wanted;
  }

  expected<void, cdra_errc> claim_exact_unobserved(cdra_region_id id) noexcept {
    size_t node = 0;
    unsigned order = height;

    // Preflight first so a rejected exact claim is byte-transactional.
    while (order > id.order) {
      saturating_increment(claim_preflight_nodes_);
      auto state = state_at(node);
      if (state == node_state::full)
        return unexpected{cdra_errc::topology_unavailable};
      if (state == node_state::free) break;
      if (state != node_state::split)
        return unexpected{cdra_errc::corrupt_state};
      auto child_shift = order - id.order - 1;
      auto right = (id.index >> child_shift) & size_t{1};
      node = node * 2 + 1 + right;
      --order;
    }
    if (order == id.order) {
      saturating_increment(claim_preflight_nodes_);
      auto state = state_at(node);
      if (state == node_state::full || state == node_state::split)
        return unexpected{cdra_errc::topology_unavailable};
      if (state != node_state::free)
        return unexpected{cdra_errc::corrupt_state};
    }

    node = 0;
    order = height;
    while (order > id.order) {
      saturating_increment(claim_commit_nodes_);
      auto state = state_at(node);
      if (state == node_state::free) {
        set_state(node, node_state::split);
        frontier_record_split(order);
        saturating_increment(split_operations_);
      }
      auto child_shift = order - id.order - 1;
      auto right = (id.index >> child_shift) & size_t{1};
      node = node * 2 + 1 + right;
      --order;
    }
    saturating_increment(claim_commit_nodes_);
    set_state(node, node_state::full);
    frontier_record_claim(order);
    return {};
  }

  void consider_envelope(envelope_candidate& best, unsigned envelope_order,
                         size_t envelope_index,
                         cdra_placement placement) const noexcept {
    if (!best.found) {
      best = {true, envelope_order, envelope_index};
      return;
    }
    bool prefer_larger = placement == cdra_placement::preserve_right_growth;
    if ((prefer_larger && envelope_order > best.order) ||
        (!prefer_larger && envelope_order < best.order)) {
      best = {true, envelope_order, envelope_index};
      return;
    }
    if (envelope_order != best.order) return;
    auto candidate_base = envelope_index << envelope_order;
    auto best_base = best.index << best.order;
    if (candidate_base < best_base)
      best = {true, envelope_order, envelope_index};
  }

  expected<void, cdra_errc> find_envelope(size_t node, unsigned order,
                                          size_t index, unsigned target_order,
                                          cdra_placement placement,
                                          envelope_candidate& best,
                                          size_t& visited) const noexcept {
    ++visited;
    auto state = state_at(node);
    if (state == node_state::full) return {};
    if (state == node_state::free) {
      if (order >= target_order)
        consider_envelope(best, order, index, placement);
      return {};
    }
    if (state != node_state::split) return unexpected{cdra_errc::corrupt_state};
    if (order == 0) return unexpected{cdra_errc::corrupt_state};
    if (order == target_order) return {};

    auto left = find_envelope(node * 2 + 1, order - 1, index * 2, target_order,
                              placement, best, visited);
    if (!left) return left;
    return find_envelope(node * 2 + 2, order - 1, index * 2 + 1, target_order,
                         placement, best, visited);
  }

  expected<cdra_region, cdra_errc> try_acquire_order(
      unsigned order, cdra_placement placement, size_t root_node = 0,
      unsigned root_order = height, size_t root_index = 0) noexcept {
    if (root_node == 0 && root_order == height && root_index == 0 &&
        !frontier_has_envelope(order))
      return unexpected{cdra_errc::capacity_exhausted};
    envelope_candidate envelope{};
    size_t visited = 0;
    auto found = find_envelope(root_node, root_order, root_index, order,
                               placement, envelope, visited);
    saturating_add(visited_nodes_, visited);
    if (!found) return unexpected{found.error()};
    if (!envelope.found) return unexpected{cdra_errc::capacity_exhausted};

    cdra_region_id id{order, envelope.index << (envelope.order - order)};
    auto claimed = claim_exact_unobserved(id);
    if (!claimed) return unexpected{claimed.error()};
    return make_region(id);
  }

  expected<cdra_region, cdra_errc> try_reserve_growth_order(
      unsigned order, unsigned growth_order, size_t root_node = 0,
      unsigned root_order = height, size_t root_index = 0) noexcept {
    if (root_node == 0 && root_order == height && root_index == 0 &&
        !frontier_has_envelope(growth_order))
      return unexpected{cdra_errc::capacity_exhausted};
    envelope_candidate envelope{};
    size_t visited = 0;
    auto found =
        find_envelope(root_node, root_order, root_index, growth_order,
                      cdra_placement::pack_for_coalescing, envelope, visited);
    saturating_add(visited_nodes_, visited);
    if (!found) return unexpected{found.error()};
    if (!envelope.found) return unexpected{cdra_errc::capacity_exhausted};

    cdra_region_id reservation{
        growth_order, envelope.index << (envelope.order - growth_order)};
    auto claimed = claim_exact_unobserved(reservation);
    if (!claimed) return unexpected{claimed.error()};
    cdra_region_id current{order, reservation.index << (growth_order - order)};
    return make_reserved_region(current, reservation);
  }

  cdra_region make_region(cdra_region_id id) const noexcept {
    auto bytes = size_t{1} << (LeafShift + id.order);
    auto offset = base_leaf(id) << LeafShift;
    return {id, arena_ + offset, bytes, id, bytes, false};
  }

  cdra_region make_reserved_region(cdra_region_id id,
                                   cdra_region_id reservation) const noexcept {
    auto bytes = size_t{1} << (LeafShift + id.order);
    auto reserved_bytes = size_t{1} << (LeafShift + reservation.order);
    auto offset = base_leaf(id) << LeafShift;
    return {id, arena_ + offset, bytes, reservation, reserved_bytes, true};
  }

  bool region_matches(cdra_region region) const noexcept {
    if (!valid_node(region.id) || !valid_node(region.reservation) ||
        region.reservation.order < region.id.order)
      return false;
    if ((base_leaf(region.id) != base_leaf(region.reservation)) ||
        (!region.has_growth_reservation && region.reservation != region.id))
      return false;
    auto bytes = capacity_for_order(region.id.order);
    auto reserved_bytes = capacity_for_order(region.reservation.order);
    return make_region(region.id).data == region.data && bytes == region.size &&
           reserved_bytes == region.reserved_size;
  }

  static constexpr bool valid_request(cdra_request request) noexcept {
    if (request.min_order > request.preferred_order ||
        request.preferred_order > request.max_order ||
        request.max_order > height || !valid_placement(request.placement))
      return false;
    if (request.placement == cdra_placement::reserve_declared_right_growth)
      return request.growth_order >= request.preferred_order &&
             request.growth_order <= height;
    return request.growth_order == cdra_no_growth_order;
  }

  expected<cdra_region, cdra_errc> try_acquire_from(
      cdra_request request, size_t root_node, unsigned root_order,
      size_t root_index) noexcept {
    saturating_increment(acquire_searches_);
    if (request.placement == cdra_placement::reserve_declared_right_growth) {
      // Availability is determined by the reservation ceiling. A smaller
      // current view cannot make the same corridor available after a miss.
      return try_reserve_growth_order(request.preferred_order,
                                      request.growth_order, root_node,
                                      root_order, root_index);
    }

    auto preferred =
        try_acquire_order(request.preferred_order, request.placement, root_node,
                          root_order, root_index);
    if (preferred || preferred.error() != cdra_errc::capacity_exhausted)
      return preferred;

    for (unsigned order = request.preferred_order; order > request.min_order;) {
      --order;
      auto fallback = try_acquire_order(order, request.placement, root_node,
                                        root_order, root_index);
      if (fallback || fallback.error() != cdra_errc::capacity_exhausted)
        return fallback;
    }
    return unexpected{cdra_errc::capacity_exhausted};
  }

  bool validate_subtree(size_t node, unsigned order, size_t& free_bytes,
                        size_t& unavailable_bytes, size_t& free_nodes,
                        size_t& full_nodes, size_t& split_nodes,
                        unsigned& largest_free_order, bool& has_free_region,
                        size_t* free_by_order,
                        size_t& validation_reads) const noexcept {
    ++validation_reads;
    auto state = state_at(node);
    if (state == node_state::free) {
      auto bytes = size_t{1} << (LeafShift + order);
      free_bytes += bytes;
      ++free_nodes;
      if (!has_free_region || order > largest_free_order)
        largest_free_order = order;
      has_free_region = true;
      if (free_by_order != nullptr) ++free_by_order[order];
      return descendants_are_free(node, order, validation_reads);
    }
    if (state == node_state::full) {
      unavailable_bytes += size_t{1} << (LeafShift + order);
      ++full_nodes;
      return descendants_are_free(node, order, validation_reads);
    }
    if (state != node_state::split || order == 0) return false;
    ++split_nodes;
    auto left = node * 2 + 1;
    auto right = left + 1;
    auto left_state = state_at(left);
    auto right_state = state_at(right);
    validation_reads += 2;
    if (left_state == node_state::free && right_state == node_state::free)
      return false;
    return validate_subtree(left, order - 1, free_bytes, unavailable_bytes,
                            free_nodes, full_nodes, split_nodes,
                            largest_free_order, has_free_region, free_by_order,
                            validation_reads) &&
           validate_subtree(right, order - 1, free_bytes, unavailable_bytes,
                            free_nodes, full_nodes, split_nodes,
                            largest_free_order, has_free_region, free_by_order,
                            validation_reads);
  }

  bool descendants_are_free(size_t node, unsigned order,
                            size_t& validation_reads) const noexcept {
    if (order == 0) return true;
    auto left = node * 2 + 1;
    auto right = left + 1;
    auto left_state = state_at(left);
    auto right_state = state_at(right);
    validation_reads += 2;
    if (left_state != node_state::free || right_state != node_state::free)
      return false;
    return descendants_are_free(left, order - 1, validation_reads) &&
           descendants_are_free(right, order - 1, validation_reads);
  }

  bool frontier_matches(const size_t* observed) const noexcept {
    if (frontier_ == nullptr) return true;
    for (unsigned order = 0; order <= height; ++order)
      if (frontier_[order] != observed[order]) return false;
    return true;
  }

  expected<void, cdra_errc> initialize_impl(
      byte* arena, size_t arena_bytes, void* metadata, size_t metadata_bytes,
      void* frontier, size_t frontier_bytes, bool attach_frontier) noexcept {
    if (initialized_) return unexpected{cdra_errc::invalid_region};
    if (!arena || !metadata) return unexpected{cdra_errc::invalid_region};
    if ((reinterpret_cast<uintptr_t>(arena) & (leaf_size - 1)) != 0 ||
        (reinterpret_cast<uintptr_t>(metadata) & (metadata_alignment - 1)) != 0)
      return unexpected{cdra_errc::invalid_alignment};
    if (arena_bytes < arena_size) return unexpected{cdra_errc::invalid_region};
    if (metadata_bytes < metadata_size)
      return unexpected{cdra_errc::insufficient_metadata};
    if (attach_frontier) {
      if (!frontier || frontier_bytes < frontier_size)
        return unexpected{cdra_errc::insufficient_frontier};
      if ((reinterpret_cast<uintptr_t>(frontier) & (frontier_alignment - 1)) !=
          0)
        return unexpected{cdra_errc::invalid_alignment};
    }

    auto arena_start = reinterpret_cast<uintptr_t>(arena);
    auto metadata_start = reinterpret_cast<uintptr_t>(metadata);
    uintptr_t arena_end{};
    uintptr_t metadata_end{};
    if (!pointer_range(arena_start, arena_size, arena_end) ||
        !pointer_range(metadata_start, metadata_size, metadata_end))
      return unexpected{cdra_errc::arithmetic_overflow};
    if (arena_start < metadata_end && metadata_start < arena_end)
      return unexpected{cdra_errc::region_overlap};

    uintptr_t frontier_start{};
    uintptr_t frontier_end{};
    if (attach_frontier) {
      frontier_start = reinterpret_cast<uintptr_t>(frontier);
      if (!pointer_range(frontier_start, frontier_size, frontier_end))
        return unexpected{cdra_errc::arithmetic_overflow};
      if ((frontier_start < arena_end && arena_start < frontier_end) ||
          (frontier_start < metadata_end && metadata_start < frontier_end))
        return unexpected{cdra_errc::region_overlap};
    }

    for (size_t i = 0; i < metadata_size; ++i)
      static_cast<uint8_t*>(metadata)[i] = 0;
    if (attach_frontier) {
      auto* counts = static_cast<size_t*>(frontier);
      for (size_t i = 0; i < frontier_count; ++i) counts[i] = 0;
      counts[height] = 1;
      frontier_ = counts;
    }
    arena_ = arena;
    metadata_ = static_cast<uint8_t*>(metadata);
    initialized_ = true;
    return {};
  }

 public:
  cooperative_dyadic_region_allocator() noexcept = default;
  cooperative_dyadic_region_allocator(
      const cooperative_dyadic_region_allocator&) = delete;
  cooperative_dyadic_region_allocator& operator=(
      const cooperative_dyadic_region_allocator&) = delete;

  [[nodiscard]] expected<void, cdra_errc> initialize(
      byte* arena, size_t arena_bytes, void* metadata,
      size_t metadata_bytes) noexcept {
    return initialize_impl(arena, arena_bytes, metadata, metadata_bytes,
                           nullptr, 0, false);
  }

  [[nodiscard]] expected<void, cdra_errc> initialize_with_frontier(
      byte* arena, size_t arena_bytes, void* metadata, size_t metadata_bytes,
      void* frontier, size_t frontier_bytes) noexcept {
    return initialize_impl(arena, arena_bytes, metadata, metadata_bytes,
                           frontier, frontier_bytes, true);
  }

  [[nodiscard]] bool initialized() const noexcept { return operation_ready(); }
  [[nodiscard]] bool has_frontier() const noexcept {
    return operation_ready() && frontier_ != nullptr;
  }

  [[nodiscard]] expected<cdra_frontier_snapshot, cdra_errc>
  try_frontier_snapshot() const noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (frontier_ == nullptr)
      return unexpected{cdra_errc::frontier_unavailable};

    saturating_increment(frontier_queries_);
    cdra_frontier_snapshot out{};
    for (unsigned order = 0; order <= height; ++order) {
      ++out.order_reads;
      saturating_increment(frontier_order_reads_);
      auto count = frontier_[order];
      if (count > nodes_at_order(order))
        return unexpected{cdra_errc::corrupt_state};
      auto bytes = count << (LeafShift + order);
      if (bytes > arena_size - out.free_bytes ||
          count > node_count - out.free_nodes)
        return unexpected{cdra_errc::corrupt_state};
      out.free_bytes += bytes;
      out.free_nodes += count;
      if (count != 0) {
        out.largest_free_order = order;
        out.has_free_region = true;
      }
    }
    return out;
  }

  [[nodiscard]] static constexpr bool valid_node(cdra_region_id id) noexcept {
    return id.order <= height && id.index < nodes_at_order(id.order);
  }

  [[nodiscard]] static constexpr size_t capacity_for_order(
      unsigned order) noexcept {
    return order <= height ? size_t{1} << (LeafShift + order) : size_t{0};
  }

  [[nodiscard]] expected<size_t, cdra_errc> capacity_of(
      cdra_region_id id) const noexcept {
    if (!valid_node(id)) return unexpected{cdra_errc::invalid_node};
    return capacity_for_order(id.order);
  }

  [[nodiscard]] expected<byte*, cdra_errc> address_of(
      cdra_region_id id) const noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (!valid_node(id)) return unexpected{cdra_errc::invalid_node};
    return make_region(id).data;
  }

  [[nodiscard]] static expected<cdra_region_id, cdra_errc> parent_of(
      cdra_region_id id) noexcept {
    if (!valid_node(id) || id.order == height)
      return unexpected{cdra_errc::invalid_node};
    return cdra_region_id{id.order + 1, id.index >> 1};
  }

  [[nodiscard]] static expected<cdra_region_id, cdra_errc> buddy_of(
      cdra_region_id id) noexcept {
    if (!valid_node(id) || id.order == height)
      return unexpected{cdra_errc::invalid_node};
    return cdra_region_id{id.order, id.index ^ size_t{1}};
  }

  [[nodiscard]] static expected<cdra_region_id, cdra_errc> left_child_of(
      cdra_region_id id) noexcept {
    if (!valid_node(id) || id.order == 0)
      return unexpected{cdra_errc::invalid_node};
    return cdra_region_id{id.order - 1, id.index << 1};
  }

  [[nodiscard]] static expected<cdra_region_id, cdra_errc> right_child_of(
      cdra_region_id id) noexcept {
    if (!valid_node(id) || id.order == 0)
      return unexpected{cdra_errc::invalid_node};
    return cdra_region_id{id.order - 1, (id.index << 1) + 1};
  }

  [[nodiscard]] expected<cdra_region, cdra_errc> try_acquire(
      cdra_request request) noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (!valid_request(request)) return unexpected{cdra_errc::invalid_request};
    return try_acquire_from(request, 0, height, 0);
  }

  // The envelope is a caller-held coordinate, not allocator-owned cursor
  // state. No result may escape this dyadic subtree.
  [[nodiscard]] expected<cdra_region, cdra_errc> try_acquire_in(
      cdra_region_id envelope, cdra_request request) noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (!valid_node(envelope)) return unexpected{cdra_errc::invalid_node};
    if (!valid_request(request) || request.max_order > envelope.order ||
        (request.placement == cdra_placement::reserve_declared_right_growth &&
         request.growth_order > envelope.order))
      return unexpected{cdra_errc::invalid_request};
    return try_acquire_from(request, tree_index(envelope), envelope.order,
                            envelope.index);
  }

  [[nodiscard]] expected<cdra_region, cdra_errc> try_claim_exact(
      cdra_region_id id) noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (!valid_node(id)) return unexpected{cdra_errc::invalid_node};
    saturating_increment(exact_claim_attempts_);
    auto claimed = claim_exact_unobserved(id);
    if (!claimed) return unexpected{claimed.error()};
    saturating_increment(exact_claim_successes_);
    return make_region(id);
  }

  [[nodiscard]] expected<size_t, cdra_errc> try_composite_segment_count(
      size_t leaves) const noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (leaves == 0 || leaves > leaf_count)
      return unexpected{cdra_errc::invalid_request};
    composite_plan_work work{};
    auto result = plan_composite(leaves, nullptr, 0, work);
    record_composite_plan_work(work);
    return result;
  }

  [[nodiscard]] expected<cdra_composite_region, cdra_errc>
  try_acquire_composite(size_t leaves, cdra_region_id* directory,
                        size_t directory_capacity) noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (leaves == 0 || leaves > leaf_count)
      return unexpected{cdra_errc::invalid_request};
    saturating_increment(composite_attempts_);

    // The count-only pass establishes capacity and the exact caller bound
    // before either allocator metadata or caller directory bytes are touched.
    composite_plan_work preflight_work{};
    envelope_candidate containing_envelope{};
    auto segment_count = plan_composite(leaves, nullptr, 0, preflight_work,
                                        &containing_envelope);
    record_composite_plan_work(preflight_work);
    saturating_add(composite_visited_nodes_, preflight_work.visited());
    if (!segment_count) return unexpected{segment_count.error()};
    if (*segment_count > directory_capacity)
      return unexpected{cdra_errc::insufficient_directory};
    auto directory_valid =
        validate_composite_directory(directory, directory_capacity);
    if (!directory_valid) return unexpected{directory_valid.error()};

    size_t written_count = 0;
    if (containing_envelope.found) {
      // The preflight coordinate is sufficient to materialize the common
      // one-envelope plan; external serialization guarantees its topology has
      // not changed.  A fragmented fallback still repeats the full plan.
      auto written = plan_composite_within_envelope(
          leaves, containing_envelope, directory, directory_capacity);
      if (!written) return unexpected{written.error()};
      written_count = *written;
    } else {
      composite_plan_work write_work{};
      auto written =
          plan_composite(leaves, directory, directory_capacity, write_work);
      record_composite_plan_work(write_work);
      saturating_add(composite_visited_nodes_, write_work.visited());
      if (!written) return unexpected{written.error()};
      written_count = *written;
    }
    if (written_count != *segment_count)
      return unexpected{cdra_errc::corrupt_state};

    size_t claimed = 0;
    for (; claimed < *segment_count; ++claimed) {
      auto result = claim_exact_unobserved(directory[claimed]);
      if (result) continue;
      while (claimed != 0) {
        --claimed;
        release_composite_id_unobserved(directory[claimed]);
      }
      for (size_t i = 0; i < *segment_count; ++i) directory[i] = {};
      saturating_increment(composite_rollbacks_);
      return unexpected{result.error()};
    }

    saturating_increment(composite_successes_);
    saturating_add(composite_segments_, *segment_count);
    return cdra_composite_region{directory, *segment_count, directory_capacity,
                                 leaves, leaves * leaf_size};
  }

  [[nodiscard]] expected<cdra_region, cdra_errc> composite_segment(
      const cdra_composite_region& composite, size_t index) const noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (index >= composite.segment_count)
      return unexpected{cdra_errc::invalid_request};
    if (!composite_shape_matches(composite, true))
      return unexpected{cdra_errc::invalid_release};
    return make_region(composite.segments[index]);
  }

  [[nodiscard]] expected<void, cdra_errc> release_composite(
      cdra_composite_region& composite) noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (!composite_shape_matches(composite, true))
      return unexpected{cdra_errc::invalid_release};

    auto* directory = composite.segments;
    auto segment_count = composite.segment_count;
    for (size_t i = 0; i < segment_count; ++i)
      release_composite_id_unobserved(directory[i]);
    for (size_t i = 0; i < segment_count; ++i) directory[i] = {};
    composite = {};
    return {};
  }

  [[nodiscard]] expected<void, cdra_errc> release(cdra_region region) noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    if (!region_matches(region) ||
        !path_reaches(region.reservation, node_state::full))
      return unexpected{cdra_errc::invalid_release};

    auto node = tree_index(region.reservation);
    set_state(node, node_state::free);
    frontier_record_release(region.reservation.order);
    auto order = region.reservation.order;
    while (node != 0) {
      saturating_increment(release_parent_nodes_);
      auto parent = (node - 1) >> 1;
      if (state_at(parent) != node_state::split)
        return unexpected{cdra_errc::corrupt_state};
      auto left = parent * 2 + 1;
      auto right = left + 1;
      if (state_at(left) != node_state::free ||
          state_at(right) != node_state::free)
        break;
      set_state(parent, node_state::free);
      ++order;
      frontier_record_coalesce(order);
      saturating_increment(coalesce_operations_);
      node = parent;
    }
    return {};
  }

  [[nodiscard]] expected<void, cdra_errc> try_expand_right(
      cdra_region& region) noexcept {
    if (!operation_ready()) return unexpected{cdra_errc::invalid_region};
    saturating_increment(expansion_attempts_);
    if (!region_matches(region) || region.id.order >= height ||
        (region.id.index & size_t{1}) != 0 ||
        !path_reaches(region.reservation, node_state::full))
      return unexpected{cdra_errc::cannot_expand};

    if (region.has_growth_reservation) {
      if (region.id.order >= region.reservation.order)
        return unexpected{cdra_errc::cannot_expand};
      region.id = {region.id.order + 1, region.id.index >> 1};
      region.size <<= 1;
      saturating_increment(expansion_successes_);
      return {};
    }

    auto node = tree_index(region.id);
    auto parent = (node - 1) >> 1;
    auto buddy = node + 1;
    if (state_at(parent) != node_state::split ||
        state_at(buddy) != node_state::free)
      return unexpected{cdra_errc::topology_unavailable};

    set_state(node, node_state::free);
    set_state(buddy, node_state::free);
    set_state(parent, node_state::full);
    frontier_record_promotion(region.id.order);
    region.id = {region.id.order + 1, region.id.index >> 1};
    region.reservation = region.id;
    region.size <<= 1;
    region.reserved_size = region.size;
    saturating_increment(expansion_successes_);
    return {};
  }

  [[nodiscard]] bool debug_validate_state() const noexcept {
    if (!operation_ready()) return false;
    size_t free_bytes = 0;
    size_t unavailable_bytes = 0;
    size_t free_nodes = 0;
    size_t full_nodes = 0;
    size_t split_nodes = 0;
    unsigned largest = 0;
    bool has_free = false;
    size_t free_by_order[frontier_count]{};
    size_t validation_reads = 0;
    if (!validate_subtree(0, height, free_bytes, unavailable_bytes, free_nodes,
                          full_nodes, split_nodes, largest, has_free,
                          free_by_order, validation_reads) ||
        !frontier_matches(free_by_order))
      return false;
    return free_bytes <= arena_size && unavailable_bytes <= arena_size &&
           free_bytes + unavailable_bytes == arena_size;
  }

  [[nodiscard]] cdra_snapshot snapshot() const noexcept {
    cdra_snapshot out{};
    if (!operation_ready()) return out;
    out.arena_bytes = arena_size;
    out.leaf_bytes = leaf_size;
    out.metadata_bytes = metadata_size;
    out.frontier_bytes = frontier_ == nullptr ? 0 : frontier_size;
    size_t free_by_order[frontier_count]{};
    size_t validation_reads = 0;
    bool valid = validate_subtree(
        0, height, out.free_bytes, out.unavailable_bytes, out.free_nodes,
        out.full_nodes, out.split_nodes, out.largest_free_order,
        out.has_free_region, free_by_order, validation_reads);
    out.full_validation_state_reads = validation_reads;
    out.frontier_consistent = valid && frontier_matches(free_by_order);
    valid = valid && out.frontier_consistent;
    if (!valid) {
      out.free_bytes = 0;
      out.unavailable_bytes = 0;
      out.free_nodes = 0;
      out.full_nodes = 0;
      out.split_nodes = 0;
      out.largest_free_order = 0;
      out.has_free_region = false;
    }
#if OGI_CDRA_OBSERVABILITY
    out.acquire_searches = acquire_searches_;
    out.visited_nodes = visited_nodes_;
    out.split_operations = split_operations_;
    out.coalesce_operations = coalesce_operations_;
    out.exact_claim_attempts = exact_claim_attempts_;
    out.exact_claim_successes = exact_claim_successes_;
    out.expansion_attempts = expansion_attempts_;
    out.expansion_successes = expansion_successes_;
    out.composite_attempts = composite_attempts_;
    out.composite_successes = composite_successes_;
    out.composite_visited_nodes = composite_visited_nodes_;
    out.composite_segments = composite_segments_;
    out.composite_rollbacks = composite_rollbacks_;
    out.composite_plan_attempts = composite_plan_attempts_;
    out.composite_envelope_visited_nodes = composite_envelope_visited_nodes_;
    out.composite_fallback_visited_nodes = composite_fallback_visited_nodes_;
    out.claim_preflight_nodes = claim_preflight_nodes_;
    out.claim_commit_nodes = claim_commit_nodes_;
    out.release_parent_nodes = release_parent_nodes_;
    out.ownership_validation_nodes = ownership_validation_nodes_;
    out.frontier_queries = frontier_queries_;
    out.frontier_order_reads = frontier_order_reads_;
    out.frontier_skipped_orders = frontier_skipped_orders_;
    out.frontier_capacity_rejections = frontier_capacity_rejections_;
#endif
    return out;
  }
};

}  // namespace ogi::experimental
