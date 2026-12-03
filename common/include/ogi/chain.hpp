#pragma once

#include <new>

#include <ogi/array.hpp>
#include <ogi/memory.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/type_traits.hpp>
#include <ogi/utility.hpp>

#ifndef OGI_CONTAINER_OBSERVABILITY
#if !defined(NDEBUG) || defined(OGI_ALLOCATOR_DEBUG) || \
    (defined(OGI_CHAIN_ALLOCATOR_DEBUG) && OGI_CHAIN_ALLOCATOR_DEBUG)
#define OGI_CONTAINER_OBSERVABILITY 1
#else
#define OGI_CONTAINER_OBSERVABILITY 0
#endif
#endif

namespace ogi {

struct chain_repack_policy {
  bool enabled = false;
  size_t piece_count_threshold = 0;
  size_t node_byte_ratio_threshold_percent = 0;
  size_t min_ops_between_repacks = 0;
};

//  pieces in logical order for O(1) iteration.
// ═══════════════════════════════════════════════════════════════════════

template <class T, ChainAllocator Allocator>
class chain {
 public:
  using allocator_t = Allocator;
  using size_type = typename Allocator::size_type;
  using segment_t = typename Allocator::segment;

  struct debug_dense_run_summary {
    size_t node_count{};
    size_t block_count{};
    size_t elem_count{};
    size_t min_piece_count{};
    size_t max_piece_count{};
    bool all_piece_counts_representable{true};
  };

  struct debug_storage_stats {
    size_t size{};
    size_t payload_live_bytes{};
    size_t capacity{};
    size_t tail_append_capacity{};
    size_t reserved_append_capacity{};

    size_t committed_block_count{};
    size_t reserved_block_count{};
    size_t committed_block_bytes{};
    size_t reserved_block_bytes{};
    size_t largest_committed_block_bytes{};
    size_t largest_reserved_block_bytes{};
    size_t largest_accepted_block_bytes{};

    size_t live_piece_count{};
    size_t live_rope_node_count{};
    size_t live_rope_node_bytes{};
    size_t free_interval_record_slot_count{};
    size_t free_interval_record_slot_bytes{};
    size_t known_metadata_slot_count{};
    size_t known_metadata_slot_bytes{};
    size_t node_wm_bytes{};
    size_t returned_interval_count{};
    size_t returned_interval_bytes{};
    size_t repack_count{};

    bool committed_blocks_representable{};
    bool reserved_blocks_representable{};
    bool free_interval_metadata_valid{};
  };

  struct debug_treap_stats {
    size_t rebuild_count{};
    size_t tail_flush_count{};
    size_t last_rebuild_piece_count{};
    size_t max_rebuild_piece_count{};
    size_t total_rebuild_piece_count{};
    size_t last_rebuild_scratch_bytes{};
    size_t total_rebuild_scratch_bytes{};
  };

 private:
  // ── block header ───────────────────────────────────────────────────

  struct block_header {
    block_header* prev;
    block_header* next;
    size_type total_size;
    uint32_t elem_wm;         // element watermark (bytes from header end)
    uint32_t node_wm;         // node watermark (bytes from block end)
    uint32_t free_start;      // first returned byte offset, or 0 if none
    uint32_t free_end;        // one-past returned byte offset, or 0 if none
    uint32_t free_next;       // offset of first additional returned interval
    uint32_t live_elem_mark;  // transient consolidate() mark
  };

  struct free_interval_record {
    uint32_t start;
    uint32_t end;
    uint32_t next;
  };

  // ── rope node (piece descriptor) ──────────────────────────────────

  struct rope_node {
    T* start;
    block_header* block;
    size_t subtree_size;
    rope_node* left;
    rope_node* right;
    rope_node* leaf_prev;
    rope_node* leaf_next;
    uint32_t count;
    uint32_t priority;
  };

  struct piece_run {
    rope_node* first{};
    rope_node* last{};
    block_header* block_first{};
    block_header* block_last{};
    size_t node_count{};
    size_t elem_count{};
  };

  // ── insert_range source-category scaffolding ──────────────────────

  struct copy_source_tag {};
  struct move_source_tag {};
  struct range_move_source_tag {};

  template <class R>
  struct is_ogi_span_of_T_impl : false_type {};

  template <class U, size_t B>
  struct is_ogi_span_of_T_impl<span<U, B>>
      : integral_constant<bool, is_same_v<remove_cv_t<U>, T>> {};

  template <class R>
  static constexpr bool is_ogi_span_of_T =
      is_ogi_span_of_T_impl<remove_cvref_t<R>>::value;

  template <class R>
  struct is_ogi_const_span_of_T_impl : false_type {};

  template <class U, size_t B>
  struct is_ogi_const_span_of_T_impl<span<U, B>>
      : integral_constant<bool, is_const_v<U> && is_same_v<remove_cv_t<U>, T>> {
  };

  template <class R>
  static constexpr bool is_ogi_const_span_of_T =
      is_ogi_const_span_of_T_impl<remove_cvref_t<R>>::value;

  template <class I>
  static constexpr bool is_pointer_iterator_to_T =
      is_pointer_v<remove_cvref_t<I>> &&
      is_same_v<remove_cv_t<remove_pointer_t<remove_cvref_t<I>>>, T>;

  template <class R>
  static constexpr bool is_pointer_range_to_T =
      requires(remove_reference_t<R>& r) {
        requires Range<remove_reference_t<R>>;
        requires is_pointer_iterator_to_T<decltype(r.begin())>;
        requires is_pointer_iterator_to_T<decltype(r.end())>;
      };

  struct range_count_result {
    bool known;
    size_t count;
  };

  static_assert(sizeof(free_interval_record) <= sizeof(rope_node));
  static_assert(alignof(free_interval_record) <= alignof(rope_node));

  // ── representability / block layout helpers ───────────────────────

  static constexpr size_t max_size(size_t a, size_t b) noexcept {
    return a > b ? a : b;
  }

  static constexpr size_t min_size(size_t a, size_t b) noexcept {
    return a < b ? a : b;
  }

  static constexpr size_t raw_chain_block_offset_limit =
      static_cast<size_t>(~uint32_t{0});

  static constexpr size_t block_alignment =
      max_size(max_size(alignof(block_header), alignof(T)),
               max_size(alignof(rope_node), alignof(free_interval_record)));

  static constexpr size_t align_up(size_t v, size_t a) noexcept {
    return (v + a - 1) & ~(a - 1);
  }

  static constexpr size_t align_down(size_t v, size_t a) noexcept {
    return v & ~(a - 1);
  }

  static size_t align_up_delta(byte const* p, size_t a) noexcept {
    auto addr = reinterpret_cast<uintptr_t>(p);
    auto misalignment = addr & (a - 1);
    return misalignment == 0 ? size_t{0} : a - misalignment;
  }

  static bool ptr_is_block_aligned(void const* p) noexcept {
    return (reinterpret_cast<uintptr_t>(p) & (block_alignment - 1)) == 0;
  }

  static constexpr size_t round_down_to_multiple(size_t v, size_t a) noexcept {
    return a <= 1 ? v : v - (v % a);
  }

  static constexpr size_t size_t_max() noexcept { return ~size_t{0}; }

  static constexpr size_t allocator_size_type_max() noexcept {
    if constexpr (sizeof(size_type) < sizeof(size_t))
      return static_cast<size_t>(static_cast<size_type>(~size_type{0}));
    else
      return size_t_max();
  }

  static constexpr size_t optional_test_block_limit() noexcept {
#ifdef OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES
    static_assert(OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES > 0,
                  "OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES must be positive");
    return static_cast<size_t>(OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES);
#else
    return size_t_max();
#endif
  }

  static constexpr size_t unaligned_max_chain_block_bytes() noexcept {
    return min_size(
        min_size(raw_chain_block_offset_limit, allocator_size_type_max()),
        optional_test_block_limit());
  }

  static constexpr size_t max_chain_block_bytes() noexcept {
    return align_down(unaligned_max_chain_block_bytes(), block_alignment);
  }

  static constexpr size_t allocator_request_granularity() noexcept {
    if constexpr (requires { Allocator::allocation_granularity; })
      return static_cast<size_t>(Allocator::allocation_granularity);
    else
      return 1;
  }

  static constexpr size_t allocator_request_byte_limit() noexcept {
    auto limit = allocator_size_type_max();
    if constexpr (requires { Allocator::max_allocation_request_bytes; }) {
      auto safe = static_cast<size_t>(Allocator::max_allocation_request_bytes);
      limit = min_size(limit, safe);
    }
    return limit;
  }

  static constexpr size_t allocator_rounded_request_limit() noexcept {
    return round_down_to_multiple(allocator_request_byte_limit(),
                                  allocator_request_granularity());
  }

  static constexpr size_t max_chain_block_request_bytes() noexcept {
    return align_down(
        min_size(max_chain_block_bytes(), allocator_rounded_request_limit()),
        block_alignment);
  }

  static constexpr bool checked_add(size_t a, size_t b, size_t& out) noexcept {
    if (a > size_t_max() - b) return false;
    out = a + b;
    return true;
  }

  static constexpr bool checked_mul(size_t a, size_t b, size_t& out) noexcept {
    if (a != 0 && b > size_t_max() / a) return false;
    out = a * b;
    return true;
  }

  static constexpr uintptr_t uintptr_t_max() noexcept { return ~uintptr_t{0}; }

  static constexpr bool checked_uintptr_add(uintptr_t a, size_t b,
                                            uintptr_t& out) noexcept {
    if constexpr (sizeof(size_t) > sizeof(uintptr_t)) {
      if (b > static_cast<size_t>(uintptr_t_max())) return false;
    }
    auto ub = static_cast<uintptr_t>(b);
    if (a > uintptr_t_max() - ub) return false;
    out = a + ub;
    return true;
  }

  static constexpr bool checked_align_up(size_t v, size_t a,
                                         size_t& out) noexcept {
    if (a == 0) return false;
    size_t rem = v & (a - 1);
    if (rem == 0) {
      out = v;
      return true;
    }
    return checked_add(v, a - rem, out);
  }

  static size_t checked_add_or_trap(size_t a, size_t b) noexcept {
    size_t out = 0;
    detail::assert_that(checked_add(a, b, out));
    return out;
  }

  static size_t checked_mul_or_trap(size_t a, size_t b) noexcept {
    size_t out = 0;
    detail::assert_that(checked_mul(a, b, out));
    return out;
  }

  static size_t checked_align_up_or_trap(size_t v, size_t a) noexcept {
    size_t out = 0;
    detail::assert_that(checked_align_up(v, a, out));
    return out;
  }

  template <class D>
  static constexpr bool sized_difference_to_size_t(D diff,
                                                   size_t& out) noexcept {
    using U = remove_cvref_t<D>;
    if constexpr (!is_integral_v<U> || is_same_v<U, bool>) {
      return false;
    } else if constexpr (is_signed_v<U>) {
      if (diff < U{0}) return false;
      using Unsigned = make_unsigned_t<U>;
      auto u = static_cast<Unsigned>(diff);
      if constexpr (sizeof(Unsigned) > sizeof(size_t)) {
        if (u > static_cast<Unsigned>(size_t_max())) return false;
      }
      out = static_cast<size_t>(u);
      return true;
    } else if constexpr (is_unsigned_v<U>) {
      if constexpr (sizeof(U) > sizeof(size_t)) {
        if (diff > static_cast<U>(size_t_max())) return false;
      }
      out = static_cast<size_t>(diff);
      return true;
    } else {
      return false;
    }
  }

  template <class R>
  static range_count_result range_count_if_sized(R& r) {
    if constexpr (SizedRange<R>) {
      size_t count = 0;
      if (sized_difference_to_size_t(r.end() - r.begin(), count))
        return {true, count};
    }
    return {false, 0};
  }

  static constexpr size_t header_overhead() noexcept {
    return align_up(sizeof(block_header), block_alignment);
  }

  static constexpr bool minimum_block_bytes(size_t& out) noexcept {
    size_t with_elem = 0;
    if (!checked_add(header_overhead(), sizeof(T), with_elem)) return false;
    return checked_add(with_elem, sizeof(rope_node), out);
  }

  static constexpr bool effective_block_limit_holds_one_piece() noexcept {
    size_t minimum = 0;
    return minimum_block_bytes(minimum) && minimum <= max_chain_block_bytes();
  }

  static constexpr size_t minimum_fresh_block_request_bytes() noexcept {
    size_t minimum = 0;
    if (!minimum_block_bytes(minimum)) return 0;
    size_t request = 0;
    if (!checked_align_up(minimum, block_alignment, request)) return 0;
    return request;
  }

  static constexpr bool fresh_block_request_limit_holds_one_piece() noexcept {
    auto minimum = minimum_fresh_block_request_bytes();
    return minimum != 0 && minimum <= max_chain_block_request_bytes();
  }

  static constexpr bool block_request_admissible(size_t min_bytes) noexcept {
    if (min_bytes == 0 || min_bytes > max_chain_block_bytes()) return false;
    size_t request = 0;
    if (!checked_align_up(min_bytes, block_alignment, request)) return false;
    return request <= max_chain_block_request_bytes();
  }

  static constexpr size_t max_piece_elems() noexcept {
    size_t reserved = 0;
    if (!checked_add(header_overhead(), sizeof(rope_node), reserved)) return 0;
    if (max_chain_block_bytes() <= reserved) return 0;
    return (max_chain_block_bytes() - reserved) / sizeof(T);
  }

  static constexpr size_t max_fresh_dense_piece_elems() noexcept {
    size_t reserved = 0;
    if (!checked_add(header_overhead(), sizeof(rope_node), reserved)) return 0;
    auto limit =
        min_size(max_chain_block_bytes(), max_chain_block_request_bytes());
    if (limit <= reserved) return 0;
    auto by_request = (limit - reserved) / sizeof(T);
    return min_size(by_request, max_piece_elems());
  }

  static constexpr size_t max_fresh_node_block_nodes() noexcept {
    auto limit =
        min_size(max_chain_block_bytes(), max_chain_block_request_bytes());
    if (limit <= header_overhead()) return 0;

    auto n = (limit - header_overhead()) / sizeof(rope_node);
    while (n > 0) {
      size_t node_bytes = 0;
      size_t bytes = 0;
      size_t request = 0;
      if (checked_mul(n, sizeof(rope_node), node_bytes) &&
          checked_add(header_overhead(), node_bytes, bytes) &&
          checked_align_up(bytes, block_alignment, request) && request <= limit)
        return n;
      --n;
    }
    return 0;
  }

  static constexpr bool allocator_request_admissible(size_t bytes) noexcept {
    if (bytes == 0 || bytes > allocator_size_type_max()) return false;
    return bytes <= allocator_rounded_request_limit();
  }

  static constexpr bool scratch_pointer_array_payload_bytes(
      size_t count, size_t& out) noexcept {
    return checked_mul(count, sizeof(rope_node*), out);
  }

  static constexpr bool scratch_pointer_array_request_bytes(
      size_t count, size_t& out) noexcept {
    if (count == 0) {
      out = 0;
      return true;
    }

    size_t pointer_bytes = 0;
    if (!scratch_pointer_array_payload_bytes(count, pointer_bytes))
      return false;
    if (!checked_add(pointer_bytes, alignof(rope_node*) - size_t{1}, out))
      return false;

    // Scratch is not chain-block storage, but a chain_allocator request can
    // still be page-rounded internally.  Reject oversized requests before the
    // size_type cast so that rounding cannot wrap the allocator byte count.
    return allocator_request_admissible(out);
  }

  static constexpr bool scratch_pointer_array_request_admissible(
      size_t count) noexcept {
    size_t request_bytes = 0;
    return scratch_pointer_array_request_bytes(count, request_bytes);
  }

  static size_t scratch_pointer_array_payload_bytes_or_trap(
      size_t count) noexcept {
    size_t pointer_bytes = 0;
    detail::assert_that(
        scratch_pointer_array_payload_bytes(count, pointer_bytes));
    return pointer_bytes;
  }

  static size_t scratch_pointer_array_request_bytes_or_trap(
      size_t count) noexcept {
    size_t request_bytes = 0;
    detail::assert_that(
        scratch_pointer_array_request_bytes(count, request_bytes));
    return request_bytes;
  }

  static_assert(block_alignment != 0 &&
                    (block_alignment & (block_alignment - 1)) == 0,
                "chain block_alignment must be a power of two");
  static_assert(allocator_request_granularity() > 0,
                "Allocator::allocation_granularity must be positive");
  static_assert(max_chain_block_bytes() % block_alignment == 0,
                "chain effective block limit must be block-aligned");
  static_assert(effective_block_limit_holds_one_piece(),
                "OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES / chain block limit too "
                "small for chain<T, Allocator>: it must hold "
                "header_overhead() + sizeof(T) + sizeof(rope_node)");
  static_assert(fresh_block_request_limit_holds_one_piece(),
                "chain<T, Allocator> allocator request limit too small: "
                "max_chain_block_request_bytes() must hold "
                "header_overhead() + sizeof(T) + sizeof(rope_node)");
  static_assert(max_piece_elems() > 0,
                "chain<T, Allocator> block limit cannot hold one element "
                "and one rope_node");
  static_assert(max_fresh_dense_piece_elems() > 0,
                "chain<T, Allocator> fresh block request limit cannot hold "
                "one dense linearize piece");
  static_assert(max_fresh_node_block_nodes() > 0,
                "chain<T, Allocator> fresh block request limit cannot hold "
                "one relocated rope_node");

  static uint32_t block_offset(size_t off) noexcept {
    detail::assert_that(off <= raw_chain_block_offset_limit);
    detail::assert_that(off <= max_chain_block_bytes());
    // Checked block-local offset narrowing; all callers proved the offset
    // fits in the private uint32_t block metadata representation.
    return static_cast<uint32_t>(off);
  }

  static uint32_t block_offset(block_header* blk, size_t off) noexcept {
    detail::assert_that(off <= static_cast<size_t>(blk->total_size));
    return block_offset(off);
  }

  static uint32_t block_offset_from(block_header* blk,
                                    byte const* ptr) noexcept {
    auto* base = reinterpret_cast<byte const*>(blk);
    auto delta = ptr - base;
    detail::assert_that(delta >= 0);
    return block_offset(blk, static_cast<size_t>(delta));
  }

  static uint32_t block_watermark(size_t bytes) noexcept {
    return block_offset(bytes);
  }

  static uint32_t block_watermark(block_header* blk, size_t bytes) noexcept {
    detail::assert_that(bytes <= static_cast<size_t>(blk->total_size));
    return block_watermark(bytes);
  }

  static void advance_elem_wm(block_header* blk, size_t bytes) noexcept {
    auto next = checked_add_or_trap(static_cast<size_t>(blk->elem_wm), bytes);
    blk->elem_wm = block_watermark(blk, next);
  }

  static void advance_node_wm(block_header* blk, size_t bytes) noexcept {
    auto next = checked_add_or_trap(static_cast<size_t>(blk->node_wm), bytes);
    blk->node_wm = block_watermark(blk, next);
  }

  static size_t element_bytes(size_t n) noexcept {
    return checked_mul_or_trap(n, sizeof(T));
  }

  static size_t dense_block_bytes_for_piece(size_t n) noexcept {
    detail::assert_that(n > 0);
    detail::assert_that(n <= max_fresh_dense_piece_elems());
    auto bytes = checked_add_or_trap(header_overhead(), element_bytes(n));
    bytes = checked_add_or_trap(bytes, sizeof(rope_node));
    detail::assert_that(block_request_admissible(bytes));
    return bytes;
  }

  static size_t node_block_bytes_for_nodes(size_t n) noexcept {
    detail::assert_that(n > 0);
    detail::assert_that(n <= max_fresh_node_block_nodes());
    auto node_bytes = checked_mul_or_trap(n, sizeof(rope_node));
    auto bytes = checked_add_or_trap(header_overhead(), node_bytes);
    detail::assert_that(block_request_admissible(bytes));
    return bytes;
  }

  static uint32_t piece_count(size_t n) noexcept {
    detail::assert_that(n <= max_piece_elems());
    // Checked piece-length narrowing; a single rope_node may describe only
    // max_piece_elems() elements.
    return static_cast<uint32_t>(n);
  }

  static bool try_piece_count_add(uint32_t a, uint32_t b,
                                  uint32_t& out) noexcept {
    size_t sum = 0;
    if (!checked_add(static_cast<size_t>(a), static_cast<size_t>(b), sum))
      return false;
    if (sum > max_piece_elems()) return false;
    // Checked by the max_piece_elems() bound above.
    out = static_cast<uint32_t>(sum);
    return true;
  }

  static uint32_t piece_count_add(uint32_t a, uint32_t b) noexcept {
    uint32_t out = 0;
    detail::assert_that(try_piece_count_add(a, b, out));
    return out;
  }

  static byte* elem_start(block_header* blk) noexcept {
    return reinterpret_cast<byte*>(blk) + header_overhead();
  }

  static byte* elem_end(block_header* blk) noexcept {
    return elem_start(blk) + blk->elem_wm;
  }

  static byte* node_region_start(block_header* blk) noexcept {
    return reinterpret_cast<byte*>(blk) + blk->total_size - blk->node_wm;
  }

  static bool has_elem_capacity(block_header* blk, size_t n) noexcept {
    return header_overhead() + blk->elem_wm + n + blk->node_wm <=
           blk->total_size;
  }

  static size_t empty_block_append_capacity(block_header const* blk) noexcept {
    if (!blk) return 0;
    size_t reserved = 0;
    if (!checked_add(header_overhead(), sizeof(rope_node), reserved)) return 0;
    auto total = static_cast<size_t>(blk->total_size);
    if (total <= reserved) return 0;
    auto elems = (total - reserved) / sizeof(T);
    if (elems > max_piece_elems()) elems = max_piece_elems();
    return elems;
  }

  static size_t empty_block_dense_capacity(block_header const* blk,
                                           size_t node_count) noexcept {
    if (!blk || node_count == 0) return 0;
    size_t node_bytes{};
    size_t reserved{};
    if (!checked_mul(node_count, sizeof(rope_node), node_bytes) ||
        !checked_add(header_overhead(), node_bytes, reserved))
      return 0;
    auto total = static_cast<size_t>(blk->total_size);
    if (total <= reserved) return 0;
    auto elems = (total - reserved) / sizeof(T);
    if (elems > max_piece_elems()) elems = max_piece_elems();
    return elems;
  }

  static void poison_block_interior(block_header* blk) noexcept {
    OGI_POISON(elem_start(blk), blk->total_size - header_overhead());
  }

  static bool has_node_capacity(block_header* blk) noexcept {
    return header_overhead() + blk->elem_wm + blk->node_wm +
               sizeof(rope_node) <=
           blk->total_size;
  }

  static bool has_capacity_for(block_header* blk, size_t element_count,
                               size_t node_count) noexcept {
    if (!blk) return false;
    size_t element_bytes_needed{};
    size_t node_bytes_needed{};
    size_t used{};
    size_t needed{};
    return checked_mul(element_count, sizeof(T), element_bytes_needed) &&
           checked_mul(node_count, sizeof(rope_node), node_bytes_needed) &&
           checked_add(header_overhead(), static_cast<size_t>(blk->elem_wm),
                       used) &&
           checked_add(used, static_cast<size_t>(blk->node_wm), used) &&
           checked_add(used, element_bytes_needed, needed) &&
           checked_add(needed, node_bytes_needed, needed) &&
           needed <= static_cast<size_t>(blk->total_size);
  }

  static constexpr size_t preferred_block_bytes() noexcept {
    constexpr size_t min_elems = 64;
    constexpr size_t min_nodes = 2;

    size_t elem_bytes = 0;
    size_t node_bytes = 0;
    size_t want = 0;
    size_t tmp = 0;
    bool want_ok = checked_mul(min_elems, sizeof(T), elem_bytes) &&
                   checked_mul(min_nodes, sizeof(rope_node), node_bytes) &&
                   checked_add(header_overhead(), elem_bytes, tmp) &&
                   checked_add(tmp, node_bytes, want);
    if (want_ok) {
      auto chosen = want < 4096 ? size_t{4096} : want;
      size_t request = 0;
      if (checked_align_up(chosen, block_alignment, request) &&
          request <= max_chain_block_request_bytes())
        return request;
    }

    return max_chain_block_request_bytes();
  }

  // ── priority generation ───────────────────────────────────────────

  static uint32_t priority_from_hash(uintptr_t h) noexcept {
    // Intentional hash narrowing for treap priority bits; this is not a
    // block-local offset or piece-count conversion.
    return static_cast<uint32_t>(h);
  }

  static uint32_t node_priority(rope_node* n) noexcept {
    auto h = reinterpret_cast<uintptr_t>(n);
    h ^= h >> 16;
    h *= 0x45d9f3b;
    h ^= h >> 16;
    return priority_from_hash(h);
  }

  // ── intrusive node allocation ─────────────────────────────────────

  static rope_node* alloc_rope_node_slot(block_header* blk) noexcept {
    detail::assert_that(blk != nullptr);
    detail::assert_that(has_node_capacity(blk));
    byte* slot_addr = reinterpret_cast<byte*>(blk) + blk->total_size -
                      blk->node_wm - sizeof(rope_node);
    OGI_UNPOISON(slot_addr, sizeof(rope_node));
    advance_node_wm(blk, sizeof(rope_node));
    return reinterpret_cast<rope_node*>(slot_addr);
  }

  rope_node* alloc_rope_node(block_header* prefer) noexcept {
    block_header* blk = prefer;
    if (!blk || !has_node_capacity(blk)) blk = tail_block_;
    if (!blk || !has_node_capacity(blk)) {
      blk = allocate_block();
      tail_block_ = blk;
    }

    auto* nd = alloc_rope_node_slot(blk);
    nd->start = {};
    nd->block = blk;
    nd->subtree_size = 0;
    nd->left = {};
    nd->right = {};
    nd->leaf_prev = {};
    nd->leaf_next = {};
    nd->count = 0;
    nd->priority = node_priority(nd);
    ++total_nodes_;
    return nd;
  }

  // ── block management ──────────────────────────────────────────────

  static block_header* initialize_unlinked_block(segment_t kept) noexcept {
    detail::assert_that(kept.data != nullptr);
    auto total = static_cast<size_t>(kept.count);
    detail::assert_that(total <= max_chain_block_bytes());
    detail::assert_that((total % block_alignment) == 0);

    detail::assert_that(ptr_is_block_aligned(kept.data));

    auto* blk = reinterpret_cast<block_header*>(kept.data);
    blk->prev = {};
    blk->next = {};
    blk->total_size = kept.count;
    blk->elem_wm = 0;
    blk->node_wm = 0;
    blk->free_start = 0;
    blk->free_end = 0;
    blk->free_next = 0;
    blk->live_elem_mark = 0;
    poison_block_interior(blk);
    return blk;
  }

  block_header* try_allocate_unlinked_block_bytes(size_t min_bytes) noexcept {
    detail::assert_that(min_bytes <= max_chain_block_bytes());
    auto request_bytes = checked_align_up_or_trap(min_bytes, block_alignment);
    detail::assert_that(request_bytes > 0);
    detail::assert_that(request_bytes <= max_chain_block_request_bytes());

    auto seg = detail::try_chain_allocate(
        *alloc_, static_cast<size_type>(request_bytes));
    if (seg.data == nullptr) return nullptr;
    detail::assert_that(seg.data != nullptr);
    detail::assert_that(static_cast<size_t>(seg.count) >= request_bytes);

    auto seg_count = static_cast<size_t>(seg.count);
    auto prefix = align_up_delta(seg.data, block_alignment);
    detail::assert_that(prefix <= seg_count);
    auto usable = seg_count - prefix;
    auto keep =
        align_down(min_size(usable, max_chain_block_bytes()), block_alignment);
    detail::assert_that(keep >= request_bytes);

    auto* kept_data = seg.data + prefix;
    if (prefix > 0) {
      alloc_->deallocate(seg.data, static_cast<size_type>(prefix));
      // The unaligned prefix is allocator-owned again; never make it part of
      // this chain block.
    }

    auto kept_count = static_cast<size_type>(keep);
    if (usable > keep) {
      auto suffix = static_cast<size_type>(usable - keep);
      alloc_->deallocate(kept_data + keep, suffix);
      // The suffix is allocator-owned again; only initialize the kept prefix.
    }

    return initialize_unlinked_block(segment_t{kept_data, kept_count});
  }

  block_header* allocate_unlinked_block_bytes(size_t min_bytes) noexcept {
    auto* result = try_allocate_unlinked_block_bytes(min_bytes);
    detail::assert_that(result != nullptr);
    return result;
  }

  segment_t allocate_scratch_bytes(size_t request_bytes) noexcept {
    // Scratch extents are not chain blocks.  They may be at-least allocator
    // results, so callers must deallocate the returned segment.count exactly.
    detail::assert_that(allocator_request_admissible(request_bytes));
    auto seg = alloc_->allocate(static_cast<size_type>(request_bytes));
    detail::assert_that(seg.data != nullptr);
    detail::assert_that(static_cast<size_t>(seg.count) >= request_bytes);
    return seg;
  }

  static void append_block(block_header*& head, block_header*& tail,
                           block_header* blk) noexcept {
    detail::assert_that(blk != nullptr);
    detail::assert_that(blk->prev == nullptr && blk->next == nullptr);
    if (!head) {
      head = blk;
    } else {
      detail::assert_that(tail != nullptr);
      tail->next = blk;
      blk->prev = tail;
    }
    tail = blk;
  }

  void append_block_to_current_list(block_header* blk) noexcept {
    append_block(block_head_, block_list_tail_, blk);
  }

  static size_t append_block_request_bytes_for_elems(
      size_t desired_elems) noexcept {
    if (desired_elems == 0) desired_elems = 1;
    auto chunk = desired_elems < max_fresh_dense_piece_elems()
                     ? desired_elems
                     : max_fresh_dense_piece_elems();
    auto bytes = dense_block_bytes_for_piece(chunk);
    auto preferred = preferred_block_bytes();
    if (preferred > bytes && block_request_admissible(preferred))
      bytes = preferred;
    return bytes;
  }

  static size_t dense_block_request_bytes_for_elems_and_nodes(
      size_t desired_elems, size_t node_count) noexcept {
    if (desired_elems == 0 || node_count == 0) return 0;
    size_t node_bytes{};
    size_t fixed{};
    if (!checked_mul(node_count, sizeof(rope_node), node_bytes) ||
        !checked_add(header_overhead(), node_bytes, fixed) ||
        fixed >= max_chain_block_bytes())
      return 0;
    auto maximum = (max_chain_block_bytes() - fixed) / sizeof(T);
    if (maximum > max_piece_elems()) maximum = max_piece_elems();
    if (maximum == 0) return 0;
    auto chunk = desired_elems < maximum ? desired_elems : maximum;
    size_t element_bytes_needed{};
    size_t minimum{};
    size_t request{};
    if (!checked_mul(chunk, sizeof(T), element_bytes_needed) ||
        !checked_add(fixed, element_bytes_needed, minimum) ||
        !checked_align_up(minimum, block_alignment, request) ||
        request > max_chain_block_request_bytes())
      return 0;
    auto preferred = preferred_block_bytes();
    size_t preferred_fixed{};
    if (preferred > request &&
        checked_add(header_overhead(), node_bytes, preferred_fixed) &&
        preferred > preferred_fixed &&
        (preferred - preferred_fixed) / sizeof(T) >= chunk &&
        block_request_admissible(preferred))
      request = preferred;
    return request;
  }

  block_header* allocate_unlinked_append_block(
      size_t desired_elems = 1) noexcept {
    return allocate_unlinked_block_bytes(
        append_block_request_bytes_for_elems(desired_elems));
  }

  block_header* try_allocate_unlinked_append_block(
      size_t desired_elems = 1) noexcept {
    return try_allocate_unlinked_block_bytes(
        append_block_request_bytes_for_elems(desired_elems));
  }

  block_header* allocate_append_block(size_t desired_elems = 1) noexcept {
    block_header* blk = pop_reserved_append_block();
    if (!blk) blk = allocate_unlinked_append_block(desired_elems);
    append_block_to_current_list(blk);
    return blk;
  }

  block_header* allocate_block() noexcept {
    auto* blk = allocate_unlinked_block_bytes(preferred_block_bytes());
    append_block_to_current_list(blk);
    return blk;
  }

  static bool has_free_intervals(block_header const* blk) noexcept {
    return blk->free_start != blk->free_end;
  }

  static free_interval_record* free_interval_at(block_header* blk,
                                                uint32_t off) noexcept {
    return reinterpret_cast<free_interval_record*>(
        reinterpret_cast<byte*>(blk) + off);
  }

  static free_interval_record const* free_interval_at(block_header const* blk,
                                                      uint32_t off) noexcept {
    return reinterpret_cast<free_interval_record const*>(
        reinterpret_cast<byte const*>(blk) + off);
  }

  uint32_t alloc_free_interval_record(block_header* blk) noexcept {
    if (!has_node_capacity(blk)) return 0;

    byte* slot_addr = reinterpret_cast<byte*>(blk) + blk->total_size -
                      blk->node_wm - sizeof(rope_node);
    OGI_UNPOISON(slot_addr, sizeof(free_interval_record));
    advance_node_wm(blk, sizeof(rope_node));
    auto off = block_offset_from(blk, slot_addr);
    auto* rec = reinterpret_cast<free_interval_record*>(slot_addr);
    rec->start = 0;
    rec->end = 0;
    rec->next = 0;
    return off;
  }

  bool try_mark_free_interval(block_header* blk, uint32_t start,
                              uint32_t end) noexcept {
    detail::assert_that(start < end && end <= blk->total_size);
    if (!has_free_intervals(blk)) {
      blk->free_start = start;
      blk->free_end = end;
      return true;
    }

    auto rec_off = alloc_free_interval_record(blk);
    if (rec_off == 0) return false;

    auto* rec = free_interval_at(blk, rec_off);
    rec->start = start;
    rec->end = end;
    rec->next = blk->free_next;
    blk->free_next = rec_off;
    return true;
  }

  void mark_free_interval(block_header* blk, uint32_t start,
                          uint32_t end) noexcept {
    detail::assert_that(try_mark_free_interval(blk, start, end));
  }

  bool free_interval_covers(block_header* blk, size_t cursor,
                            size_t& covered_end) noexcept {
    bool found = false;
    auto visit = [&](uint32_t start, uint32_t end) noexcept {
      if (start <= cursor && cursor < end) {
        if (end > covered_end) covered_end = end;
        found = true;
      }
    };

    if (has_free_intervals(blk)) visit(blk->free_start, blk->free_end);
    for (auto off = blk->free_next; off != 0;) {
      auto* rec = free_interval_at(blk, off);
      auto next = rec->next;
      visit(rec->start, rec->end);
      off = next;
    }
    return found;
  }

  size_t next_free_interval_start(block_header* blk, size_t cursor,
                                  size_t total) noexcept {
    size_t next_start = total;
    auto visit = [&](uint32_t start, uint32_t) noexcept {
      if (start > cursor && start < next_start) next_start = start;
    };

    if (has_free_intervals(blk)) visit(blk->free_start, blk->free_end);
    for (auto off = blk->free_next; off != 0;) {
      auto* rec = free_interval_at(blk, off);
      auto next = rec->next;
      visit(rec->start, rec->end);
      off = next;
    }
    return next_start;
  }

  static bool debug_byte_range_unpoisoned(void const* p, size_t n) noexcept {
    auto* b = static_cast<unsigned char const*>(p);
    for (size_t i = 0; i < n; ++i) {
      if (sanitizer::address_is_poisoned(b + i)) return false;
    }
    return true;
  }

  static bool debug_interval_range_valid(block_header const* blk,
                                         uint32_t start,
                                         uint32_t end) noexcept {
    if (start >= end) return false;
    return static_cast<size_t>(end) <= static_cast<size_t>(blk->total_size);
  }

  static size_t debug_possible_free_interval_record_slots(
      block_header const* blk) noexcept {
    if (!blk) return 0;
    auto total = static_cast<size_t>(blk->total_size);
    auto node_wm = static_cast<size_t>(blk->node_wm);
    if (node_wm > total) return 0;
    return node_wm / sizeof(rope_node);
  }

  static bool debug_free_interval_record_offset_valid(block_header const* blk,
                                                      uint32_t off) noexcept {
    if (off == 0) return false;
    if (!blk) return false;

    auto total = static_cast<size_t>(blk->total_size);
    auto node_wm = static_cast<size_t>(blk->node_wm);
    if (node_wm > total) return false;

    auto off_sz = static_cast<size_t>(off);
    auto node_begin = total - node_wm;
    if (off_sz < node_begin) return false;
    if (off_sz > total) return false;
    if (sizeof(free_interval_record) > total - off_sz) return false;
    if (sizeof(rope_node) > total - off_sz) return false;
    if (((total - off_sz) % sizeof(rope_node)) != 0) return false;

    auto* addr = reinterpret_cast<byte const*>(blk) + off_sz;
    auto aligned =
        (reinterpret_cast<uintptr_t>(addr) % alignof(rope_node)) == 0 &&
        (reinterpret_cast<uintptr_t>(addr) % alignof(free_interval_record)) ==
            0;
    if (!aligned) return false;
    return debug_byte_range_unpoisoned(addr, sizeof(free_interval_record));
  }

  template <class Visitor>
  static bool debug_validate_and_walk_free_intervals(block_header const* blk,
                                                     Visitor&& visit) noexcept {
    if (!blk) return false;
    if (!block_storage_representable(blk)) return false;

    if (!has_free_intervals(blk)) return blk->free_next == 0;

    if (!debug_interval_range_valid(blk, blk->free_start, blk->free_end))
      return false;
    visit(blk->free_start, blk->free_end, false);

    auto off = blk->free_next;
    auto remaining = debug_possible_free_interval_record_slots(blk);
    while (off != 0) {
      if (remaining == 0) return false;
      if (!debug_free_interval_record_offset_valid(blk, off)) return false;

      auto* rec = free_interval_at(blk, off);
      auto start = rec->start;
      auto end = rec->end;
      auto next = rec->next;
      if (!debug_interval_range_valid(blk, start, end)) return false;
      visit(start, end, true);

      --remaining;
      off = next;
    }

    return true;
  }

  struct debug_free_interval_stats_result {
    size_t interval_count{};
    size_t interval_bytes{};
    size_t record_slot_count{};
    bool valid{true};
  };

  static debug_free_interval_stats_result debug_free_interval_stats_for_block(
      block_header const* blk) noexcept {
    debug_free_interval_stats_result out{};
    out.valid = debug_validate_and_walk_free_intervals(
        blk, [&](uint32_t start, uint32_t end, bool record_slot) noexcept {
          out.interval_count = checked_add_or_trap(out.interval_count, 1);
          out.interval_bytes = checked_add_or_trap(
              out.interval_bytes,
              static_cast<size_t>(end) - static_cast<size_t>(start));
          if (record_slot)
            out.record_slot_count =
                checked_add_or_trap(out.record_slot_count, 1);
        });
    return out;
  }

  static size_t debug_count_returned_intervals(
      block_header const* blk) noexcept {
    return debug_free_interval_stats_for_block(blk).interval_count;
  }

  static size_t debug_returned_interval_bytes(
      block_header const* blk) noexcept {
    return debug_free_interval_stats_for_block(blk).interval_bytes;
  }

  static size_t debug_free_interval_record_slot_count(
      block_header const* blk) noexcept {
    return debug_free_interval_stats_for_block(blk).record_slot_count;
  }

  static size_t debug_node_wm_bytes(block_header const* blk) noexcept {
    return blk ? static_cast<size_t>(blk->node_wm) : size_t{0};
  }

  struct debug_block_list_stats_result {
    size_t count{};
    size_t bytes{};
    size_t largest{};
  };

  static debug_block_list_stats_result debug_accumulate_block_list_stats(
      block_header const* head) noexcept {
    debug_block_list_stats_result out{};
    for (auto* blk = head; blk; blk = blk->next) {
      auto bytes = static_cast<size_t>(blk->total_size);
      out.count = checked_add_or_trap(out.count, 1);
      out.bytes = checked_add_or_trap(out.bytes, bytes);
      if (bytes > out.largest) out.largest = bytes;
    }
    return out;
  }

  void deallocate_block_storage(block_header* blk) noexcept {
    auto* base = reinterpret_cast<byte*>(blk);
    auto total = static_cast<size_type>(blk->total_size);

    if (!has_free_intervals(blk)) {
      alloc_->deallocate(base, total);
      return;
    }

    size_t prefix_end = 0;
    size_t cursor = 0;
    while (cursor < total) {
      size_t covered_end = cursor;
      if (free_interval_covers(blk, cursor, covered_end)) {
        cursor = covered_end;
        continue;
      }

      size_t next_start = next_free_interval_start(blk, cursor, total);
      if (next_start > cursor) {
        if (cursor == 0) {
          // Keep the block header (and the interval-list head inside it)
          // addressable until all returned intervals have been consulted.
          prefix_end = next_start;
        } else {
          alloc_->deallocate(base + cursor,
                             static_cast<size_type>(next_start - cursor));
        }
      }
      cursor = next_start;
    }

    if (prefix_end > 0)
      alloc_->deallocate(base, static_cast<size_type>(prefix_end));
  }

  static bool block_storage_representable(block_header const* blk) noexcept {
    if (!blk) return false;
    if (!ptr_is_block_aligned(blk)) return false;
    auto total = static_cast<size_t>(blk->total_size);
    if (total > max_chain_block_bytes()) return false;
    if ((total % block_alignment) != 0) return false;
    return true;
  }

  bool committed_list_contains(block_header const* target) const noexcept {
    for (auto* blk = block_head_; blk; blk = blk->next) {
      if (blk == target) return true;
    }
    return false;
  }

  bool reserve_list_contains(block_header const* target) const noexcept {
    for (auto* blk = reserve_head_; blk; blk = blk->next) {
      if (blk == target) return true;
    }
    return false;
  }

  bool leaf_chain_references_block(block_header const* target) const noexcept {
    for (auto* nd = sentinel_.leaf_next; nd != &sentinel_; nd = nd->leaf_next) {
      if (nd->block == target) return true;
    }
    return false;
  }

  bool reserved_block_invariants_hold(block_header const* blk) const noexcept {
    if (!block_storage_representable(blk)) return false;
    if (blk->elem_wm != 0 || blk->node_wm != 0) return false;
    if (blk->free_start != 0 || blk->free_end != 0 || blk->free_next != 0)
      return false;
    if (empty_block_append_capacity(blk) == 0) return false;
    if (committed_list_contains(blk)) return false;
    if (leaf_chain_references_block(blk)) return false;
    return true;
  }

  void assert_reserved_block_invariants(
      block_header const* blk) const noexcept {
    detail::assert_that(reserved_block_invariants_hold(blk));
  }

  void append_reserved_block(block_header* blk) noexcept {
    detail::assert_that(blk != nullptr);
    detail::assert_that(blk->prev == nullptr && blk->next == nullptr);
    detail::assert_that(!reserve_list_contains(blk));
    assert_reserved_block_invariants(blk);

    auto cap = empty_block_append_capacity(blk);
    reserved_append_capacity_ =
        checked_add_or_trap(reserved_append_capacity_, cap);
    append_block(reserve_head_, reserve_tail_, blk);
  }

  block_header* pop_reserved_append_block() noexcept {
    block_header* blk = reserve_head_;
    if (!blk) return nullptr;
    assert_reserved_block_invariants(blk);

    auto cap = empty_block_append_capacity(blk);
    detail::assert_that(cap <= reserved_append_capacity_);
    reserved_append_capacity_ -= cap;

    reserve_head_ = blk->next;
    if (reserve_head_)
      reserve_head_->prev = nullptr;
    else
      reserve_tail_ = nullptr;
    blk->prev = nullptr;
    blk->next = nullptr;
    return blk;
  }

  block_header* pop_reserved_block_with_capacity(size_t element_count,
                                                 size_t node_count) noexcept {
    block_header* block = reserve_head_;
    while (block && !has_capacity_for(block, element_count, node_count))
      block = block->next;
    if (!block) return nullptr;
    assert_reserved_block_invariants(block);
    auto cap = empty_block_append_capacity(block);
    detail::assert_that(cap <= reserved_append_capacity_);
    reserved_append_capacity_ -= cap;
    if (block->prev)
      block->prev->next = block->next;
    else
      reserve_head_ = block->next;
    if (block->next)
      block->next->prev = block->prev;
    else
      reserve_tail_ = block->prev;
    block->prev = nullptr;
    block->next = nullptr;
    return block;
  }

  void free_all_reserved_blocks() noexcept {
    block_header* b = reserve_head_;
    while (b) {
      block_header* nxt = b->next;
      assert_reserved_block_invariants(b);
      b->prev = nullptr;
      b->next = nullptr;
      deallocate_block_storage(b);
      b = nxt;
    }
    reserve_head_ = {};
    reserve_tail_ = {};
    reserved_append_capacity_ = 0;
  }

  void free_block(block_header* blk) noexcept {
    if (blk->prev)
      blk->prev->next = blk->next;
    else
      block_head_ = blk->next;
    if (blk->next) blk->next->prev = blk->prev;
    if (block_list_tail_ == blk) block_list_tail_ = blk->prev;

    if (tail_block_ == blk) tail_block_ = {};
    if (head_block_ == blk) head_block_ = {};

    deallocate_block_storage(blk);
  }

  void free_all_blocks() noexcept {
    block_header* b = block_head_;
    while (b) {
      block_header* nxt = b->next;
      deallocate_block_storage(b);
      b = nxt;
    }
    block_head_ = {};
    block_list_tail_ = {};
    tail_block_ = {};
    head_block_ = {};
  }

  static void reset_empty_block_for_append_reuse(block_header* blk) noexcept {
    poison_block_interior(blk);
    blk->elem_wm = 0;
    blk->node_wm = 0;
    blk->free_start = 0;
    blk->free_end = 0;
    blk->free_next = 0;
    blk->live_elem_mark = 0;
  }

  void move_empty_committed_blocks_to_reserve_or_free() noexcept {
    block_header* b = block_head_;
    block_head_ = {};
    block_list_tail_ = {};
    tail_block_ = {};
    head_block_ = {};

    while (b) {
      block_header* nxt = b->next;
      b->prev = nullptr;
      b->next = nullptr;
      reset_empty_block_for_append_reuse(b);

      if (empty_block_append_capacity(b) > 0)
        append_reserved_block(b);
      else
        deallocate_block_storage(b);

      b = nxt;
    }
  }

  // ── leaf chain splicing ───────────────────────────────────────────

  void splice_before(rope_node* pos, rope_node* nd) noexcept {
    nd->leaf_prev = pos->leaf_prev;
    nd->leaf_next = pos;
    pos->leaf_prev->leaf_next = nd;
    pos->leaf_prev = nd;
  }

  void splice_after(rope_node* pos, rope_node* nd) noexcept {
    nd->leaf_next = pos->leaf_next;
    nd->leaf_prev = pos;
    pos->leaf_next->leaf_prev = nd;
    pos->leaf_next = nd;
  }

  void unlink_leaf(rope_node* nd) noexcept {
    nd->leaf_prev->leaf_next = nd->leaf_next;
    nd->leaf_next->leaf_prev = nd->leaf_prev;
  }

  // ── element construction helpers ──────────────────────────────────

  static size_t element_capacity_at_watermark(block_header* blk) noexcept {
    auto used = checked_add_or_trap(header_overhead(), blk->elem_wm);
    used = checked_add_or_trap(used, blk->node_wm);
    detail::assert_that(used <= static_cast<size_t>(blk->total_size));
    return (static_cast<size_t>(blk->total_size) - used) / sizeof(T);
  }

  static size_t appendable_piece_capacity(rope_node* nd,
                                          block_header* blk) noexcept {
    if (!nd || !blk || !nd->start || nd->block != blk) return 0;
    if (reinterpret_cast<byte*>(nd->start + nd->count) != elem_end(blk))
      return 0;
    detail::assert_that(static_cast<size_t>(nd->count) <= max_piece_elems());
    auto elem_avail = element_capacity_at_watermark(blk);
    auto piece_avail = max_piece_elems() - nd->count;
    return elem_avail < piece_avail ? elem_avail : piece_avail;
  }

  size_t current_tail_append_capacity() const noexcept {
    auto* tail = sentinel_.leaf_prev;
    if (tail == &sentinel_) return 0;
    // tail_block_ is only an append-path hint; the capacity definition is
    // based on the logical tail piece's physical block.
    return appendable_piece_capacity(const_cast<rope_node*>(tail), tail->block);
  }

  size_t tail_append_capacity_total() const noexcept {
    auto capacity = checked_add_or_trap(size_, current_tail_append_capacity());
    return checked_add_or_trap(capacity, reserved_append_capacity_);
  }

  template <class SourceCursor, class SourceTag>
  void construct_to_watermark_counted(block_header* blk, SourceCursor& src,
                                      size_t n, SourceTag,
                                      size_t& constructed) {
    constructed = 0;
    if (n == 0) return;
    detail::assert_that(n <= element_capacity_at_watermark(blk));

    auto bytes = element_bytes(n);
    byte* dst = elem_start(blk) + blk->elem_wm;
    OGI_UNPOISON(dst, bytes);

    if constexpr (is_same_v<SourceTag, copy_source_tag>) {
      if constexpr (is_trivially_copyable_v<T> &&
                    is_pointer_v<remove_cvref_t<SourceCursor>>) {
        memcpy(dst, src, bytes);
        src += n;
        constructed = n;
      } else {
        T* d = reinterpret_cast<T*>(dst);
        for (size_t i = 0; i < n; ++i) {
          ::new (static_cast<void*>(d + i)) T(src[i]);
          ++constructed;
        }
        src += n;
      }
    } else if constexpr (is_same_v<SourceTag, move_source_tag>) {
      if constexpr (is_trivially_copyable_v<T> &&
                    is_pointer_v<remove_cvref_t<SourceCursor>>) {
        memcpy(dst, src, bytes);
        src += n;
        constructed = n;
      } else {
        T* d = reinterpret_cast<T*>(dst);
        for (size_t i = 0; i < n; ++i) {
          ::new (static_cast<void*>(d + i)) T(ogi::move(src[i]));
          ++constructed;
        }
        src += n;
      }
    } else {
      static_assert(is_same_v<SourceTag, range_move_source_tag>);
      T* d = reinterpret_cast<T*>(dst);
      for (size_t i = 0; i < n; ++i) {
        ::new (static_cast<void*>(d + i)) T(ogi::move(*src));
        ++constructed;
        ++src;
      }
    }

    advance_elem_wm(blk, bytes);
  }

  template <class SourceCursor, class SourceTag>
  void construct_to_watermark(block_header* blk, SourceCursor& src, size_t n,
                              SourceTag tag) {
    size_t constructed = 0;
    construct_to_watermark_counted(blk, src, n, tag, constructed);
    detail::assert_that(constructed == n);
  }

  T* next_elem_slot(block_header* blk) noexcept {
    byte* addr = elem_start(blk) + blk->elem_wm;
    OGI_UNPOISON(addr, sizeof(T));
    advance_elem_wm(blk, sizeof(T));
    return reinterpret_cast<T*>(addr);
  }

  void try_deallocate_elem(block_header* blk, T* ptr, size_t count) noexcept {
    size_t bytes = element_bytes(count);
    auto* raw = reinterpret_cast<byte*>(ptr);
    if (bytes >= Allocator::min_hole_size) {
      auto start = block_offset_from(blk, raw);
      auto end_off = checked_add_or_trap(static_cast<size_t>(start), bytes);
      auto end = block_offset(blk, end_off);
      if (try_mark_free_interval(blk, start, end)) {
        alloc_->deallocate(raw, static_cast<size_type>(bytes));
        return;
      }
    }
    OGI_POISON(raw, bytes);
  }

  static bool byte_intervals_overlap(uintptr_t a_begin, uintptr_t a_end,
                                     uintptr_t b_begin,
                                     uintptr_t b_end) noexcept {
    return a_begin < b_end && b_begin < a_end;
  }

  static void element_byte_interval(T const* ptr, size_t count,
                                    uintptr_t& begin, uintptr_t& end) noexcept {
    begin = reinterpret_cast<uintptr_t>(ptr);
    auto bytes = element_bytes(count);
    detail::assert_that(checked_uintptr_add(begin, bytes, end));
  }

  bool source_overlaps_live_elements(T const* src,
                                     size_t count) const noexcept {
    if (count == 0) return false;

    uintptr_t src_begin = 0;
    uintptr_t src_end = 0;
    element_byte_interval(src, count, src_begin, src_end);

    if constexpr (requires {
                    alloc_->backing_may_overlap(src, src_end - src_begin);
                  }) {
      if (!alloc_->backing_may_overlap(src, src_end - src_begin)) return false;
    }

    for (auto* nd = sentinel_.leaf_next; nd != &sentinel_; nd = nd->leaf_next) {
#if OGI_CONTAINER_OBSERVABILITY
      ++alias_piece_scan_count_;
#endif
      if (nd->count == 0) continue;
      uintptr_t live_begin = 0;
      uintptr_t live_end = 0;
      element_byte_interval(nd->start, nd->count, live_begin, live_end);
      if (byte_intervals_overlap(src_begin, src_end, live_begin, live_end))
        return true;
    }
    return false;
  }

  expected<void, resource_errc> try_validate_contiguous_source(
      T const* src, size_t count, bool caller_proves_noalias) const noexcept {
    if (count != 0 && src == nullptr)
      return unexpected{resource_errc::invalid_region};
    if (count == 0) return {};
    size_t bytes{};
    if (!checked_mul(count, sizeof(T), bytes))
      return unexpected{resource_errc::arithmetic_overflow};
    auto begin = reinterpret_cast<uintptr_t>(src);
    if (bytes > UINTPTR_MAX - begin)
      return unexpected{resource_errc::arithmetic_overflow};

    if (caller_proves_noalias) {
#ifndef NDEBUG
      if (source_overlaps_live_elements(src, count))
        return unexpected{resource_errc::region_overlap};
#endif
      return {};
    }
    if (source_overlaps_live_elements(src, count))
      return unexpected{resource_errc::region_overlap};
    return {};
  }

  void validate_contiguous_source_non_overlapping(T const* src,
                                                  size_t count) const noexcept {
    // Phase I2 policy: contiguous self-overlap is not staged yet.  Trap before
    // any structural mutation rather than copying from overlapping storage.
    auto result = try_validate_contiguous_source(src, count, false);
    detail::assert_that(result.has_value());
  }

  size_t checked_size_growth(size_t count) const noexcept {
    return checked_add_or_trap(size_, count);
  }

  void note_tail_growth(size_t n) noexcept {
    if (!tree_valid_) return;
    pending_tail_delta_ = checked_add_or_trap(pending_tail_delta_, n);
  }

  void invalidate_tree_structural() noexcept {
    tree_valid_ = false;
    pending_tail_delta_ = 0;
  }

  void note_iterator_rank_hints_stale() noexcept {
    iterator_generation_ = checked_add_or_trap(iterator_generation_, 1);
  }

  bool repack_policy_has_active_threshold() const noexcept {
    return repack_policy_.piece_count_threshold != 0 ||
           repack_policy_.node_byte_ratio_threshold_percent != 0;
  }

  bool repack_piece_threshold_exceeded(
      debug_storage_stats const& stats) const noexcept {
    auto threshold = repack_policy_.piece_count_threshold;
    return threshold != 0 && stats.live_piece_count >= threshold;
  }

  bool repack_ratio_threshold_exceeded(
      debug_storage_stats const& stats) const noexcept {
    auto threshold = repack_policy_.node_byte_ratio_threshold_percent;
    if (threshold == 0) return false;
    auto numerator =
        checked_mul_or_trap(stats.live_rope_node_bytes, size_t{100});
    auto denominator =
        stats.payload_live_bytes == 0 ? size_t{1} : stats.payload_live_bytes;
    return (numerator / denominator) >= threshold;
  }

  bool repack_threshold_exceeded(
      debug_storage_stats const& stats) const noexcept {
    return repack_piece_threshold_exceeded(stats) ||
           repack_ratio_threshold_exceeded(stats);
  }

  void note_repack_observed() noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    repack_count_ = checked_add_or_trap(repack_count_, 1);
#endif
  }

  bool maybe_auto_repack_after_mutation() noexcept {
    if constexpr (!requires { Allocator::min_hole_size; }) {
      // Some test allocators exercise append-only chain paths but do not
      // provide the free-hole contract needed by consolidate().
      return false;
    } else {
      if (!repack_policy_.enabled) return false;
      if (!repack_policy_has_active_threshold()) return false;
      if (size_ == 0) return false;

      repack_ops_since_last_ = checked_add_or_trap(repack_ops_since_last_, 1);
      auto min_ops = repack_policy_.min_ops_between_repacks;
      if (min_ops != 0 && repack_ops_since_last_ < min_ops) return false;

      auto stats = debug_storage_stats_snapshot();
      if (!repack_threshold_exceeded(stats)) return false;

      consolidate();
      repack_ops_since_last_ = 0;
      note_repack_observed();
      return true;
    }
  }

  void flush_pending_tail_delta() noexcept {
    if (pending_tail_delta_ == 0) return;
    flush_rightmost(root_, pending_tail_delta_);
    pending_tail_delta_ = 0;
    note_treap_tail_flush_observed();
  }

  void prepare_valid_tree_for_incremental_update() noexcept {
    detail::assert_that(tree_valid_);
    flush_pending_tail_delta();
  }

  static rope_node* treap_leftmost_node(rope_node* n) noexcept {
    detail::assert_that(n != nullptr);
    while (n->left) n = n->left;
    return n;
  }

  static rope_node* treap_rightmost_node(rope_node* n) noexcept {
    detail::assert_that(n != nullptr);
    while (n->right) n = n->right;
    return n;
  }

  static void add_to_right_spine_subtree_size(rope_node* n,
                                              size_t delta) noexcept {
    while (n) {
      n->subtree_size = checked_add_or_trap(n->subtree_size, delta);
      n = n->right;
    }
  }

  static void unlink_block_from_run(piece_run& run,
                                    block_header* blk) noexcept {
    detail::assert_that(blk != nullptr);
    if (blk->prev)
      blk->prev->next = blk->next;
    else
      run.block_first = blk->next;

    if (blk->next)
      blk->next->prev = blk->prev;
    else
      run.block_last = blk->prev;

    blk->prev = nullptr;
    blk->next = nullptr;
  }

  void append_node_to_run(piece_run& run, rope_node* nd) noexcept {
    detail::assert_that(nd != nullptr);
    detail::assert_that(nd->leaf_prev == nullptr);
    detail::assert_that(nd->leaf_next == nullptr);
    nd->leaf_prev = run.last;
    nd->leaf_next = nullptr;
    if (run.last)
      run.last->leaf_next = nd;
    else
      run.first = nd;
    run.last = nd;
    ++run.node_count;
    run.elem_count = checked_add_or_trap(run.elem_count, nd->count);
  }

  struct in_flight_chunk_guard {
    chain* owner{};
    piece_run* run{};
    block_header* block{};
    T* first{};
    size_t constructed{};

    in_flight_chunk_guard(chain* o, piece_run* r, block_header* b,
                          T* f) noexcept
        : owner{o}, run{r}, block{b}, first{f} {}

    in_flight_chunk_guard(in_flight_chunk_guard const&) = delete;
    in_flight_chunk_guard& operator=(in_flight_chunk_guard const&) = delete;

    ~in_flight_chunk_guard() noexcept {
      if (!owner || !block) return;
      for (size_t i = 0; i < constructed; ++i) first[i].~T();
      if (constructed > 0) OGI_POISON(first, owner->element_bytes(constructed));
      if (run) unlink_block_from_run(*run, block);
      owner->deallocate_block_storage(block);
    }

    void release() noexcept {
      owner = nullptr;
      run = nullptr;
      block = nullptr;
      first = nullptr;
      constructed = 0;
    }
  };

  struct predecessor_extension_guard {
    chain* owner{};
    rope_node* node{};
    block_header* block{};
    T* first{};
    uint32_t old_count{};
    uint32_t old_elem_wm{};
    size_t reserved{};
    size_t constructed{};

    predecessor_extension_guard() noexcept = default;

    predecessor_extension_guard(predecessor_extension_guard const&) = delete;
    predecessor_extension_guard& operator=(predecessor_extension_guard const&) =
        delete;

    ~predecessor_extension_guard() noexcept { rollback(); }

    void arm(chain* o, rope_node* nd, size_t n) noexcept {
      detail::assert_that(owner == nullptr);
      detail::assert_that(o != nullptr);
      detail::assert_that(nd != nullptr);
      detail::assert_that(nd->block != nullptr);
      owner = o;
      node = nd;
      block = nd->block;
      first = reinterpret_cast<T*>(elem_start(block) + block->elem_wm);
      old_count = nd->count;
      old_elem_wm = block->elem_wm;
      reserved = n;
      constructed = 0;
    }

    void commit() noexcept {
      owner = nullptr;
      node = nullptr;
      block = nullptr;
      first = nullptr;
      old_count = 0;
      old_elem_wm = 0;
      reserved = 0;
      constructed = 0;
    }

    void rollback() noexcept {
      if (!owner || !block) return;
      for (size_t i = 0; i < constructed; ++i) first[i].~T();
      if (reserved > 0) OGI_POISON(first, owner->element_bytes(reserved));
      block->elem_wm = old_elem_wm;
      if (node) node->count = old_count;
      commit();
    }
  };

  struct piece_run_guard {
    chain* owner{};
    piece_run run{};

    explicit piece_run_guard(chain* o) noexcept : owner{o} {}

    piece_run_guard(piece_run_guard const&) = delete;
    piece_run_guard& operator=(piece_run_guard const&) = delete;

    ~piece_run_guard() noexcept {
      if (owner) owner->destroy_unspliced_run(run);
    }

    piece_run release() noexcept {
      owner = nullptr;
      piece_run out = run;
      run = {};
      return out;
    }
  };

  template <class SourceTag, class SourceCursor>
  piece_run build_dense_run(SourceCursor& src, size_t count, SourceTag tag) {
    detail::assert_that(count > 0);

    piece_run_guard guard{this};
    size_t remaining = count;

    while (remaining > 0) {
      auto chunk = remaining < max_fresh_dense_piece_elems()
                       ? remaining
                       : max_fresh_dense_piece_elems();
      block_header* blk =
          allocate_unlinked_block_bytes(dense_block_bytes_for_piece(chunk));
      append_block(guard.run.block_first, guard.run.block_last, blk);

      T* first = reinterpret_cast<T*>(elem_start(blk) + blk->elem_wm);
      in_flight_chunk_guard chunk_guard{this, &guard.run, blk, first};
      construct_to_watermark_counted(blk, src, chunk, tag,
                                     chunk_guard.constructed);
      detail::assert_that(chunk_guard.constructed == chunk);

      rope_node* nd = alloc_rope_node_slot(blk);
      nd->start = first;
      nd->block = blk;
      nd->subtree_size = chunk;
      nd->left = nullptr;
      nd->right = nullptr;
      nd->leaf_prev = nullptr;
      nd->leaf_next = nullptr;
      nd->count = piece_count(chunk);
      nd->priority = node_priority(nd);

      append_node_to_run(guard.run, nd);
      chunk_guard.release();
      remaining -= chunk;
    }

    detail::assert_that(guard.run.elem_count == count);
    return guard.release();
  }

  void destroy_unspliced_run(piece_run run) noexcept {
    for (rope_node* nd = run.first; nd;) {
      rope_node* next = nd->leaf_next;
      if (nd->start && nd->count > 0) {
        for (uint32_t i = 0; i < nd->count; ++i) nd->start[i].~T();
        OGI_POISON(nd->start, element_bytes(nd->count));
      }
      nd->start = nullptr;
      nd->block = nullptr;
      nd->subtree_size = 0;
      nd->left = nullptr;
      nd->right = nullptr;
      nd->leaf_prev = nullptr;
      nd->leaf_next = nullptr;
      nd->count = 0;
      nd = next;
    }

    for (block_header* blk = run.block_first; blk;) {
      block_header* next = blk->next;
      blk->prev = nullptr;
      blk->next = nullptr;
      deallocate_block_storage(blk);
      blk = next;
    }
  }

  void attach_run_blocks(piece_run& run) noexcept {
    block_header* first = run.block_first;
    if (!first) return;
    block_header* last = run.block_last;
    detail::assert_that(last != nullptr);
    detail::assert_that(first->prev == nullptr);
    detail::assert_that(last->next == nullptr);

    if (!block_head_) {
      block_head_ = first;
    } else {
      detail::assert_that(block_list_tail_ != nullptr);
      block_list_tail_->next = first;
      first->prev = block_list_tail_;
    }
    block_list_tail_ = last;

    run.block_first = nullptr;
    run.block_last = nullptr;
  }

  void splice_run_before(rope_node* pos, piece_run run) noexcept {
    detail::assert_that(pos != nullptr);
    detail::assert_that(run.first != nullptr && run.last != nullptr);
    detail::assert_that(run.first->leaf_prev == nullptr);
    detail::assert_that(run.last->leaf_next == nullptr);

    rope_node* prev = pos->leaf_prev;
    detail::assert_that(prev != nullptr);
    run.first->leaf_prev = prev;
    run.last->leaf_next = pos;
    prev->leaf_next = run.first;
    pos->leaf_prev = run.last;
  }

  void splice_run_after(rope_node* pos, piece_run run) noexcept {
    detail::assert_that(pos != nullptr);
    detail::assert_that(run.first != nullptr && run.last != nullptr);
    detail::assert_that(run.first->leaf_prev == nullptr);
    detail::assert_that(run.last->leaf_next == nullptr);

    rope_node* next = pos->leaf_next;
    detail::assert_that(next != nullptr);
    run.first->leaf_prev = pos;
    run.last->leaf_next = next;
    next->leaf_prev = run.last;
    pos->leaf_next = run.first;
  }

  rope_node* alloc_split_node_preserving_append_tail(
      block_header* prefer, block_header* element_block) noexcept {
    detail::assert_that(element_block != nullptr);

    block_header* storage = nullptr;
    if (prefer && has_node_capacity(prefer)) {
      storage = prefer;
    } else {
      storage = allocate_unlinked_block_bytes(node_block_bytes_for_nodes(1));
      append_block_to_current_list(storage);
    }

    rope_node* nd = alloc_rope_node_slot(storage);
    nd->start = nullptr;
    nd->block = element_block;
    nd->subtree_size = 0;
    nd->left = nullptr;
    nd->right = nullptr;
    nd->leaf_prev = nullptr;
    nd->leaf_next = nullptr;
    nd->count = 0;
    nd->priority = node_priority(nd);
    ++total_nodes_;
    return nd;
  }

  template <class SourceCursor, class SourceTag>
  void append_counted_range(SourceCursor& cursor, size_t count, SourceTag tag) {
    if (count == 0) return;
    auto final_size = checked_size_growth(count);

    size_t remaining = count;
    while (remaining > 0) {
      auto* tail = sentinel_.leaf_prev;

      // Fast path: fill the tail block without exceeding the per-piece
      // count limit.
      if (tail != &sentinel_) {
        auto* tail_blk = tail->block;
        auto avail = appendable_piece_capacity(tail, tail_blk);
        size_t n = remaining < avail ? remaining : avail;
        if (n > 0) {
          construct_to_watermark(tail_blk, cursor, n, tag);
          tail_block_ = tail_blk;
          tail->count = piece_count_add(tail->count, piece_count(n));
          size_ += n;
          note_tail_growth(n);
          remaining -= n;
          continue;
        }
      }

      // Slow path: new append block + new rope node, then fill it.
      block_header* blk = allocate_append_block(remaining);
      T* slot = reinterpret_cast<T*>(elem_start(blk) + blk->elem_wm);
      construct_to_watermark(blk, cursor, 1, tag);
      --remaining;

      rope_node* nd = alloc_rope_node(blk);
      nd->start = slot;
      nd->block = blk;
      nd->count = 1;
      nd->subtree_size = 1;
      tail_block_ = blk;
      splice_before(&sentinel_, nd);
      size_++;
      invalidate_tree_structural();

      auto avail = appendable_piece_capacity(nd, blk);
      size_t n = remaining < avail ? remaining : avail;
      if (n > 0) {
        construct_to_watermark(blk, cursor, n, tag);
        nd->count = piece_count_add(nd->count, piece_count(n));
        size_ += n;
        remaining -= n;
      }
    }

    detail::assert_that(size_ == final_size);
    note_iterator_rank_hints_stale();
    (void)maybe_auto_repack_after_mutation();
  }

  debug_dense_run_summary summarize_unspliced_run(
      piece_run run) const noexcept {
    debug_dense_run_summary summary{};
    summary.node_count = run.node_count;
    summary.elem_count = run.elem_count;
    summary.min_piece_count = run.node_count == 0 ? 0 : size_t_max();

    size_t observed_nodes = 0;
    size_t observed_elems = 0;
    for (rope_node* nd = run.first; nd; nd = nd->leaf_next) {
      ++observed_nodes;
      auto count = static_cast<size_t>(nd->count);
      observed_elems = checked_add_or_trap(observed_elems, count);
      if (count == 0 || count > max_piece_elems())
        summary.all_piece_counts_representable = false;
      if (count < summary.min_piece_count) summary.min_piece_count = count;
      if (count > summary.max_piece_count) summary.max_piece_count = count;
    }

    for (block_header* blk = run.block_first; blk; blk = blk->next)
      ++summary.block_count;

    detail::assert_that(observed_nodes == run.node_count);
    detail::assert_that(observed_elems == run.elem_count);
    return summary;
  }

 public:
  // ── iterator ──────────────────────────────────────────────────────

  template <bool Const>
  class iter {
    using node_ptr = conditional_t<Const, const rope_node*, rope_node*>;
    using pointer = conditional_t<Const, const T*, T*>;
    using reference = conditional_t<Const, const T&, T&>;

    node_ptr node_;
    uint32_t offset_;
    size_t index_;
    size_t generation_;

    friend class chain;
    friend class iter<!Const>;
    iter(node_ptr n, uint32_t o, size_t i, size_t g) noexcept
        : node_{n}, offset_{o}, index_{i}, generation_{g} {}

   public:
    using value_type = T;

    iter() noexcept : node_{}, offset_{}, index_{}, generation_{} {}

    template <bool C2, class = enable_if_t<Const && !C2>>
    iter(const iter<C2>& o) noexcept
        : node_{o.node_},
          offset_{o.offset_},
          index_{o.index_},
          generation_{o.generation_} {}

    reference operator*() const noexcept { return node_->start[offset_]; }
    pointer operator->() const noexcept { return &node_->start[offset_]; }

    iter& operator++() noexcept {
      detail::assert_that(node_ != nullptr && node_->count != 0);
      ++index_;
      ++offset_;
      if (offset_ >= node_->count) {
        node_ = node_->leaf_next;
        offset_ = 0;
      }
      return *this;
    }

    iter operator++(int) noexcept {
      auto t = *this;
      ++*this;
      return t;
    }

    iter& operator--() noexcept {
      --index_;
      if (offset_ == 0) {
        node_ = node_->leaf_prev;
        offset_ = node_->count ? node_->count - 1 : 0;
      } else {
        --offset_;
      }
      return *this;
    }

    iter operator--(int) noexcept {
      auto t = *this;
      --*this;
      return t;
    }

    bool operator==(const iter& o) const noexcept {
      return node_ == o.node_ && offset_ == o.offset_;
    }
    bool operator!=(const iter& o) const noexcept { return !(*this == o); }

    pointer stable_ptr() const noexcept { return &node_->start[offset_]; }
  };

  using iterator = iter<false>;
  using const_iterator = iter<true>;

 private:
  iterator make_iterator(rope_node* n, uint32_t o, size_t i) noexcept {
    return iterator{n, o, i, iterator_generation_};
  }

  const_iterator make_const_iterator(rope_node const* n, uint32_t o,
                                     size_t i) const noexcept {
    return const_iterator{n, o, i, iterator_generation_};
  }

  iterator make_stale_iterator(rope_node* n, uint32_t o, size_t i,
                               size_t old_generation) noexcept {
    return iterator{n, o, i, old_generation};
  }

  bool iterator_rank_hint_current(const_iterator pos) const noexcept {
    return pos.generation_ == iterator_generation_;
  }

  bool auto_repack_may_fire_after_next_mutation(
      size_t post_mutation_size) const noexcept {
    if constexpr (!requires { Allocator::min_hole_size; }) {
      return false;
    } else {
      if (!repack_policy_.enabled) return false;
      if (!repack_policy_has_active_threshold()) return false;
      if (post_mutation_size == 0) return false;
      auto min_ops = repack_policy_.min_ops_between_repacks;
      return min_ops == 0 ||
             checked_add_or_trap(repack_ops_since_last_, size_t{1}) >= min_ops;
    }
  }

  size_t leaf_rank_for_iterator_or_trap(const_iterator pos) const noexcept {
    detail::assert_that(pos.node_ != &sentinel_);
    detail::assert_that(pos.offset_ < pos.node_->count);

    size_t rank = 0;
    for (auto* nd = sentinel_.leaf_next; nd != &sentinel_; nd = nd->leaf_next) {
      if (nd == pos.node_)
        return checked_add_or_trap(rank, static_cast<size_t>(pos.offset_));
      rank = checked_add_or_trap(rank, static_cast<size_t>(nd->count));
    }

    detail::assert_that(false);
    return 0;
  }

  iterator iterator_at_or_end(size_t pos) noexcept {
    return pos >= size_ ? end() : iter_at(pos);
  }

  template <class SourceTag, class SourceCursor>
  void insert_counted_range(const_iterator pos, SourceCursor& cursor,
                            size_t count, SourceTag tag) {
    if (count == 0) return;

    if (pos.node_ == &sentinel_) {
      append_counted_range(cursor, count, tag);
      return;
    }

    auto final_size = checked_size_growth(count);
    auto* node = const_cast<rope_node*>(pos.node_);
    auto offset = pos.offset_;
    detail::assert_that(node != &sentinel_);
    detail::assert_that(offset < node->count);

    size_t remaining = count;
    predecessor_extension_guard prefix_guard;

    if (offset == 0) {
      auto* prev = node->leaf_prev;
      if (prev != &sentinel_) {
        auto avail = appendable_piece_capacity(prev, prev->block);
        size_t n = remaining < avail ? remaining : avail;
        if (n > 0) {
          prefix_guard.arm(this, prev, n);
          construct_to_watermark_counted(prev->block, cursor, n, tag,
                                         prefix_guard.constructed);
          detail::assert_that(prefix_guard.constructed == n);
          prev->count = piece_count_add(prev->count, piece_count(n));
          remaining -= n;
        }
      }

      if (remaining == 0) {
        prefix_guard.commit();
        size_ = final_size;
        invalidate_tree_structural();
        note_iterator_rank_hints_stale();
        (void)maybe_auto_repack_after_mutation();
        return;
      }
    }

    piece_run run = build_dense_run(cursor, remaining, tag);
    detail::assert_that(run.elem_count == remaining);
    detail::assert_that(run.node_count > 0);

    if (offset == 0) {
      attach_run_blocks(run);
      splice_run_before(node, run);
      total_nodes_ = checked_add_or_trap(total_nodes_, run.node_count);
    } else {
      rope_node* right_half =
          alloc_split_node_preserving_append_tail(node->block, node->block);
      right_half->start = node->start + offset;
      right_half->count =
          piece_count(static_cast<size_t>(node->count) - offset);
      right_half->subtree_size = right_half->count;
      right_half->block = node->block;

      node->count = piece_count(offset);
      node->subtree_size = node->count;

      attach_run_blocks(run);
      splice_run_after(node, run);
      splice_after(run.last, right_half);
      total_nodes_ = checked_add_or_trap(total_nodes_, run.node_count);
    }

    prefix_guard.commit();
    size_ = final_size;
    invalidate_tree_structural();
    note_iterator_rank_hints_stale();
    (void)maybe_auto_repack_after_mutation();
  }

  bool reserved_dense_run_available(size_t count,
                                    bool needs_split_node) const noexcept {
    size_t remaining = count;
    bool first_used = true;
    for (auto* block = reserve_head_; block && remaining != 0;
         block = block->next) {
      auto nodes =
          size_t{1} + (first_used && needs_split_node ? size_t{1} : size_t{0});
      auto available = empty_block_dense_capacity(block, nodes);
      if (available == 0) continue;
      auto consumed = remaining < available ? remaining : available;
      remaining -= consumed;
      first_used = false;
    }
    return remaining == 0;
  }

  expected<void, resource_errc> try_insert_contiguous_no_grow(
      const_iterator pos, T const* source, size_t count,
      bool caller_proves_noalias) noexcept {
    auto valid =
        try_validate_contiguous_source(source, count, caller_proves_noalias);
    if (!valid) return valid;
    if (count == 0) return {};
    size_t final_size{};
    if (!checked_add(size_, count, final_size))
      return unexpected{resource_errc::arithmetic_overflow};

    if (pos.node_ == &sentinel_) {
      if (capacity() < final_size)
        return unexpected{resource_errc::capacity_exhausted};
      auto repack_enabled = repack_policy_.enabled;
      repack_policy_.enabled = false;
      auto cursor = source;
      append_counted_range(cursor, count, copy_source_tag{});
      repack_policy_.enabled = repack_enabled;
      return {};
    }

    auto* node = const_cast<rope_node*>(pos.node_);
    detail::assert_that(node != &sentinel_ && pos.offset_ < node->count);
    auto needs_split_node = pos.offset_ != 0;
    if (!reserved_dense_run_available(count, needs_split_node))
      return unexpected{resource_errc::capacity_exhausted};

    piece_run run{};
    auto cursor = source;
    size_t remaining = count;
    bool first_used = true;
    while (remaining != 0) {
      auto nodes =
          size_t{1} + (first_used && needs_split_node ? size_t{1} : size_t{0});
      auto* block = reserve_head_;
      while (block && empty_block_dense_capacity(block, nodes) == 0)
        block = block->next;
      detail::assert_that(block != nullptr);
      auto available = empty_block_dense_capacity(block, nodes);
      auto chunk = remaining < available ? remaining : available;
      block = pop_reserved_block_with_capacity(chunk, nodes);
      detail::assert_that(block != nullptr);
      append_block(run.block_first, run.block_last, block);

      auto* first = reinterpret_cast<T*>(elem_start(block));
      construct_to_watermark(block, cursor, chunk, copy_source_tag{});
      auto* run_node = alloc_rope_node_slot(block);
      run_node->start = first;
      run_node->block = block;
      run_node->subtree_size = chunk;
      run_node->left = nullptr;
      run_node->right = nullptr;
      run_node->leaf_prev = nullptr;
      run_node->leaf_next = nullptr;
      run_node->count = piece_count(chunk);
      run_node->priority = node_priority(run_node);
      append_node_to_run(run, run_node);
      remaining -= chunk;
      first_used = false;
    }

    invalidate_tree_structural();
    if (pos.offset_ == 0) {
      attach_run_blocks(run);
      splice_run_before(node, run);
      total_nodes_ = checked_add_or_trap(total_nodes_, run.node_count);
    } else {
      auto* right_half = alloc_split_node_preserving_append_tail(
          run.first->block, node->block);
      right_half->start = node->start + pos.offset_;
      right_half->count =
          piece_count(static_cast<size_t>(node->count) - pos.offset_);
      right_half->subtree_size = right_half->count;
      right_half->block = node->block;
      node->count = piece_count(pos.offset_);
      node->subtree_size = node->count;
      attach_run_blocks(run);
      splice_run_after(node, run);
      splice_after(run.last, right_half);
      total_nodes_ = checked_add_or_trap(total_nodes_, run.node_count);
    }
    size_ = final_size;
    note_iterator_rank_hints_stale();
    return {};
  }

 public:
  // ── lifetime ──────────────────────────────────────────────────────

  // Default constructor: creates an empty, unusable chain.
  // Must be move-assigned from a real chain before use.
  chain() noexcept : alloc_{} {
    sentinel_.leaf_prev = &sentinel_;
    sentinel_.leaf_next = &sentinel_;
    sentinel_.count = 0;
    sentinel_.start = {};
    sentinel_.block = {};
    sentinel_.left = {};
    sentinel_.right = {};
    sentinel_.subtree_size = 0;
    sentinel_.priority = 0;
  }

  explicit chain(Allocator& alloc) noexcept : alloc_{&alloc} {
    sentinel_.leaf_prev = &sentinel_;
    sentinel_.leaf_next = &sentinel_;
    sentinel_.count = 0;
    sentinel_.start = {};
    sentinel_.block = {};
    sentinel_.left = {};
    sentinel_.right = {};
    sentinel_.subtree_size = 0;
    sentinel_.priority = 0;
  }

  ~chain() noexcept {
    if (alloc_) {
      clear();
      free_all_blocks();
      free_all_reserved_blocks();
    }
  }

  chain(const chain&) = delete;
  chain& operator=(const chain&) = delete;

  chain(chain&& o) noexcept
      : alloc_{o.alloc_},
        block_head_{o.block_head_},
        block_list_tail_{o.block_list_tail_},
        reserve_head_{o.reserve_head_},
        reserve_tail_{o.reserve_tail_},
        root_{o.root_},
        tail_block_{o.tail_block_},
        head_block_{o.head_block_},
        size_{o.size_},
        front_slack_{o.front_slack_},
        tree_valid_{o.tree_valid_},
        pending_tail_delta_{o.pending_tail_delta_},
        reserved_append_capacity_{o.reserved_append_capacity_},
        iterator_generation_{o.iterator_generation_},
        repack_policy_{o.repack_policy_},
        repack_ops_since_last_{o.repack_ops_since_last_},
        total_nodes_{o.total_nodes_} {
    steal_sentinel(o);
    move_treap_stats_from(o);
    move_repack_stats_from(o);
    o.block_head_ = {};
    o.block_list_tail_ = {};
    o.reserve_head_ = {};
    o.reserve_tail_ = {};
    o.root_ = {};
    o.tail_block_ = {};
    o.head_block_ = {};
    o.size_ = {};
    o.front_slack_ = {};
    o.tree_valid_ = {};
    o.pending_tail_delta_ = {};
    o.reserved_append_capacity_ = {};
    o.iterator_generation_ = {};
    o.repack_policy_ = {};
    o.repack_ops_since_last_ = {};
    o.total_nodes_ = {};
  }

  chain& operator=(chain&& o) noexcept {
    if (this != &o) {
      clear();
      free_all_blocks();
      free_all_reserved_blocks();
      alloc_ = o.alloc_;
      block_head_ = o.block_head_;
      block_list_tail_ = o.block_list_tail_;
      reserve_head_ = o.reserve_head_;
      reserve_tail_ = o.reserve_tail_;
      root_ = o.root_;
      tail_block_ = o.tail_block_;
      head_block_ = o.head_block_;
      size_ = o.size_;
      front_slack_ = o.front_slack_;
      tree_valid_ = o.tree_valid_;
      pending_tail_delta_ = o.pending_tail_delta_;
      reserved_append_capacity_ = o.reserved_append_capacity_;
      iterator_generation_ = o.iterator_generation_;
      repack_policy_ = o.repack_policy_;
      repack_ops_since_last_ = o.repack_ops_since_last_;
      total_nodes_ = o.total_nodes_;
      steal_sentinel(o);
      move_treap_stats_from(o);
      move_repack_stats_from(o);
      o.block_head_ = {};
      o.block_list_tail_ = {};
      o.reserve_head_ = {};
      o.reserve_tail_ = {};
      o.root_ = {};
      o.tail_block_ = {};
      o.head_block_ = {};
      o.size_ = {};
      o.front_slack_ = {};
      o.tree_valid_ = {};
      o.pending_tail_delta_ = {};
      o.reserved_append_capacity_ = {};
      o.iterator_generation_ = {};
      o.repack_policy_ = {};
      o.repack_ops_since_last_ = {};
      o.total_nodes_ = {};
    }
    return *this;
  }

  // ── allocator access ───────────────────────────────────────────────

  Allocator& allocator() noexcept { return *alloc_; }

  // ── repack policy ─────────────────────────────────────────────────

  void set_repack_policy(chain_repack_policy p) noexcept {
    repack_policy_ = p;
    repack_ops_since_last_ = 0;
  }

  void repack_now() noexcept {
    bool had_elements = size_ != 0;
    consolidate();
    repack_ops_since_last_ = 0;
    if (had_elements) note_repack_observed();
  }

  // ── capacity ──────────────────────────────────────────────────────

  bool empty() const noexcept { return size_ == 0; }
  size_t size() const noexcept { return size_; }
  size_t capacity() const noexcept { return tail_append_capacity_total(); }

  [[nodiscard]] static expected<resource_requirements, resource_errc>
  requirements_for_append_capacity(size_t count) noexcept {
    resource_requirements out{};
    out.alignment = block_alignment;
    out.slot_count = count;
    size_t remaining = count;
    while (remaining != 0) {
      auto request = append_block_request_bytes_for_elems(remaining);
      if (request == 0) return unexpected{resource_errc::arithmetic_overflow};
      size_t reserved{};
      size_t block_capacity{};
      if (!checked_add(header_overhead(), sizeof(rope_node), reserved) ||
          request <= reserved)
        return unexpected{resource_errc::arithmetic_overflow};
      block_capacity = (request - reserved) / sizeof(T);
      if (block_capacity > max_piece_elems())
        block_capacity = max_piece_elems();
      if (block_capacity == 0)
        return unexpected{resource_errc::arithmetic_overflow};
      size_t next_bytes{};
      size_t next_objects{};
      size_t block_metadata{};
      size_t next_metadata{};
      if (!checked_add(out.backing_bytes, request, next_bytes) ||
          !checked_add(out.object_count, block_capacity + 1, next_objects) ||
          !checked_add(header_overhead(), sizeof(rope_node), block_metadata) ||
          !checked_add(out.metadata_bytes, block_metadata, next_metadata))
        return unexpected{resource_errc::arithmetic_overflow};
      out.backing_bytes = next_bytes;
      out.committed_bytes = next_bytes;
      out.metadata_bytes = next_metadata;
      out.object_count = next_objects;
      remaining = remaining > block_capacity ? remaining - block_capacity : 0;
    }
    return out;
  }

  [[nodiscard]] static expected<resource_requirements, resource_errc>
  requirements_for_insert_range(size_t count,
                                bool may_split_piece = true) noexcept {
    resource_requirements out{};
    out.alignment = block_alignment;
    out.slot_count = count;
    size_t remaining = count;
    bool first = true;
    while (remaining != 0) {
      auto nodes =
          size_t{1} + (first && may_split_piece ? size_t{1} : size_t{0});
      auto request =
          dense_block_request_bytes_for_elems_and_nodes(remaining, nodes);
      if (request == 0) return unexpected{resource_errc::arithmetic_overflow};
      size_t node_bytes{};
      size_t fixed{};
      if (!checked_mul(nodes, sizeof(rope_node), node_bytes) ||
          !checked_add(header_overhead(), node_bytes, fixed) ||
          request <= fixed)
        return unexpected{resource_errc::arithmetic_overflow};
      auto capacity = (request - fixed) / sizeof(T);
      if (capacity > max_piece_elems()) capacity = max_piece_elems();
      if (capacity == 0) return unexpected{resource_errc::arithmetic_overflow};
      size_t next_bytes{};
      size_t next_metadata{};
      size_t next_objects{};
      if (!checked_add(out.backing_bytes, request, next_bytes) ||
          !checked_add(out.metadata_bytes, fixed, next_metadata) ||
          !checked_add(out.object_count, capacity + nodes, next_objects))
        return unexpected{resource_errc::arithmetic_overflow};
      out.backing_bytes = next_bytes;
      out.committed_bytes = next_bytes;
      out.metadata_bytes = next_metadata;
      out.object_count = next_objects;
      remaining = remaining > capacity ? remaining - capacity : 0;
      first = false;
    }
    return out;
  }

  [[nodiscard]] expected<void, resource_errc> try_reserve(
      size_t total_count) noexcept {
    auto have = capacity();
    if (have >= total_count) return {};
    if (alloc_ == nullptr) return unexpected{resource_errc::invalid_region};

    block_header* pending_head{};
    block_header* pending_tail{};
    size_t pending_capacity{};
    auto release_pending = [&] noexcept {
      for (auto* block = pending_head; block;) {
        auto* next = block->next;
        block->prev = nullptr;
        block->next = nullptr;
        deallocate_block_storage(block);
        block = next;
      }
      pending_head = nullptr;
      pending_tail = nullptr;
      pending_capacity = 0;
    };

    while (pending_capacity < total_count - have) {
      auto remaining = total_count - have - pending_capacity;
      auto* block = try_allocate_unlinked_append_block(remaining);
      if (block == nullptr) {
        release_pending();
        return unexpected{resource_errc::capacity_exhausted};
      }
      auto gained = empty_block_append_capacity(block);
      size_t next_capacity{};
      if (gained == 0 ||
          !checked_add(pending_capacity, gained, next_capacity)) {
        deallocate_block_storage(block);
        release_pending();
        return unexpected{resource_errc::arithmetic_overflow};
      }
      append_block(pending_head, pending_tail, block);
      pending_capacity = next_capacity;
    }

    while (pending_head) {
      auto* block = pending_head;
      pending_head = block->next;
      if (pending_head)
        pending_head->prev = nullptr;
      else
        pending_tail = nullptr;
      block->prev = nullptr;
      block->next = nullptr;
      append_reserved_block(block);
    }
    return {};
  }

  [[nodiscard]] expected<void, resource_errc> try_reserve_insert_range(
      size_t count, bool may_split_piece = true) noexcept {
    if (count == 0 || reserved_dense_run_available(count, may_split_piece))
      return {};
    if (alloc_ == nullptr) return unexpected{resource_errc::invalid_region};

    block_header* pending_head{};
    block_header* pending_tail{};
    auto release_pending = [&] noexcept {
      for (auto* block = pending_head; block;) {
        auto* next = block->next;
        block->prev = nullptr;
        block->next = nullptr;
        deallocate_block_storage(block);
        block = next;
      }
      pending_head = nullptr;
      pending_tail = nullptr;
    };

    size_t remaining = count;
    bool first = true;
    while (remaining != 0) {
      auto nodes =
          size_t{1} + (first && may_split_piece ? size_t{1} : size_t{0});
      auto request =
          dense_block_request_bytes_for_elems_and_nodes(remaining, nodes);
      if (request == 0) {
        release_pending();
        return unexpected{resource_errc::arithmetic_overflow};
      }
      auto* block = try_allocate_unlinked_block_bytes(request);
      if (!block) {
        release_pending();
        return unexpected{resource_errc::capacity_exhausted};
      }
      auto capacity = empty_block_dense_capacity(block, nodes);
      if (capacity == 0) {
        deallocate_block_storage(block);
        release_pending();
        return unexpected{resource_errc::arithmetic_overflow};
      }
      append_block(pending_head, pending_tail, block);
      remaining = remaining > capacity ? remaining - capacity : 0;
      first = false;
    }

    while (pending_head) {
      auto* block = pending_head;
      pending_head = block->next;
      if (pending_head)
        pending_head->prev = nullptr;
      else
        pending_tail = nullptr;
      block->prev = nullptr;
      block->next = nullptr;
      append_reserved_block(block);
    }
    return {};
  }

  void reserve_or_trap(size_t total_count) noexcept {
    auto result = try_reserve(total_count);
    detail::assert_that(result.has_value());
  }

  void reserve(size_t total_count) { reserve_or_trap(total_count); }

  // ── element access ────────────────────────────────────────────────

  T& front() noexcept {
    auto* nd = sentinel_.leaf_next;
    return nd->start[0];
  }
  const T& front() const noexcept {
    auto* nd = sentinel_.leaf_next;
    return nd->start[0];
  }
  T& back() noexcept {
    auto* nd = sentinel_.leaf_prev;
    return nd->start[nd->count - 1];
  }
  const T& back() const noexcept {
    auto* nd = sentinel_.leaf_prev;
    return nd->start[nd->count - 1];
  }

  // ── iterators ─────────────────────────────────────────────────────

  iterator begin() noexcept { return make_iterator(sentinel_.leaf_next, 0, 0); }
  iterator end() noexcept { return make_iterator(&sentinel_, 0, size_); }

  const_iterator begin() const noexcept {
    return make_const_iterator(sentinel_.leaf_next, 0, 0);
  }
  const_iterator end() const noexcept {
    return make_const_iterator(&sentinel_, 0, size_);
  }
  const_iterator cbegin() const noexcept { return begin(); }
  const_iterator cend() const noexcept { return end(); }

  // ── push_back (O(1) amortized) ────────────────────────────────────

  iterator push_back(const T& v) { return emplace_back(v); }
  iterator push_back(T&& v) { return emplace_back(ogi::move(v)); }

  template <class... Args>
  iterator emplace_back(Args&&... args) {
    auto* tail = sentinel_.leaf_prev;

    // Fast path: extend the logical tail piece in-place when its physical
    // end is still at the block element watermark.  tail_block_ is only a
    // hint and may have been cleared by non-append maintenance.
    if (tail != &sentinel_) {
      auto* tail_blk = tail->block;
      if (appendable_piece_capacity(tail, tail_blk) > 0) {
        size_t inserted_index = size_;
        T* slot = next_elem_slot(tail_blk);
        ::new (static_cast<void*>(slot)) T(ogi::forward<Args>(args)...);
        tail_block_ = tail_blk;
        tail->count = piece_count_add(tail->count, 1);
        size_++;
        note_tail_growth(1);
        note_iterator_rank_hints_stale();
        if (maybe_auto_repack_after_mutation()) return iter_at(inserted_index);
        return make_iterator(tail, tail->count - 1, inserted_index);
      }
    }

    const bool maintain_tree = tree_valid_;
    if (maintain_tree) prepare_valid_tree_for_incremental_update();

    // Slow path: new append block + new node.
    block_header* blk = allocate_append_block();
    T* slot = next_elem_slot(blk);
    ::new (static_cast<void*>(slot)) T(ogi::forward<Args>(args)...);

    rope_node* nd = alloc_rope_node(blk);
    nd->start = slot;
    nd->block = blk;
    nd->count = 1;
    nd->subtree_size = 1;

    size_t inserted_index = size_;
    tail_block_ = blk;
    splice_before(&sentinel_, nd);
    size_++;
    if (maintain_tree)
      root_ = treap_join(root_, nd);
    else
      invalidate_tree_structural();
    note_iterator_rank_hints_stale();
    if (maybe_auto_repack_after_mutation()) return iter_at(inserted_index);
    return make_iterator(nd, 0, inserted_index);
  }

  template <class... Args>
  [[nodiscard]] expected<iterator, resource_errc> try_emplace_back_no_grow(
      Args&&... args) noexcept {
    size_t final_size{};
    if (!checked_add(size_, size_t{1}, final_size))
      return unexpected{resource_errc::arithmetic_overflow};
    if (capacity() < final_size)
      return unexpected{resource_errc::capacity_exhausted};
    auto repack_enabled = repack_policy_.enabled;
    repack_policy_.enabled = false;
    auto result = emplace_back(ogi::forward<Args>(args)...);
    repack_policy_.enabled = repack_enabled;
    return result;
  }

  [[nodiscard]] expected<iterator, resource_errc> try_push_back_no_grow(
      const T& value) noexcept {
    return try_emplace_back_no_grow(value);
  }

  [[nodiscard]] expected<iterator, resource_errc> try_push_back_no_grow(
      T&& value) noexcept {
    return try_emplace_back_no_grow(ogi::move(value));
  }

  // ── append_range (bulk push_back) ──────────────────────────────────

  template <size_t B>
  void append_range(span<const T, B> src) {
    append_range(src.data, src.count);
  }

  void append_range(T const* src, size_t count) {
    if (count == 0) return;
    validate_contiguous_source_non_overlapping(src, count);
    append_counted_range(src, count, copy_source_tag{});
  }

  void append_range_noalias(T const* src, size_t count) {
    if (count == 0) return;
    auto valid = try_validate_contiguous_source(src, count, true);
    detail::assert_that(valid.has_value());
    append_counted_range(src, count, copy_source_tag{});
  }

  template <size_t B>
  void append_range_noalias(span<const T, B> src) {
    append_range_noalias(src.data, static_cast<size_t>(src.count));
  }

  [[nodiscard]] expected<void, resource_errc> try_append_range_no_grow(
      T const* src, size_t count) noexcept {
    auto valid = try_validate_contiguous_source(src, count, false);
    if (!valid) return valid;
    size_t final_size{};
    if (!checked_add(size_, count, final_size))
      return unexpected{resource_errc::arithmetic_overflow};
    if (capacity() < final_size)
      return unexpected{resource_errc::capacity_exhausted};
    auto repack_enabled = repack_policy_.enabled;
    repack_policy_.enabled = false;
    append_counted_range(src, count, copy_source_tag{});
    repack_policy_.enabled = repack_enabled;
    return {};
  }

  [[nodiscard]] expected<void, resource_errc> try_append_range_no_grow_noalias(
      T const* src, size_t count) noexcept {
    auto valid = try_validate_contiguous_source(src, count, true);
    if (!valid) return valid;
    size_t final_size{};
    if (!checked_add(size_, count, final_size))
      return unexpected{resource_errc::arithmetic_overflow};
    if (capacity() < final_size)
      return unexpected{resource_errc::capacity_exhausted};
    auto repack_enabled = repack_policy_.enabled;
    repack_policy_.enabled = false;
    append_counted_range(src, count, copy_source_tag{});
    repack_policy_.enabled = repack_enabled;
    return {};
  }

  // ── push_front (O(1) amortized) ───────────────────────────────────

  iterator push_front(const T& v) { return emplace_front(v); }
  iterator push_front(T&& v) { return emplace_front(ogi::move(v)); }

  template <class... Args>
  iterator emplace_front(Args&&... args) {
    auto* head = sentinel_.leaf_next;

    // Fast path: extend head piece backward into pre-reserved space.
    if (head != &sentinel_ && head_block_ && head->block == head_block_ &&
        front_slack_ > 0) {
      const bool maintain_tree = tree_valid_;
      rope_node* left_root{};
      rope_node* right_root{};
      if (maintain_tree) {
        prepare_valid_tree_for_incremental_update();
        treap_split(root_, head->count, left_root, right_root);
        detail::assert_that(left_root != nullptr);
        detail::assert_that(treap_rightmost_node(left_root) == head);
      }

      T* slot = head->start - 1;
      OGI_UNPOISON(slot, sizeof(T));
      ::new (static_cast<void*>(slot)) T(ogi::forward<Args>(args)...);
      head->start = slot;
      head->count = piece_count_add(head->count, 1);
      size_++;
      front_slack_--;
      if (maintain_tree) {
        add_to_right_spine_subtree_size(left_root, 1);
        root_ = treap_join(left_root, right_root);
      } else {
        invalidate_tree_structural();
      }
      note_iterator_rank_hints_stale();
      if (maybe_auto_repack_after_mutation()) return iter_at(0);
      return make_iterator(head, 0, 0);
    }

    const bool maintain_tree = tree_valid_;
    if (maintain_tree) prepare_valid_tree_for_incremental_update();

    // Slow path: new block with pre-reserved front space.
    block_header* blk = allocate_block();
    size_t avail =
        (blk->total_size - header_overhead() - sizeof(rope_node)) / sizeof(T);
    size_t reserve = avail < 16 ? avail : 16;

    // Pre-reserve by advancing elem_wm past the reserved region.
    blk->elem_wm = block_watermark(blk, element_bytes(reserve));

    // Place element at the last reserved position.
    T* slot = reinterpret_cast<T*>(elem_start(blk)) + reserve - 1;
    OGI_UNPOISON(slot, sizeof(T));
    ::new (static_cast<void*>(slot)) T(ogi::forward<Args>(args)...);

    rope_node* nd = alloc_rope_node(blk);
    nd->start = slot;
    nd->block = blk;
    nd->count = 1;
    nd->subtree_size = 1;

    head_block_ = blk;
    front_slack_ = reserve - 1;
    splice_after(&sentinel_, nd);
    size_++;
    if (maintain_tree)
      root_ = treap_join(nd, root_);
    else
      invalidate_tree_structural();
    note_iterator_rank_hints_stale();
    if (maybe_auto_repack_after_mutation()) return iter_at(0);
    return make_iterator(nd, 0, 0);
  }

  template <class... Args>
  [[nodiscard]] expected<iterator, resource_errc> try_emplace_front_no_grow(
      Args&&... args) noexcept {
    size_t ignored{};
    if (!checked_add(size_, size_t{1}, ignored))
      return unexpected{resource_errc::arithmetic_overflow};
    auto* head = sentinel_.leaf_next;
    if (head != &sentinel_ && head_block_ && head->block == head_block_ &&
        front_slack_ > 0) {
      auto repack_enabled = repack_policy_.enabled;
      repack_policy_.enabled = false;
      auto result = emplace_front(ogi::forward<Args>(args)...);
      repack_policy_.enabled = repack_enabled;
      return result;
    }

    auto* block = pop_reserved_append_block();
    if (block == nullptr) return unexpected{resource_errc::capacity_exhausted};
    append_block_to_current_list(block);

    const bool maintain_tree = tree_valid_;
    if (maintain_tree) prepare_valid_tree_for_incremental_update();
    size_t available =
        (block->total_size - header_overhead() - sizeof(rope_node)) / sizeof(T);
    size_t front_reserve = available < 16 ? available : 16;
    detail::assert_that(front_reserve != 0);
    block->elem_wm = block_watermark(block, element_bytes(front_reserve));
    T* slot = reinterpret_cast<T*>(elem_start(block)) + front_reserve - 1;
    OGI_UNPOISON(slot, sizeof(T));
    ::new (static_cast<void*>(slot)) T(ogi::forward<Args>(args)...);

    auto* node = alloc_rope_node_slot(block);
    node->start = slot;
    node->block = block;
    node->count = 1;
    node->subtree_size = 1;
    node->left = nullptr;
    node->right = nullptr;
    node->priority = node_priority(node);
    ++total_nodes_;
    head_block_ = block;
    front_slack_ = front_reserve - 1;
    splice_after(&sentinel_, node);
    ++size_;
    if (maintain_tree)
      root_ = treap_join(node, root_);
    else
      invalidate_tree_structural();
    note_iterator_rank_hints_stale();
    return make_iterator(node, 0, 0);
  }

  [[nodiscard]] expected<iterator, resource_errc> try_push_front_no_grow(
      const T& value) noexcept {
    return try_emplace_front_no_grow(value);
  }

  [[nodiscard]] expected<iterator, resource_errc> try_push_front_no_grow(
      T&& value) noexcept {
    return try_emplace_front_no_grow(ogi::move(value));
  }

  // ── emplace (insert before iterator) ─────────────────────────────

  template <class... Args>
  iterator emplace(const_iterator pos, Args&&... args) {
    // End insert = push_back.
    if (pos.node_ == &sentinel_)
      return emplace_back(ogi::forward<Args>(args)...);
    // Begin insert = push_front.
    if (pos.node_ == sentinel_.leaf_next && pos.offset_ == 0)
      return emplace_front(ogi::forward<Args>(args)...);

    auto* node = const_cast<rope_node*>(pos.node_);
    auto offset = pos.offset_;
    const bool hint_current = iterator_rank_hint_current(pos);
    const bool maintain_tree = tree_valid_ && hint_current;

    // Fast path: extend the preceding piece if at its start boundary
    // and the piece's logical end matches the block's physical watermark
    // (so that next_elem_slot returns the slot right after the piece).
    if (offset == 0) {
      auto* prev = node->leaf_prev;
      if (prev != &sentinel_ && prev->block &&
          reinterpret_cast<byte*>(prev->start + prev->count) ==
              elem_end(prev->block) &&
          has_elem_capacity(prev->block, sizeof(T))) {
        rope_node* left_root{};
        rope_node* right_root{};
        size_t inserted_index = pos.index_;
        if (!hint_current && auto_repack_may_fire_after_next_mutation(
                                 checked_add_or_trap(size_, size_t{1})))
          inserted_index = leaf_rank_for_iterator_or_trap(pos);
        if (maintain_tree) {
          prepare_valid_tree_for_incremental_update();
          treap_split(root_, inserted_index, left_root, right_root);
          detail::assert_that(left_root != nullptr);
          detail::assert_that(right_root != nullptr);
          detail::assert_that(treap_rightmost_node(left_root) == prev);
          detail::assert_that(treap_leftmost_node(right_root) == node);
        }

        T* slot = next_elem_slot(prev->block);
        ::new (static_cast<void*>(slot)) T(ogi::forward<Args>(args)...);
        prev->count = piece_count_add(prev->count, 1);
        size_++;
        if (maintain_tree) {
          add_to_right_spine_subtree_size(left_root, 1);
          root_ = treap_join(left_root, right_root);
        } else {
          invalidate_tree_structural();
        }
        note_iterator_rank_hints_stale();
        if (maybe_auto_repack_after_mutation()) return iter_at(inserted_index);
        if (hint_current)
          return make_iterator(prev, prev->count - 1, inserted_index);
        return make_stale_iterator(prev, prev->count - 1, inserted_index,
                                   pos.generation_);
      }
    }

    size_t insertion_index = pos.index_;
    if (!hint_current && auto_repack_may_fire_after_next_mutation(
                             checked_add_or_trap(size_, size_t{1})))
      insertion_index = leaf_rank_for_iterator_or_trap(pos);
    if (maintain_tree) {
      prepare_valid_tree_for_incremental_update();
    }

    // General path: allocate element + node, splice into leaf chain.
    block_header* blk = tail_block_;
    if (!blk || !has_elem_capacity(blk, sizeof(T))) {
      blk = allocate_block();
      tail_block_ = blk;
    }

    T* elem = next_elem_slot(blk);
    ::new (static_cast<void*>(elem)) T(ogi::forward<Args>(args)...);

    rope_node* new_node = alloc_rope_node(blk);
    new_node->start = elem;
    new_node->block = blk;
    new_node->count = 1;
    new_node->subtree_size = 1;

    if (maintain_tree) {
      rope_node* left_root{};
      rope_node* right_root{};
      treap_split(root_, insertion_index, left_root, right_root);
      detail::assert_that(right_root != nullptr);
      auto* after_nd = treap_leftmost_node(right_root);
      splice_before(after_nd, new_node);
      root_ = treap_join(treap_join(left_root, new_node), right_root);
    } else if (offset == 0) {
      // Insert new node before current node.
      splice_before(node, new_node);
    } else {
      // Split current piece at offset.
      rope_node* right_half = alloc_rope_node(node->block);
      right_half->start = node->start + offset;
      right_half->count =
          piece_count(static_cast<size_t>(node->count) - offset);
      right_half->subtree_size = right_half->count;
      right_half->block = node->block;

      node->count = piece_count(offset);

      // Splice: node -> new_node -> right_half
      splice_after(node, new_node);
      splice_after(new_node, right_half);
    }

    size_++;
    if (!maintain_tree) invalidate_tree_structural();
    note_iterator_rank_hints_stale();
    if (maybe_auto_repack_after_mutation()) return iter_at(insertion_index);
    if (hint_current) return make_iterator(new_node, 0, insertion_index);
    return make_stale_iterator(new_node, 0, insertion_index, pos.generation_);
  }

  template <class... Args>
  [[nodiscard]] expected<iterator, resource_errc> try_emplace_no_grow(
      const_iterator pos, Args&&... args) noexcept {
    if (pos.node_ == &sentinel_)
      return try_emplace_back_no_grow(ogi::forward<Args>(args)...);
    if (pos.node_ == sentinel_.leaf_next && pos.offset_ == 0)
      return try_emplace_front_no_grow(ogi::forward<Args>(args)...);
    size_t ignored{};
    if (!checked_add(size_, size_t{1}, ignored))
      return unexpected{resource_errc::arithmetic_overflow};

    auto* node = const_cast<rope_node*>(pos.node_);
    detail::assert_that(node != &sentinel_ && pos.offset_ < node->count);
    if (pos.offset_ == 0) {
      auto* previous = node->leaf_prev;
      if (previous != &sentinel_ && previous->block &&
          reinterpret_cast<byte*>(previous->start + previous->count) ==
              elem_end(previous->block) &&
          has_elem_capacity(previous->block, sizeof(T))) {
        auto repack_enabled = repack_policy_.enabled;
        repack_policy_.enabled = false;
        auto result = emplace(pos, ogi::forward<Args>(args)...);
        repack_policy_.enabled = repack_enabled;
        return result;
      }
    }

    auto nodes_needed = pos.offset_ == 0 ? size_t{1} : size_t{2};
    block_header* storage = tail_block_;
    if (!has_capacity_for(storage, 1, nodes_needed)) {
      storage = pop_reserved_block_with_capacity(1, nodes_needed);
      if (!storage) return unexpected{resource_errc::capacity_exhausted};
      append_block_to_current_list(storage);
      tail_block_ = storage;
    }

    // Avoid treap_split allocating an additional piece node. The ordinary
    // leaf-chain branch below uses exactly the nodes admitted above.
    invalidate_tree_structural();
    auto repack_enabled = repack_policy_.enabled;
    repack_policy_.enabled = false;
    auto result = emplace(pos, ogi::forward<Args>(args)...);
    repack_policy_.enabled = repack_enabled;
    return result;
  }

  [[nodiscard]] expected<iterator, resource_errc> try_insert_no_grow(
      const_iterator pos, const T& value) noexcept {
    return try_emplace_no_grow(pos, value);
  }

  [[nodiscard]] expected<iterator, resource_errc> try_insert_no_grow(
      const_iterator pos, T&& value) noexcept {
    return try_emplace_no_grow(pos, ogi::move(value));
  }

  // ── erase ────────────────────────────────────────────────────────

  iterator erase(const_iterator pos) noexcept {
    auto* node = const_cast<rope_node*>(pos.node_);
    auto offset = pos.offset_;
    detail::assert_that(node != &sentinel_ && offset < node->count);

    const bool hint_current = iterator_rank_hint_current(pos);
    const bool maintain_tree = tree_valid_ && hint_current;
    const auto old_count = node->count;
    rope_node* before_piece{};
    rope_node* piece_and_after{};
    rope_node* piece_tree{};
    rope_node* after_piece{};

    size_t next_index = pos.index_;
    if (!hint_current && auto_repack_may_fire_after_next_mutation(size_ - 1))
      next_index = leaf_rank_for_iterator_or_trap(pos);
    if (maintain_tree) {
      prepare_valid_tree_for_incremental_update();
      detail::assert_that(pos.index_ >= offset);
      auto piece_start = pos.index_ - offset;
      treap_split(root_, piece_start, before_piece, piece_and_after);
      detail::assert_that(piece_and_after != nullptr);
      treap_split(piece_and_after, old_count, piece_tree, after_piece);
      detail::assert_that(piece_tree == node);
      detail::assert_that(node->left == nullptr);
      detail::assert_that(node->right == nullptr);
    }

    if (old_count == 1) {
      // Single-element piece: destroy, unlink, mark dead.
      rope_node* nxt_node = node->leaf_next;
      node->start[0].~T();
      try_deallocate_elem(node->block, node->start, 1);
      unlink_leaf(node);
      node->count = 0;
      node->start = {};

      size_--;
      if (maintain_tree)
        root_ = treap_join(before_piece, after_piece);
      else
        invalidate_tree_structural();
      note_iterator_rank_hints_stale();
      if (maybe_auto_repack_after_mutation())
        return iterator_at_or_end(next_index);
      if (hint_current) return make_iterator(nxt_node, 0, next_index);
      return make_stale_iterator(nxt_node, 0, next_index, pos.generation_);
    }

    if (offset == 0) {
      // First element: advance start, shrink count.
      node->start[0].~T();
      try_deallocate_elem(node->block, node->start, 1);
      node->start++;
      node->count--;
      update_size(node);
      size_--;
      if (maintain_tree)
        root_ = treap_join(treap_join(before_piece, node), after_piece);
      else
        invalidate_tree_structural();
      note_iterator_rank_hints_stale();
      if (maybe_auto_repack_after_mutation())
        return iterator_at_or_end(next_index);
      // Next element is now at offset 0 of the same node.
      if (hint_current) return make_iterator(node, 0, next_index);
      return make_stale_iterator(node, 0, next_index, pos.generation_);
    }

    if (offset == old_count - 1) {
      // Last element: shrink count.  Next is first of next node.
      node->start[offset].~T();
      try_deallocate_elem(node->block, node->start + offset, 1);
      node->count--;
      update_size(node);
      size_--;
      if (maintain_tree)
        root_ = treap_join(treap_join(before_piece, node), after_piece);
      else
        invalidate_tree_structural();
      note_iterator_rank_hints_stale();
      if (maybe_auto_repack_after_mutation())
        return iterator_at_or_end(next_index);
      if (hint_current) return make_iterator(node->leaf_next, 0, next_index);
      return make_stale_iterator(node->leaf_next, 0, next_index,
                                 pos.generation_);
    }

    // Mid-piece: split around the gap.
    node->start[offset].~T();
    try_deallocate_elem(node->block, node->start + offset, 1);

    rope_node* right_half = alloc_rope_node(node->block);
    right_half->start = node->start + offset + 1;
    right_half->count =
        piece_count(static_cast<size_t>(old_count) - offset - 1);
    right_half->subtree_size = right_half->count;
    right_half->block = node->block;

    node->count = piece_count(offset);
    update_size(node);
    splice_after(node, right_half);

    size_--;
    if (maintain_tree) {
      auto* replacement = treap_join(node, right_half);
      root_ = treap_join(treap_join(before_piece, replacement), after_piece);
    } else {
      invalidate_tree_structural();
    }
    note_iterator_rank_hints_stale();
    if (maybe_auto_repack_after_mutation())
      return iterator_at_or_end(next_index);
    if (hint_current) return make_iterator(right_half, 0, next_index);
    return make_stale_iterator(right_half, 0, next_index, pos.generation_);
  }

  // ── pop ───────────────────────────────────────────────────────────

  void pop_back() noexcept {
    auto* tail = sentinel_.leaf_prev;
    detail::assert_that(tail != &sentinel_);
    erase(make_const_iterator(tail, tail->count - 1, size_ - 1));
  }

  void pop_front() noexcept { erase(begin()); }

  // ── insert_range (O(k)) ──────────────────────────────────────────

  void insert_range(const_iterator pos, T const* src, size_t count) {
    if (count == 0) return;
    validate_contiguous_source_non_overlapping(src, count);
    insert_counted_range(pos, src, count, copy_source_tag{});
  }

  void insert_range_noalias(const_iterator pos, T const* src, size_t count) {
    if (count == 0) return;
    auto valid = try_validate_contiguous_source(src, count, true);
    detail::assert_that(valid.has_value());
    insert_counted_range(pos, src, count, copy_source_tag{});
  }

  [[nodiscard]] expected<void, resource_errc> try_insert_range_no_grow(
      const_iterator pos, T const* src, size_t count) noexcept {
    return try_insert_contiguous_no_grow(pos, src, count, false);
  }

  [[nodiscard]] expected<void, resource_errc> try_insert_range_no_grow_noalias(
      const_iterator pos, T const* src, size_t count) noexcept {
    return try_insert_contiguous_no_grow(pos, src, count, true);
  }

  template <size_t B>
  void insert_range(const_iterator pos, span<const T, B> src) {
    insert_range(pos, src.data, static_cast<size_t>(src.count));
  }

  template <size_t B>
  void insert_range_noalias(const_iterator pos, span<const T, B> src) {
    insert_range_noalias(pos, src.data, static_cast<size_t>(src.count));
  }

  template <Range R>
    requires(!is_ogi_const_span_of_T<R>)
  void insert_range(const_iterator pos, R&& r) {
    auto& rr = r;
    auto counted = range_count_if_sized(rr);
    if (counted.known) {
      if (counted.count == 0) return;
      decltype(auto) cursor = rr.begin();
      insert_counted_range(pos, cursor, counted.count, range_move_source_tag{});
      return;
    }

    auto it = rr.begin();
    auto&& last = rr.end();
    for (; !(it == last); ++it) {
      (void)checked_size_growth(1);
      if (tree_valid_) {
        auto* tail = sentinel_.leaf_prev;
        bool pure_tail_piece_growth =
            pos.node_ == &sentinel_ && tail != &sentinel_ &&
            appendable_piece_capacity(tail, tail->block) > 0;
        if (!pure_tail_piece_growth) invalidate_tree_structural();
      }
      pos = const_iterator{emplace(pos, ogi::move(*it))};
      ++pos;
    }
  }

  // ── erase_range [first, last) ─────────────────────────────────────

  iterator erase_range(range<const_iterator> r) noexcept {
    size_t n = 0;
    for (auto it = r.first; !(it == r.last); ++it)
      n = checked_add_or_trap(n, size_t{1});

    if (n == 0) {
      auto* out_node = const_cast<rope_node*>(r.first.node_);
      if (iterator_rank_hint_current(r.first))
        return make_iterator(out_node, r.first.offset_, r.first.index_);
      return make_stale_iterator(out_node, r.first.offset_, r.first.index_,
                                 r.first.generation_);
    }

    const bool hint_current = iterator_rank_hint_current(r.first);
    const auto next_index =
        hint_current ? r.first.index_ : leaf_rank_for_iterator_or_trap(r.first);
    const auto old_generation = r.first.generation_;
    auto* node = const_cast<rope_node*>(r.first.node_);
    auto offset = static_cast<size_t>(r.first.offset_);
    detail::assert_that(node != &sentinel_ && offset < node->count);

    block_header* pending_block = nullptr;
    T* pending_start = nullptr;
    size_t pending_count = 0;
    auto flush_return_run = [&]() noexcept {
      if (pending_count != 0)
        try_deallocate_elem(pending_block, pending_start, pending_count);
      pending_block = nullptr;
      pending_start = nullptr;
      pending_count = 0;
    };
    auto add_return_run = [&](block_header* block, T* start,
                              size_t count) noexcept {
      if (pending_count != 0 && pending_block == block &&
          reinterpret_cast<byte*>(pending_start) +
                  element_bytes(pending_count) ==
              reinterpret_cast<byte*>(start)) {
        pending_count = checked_add_or_trap(pending_count, count);
        return;
      }
      flush_return_run();
      pending_block = block;
      pending_start = start;
      pending_count = count;
    };

    invalidate_tree_structural();
    size_t remaining = n;
    rope_node* out_node = nullptr;
    uint32_t out_offset = 0;
    while (remaining != 0) {
      detail::assert_that(node != &sentinel_ && offset < node->count);
      auto old_count = static_cast<size_t>(node->count);
      auto available = old_count - offset;
      auto take = remaining < available ? remaining : available;
      auto* erased_start = node->start + offset;
      auto* next_node = node->leaf_next;

      for (size_t i = 0; i < take; ++i) erased_start[i].~T();
      add_return_run(node->block, erased_start, take);

      if (take == old_count) {
        unlink_leaf(node);
        node->count = 0;
        node->start = nullptr;
        out_node = next_node;
        out_offset = 0;
      } else if (offset == 0) {
        node->start += take;
        node->count = piece_count(old_count - take);
        update_size(node);
        out_node = node;
        out_offset = 0;
      } else if (offset + take == old_count) {
        node->count = piece_count(offset);
        update_size(node);
        out_node = next_node;
        out_offset = 0;
      } else {
        auto* right_half = alloc_rope_node(node->block);
        right_half->start = node->start + offset + take;
        right_half->count = piece_count(old_count - offset - take);
        right_half->subtree_size = right_half->count;
        right_half->block = node->block;
        node->count = piece_count(offset);
        update_size(node);
        splice_after(node, right_half);
        out_node = right_half;
        out_offset = 0;
      }

      remaining -= take;
      if (remaining != 0) {
        detail::assert_that(out_node != &sentinel_ && out_offset == 0);
        node = out_node;
        offset = 0;
      }
    }
    flush_return_run();

    detail::assert_that(n <= size_);
    size_ -= n;
    note_iterator_rank_hints_stale();
    if (maybe_auto_repack_after_mutation())
      return iterator_at_or_end(next_index);
    if (hint_current) return make_iterator(out_node, out_offset, next_index);
    return make_stale_iterator(out_node, out_offset, next_index,
                               old_generation);
  }

  // ── clear ─────────────────────────────────────────────────────────

  void clear() noexcept {
    bool had_elements = size_ != 0;
    // Walk leaf chain, destroy all elements.
    rope_node* nd = sentinel_.leaf_next;
    while (nd != &sentinel_) {
      rope_node* nxt = nd->leaf_next;
      for (uint32_t i = 0; i < nd->count; ++i) {
        nd->start[i].~T();
      }
      nd = nxt;
    }
    sentinel_.leaf_prev = &sentinel_;
    sentinel_.leaf_next = &sentinel_;
    root_ = {};

    bool release_blocks = false;
    for (block_header* b = block_head_; b; b = b->next) {
      if (has_free_intervals(b)) {
        release_blocks = true;
        break;
      }
    }

    if (release_blocks) {
      // Blocks with returned subranges cannot be made reusable by a single
      // pair of watermarks.  Return the remaining live spans now; this keeps
      // subsequent insertions from writing into already-deallocated holes.
      // Existing pristine reserve blocks are independent of the committed
      // list and are preserved, matching vector-like clear()/reserve()
      // capacity behavior for storage that has no returned intervals.
      free_all_blocks();
    } else {
      // Reset reusable committed blocks and move append-capable blocks to the
      // pristine append reserve list.  Blocks that can no longer hold both a
      // future element and its rope node (for example tiny node-only blocks)
      // are returned instead of being counted as tail capacity.
      move_empty_committed_blocks_to_reserve_or_free();
    }
    size_ = 0;
    front_slack_ = 0;
    tree_valid_ = false;
    pending_tail_delta_ = 0;

    total_nodes_ = 0;
    if (had_elements) note_iterator_rank_hints_stale();
  }

  void release_storage() noexcept {
    clear();
    free_all_blocks();
    free_all_reserved_blocks();
  }

  // ── positional access (O(log m), treap required) ───────────────────

  T& at(size_t pos) noexcept {
    ensure_tree();
    return *find_by_index(root_, pos);
  }

  const T& at(size_t pos) const noexcept {
    const_cast<chain*>(this)->ensure_tree();
    return *find_by_index(root_, pos);
  }

  iterator iter_at(size_t pos) noexcept {
    if (pos >= size_) return end();
    ensure_tree();
    rope_node* nd = root_;
    size_t k = pos;
    while (nd) {
      size_t left_sz = subtree_size(nd->left);
      if (k < left_sz) {
        nd = nd->left;
      } else if (k < left_sz + nd->count) {
        return make_iterator(nd, piece_count(k - left_sz), pos);
      } else {
        k -= left_sz + nd->count;
        nd = nd->right;
      }
    }
    return end();
  }

  const_iterator iter_at(size_t pos) const noexcept {
    if (pos >= size_) return end();
    const_cast<chain*>(this)->ensure_tree();
    rope_node* nd = root_;
    size_t k = pos;
    while (nd) {
      size_t left_sz = subtree_size(nd->left);
      if (k < left_sz) {
        nd = nd->left;
      } else if (k < left_sz + nd->count) {
        return make_const_iterator(nd, piece_count(k - left_sz), pos);
      } else {
        k -= left_sz + nd->count;
        nd = nd->right;
      }
    }
    return end();
  }

  bool tree_valid() const noexcept { return tree_valid_; }

  debug_treap_stats debug_treap_stats_snapshot() const noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    return treap_stats_;
#else
    return {};
#endif
  }

  void debug_reset_treap_stats() noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    treap_stats_ = {};
#endif
  }

  debug_storage_stats debug_storage_stats_snapshot() const noexcept {
    debug_storage_stats out{};

    out.size = size_;
    out.payload_live_bytes = element_bytes(size_);
    out.tail_append_capacity = current_tail_append_capacity();
    out.reserved_append_capacity = reserved_append_capacity_;
    out.capacity = checked_add_or_trap(
        checked_add_or_trap(out.size, out.tail_append_capacity),
        out.reserved_append_capacity);

    auto committed = debug_accumulate_block_list_stats(block_head_);
    auto reserved = debug_accumulate_block_list_stats(reserve_head_);
    out.committed_block_count = committed.count;
    out.committed_block_bytes = committed.bytes;
    out.largest_committed_block_bytes = committed.largest;
    out.reserved_block_count = reserved.count;
    out.reserved_block_bytes = reserved.bytes;
    out.largest_reserved_block_bytes = reserved.largest;
    out.largest_accepted_block_bytes = committed.largest > reserved.largest
                                           ? committed.largest
                                           : reserved.largest;

    for (auto* nd = sentinel_.leaf_next; nd != &sentinel_; nd = nd->leaf_next) {
      if (nd->count == 0) continue;
      out.live_piece_count = checked_add_or_trap(out.live_piece_count, 1);
      out.live_rope_node_count =
          checked_add_or_trap(out.live_rope_node_count, 1);
    }
    out.live_rope_node_bytes =
        checked_mul_or_trap(out.live_rope_node_count, sizeof(rope_node));

    for (auto* blk = block_head_; blk; blk = blk->next) {
      out.node_wm_bytes =
          checked_add_or_trap(out.node_wm_bytes, debug_node_wm_bytes(blk));
    }

    out.free_interval_metadata_valid = true;
    for (auto* blk = block_head_; blk; blk = blk->next) {
      auto free_stats = debug_free_interval_stats_for_block(blk);
      if (!free_stats.valid) {
        out.free_interval_metadata_valid = false;
        break;
      }

      out.returned_interval_count = checked_add_or_trap(
          out.returned_interval_count, free_stats.interval_count);
      out.returned_interval_bytes = checked_add_or_trap(
          out.returned_interval_bytes, free_stats.interval_bytes);
      out.free_interval_record_slot_count = checked_add_or_trap(
          out.free_interval_record_slot_count, free_stats.record_slot_count);
    }

    out.free_interval_record_slot_bytes = checked_mul_or_trap(
        out.free_interval_record_slot_count, sizeof(rope_node));
    out.known_metadata_slot_count = checked_add_or_trap(
        out.live_rope_node_count, out.free_interval_record_slot_count);
    out.known_metadata_slot_bytes = checked_add_or_trap(
        out.live_rope_node_bytes, out.free_interval_record_slot_bytes);
#if OGI_CONTAINER_OBSERVABILITY
    out.repack_count = repack_count_;
#endif

    out.committed_blocks_representable = debug_committed_blocks_representable();
    out.reserved_blocks_representable =
        debug_reserved_all_blocks_representable();
    return out;
  }

  static constexpr size_t debug_largest_block_bytes() noexcept {
    return max_chain_block_bytes();
  }

  static constexpr size_t debug_largest_block_request_bytes() noexcept {
    return max_chain_block_request_bytes();
  }

  size_t debug_largest_actual_accepted_block_bytes() const noexcept {
    return debug_storage_stats_snapshot().largest_accepted_block_bytes;
  }

  static constexpr bool debug_block_request_admissible(
      size_t min_bytes) noexcept {
    return block_request_admissible(min_bytes);
  }

  static constexpr size_t debug_block_alignment() noexcept {
    return block_alignment;
  }

  static constexpr size_t debug_max_piece_elems() noexcept {
    return max_piece_elems();
  }

  static constexpr size_t debug_max_fresh_dense_piece_elems() noexcept {
    return max_fresh_dense_piece_elems();
  }

  static constexpr size_t debug_max_nodes_per_node_block() noexcept {
    return max_fresh_node_block_nodes();
  }

  static constexpr bool debug_scratch_pointer_array_request_admissible(
      size_t count) noexcept {
    return scratch_pointer_array_request_admissible(count);
  }

  bool debug_verify_heap() const noexcept { return verify_heap_impl(root_); }

  size_t debug_block_count() const noexcept {
    size_t count = 0;
    for (auto* blk = block_head_; blk; blk = blk->next) ++count;
    return count;
  }

  size_t debug_reserved_block_count() const noexcept {
    size_t count = 0;
    for (auto* blk = reserve_head_; blk; blk = blk->next) ++count;
    return count;
  }

  size_t debug_reserved_append_capacity() const noexcept {
    return reserved_append_capacity_;
  }

  size_t debug_tail_append_capacity() const noexcept {
    return current_tail_append_capacity();
  }

  size_t debug_capacity() const noexcept { return capacity(); }

  bool debug_committed_blocks_representable() const noexcept {
    block_header const* prev = nullptr;
    for (auto* blk = block_head_; blk; blk = blk->next) {
      if (blk->prev != prev) return false;
      if (!block_storage_representable(blk)) return false;
      prev = blk;
    }
    return true;
  }

  bool debug_reserved_all_blocks_representable() const noexcept {
    if ((reserve_head_ == nullptr) != (reserve_tail_ == nullptr)) return false;

    block_header const* prev = nullptr;
    size_t observed_capacity = 0;
    for (auto* blk = reserve_head_; blk; blk = blk->next) {
      if (blk->prev != prev) return false;
      if (!reserved_block_invariants_hold(blk)) return false;
      if (!checked_add(observed_capacity, empty_block_append_capacity(blk),
                       observed_capacity))
        return false;
      prev = blk;
    }

    if (prev != reserve_tail_) return false;
    return observed_capacity == reserved_append_capacity_;
  }

  bool debug_all_blocks_representable() const noexcept {
    return debug_committed_blocks_representable() &&
           debug_reserved_all_blocks_representable();
  }

  size_t debug_add_reserved_append_block_for_testing(
      size_t min_bytes = preferred_block_bytes()) noexcept {
    auto minimum = minimum_fresh_block_request_bytes();
    if (min_bytes < minimum) min_bytes = minimum;
    auto* blk = allocate_unlinked_block_bytes(min_bytes);
    auto cap = empty_block_append_capacity(blk);
    detail::assert_that(cap > 0);
    append_reserved_block(blk);
    return cap;
  }

#ifdef OGI_CHAIN_ENABLE_TEST_HOOKS
  void const* debug_first_block_address_for_testing() const noexcept {
    return block_head_;
  }

  bool debug_set_first_free_interval_next_for_testing(uint32_t off) noexcept {
    for (auto* blk = block_head_; blk; blk = blk->next) {
      if (!has_free_intervals(blk)) continue;
      blk->free_next = off;
      return true;
    }
    return false;
  }

  bool debug_set_first_free_interval_record_next_for_testing(
      uint32_t off) noexcept {
    for (auto* blk = block_head_; blk; blk = blk->next) {
      if (blk->free_next == 0) continue;
      auto* rec = free_interval_at(blk, blk->free_next);
      rec->next = off;
      return true;
    }
    return false;
  }

  bool debug_make_first_free_interval_record_self_cycle_for_testing() noexcept {
    for (auto* blk = block_head_; blk; blk = blk->next) {
      if (blk->free_next == 0) continue;
      auto* rec = free_interval_at(blk, blk->free_next);
      rec->next = blk->free_next;
      return true;
    }
    return false;
  }
#endif

  size_t debug_node_only_block_count() const noexcept {
    size_t count = 0;
    for (auto* blk = block_head_; blk; blk = blk->next) {
      if (blk->elem_wm == 0 && blk->node_wm > 0) ++count;
    }
    return count;
  }

  size_t debug_count_nodes() const noexcept {
    size_t count = 0;
    for (auto* nd = sentinel_.leaf_next; nd != &sentinel_; nd = nd->leaf_next) {
      count++;
    }
    return count;
  }

  size_t debug_count_pieces() const noexcept { return debug_count_nodes(); }

  size_t debug_alias_piece_scan_count() const noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    return alias_piece_scan_count_;
#else
    return 0;
#endif
  }

  size_t debug_block_tail_walk_steps() const noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    return block_tail_walk_steps_;
#else
    return 0;
#endif
  }

  bool debug_block_list_tail_valid() const noexcept {
    block_header* previous = nullptr;
    for (auto* block = block_head_; block; block = block->next) {
      if (block->prev != previous) return false;
      previous = block;
    }
    return previous == block_list_tail_ &&
           ((block_head_ == nullptr) == (block_list_tail_ == nullptr));
  }

  void debug_reset_block_tail_walk_steps() noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    block_tail_walk_steps_ = 0;
#endif
  }

  void debug_reset_alias_piece_scan_count() noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    alias_piece_scan_count_ = 0;
#endif
  }

  size_t debug_predecessor_appendable_capacity(const_iterator pos) noexcept {
    if (pos.node_ == &sentinel_ || pos.offset_ != 0) return 0;
    auto* prev = const_cast<rope_node*>(pos.node_->leaf_prev);
    if (prev == &sentinel_) return 0;
    return appendable_piece_capacity(prev, prev->block);
  }

  debug_dense_run_summary debug_build_destroy_dense_run(T const* src,
                                                        size_t count) {
    detail::assert_that(src != nullptr || count == 0);
    if (count == 0) return {};
    T const* cursor = src;
    auto run = build_dense_run(cursor, count, copy_source_tag{});
    auto summary = summarize_unspliced_run(run);
    destroy_unspliced_run(run);
    return summary;
  }

  template <Range R>
  debug_dense_run_summary debug_build_destroy_dense_run_from_range(R&& r) {
    auto& rr = r;
    auto counted = range_count_if_sized(rr);
    detail::assert_that(counted.known);
    if (counted.count == 0) return {};
    auto cursor = rr.begin();
    auto run = build_dense_run(cursor, counted.count, range_move_source_tag{});
    auto summary = summarize_unspliced_run(run);
    destroy_unspliced_run(run);
    return summary;
  }

  template <class... Args>
  iterator emplace_at(size_t pos, Args&&... args) {
    ensure_tree();

    // Split tree at position.
    rope_node* left_root{};
    rope_node* right_root{};
    treap_split(root_, pos, left_root, right_root);

    // Allocate element + node.
    block_header* blk = tail_block_;
    if (!blk || !has_elem_capacity(blk, sizeof(T))) {
      blk = allocate_block();
      tail_block_ = blk;
    }

    T* elem = next_elem_slot(blk);
    ::new (static_cast<void*>(elem)) T(ogi::forward<Args>(args)...);

    rope_node* nd = alloc_rope_node(blk);
    nd->start = elem;
    nd->block = blk;
    nd->count = 1;
    nd->subtree_size = 1;

    // The treap_split already patched the leaf chain correctly.
    // Find the boundary: the rightmost leaf of left_root's leaf_next
    // should be the leftmost leaf of right_root (or sentinel).
    // We splice nd between them.
    // Walk leaf chain to find the splice point: the node just before
    // the first element of right_root.
    rope_node* after_nd{};
    if (right_root) {
      // Walk to leftmost leaf of right subtree via leaf chain.
      rope_node* rl = right_root;
      while (rl->left) rl = rl->left;
      after_nd = rl;
    } else {
      after_nd = &sentinel_;
    }

    // Splice nd before after_nd.
    nd->leaf_prev = after_nd->leaf_prev;
    nd->leaf_next = after_nd;
    after_nd->leaf_prev->leaf_next = nd;
    after_nd->leaf_prev = nd;

    // Join: left + nd + right.
    rope_node* mid = treap_join(left_root, nd);
    root_ = treap_join(mid, right_root);

    size_++;
    note_iterator_rank_hints_stale();
    if (maybe_auto_repack_after_mutation()) return iter_at(pos);
    // treap_split produces valid treap outputs via treap_join and
    // bubble-up rotations.  The subsequent treap_join calls above
    // preserve the heap invariant.
    return make_iterator(nd, 0, pos);
  }

  template <class... Args>
  [[nodiscard]] expected<iterator, resource_errc> try_emplace_at_no_grow(
      size_t pos, Args&&... args) noexcept {
    if (pos > size_) return unexpected{resource_errc::invalid_region};
    return try_emplace_no_grow(iterator_at_or_end(pos),
                               ogi::forward<Args>(args)...);
  }

  iterator erase_at(size_t pos) noexcept {
    ensure_tree();
    detail::assert_that(pos < size_);

    // Locate the element by walking the treap.
    rope_node* nd = root_;
    size_t k = pos;
    while (nd) {
      size_t left_sz = subtree_size(nd->left);
      if (k < left_sz) {
        nd = nd->left;
      } else if (k < left_sz + nd->count) {
        k -= left_sz;
        break;
      } else {
        k -= left_sz + nd->count;
        nd = nd->right;
      }
    }
    detail::assert_that(nd != nullptr);

    // Erase via the leaf-chain-based erase() which returns a valid
    // iterator to the next element.
    return erase(make_const_iterator(nd, piece_count(k), pos));
  }

  // ── move_range (compatibility alias for insert_range) ─────────────

  template <Range R>
  void move_range(const_iterator pos, R&& r) {
    insert_range(pos, ogi::forward<R>(r));
  }

  // ── tiered optimization ───────────────────────────────────────────

  // trim() -- O(blocks).  Frees watermark gaps.  No pointer invalidation.
  void trim() noexcept {
    for (block_header* blk = block_head_; blk; blk = blk->next) {
      size_t gap_start_off = header_overhead() + blk->elem_wm;
      size_t gap_end_off = static_cast<size_t>(blk->total_size) - blk->node_wm;
      if (gap_end_off > gap_start_off) {
        size_t gap = gap_end_off - gap_start_off;
        byte* gap_ptr = reinterpret_cast<byte*>(blk) + gap_start_off;
        if (gap >= Allocator::min_hole_size && !has_free_intervals(blk)) {
          mark_free_interval(blk, block_offset(blk, gap_start_off),
                             block_offset(blk, gap_end_off));
          alloc_->deallocate(gap_ptr, static_cast<size_type>(gap));
        } else {
          OGI_POISON(gap_ptr, gap);
        }
        // Close the watermark gap so has_node_capacity / has_elem_capacity
        // return false.  This prevents alloc_rope_node(prefer) from writing
        // into deallocated memory when prefer is a trimmed block.
        blk->node_wm = block_watermark(
            blk, static_cast<size_t>(blk->total_size) - gap_start_off);
      }
    }
    tail_block_ = {};
    head_block_ = {};
    front_slack_ = 0;
  }

  // consolidate() -- O(live nodes).  Soft coalesces adjacent contiguous
  // pieces, moves live nodes to bounded node-only blocks, and rebuilds
  // the treap.  Does NOT invalidate element pointers.  Invalidates iterators.
  void consolidate() noexcept {
    if (size_ == 0) return;

    // Pass 1: Soft coalesce — merge adjacent pieces whose element
    // ranges are physically contiguous within the same block.
    rope_node* nd = sentinel_.leaf_next;
    while (nd != &sentinel_) {
      rope_node* nxt = nd->leaf_next;
      uint32_t merged_count = 0;
      if (nxt != &sentinel_ && nxt->count > 0 && nd->count > 0 &&
          nd->block == nxt->block && nd->start + nd->count == nxt->start &&
          try_piece_count_add(nd->count, nxt->count, merged_count)) {
        // Merge nxt into nd only when the resulting per-piece count remains
        // representable.
        nd->count = merged_count;
        unlink_leaf(nxt);
        nxt->count = 0;
        nxt->start = {};

        // Don't advance — check if the next one also merges.
      } else {
        nd = nxt;
      }
    }

    // Pass 2: Count live nodes after coalescing.
    size_t live = 0;
    for (nd = sentinel_.leaf_next; nd != &sentinel_; nd = nd->leaf_next) {
      if (nd->count > 0) ++live;
    }

    if (live == 0) return;

    // Pass 3: Copy live node records into one or more bounded node-only
    // blocks.  Pointer-array scratch is separate from chain blocks.
    constexpr size_t inline_cap = 512;
    array<rope_node*, inline_cap> inline_buf;
    rope_node** nodes_arr = inline_buf.data();
    segment_t scratch_seg{};

    if (live > inline_cap) {
      auto pointer_bytes = scratch_pointer_array_payload_bytes_or_trap(live);
      auto request_bytes = scratch_pointer_array_request_bytes_or_trap(live);
      scratch_seg = allocate_scratch_bytes(request_bytes);
      auto delta = align_up_delta(scratch_seg.data, alignof(rope_node*));
      auto scratch_count = static_cast<size_t>(scratch_seg.count);
      detail::assert_that(delta <= scratch_count);
      detail::assert_that(pointer_bytes <= scratch_count - delta);
      nodes_arr = reinterpret_cast<rope_node**>(scratch_seg.data + delta);
    }

    block_header* node_head = nullptr;
    block_header* node_tail = nullptr;
    block_header* current_node_block = nullptr;
    size_t current_node_slots = 0;
    size_t remaining_nodes = live;

    rope_node* new_leaf_head = nullptr;
    rope_node* new_leaf_tail = nullptr;
    size_t idx = 0;

    for (nd = sentinel_.leaf_next; nd != &sentinel_;) {
      rope_node* old_next = nd->leaf_next;
      if (nd->count > 0) {
        detail::assert_that(nd->block != nullptr);
        nd->block->live_elem_mark = 1;

        if (current_node_slots == 0) {
          auto chunk = remaining_nodes < max_fresh_node_block_nodes()
                           ? remaining_nodes
                           : max_fresh_node_block_nodes();
          current_node_block =
              allocate_unlinked_block_bytes(node_block_bytes_for_nodes(chunk));
          append_block(node_head, node_tail, current_node_block);
          current_node_slots = chunk;
        }

        auto* new_nd = alloc_rope_node_slot(current_node_block);
        new_nd->start = nd->start;
        new_nd->block = nd->block;  // still points to the element block
        new_nd->count = nd->count;
        new_nd->priority = node_priority(new_nd);
        new_nd->left = {};
        new_nd->right = {};
        new_nd->subtree_size = nd->count;
        new_nd->leaf_prev = new_leaf_tail ? new_leaf_tail : &sentinel_;
        new_nd->leaf_next = &sentinel_;

        if (new_leaf_tail)
          new_leaf_tail->leaf_next = new_nd;
        else
          new_leaf_head = new_nd;
        new_leaf_tail = new_nd;

        nodes_arr[idx++] = new_nd;
        --current_node_slots;
        --remaining_nodes;
      }
      nd = old_next;
    }
    detail::assert_that(idx == live);
    detail::assert_that(remaining_nodes == 0);

    // Free old blocks that no relocated live node references; erase paths
    // leave elem_wm at its high-water mark, so elem_wm == 0 is not a reliable
    // live-element test.  New node blocks are still on a temporary list, so
    // this pass cannot see or free them.
    for (block_header* blk = block_head_; blk;) {
      block_header* nxt = blk->next;
      bool has_live_elements = blk->live_elem_mark != 0;
      blk->live_elem_mark = 0;

      if (!has_live_elements) {
        free_block(blk);
        blk = nxt;
        continue;
      }

      if (blk->node_wm > 0) {
        byte* nrgn =
            reinterpret_cast<byte*>(blk) + blk->total_size - blk->node_wm;
        if (blk->node_wm >= Allocator::min_hole_size &&
            !has_free_intervals(blk)) {
          auto start = block_offset(
              blk, static_cast<size_t>(blk->total_size) - blk->node_wm);
          mark_free_interval(
              blk, start,
              block_offset(blk, static_cast<size_t>(blk->total_size)));
          alloc_->deallocate(nrgn, static_cast<size_type>(blk->node_wm));
        } else if (!has_free_intervals(blk)) {
          OGI_POISON(nrgn, blk->node_wm);
        }
      }

      blk = nxt;
    }

    // Append the relocated node blocks to the current block list.
    if (node_head) {
      if (block_head_) {
        detail::assert_that(block_list_tail_ != nullptr);
        block_list_tail_->next = node_head;
        node_head->prev = block_list_tail_;
      } else {
        block_head_ = node_head;
      }
      block_list_tail_ = node_tail;
    }

    sentinel_.leaf_next = new_leaf_head ? new_leaf_head : &sentinel_;
    sentinel_.leaf_prev = new_leaf_tail ? new_leaf_tail : &sentinel_;
    if (new_leaf_head) new_leaf_head->leaf_prev = &sentinel_;
    if (new_leaf_tail) new_leaf_tail->leaf_next = &sentinel_;

    // Build balanced treap from the relocated nodes.
    root_ = build_treap_linear(nodes_arr, live);
    if (scratch_seg.data)
      alloc_->deallocate(scratch_seg.data, scratch_seg.count);

    tree_valid_ = true;
    pending_tail_delta_ = 0;
    total_nodes_ = live;

    tail_block_ = {};
    head_block_ = {};
    front_slack_ = 0;
    note_iterator_rank_hints_stale();
  }

  // linearize() -- O(n).  Rebuilds all elements into dense contiguous
  // blocks.  INVALIDATES all stable_ptr() values and iterators.
  void linearize() noexcept {
    // linearize() is the explicit dense rebuild/compaction operation; reserved
    // append blocks are released rather than carried through the rebuild.
    free_all_reserved_blocks();

    if (size_ == 0) {
      // Just free everything and reset.  clear() may move reusable committed
      // blocks to the reserve list, so release that list as well.
      clear();
      free_all_blocks();
      free_all_reserved_blocks();
      return;
    }

    block_header* new_head = nullptr;
    block_header* new_tail = nullptr;
    rope_node* new_leaf_head = nullptr;
    rope_node* new_leaf_tail = nullptr;
    rope_node* new_root = nullptr;
    size_t new_nodes = 0;

    rope_node* src_nd = sentinel_.leaf_next;
    uint32_t src_off = 0;
    size_t remaining = size_;
    constexpr size_t piece_cap = max_fresh_dense_piece_elems();
    static_assert(piece_cap > 0);

    while (remaining > 0) {
      size_t n = remaining < piece_cap ? remaining : piece_cap;
      size_t elem_bytes = element_bytes(n);
      block_header* blk =
          allocate_unlinked_block_bytes(dense_block_bytes_for_piece(n));
      append_block(new_head, new_tail, blk);

      T* dst = reinterpret_cast<T*>(elem_start(blk));
      OGI_UNPOISON(dst, elem_bytes);
      for (size_t i = 0; i < n; ++i) {
        while (src_nd != &sentinel_ && src_off >= src_nd->count) {
          src_nd = src_nd->leaf_next;
          src_off = 0;
        }
        detail::assert_that(src_nd != &sentinel_);
        ::new (static_cast<void*>(dst + i))
            T(ogi::move(src_nd->start[src_off]));
        src_nd->start[src_off].~T();
        ++src_off;
      }
      blk->elem_wm = block_watermark(blk, elem_bytes);

      byte* node_addr =
          reinterpret_cast<byte*>(blk) + blk->total_size - sizeof(rope_node);
      OGI_UNPOISON(node_addr, sizeof(rope_node));
      blk->node_wm = block_watermark(blk, sizeof(rope_node));

      auto* nd = reinterpret_cast<rope_node*>(node_addr);
      nd->start = dst;
      nd->block = blk;
      nd->count = piece_count(n);
      nd->subtree_size = n;
      nd->left = {};
      nd->right = {};
      nd->priority = node_priority(nd);
      nd->leaf_prev = new_leaf_tail ? new_leaf_tail : &sentinel_;
      nd->leaf_next = &sentinel_;
      if (new_leaf_tail)
        new_leaf_tail->leaf_next = nd;
      else
        new_leaf_head = nd;
      new_leaf_tail = nd;

      new_root = treap_join(new_root, nd);
      ++new_nodes;
      remaining -= n;
    }

    while (src_nd != &sentinel_ && src_off >= src_nd->count) {
      src_nd = src_nd->leaf_next;
      src_off = 0;
    }
    detail::assert_that(src_nd == &sentinel_);

    // Free all old blocks, respecting any subranges previously returned by
    // trim()/consolidate().  Returning the whole block would double-free those
    // holes once allocator ASan poisoning makes stale free intervals visible.
    block_header* old = block_head_;
    while (old) {
      block_header* nxt = old->next;
      deallocate_block_storage(old);
      old = nxt;
    }

    block_head_ = new_head;
    block_list_tail_ = new_tail;
    root_ = new_root;
    sentinel_.leaf_next = new_leaf_head;
    sentinel_.leaf_prev = new_leaf_tail;
    if (new_leaf_head) new_leaf_head->leaf_prev = &sentinel_;
    if (new_leaf_tail) new_leaf_tail->leaf_next = &sentinel_;
    tree_valid_ = true;
    pending_tail_delta_ = 0;
    total_nodes_ = new_nodes;

    tail_block_ = new_tail;
    head_block_ = new_head;
    front_slack_ = 0;
    note_iterator_rank_hints_stale();
  }

 private:
  // ── treap primitives ──────────────────────────────────────────────

  static size_t subtree_size(rope_node* n) noexcept {
    return n ? n->subtree_size : 0;
  }

  static void update_size(rope_node* n) noexcept {
    if (n)
      n->subtree_size =
          subtree_size(n->left) + n->count + subtree_size(n->right);
  }

  static void fix_subtree_sizes(rope_node* n) noexcept {
    if (!n) return;
    fix_subtree_sizes(n->left);
    fix_subtree_sizes(n->right);
    n->subtree_size = subtree_size(n->left) + n->count + subtree_size(n->right);
  }

  // Split treap t at position k: left gets [0..k), right gets [k..n).
  // When the split falls within a piece, a new rope_node is allocated
  // for the right half and merged into the right subtree via treap_join
  // to preserve the max-heap invariant.  In recursive cases, bubble-up
  // rotations + sink_down restore heap order when a split-created node
  // has higher priority than an ancestor.
  void treap_split(rope_node* t, size_t k, rope_node*& left,
                   rope_node*& right) noexcept {
    if (!t) {
      left = right = nullptr;
      return;
    }

    size_t left_sz = subtree_size(t->left);

    if (k <= left_sz) {
      treap_split(t->left, k, left, t->left);
      // Bubble-up: if the recursive split placed a high-priority node
      // as t->left, rotate it up and sink t to its correct position.
      if (t->left && t->left->priority > t->priority) {
        rope_node* c = t->left;
        t->left = c->right;
        update_size(t);
        c->right = sink_down(t);
        update_size(c);
        right = c;
      } else {
        update_size(t);
        right = t;
      }
    } else if (k >= left_sz + t->count) {
      treap_split(t->right, k - left_sz - t->count, t->right, right);
      if (t->right && t->right->priority > t->priority) {
        rope_node* c = t->right;
        t->right = c->left;
        update_size(t);
        c->left = sink_down(t);
        update_size(c);
        left = c;
      } else {
        update_size(t);
        left = t;
      }
    } else {
      // Split falls within this node's piece at local offset (k - left_sz).
      uint32_t local_k = piece_count(k - left_sz);

      // Create new node for the right half of the piece.
      rope_node* new_node = alloc_rope_node(t->block);
      new_node->start = t->start + local_k;
      new_node->count = piece_count(static_cast<size_t>(t->count) - local_k);
      new_node->block = t->block;

      // Leaf chain: insert new_node after t.
      new_node->leaf_next = t->leaf_next;
      new_node->leaf_prev = t;
      if (t->leaf_next) t->leaf_next->leaf_prev = new_node;
      t->leaf_next = new_node;

      // t keeps [0..local_k), new_node gets [local_k..count).
      t->count = piece_count(local_k);

      // Merge new_node with t's right subtree via treap_join so that
      // new_node's random priority is correctly placed in the heap.
      rope_node* old_right = t->right;
      t->right = nullptr;
      new_node->left = nullptr;
      new_node->right = nullptr;
      update_size(new_node);
      update_size(t);

      left = t;
      right = treap_join(new_node, old_right);
    }
  }

  static bool verify_heap_impl(rope_node* n) noexcept {
    if (!n) return true;
    if (n->left && n->left->priority > n->priority) return false;
    if (n->right && n->right->priority > n->priority) return false;
    return verify_heap_impl(n->left) && verify_heap_impl(n->right);
  }

  // Sink node n down through rotations until the max-heap property holds.
  // Returns the new root of the subtree.  O(depth of n) worst case.
  static rope_node* sink_down(rope_node* n) noexcept {
    if (!n) return nullptr;

    uint32_t np = n->priority;
    uint32_t lp = n->left ? n->left->priority : 0;
    uint32_t rp = n->right ? n->right->priority : 0;

    if (np >= lp && np >= rp) return n;

    if (lp >= rp) {
      // Right rotation: left child becomes root.
      rope_node* c = n->left;
      n->left = c->right;
      update_size(n);
      c->right = sink_down(n);
      update_size(c);
      return c;
    } else {
      // Left rotation: right child becomes root.
      rope_node* c = n->right;
      n->right = c->left;
      update_size(n);
      c->left = sink_down(n);
      update_size(c);
      return c;
    }
  }

  // Join two treaps (left precedes right in logical order).
  static rope_node* treap_join(rope_node* left, rope_node* right) noexcept {
    if (!left) return right;
    if (!right) return left;

    if (left->priority >= right->priority) {
      left->right = treap_join(left->right, right);
      update_size(left);
      return left;
    } else {
      right->left = treap_join(left, right->left);
      update_size(right);
      return right;
    }
  }

  // Find element at index k by walking treap.
  static T* find_by_index(rope_node* n, size_t k) noexcept {
    while (n) {
      size_t left_sz = subtree_size(n->left);
      if (k < left_sz) {
        n = n->left;
      } else if (k < left_sz + n->count) {
        return &n->start[k - left_sz];
      } else {
        k -= left_sz + n->count;
        n = n->right;
      }
    }
    detail::assert_that(false);  // Index out of range.
    return nullptr;
  }

  // ── tree synchronization ──────────────────────────────────────────

  struct rebuild_tree_result {
    size_t piece_count{};
    size_t scratch_request_bytes{};
  };

  void note_treap_rebuild_observed(size_t piece_count,
                                   size_t scratch_request_bytes) noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    treap_stats_.rebuild_count =
        checked_add_or_trap(treap_stats_.rebuild_count, 1);
    treap_stats_.last_rebuild_piece_count = piece_count;
    if (piece_count > treap_stats_.max_rebuild_piece_count)
      treap_stats_.max_rebuild_piece_count = piece_count;
    treap_stats_.total_rebuild_piece_count = checked_add_or_trap(
        treap_stats_.total_rebuild_piece_count, piece_count);
    treap_stats_.last_rebuild_scratch_bytes = scratch_request_bytes;
    treap_stats_.total_rebuild_scratch_bytes = checked_add_or_trap(
        treap_stats_.total_rebuild_scratch_bytes, scratch_request_bytes);
#else
    (void)piece_count;
    (void)scratch_request_bytes;
#endif
  }

  void note_treap_tail_flush_observed() noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    treap_stats_.tail_flush_count =
        checked_add_or_trap(treap_stats_.tail_flush_count, 1);
#endif
  }

  void ensure_tree() noexcept {
    if (!tree_valid_) {
      auto rebuilt = rebuild_tree();
      note_treap_rebuild_observed(rebuilt.piece_count,
                                  rebuilt.scratch_request_bytes);
      return;
    }
    flush_pending_tail_delta();
  }

  static void flush_rightmost(rope_node* n, size_t delta) noexcept {
    while (n) {
      n->subtree_size += delta;
      n = n->right;
    }
  }

  rebuild_tree_result rebuild_tree() noexcept {
    rebuild_tree_result result{};

    // Count live pieces.
    size_t m = 0;
    for (rope_node* nd = sentinel_.leaf_next; nd != &sentinel_;
         nd = nd->leaf_next) {
      if (nd->count > 0) ++m;
    }
    result.piece_count = m;

    if (m == 0) {
      root_ = nullptr;
      tree_valid_ = true;
      pending_tail_delta_ = 0;

      return result;
    }

    // Collect live nodes into a temporary array.
    // Inline buffer covers the common small-piece case.  For larger counts,
    // allocate bounded scratch from the chain allocator.
    constexpr size_t inline_cap = 512;
    array<rope_node*, inline_cap> inline_buf;
    rope_node** nodes = inline_buf.data();

    segment_t scratch_seg{};
    if (m > inline_cap) {
      auto pointer_bytes = scratch_pointer_array_payload_bytes_or_trap(m);
      auto request_bytes = scratch_pointer_array_request_bytes_or_trap(m);
      result.scratch_request_bytes = request_bytes;
      scratch_seg = allocate_scratch_bytes(request_bytes);
      auto delta = align_up_delta(scratch_seg.data, alignof(rope_node*));
      auto scratch_count = static_cast<size_t>(scratch_seg.count);
      detail::assert_that(delta <= scratch_count);
      detail::assert_that(pointer_bytes <= scratch_count - delta);
      nodes = reinterpret_cast<rope_node**>(scratch_seg.data + delta);
    }

    size_t i = 0;
    for (rope_node* nd = sentinel_.leaf_next; nd != &sentinel_;
         nd = nd->leaf_next) {
      if (nd->count > 0) nodes[i++] = nd;
    }
    root_ = build_treap_linear(nodes, m);

    if (scratch_seg.data) {
      alloc_->deallocate(scratch_seg.data, scratch_seg.count);
    }

    tree_valid_ = true;
    pending_tail_delta_ = 0;
    return result;
  }

  // Build treap from sorted array nodes[0..m) in O(m) time.
  // Uses a right-spine stack: process nodes left-to-right, maintaining
  // a stack of the rightmost path.  Each node is pushed/popped at most
  // once → O(m) total.
  static rope_node* build_treap_linear(rope_node** nodes, size_t m) noexcept {
    if (m == 0) return nullptr;

    // Stack of nodes on the rightmost path (right spine) of the
    // tree built so far.  Size bounded by m.  Use the nodes array
    // tail as scratch space (we read left-to-right and write the
    // stack from the right end).
    // The stack depth is bounded by the tree height, which for a treap
    // is O(log n) expected.  Use a generous inline buffer.
    // If m itself exceeds buffer, reuse the nodes[] array (we process
    // left-to-right; stack entries reference nodes we've already visited).
    constexpr size_t inline_stack = 64;
    rope_node* inline_buf[inline_stack];
    rope_node** stack = (m <= inline_stack) ? inline_buf : nodes;
    // When reusing nodes[], the stack grows from the end backward
    // to avoid overwriting unprocessed entries.  But since the stack
    // depth is O(log n) << n, and we process left-to-right, using
    // indices [0..stack_top) is safe: stack_top < i always holds
    // because each node is pushed once and popped at most once.
    size_t top = 0;

    rope_node* root = nullptr;

    for (size_t i = 0; i < m; ++i) {
      rope_node* nd = nodes[i];
      nd->left = nullptr;
      nd->right = nullptr;
      nd->subtree_size = nd->count;

      rope_node* last_popped = nullptr;

      // Pop nodes with lower priority — they become left child of nd.
      while (top > 0 && stack[top - 1]->priority < nd->priority) {
        last_popped = stack[top - 1];
        --top;
      }

      if (last_popped) {
        nd->left = last_popped;
        update_size(nd);
      }

      if (top > 0) {
        // nd becomes the right child of the current stack top.
        stack[top - 1]->right = nd;
        update_size(stack[top - 1]);
      } else {
        root = nd;
      }

      stack[top++] = nd;
    }

    // Fix up ALL subtree sizes (post-order).  The right-spine-only
    // fix-up missed interior ancestors whose subtrees grew after they
    // were last updated (e.g. a node popped from the stack whose
    // child's right subtree was extended after the parent's size was
    // last computed).
    fix_subtree_sizes(root);

    return root;
  }
  // ── move support ──────────────────────────────────────────────────

  void steal_sentinel(chain& o) noexcept {
    if (o.empty()) {
      sentinel_.leaf_prev = &sentinel_;
      sentinel_.leaf_next = &sentinel_;
    } else {
      sentinel_.leaf_prev = o.sentinel_.leaf_prev;
      sentinel_.leaf_next = o.sentinel_.leaf_next;
      sentinel_.leaf_prev->leaf_next = &sentinel_;
      sentinel_.leaf_next->leaf_prev = &sentinel_;
    }
    o.sentinel_.leaf_prev = &o.sentinel_;
    o.sentinel_.leaf_next = &o.sentinel_;
  }

  void move_treap_stats_from(chain& o) noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    treap_stats_ = o.treap_stats_;
    o.treap_stats_ = {};
#else
    (void)o;
#endif
  }

  void move_repack_stats_from(chain& o) noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    repack_count_ = o.repack_count_;
    o.repack_count_ = {};
#else
    (void)o;
#endif
  }

  // ── data members ──────────────────────────────────────────────────

  Allocator* alloc_{};
  block_header* block_head_{};
  block_header* block_list_tail_{};
  block_header* reserve_head_{};
  block_header* reserve_tail_{};
  rope_node* root_{};
  block_header* tail_block_{};
  block_header* head_block_{};
  size_t size_{};
  size_t front_slack_{};
  bool tree_valid_{};
  size_t pending_tail_delta_{};
  size_t reserved_append_capacity_{};
  size_t iterator_generation_{};
  chain_repack_policy repack_policy_{};
  size_t repack_ops_since_last_{};

  size_t total_nodes_{};
#if OGI_CONTAINER_OBSERVABILITY
  debug_treap_stats treap_stats_{};
  size_t repack_count_{};
  mutable size_t alias_piece_scan_count_{};
  size_t block_tail_walk_steps_{};
#endif
  rope_node sentinel_;
};

}  // namespace ogi
