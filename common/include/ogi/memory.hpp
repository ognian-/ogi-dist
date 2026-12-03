#pragma once

#include <ogi/interval.hpp>
#include <ogi/atomic.hpp>
#include <ogi/detail/spin_wait.hpp>
#include <ogi/new.hpp>

#include <ogi/mman.hpp>
#include <ogi/resource.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/spinlock.hpp>

#include <stdio.h>

namespace ogi {

namespace detail {

inline void assert_that(bool condition) noexcept {
  if (!condition) trap();
}

#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
// Deterministic concurrency hooks are compiled only into the dedicated test
// executable.  Production instantiations have no hook branches or storage.
struct page_allocator_test_hooks {
  void* context = nullptr;
  void (*before_deallocate_advice)(void*, size_t, size_t) noexcept = nullptr;
  void (*after_deallocate_advice)(void*, size_t, size_t) noexcept = nullptr;
  void (*after_hint_l0_load)(void*, size_t, uint64_t) noexcept = nullptr;
  void (*before_single_word_scan)(void*, size_t) noexcept = nullptr;
  void (*before_multi_last_claim)(void*, size_t, size_t) noexcept = nullptr;
  void (*after_multi_rollback)(void*, size_t, size_t) noexcept = nullptr;
  size_t (*select_multi_start_word)(void*, size_t, size_t) noexcept = nullptr;
  void (*before_multi_search)(void*, size_t, size_t) noexcept = nullptr;
  void (*before_multi_word_scan)(void*, size_t) noexcept = nullptr;
};

inline page_allocator_test_hooks* page_allocator_active_test_hooks = nullptr;

inline page_allocator_test_hooks* page_allocator_test_hooks_load() noexcept {
  return atomic_load(&page_allocator_active_test_hooks, memory_order::acquire);
}
#endif

}  // namespace detail

// ── LLRB tree ─────────────────────────────────────────────────────────

namespace detail {

template <class A>
concept NodeView = requires(const A a, typename A::index_type idx) {
  A::nil;
  a.get_key(idx);
  a.set_key(idx, idx);
  a.get_left(idx);
  a.set_left(idx, idx);
  a.get_right(idx);
  a.set_right(idx, idx);
  a.get_color(idx);
  a.set_color(idx, idx);
};

template <NodeView View>
class llrb_tree {
  using index_type = typename View::index_type;

  View accessor_;
  index_type root_;

  bool is_red(index_type idx) const noexcept {
    return idx != View::nil && accessor_.get_color(idx) == 1;
  }

  index_type left_rotate(index_type h) const noexcept {
    auto x = accessor_.get_right(h);
    accessor_.set_right(h, accessor_.get_left(x));
    accessor_.set_left(x, h);
    accessor_.set_color(x, accessor_.get_color(h));
    accessor_.set_color(h, 1);
    return x;
  }

  index_type right_rotate(index_type h) const noexcept {
    auto x = accessor_.get_left(h);
    accessor_.set_left(h, accessor_.get_right(x));
    accessor_.set_right(x, h);
    accessor_.set_color(x, accessor_.get_color(h));
    accessor_.set_color(h, 1);
    return x;
  }

  void flip_colors(index_type h) const noexcept {
    accessor_.set_color(h, accessor_.get_color(h) ^ 1);
    auto l = accessor_.get_left(h);
    accessor_.set_color(l, accessor_.get_color(l) ^ 1);
    auto r = accessor_.get_right(h);
    accessor_.set_color(r, accessor_.get_color(r) ^ 1);
  }

  index_type fix_up(index_type h) const noexcept {
    if (is_red(accessor_.get_right(h)) && !is_red(accessor_.get_left(h)))
      h = left_rotate(h);
    if (is_red(accessor_.get_left(h)) &&
        is_red(accessor_.get_left(accessor_.get_left(h))))
      h = right_rotate(h);
    if (is_red(accessor_.get_left(h)) && is_red(accessor_.get_right(h)))
      flip_colors(h);
    return h;
  }

  bool less_than(index_type a, index_type b) const noexcept {
    auto va = accessor_.get_key(a);
    auto vb = accessor_.get_key(b);
    return va < vb || (va == vb && a < b);
  }

  index_type insert_at(index_type h, index_type n) const noexcept {
    if (h == View::nil) {
      accessor_.set_color(n, 1);
      return n;
    }
    if (less_than(n, h))
      accessor_.set_left(h, insert_at(accessor_.get_left(h), n));
    else
      accessor_.set_right(h, insert_at(accessor_.get_right(h), n));
    return fix_up(h);
  }

  index_type move_red_left(index_type h) const noexcept {
    flip_colors(h);
    if (is_red(accessor_.get_left(accessor_.get_right(h)))) {
      accessor_.set_right(h, right_rotate(accessor_.get_right(h)));
      h = left_rotate(h);
      flip_colors(h);
    }
    return h;
  }

  index_type move_red_right(index_type h) const noexcept {
    flip_colors(h);
    if (is_red(accessor_.get_left(accessor_.get_left(h)))) {
      h = right_rotate(h);
      flip_colors(h);
    }
    return h;
  }

  index_type min_node(index_type h) const noexcept {
    while (accessor_.get_left(h) != View::nil) h = accessor_.get_left(h);
    return h;
  }

  index_type delete_min_at(index_type h) const noexcept {
    if (accessor_.get_left(h) == View::nil) return View::nil;
    if (!is_red(accessor_.get_left(h)) &&
        !is_red(accessor_.get_left(accessor_.get_left(h))))
      h = move_red_left(h);
    accessor_.set_left(h, delete_min_at(accessor_.get_left(h)));
    return fix_up(h);
  }

  index_type delete_at(index_type h, index_type target_key,
                       index_type target_idx) const noexcept {
    if (target_key < accessor_.get_key(h) ||
        (target_key == accessor_.get_key(h) && target_idx < h)) {
      if (!is_red(accessor_.get_left(h)) &&
          !is_red(accessor_.get_left(accessor_.get_left(h))))
        h = move_red_left(h);
      accessor_.set_left(
          h, delete_at(accessor_.get_left(h), target_key, target_idx));
    } else {
      if (is_red(accessor_.get_left(h))) h = right_rotate(h);
      if (accessor_.get_key(h) == target_key && h == target_idx &&
          accessor_.get_right(h) == View::nil)
        return View::nil;
      if (!is_red(accessor_.get_right(h)) &&
          !is_red(accessor_.get_left(accessor_.get_right(h))))
        h = move_red_right(h);
      if (accessor_.get_key(h) == target_key && h == target_idx) {
        auto succ = min_node(accessor_.get_right(h));
        auto new_right = delete_min_at(accessor_.get_right(h));
        accessor_.set_left(succ, accessor_.get_left(h));
        accessor_.set_right(succ, new_right);
        accessor_.set_color(succ, accessor_.get_color(h));
        h = succ;
      } else {
        accessor_.set_right(
            h, delete_at(accessor_.get_right(h), target_key, target_idx));
      }
    }
    return fix_up(h);
  }

 public:
  llrb_tree() noexcept : accessor_{}, root_{View::nil} {}

  explicit llrb_tree(View accessor) noexcept
      : accessor_{accessor}, root_{View::nil} {}

  void insert(index_type n) noexcept {
    root_ = insert_at(root_, n);
    accessor_.set_color(root_, 0);
  }

  void remove(index_type key, index_type idx) noexcept {
    root_ = delete_at(root_, key, idx);
    if (root_ != View::nil) accessor_.set_color(root_, 0);
  }

  index_type predecessor(index_type key) const noexcept {
    auto best = View::nil;
    auto h = root_;
    while (h != View::nil) {
      if (accessor_.get_key(h) < key) {
        best = h;
        h = accessor_.get_right(h);
      } else {
        h = accessor_.get_left(h);
      }
    }
    return best;
  }

  index_type lower_bound(index_type key) const noexcept {
    auto best = View::nil;
    auto h = root_;
    while (h != View::nil) {
      if (accessor_.get_key(h) >= key) {
        best = h;
        h = accessor_.get_left(h);
      } else {
        h = accessor_.get_right(h);
      }
    }
    return best;
  }

  index_type max() const noexcept {
    if (root_ == View::nil) return View::nil;
    auto h = root_;
    while (accessor_.get_right(h) != View::nil) h = accessor_.get_right(h);
    return h;
  }

  index_type root() const noexcept { return root_; }

  bool empty() const noexcept { return root_ == View::nil; }
};

}  // namespace detail

template <size_t Bits>
class mapped_region {
  byte* data_;
  size_t size_;

 public:
  explicit mapped_region(size_t size) noexcept : size_{size} {
    capi::enum_set<map_flag> flags{map_flag::private_, map_flag::anon};
#ifdef MAP_ALIGNED_SUPER
    flags.set(map_flag::aligned_super);
#endif
    data_ = reinterpret_cast<byte*>(mmap<capi::trap_policy>(
        nullptr, size_, {prot::read, prot::write}, flags, -1, 0));
  }

  ~mapped_region() noexcept {
    OGI_UNPOISON(data_, size_);
    munmap<capi::ignore_policy>(data_, size_);
  }

  mapped_region(const mapped_region&) = delete;
  mapped_region& operator=(const mapped_region&) = delete;

  writable_memory<Bits> as_span() const noexcept {
    using S = typename writable_memory<Bits>::index_t;
    return {data_, static_cast<S>(size_)};
  }
};

// ── region factories ──────────────────────────────────────────────

// 1 TiB region, intended for page_allocator<40, 21> (2 MiB pages)
inline mapped_region<40> large_page_region() noexcept {
  return mapped_region<40>{size_t{1} << 40};
}

// 4 GiB region, intended for page_allocator<32, 14> (16 KiB pages)
inline mapped_region<32> small_page_region() noexcept {
  return mapped_region<32>{size_t{1} << 32};
}

enum class page_advice_policy : uint8_t {
  immediate,
  deferred,
  skip,
};

// Caller-owned record storage for deferred page advice.  Records describe
// disjoint page-index runs and are coalesced while quarantined.
struct page_advice_run {
  size_t start{};
  size_t count{};
};

struct page_advice_options {
  page_advice_policy policy{page_advice_policy::immediate};
  page_advice_run* quarantine_runs{};
  size_t quarantine_capacity{};
  size_t flush_threshold_pages{};
};

struct page_advice_snapshot {
  page_advice_policy policy{page_advice_policy::immediate};
  size_t quarantine_capacity{};
  size_t quarantine_runs{};
  size_t quarantine_pages{};
  size_t high_water_runs{};
  size_t high_water_pages{};
  size_t flushes{};
  size_t pressure_flushes{};
  size_t advice_calls{};
  size_t advised_pages{};
  size_t skipped_pages{};
};

// Exact caller-backing formula for the optional deferred-advice quarantine.
// Immediate and skip policies own no records.  The pointer that supplies the
// returned bytes remains an explicit page_advice_options construction input.
[[nodiscard]] constexpr expected<resource_requirements, resource_errc>
page_advice_requirements(page_advice_policy policy,
                         size_t quarantine_capacity = 0,
                         size_t flush_threshold_pages = 0) noexcept {
  switch (policy) {
    case page_advice_policy::immediate:
    case page_advice_policy::skip:
      if (quarantine_capacity != 0 || flush_threshold_pages != 0)
        return unexpected{resource_errc::policy_mismatch};
      return resource_requirements{};
    case page_advice_policy::deferred: {
      if (quarantine_capacity == 0 || flush_threshold_pages == 0)
        return unexpected{resource_errc::insufficient_slots};
      size_t bytes{};
      if (!resource_detail::checked_multiply(quarantine_capacity,
                                             sizeof(page_advice_run), bytes))
        return unexpected{resource_errc::arithmetic_overflow};
      return resource_requirements{
          .backing_bytes = bytes,
          .metadata_bytes = bytes,
          .object_count = quarantine_capacity,
          .slot_count = quarantine_capacity,
          .alignment = alignof(page_advice_run),
      };
    }
    default:
      return unexpected{resource_errc::unsupported_resource};
  }
}

template <size_t Bits, size_t PageShift>
class page_allocator {
  static_assert(Bits > PageShift);
  static_assert(Bits - PageShift >= 6, "need at least 64 pages");

  static constexpr size_t page_bits = Bits - PageShift;
  static constexpr size_t num_pages = size_t{1} << page_bits;
  static constexpr size_t l0_words = num_pages / 64;
  static constexpr size_t l0_bytes = l0_words * sizeof(uint64_t);
  static constexpr size_t l1_entries = l0_words;
  static constexpr size_t l2_entries = (l1_entries + 63) / 64;
  static constexpr size_t l3_entries = (l2_entries + 63) / 64;
  static constexpr size_t l1_offset = l0_bytes;
  static constexpr size_t l2_offset = l1_offset + l1_entries;
  static constexpr size_t l3_offset = l2_offset + l2_entries;

 public:
  using page_t = decltype(detail::uint_for_bits<page_bits>());
  static constexpr page_t nil_page = static_cast<page_t>(~page_t{0});
  static constexpr size_t bits = Bits;
  static constexpr size_t page_shift = PageShift;
  static constexpr size_t page_size = size_t{1} << PageShift;
  static constexpr size_t metadata_alignment = alignof(uint64_t);
  static constexpr size_t metadata_size = l3_offset + l3_entries;

  static_assert(static_cast<size_t>(nil_page) >= num_pages,
                "page_t too small for nil sentinel");

 private:
  char* meta_;
  byte* base_;
  page_advice_options advice_options_{};
  mutable spinlock advice_lock_{};
  size_t quarantine_run_count_{};
  size_t quarantine_page_count_{};
  size_t quarantine_high_water_runs_{};
  size_t quarantine_high_water_pages_{};
  size_t advice_flush_count_{};
  size_t advice_pressure_flush_count_{};
  size_t advice_call_count_{};
  size_t advised_page_count_{};
  size_t skipped_page_count_{};

  static void saturating_advice_add(size_t* value, size_t count = 1) noexcept {
    auto observed = atomic_load(value, memory_order::relaxed);
    for (;;) {
      auto const desired = count > resource_detail::max_size - observed
                               ? resource_detail::max_size
                               : observed + count;
      if (atomic_compare_exchange_weak(value, &observed, desired,
                                       memory_order::relaxed,
                                       memory_order::relaxed))
        return;
    }
  }

  static void update_advice_high_water(size_t* value, size_t current) noexcept {
    auto observed = atomic_load(value, memory_order::relaxed);
    while (observed < current &&
           !atomic_compare_exchange_weak(value, &observed, current,
                                         memory_order::relaxed,
                                         memory_order::relaxed)) {
    }
  }

  // ── accessors ──────────────────────────────────────────────────────
  uint64_t* l0_at(size_t i) const noexcept {
    return reinterpret_cast<uint64_t*>(meta_) + i;
  }
  uint8_t* l1_at(size_t i) const noexcept {
    return reinterpret_cast<uint8_t*>(meta_ + l1_offset) + i;
  }
  uint8_t* l2_at(size_t i) const noexcept {
    return reinterpret_cast<uint8_t*>(meta_ + l2_offset) + i;
  }
  uint8_t* l3_at(size_t i) const noexcept {
    return reinterpret_cast<uint8_t*>(meta_ + l3_offset) + i;
  }

  byte* page_addr(page_t page) const noexcept {
    return base_ + (static_cast<size_t>(page) << PageShift);
  }

  // ── bit helpers ────────────────────────────────────────────────────

  // Find first run of n contiguous zero bits.  O(log n) bit erosion.
  // Returns bit position, or 64 if not found.
  static size_t find_run(uint64_t word, size_t n) noexcept {
    uint64_t avail = ~word;
    size_t len = 1;
    while (len < n) {
      size_t step = len < (n - len) ? len : (n - len);
      avail &= (avail >> step);
      len += step;
    }
    if (avail == 0) return 64;
    return static_cast<size_t>(
        countr_zero(static_cast<unsigned long long>(avail)));
  }

  // Maximum contiguous zero-bit run in word (L1 hint value).
  static uint8_t max_run(uint64_t word) noexcept {
    uint64_t free = ~word;
    uint8_t count = 0;
    while (free) {
      free &= (free >> 1);
      ++count;
    }
    return count;
  }

  // Mask of n bits starting at position start.  Requires start + n <= 64.
  static uint64_t make_mask(size_t start, size_t n) noexcept {
    uint64_t m = (n >= 64) ? ~uint64_t{0} : ((uint64_t{1} << n) - 1);
    return m << start;
  }

  // Contiguous free (zero) bits at MSB end.
  static size_t tail_free(uint64_t w) noexcept {
    return w == 0 ? 64
                  : static_cast<size_t>(
                        countl_zero(static_cast<unsigned long long>(w)));
  }

  // Contiguous free (zero) bits at LSB end.
  static size_t head_free(uint64_t w) noexcept {
    return w == 0 ? 64
                  : static_cast<size_t>(
                        countr_zero(static_cast<unsigned long long>(w)));
  }

  // ── hint updates ───────────────────────────────────────────────────
  void update_hints(size_t word_idx) noexcept {
    auto word = atomic_load(l0_at(word_idx), memory_order::relaxed);
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
    if (auto* hooks = detail::page_allocator_test_hooks_load();
        hooks && hooks->after_hint_l0_load)
      hooks->after_hint_l0_load(hooks->context, word_idx, word);
#endif
    atomic_store(l1_at(word_idx), max_run(word), memory_order::relaxed);

    auto l2i = word_idx / 64;
    if (l2i < l2_entries) {
      uint8_t mx = 0;
      auto base = l2i * 64;
      auto end = base + 64 < l1_entries ? base + 64 : l1_entries;
      for (auto j = base; j < end; ++j) {
        auto h = atomic_load(l1_at(j), memory_order::relaxed);
        if (h > mx) mx = h;
      }
      atomic_store(l2_at(l2i), mx, memory_order::relaxed);

      auto l3i = l2i / 64;
      if (l3i < l3_entries) {
        uint8_t mx3 = 0;
        auto l2_base = l3i * 64;
        auto l2_end = l2_base + 64 < l2_entries ? l2_base + 64 : l2_entries;
        for (auto j = l2_base; j < l2_end; ++j) {
          auto h = atomic_load(l2_at(j), memory_order::relaxed);
          if (h > mx3) mx3 = h;
        }
        atomic_store(l3_at(l3i), mx3, memory_order::relaxed);
      }
    }
  }

  // ── zone hinting ──────────────────────────────────────────────────
  size_t zone_start() const noexcept {
    char dummy;
    auto h = reinterpret_cast<uintptr_t>(&dummy);
    return static_cast<size_t>((h >> 12) % l0_words);
  }

  size_t multi_zone_start() const noexcept {
    char dummy;
    uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&dummy));
    h ^= h >> 30;
    h *= uint64_t{0xbf58476d1ce4e5b9ULL};
    h ^= h >> 27;
    h *= uint64_t{0x94d049bb133111ebULL};
    h ^= h >> 31;
    return static_cast<size_t>(h % l0_words);
  }

  // ── single-word allocation (count <= 64) ───────────────────────────
  page_t allocate_single(size_t n) noexcept {
    auto start = zone_start();

    auto try_range = [&](size_t from, size_t to, bool use_hints) -> page_t {
      for (size_t wi = from; wi < to;) {
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
        if (auto* hooks = detail::page_allocator_test_hooks_load();
            hooks && hooks->before_single_word_scan)
          hooks->before_single_word_scan(hooks->context, wi);
#endif
        if (use_hints) {
          if constexpr (l3_entries > 1) {
            auto l3i = wi / (64 * 64);
            if (l3i < l3_entries) {
              auto l3h = atomic_load(l3_at(l3i), memory_order::relaxed);
              if (static_cast<size_t>(l3h) < n) {
                wi = (l3i + 1) * 64 * 64;
                continue;
              }
            }
          }
          auto l2i = wi / 64;
          if (l2i < l2_entries) {
            auto l2h = atomic_load(l2_at(l2i), memory_order::relaxed);
            if (static_cast<size_t>(l2h) < n) {
              wi = (l2i + 1) * 64;
              continue;
            }
          }
          auto l1h = atomic_load(l1_at(wi), memory_order::relaxed);
          if (static_cast<size_t>(l1h) < n) {
            ++wi;
            continue;
          }
        }
        auto word = atomic_load(l0_at(wi), memory_order::acquire);
        for (;;) {
          auto pos = find_run(word, n);
          if (pos >= 64) break;
          auto mask = make_mask(pos, n);
          if (atomic_compare_exchange_weak(
                  l0_at(wi), &word, static_cast<uint64_t>(word | mask),
                  memory_order::acq_rel, memory_order::acquire)) {
            update_hints(wi);
            return static_cast<page_t>(wi * 64 + pos);
          }
          detail::cpu_relax();
        }
        ++wi;
      }
      return nil_page;
    };

    // Hints are acceleration only.  Concurrent relaxed recomputation can
    // leave a false-negative maximum behind, so a complete hinted miss is
    // always followed by one bounded L0-only scan before reporting
    // exhaustion.  A successful claim is still linearized solely by L0 CAS.
    auto result = try_range(start, l0_words, true);
    if (result != nil_page) return result;
    result = try_range(0, start, true);
    if (result != nil_page) return result;
    result = try_range(start, l0_words, false);
    if (result != nil_page) return result;
    return try_range(0, start, false);
  }

  // ── multi-word allocation (count > 64) ─────────────────────────────
  page_t allocate_multi(size_t count) noexcept {
    size_t start_word = multi_zone_start();
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
    if (auto* hooks = detail::page_allocator_test_hooks_load(); hooks) {
      if (hooks->select_multi_start_word)
        start_word = hooks->select_multi_start_word(hooks->context, start_word,
                                                    l0_words);
      if (start_word >= l0_words) start_word %= l0_words;
      if (hooks->before_multi_search)
        hooks->before_multi_search(hooks->context, start_word, l0_words);
    }
#endif
    auto try_range = [&](size_t from, size_t to) noexcept -> page_t {
      for (size_t wi = from; wi < to;) {
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
        if (auto* hooks = detail::page_allocator_test_hooks_load();
            hooks && hooks->before_multi_word_scan)
          hooks->before_multi_word_scan(hooks->context, wi);
#endif
        auto w = atomic_load(l0_at(wi), memory_order::acquire);
        size_t first_word, first_bit, first_bits;

        if (w == 0) {
          first_word = wi;
          first_bit = 0;
          first_bits = 64;
        } else {
          auto tf = tail_free(w);
          if (tf == 0) {
            ++wi;
            continue;
          }
          first_word = wi;
          first_bit = 64 - tf;
          first_bits = tf;
        }

        // accumulate fully-free middle words
        size_t accumulated = first_bits;
        size_t end_word = first_word + 1;
        while (accumulated < count && end_word < l0_words) {
          auto wm = atomic_load(l0_at(end_word), memory_order::acquire);
          if (wm == 0) {
            accumulated += 64;
            ++end_word;
          } else {
            accumulated += head_free(wm);
            break;
          }
        }

        if (accumulated < count) {
          wi = end_word < l0_words ? end_word : to;
          continue;
        }

        // compute exact layout
        auto start_page = static_cast<page_t>(first_word * 64 + first_bit);
        size_t last_page_idx = first_bit + count - 1;
        size_t last_word = first_word + last_page_idx / 64;
        size_t last_bits = last_page_idx % 64 + 1;

        // phase 1: CAS first word
        size_t first_n = (first_word == last_word) ? count : (64 - first_bit);
        auto first_mask = make_mask(first_bit, first_n);
        auto old_first = atomic_load(l0_at(first_word), memory_order::acquire);
        bool failed = false;
        for (;;) {
          if (old_first & first_mask) {
            failed = true;
            break;
          }
          if (atomic_compare_exchange_weak(
                  l0_at(first_word), &old_first,
                  static_cast<uint64_t>(old_first | first_mask),
                  memory_order::acq_rel, memory_order::acquire))
            break;
          detail::cpu_relax();
        }
        if (failed) {
          wi = first_word + 1;
          continue;
        }

        if (first_word == last_word) {
          update_hints(first_word);
          return start_page;
        }

        // phase 2: CAS middle words (0 -> ~0)
        size_t claimed_mid = first_word + 1;
        for (size_t mw = first_word + 1; mw < last_word; ++mw) {
          uint64_t zero = 0;
          if (!atomic_compare_exchange_strong(l0_at(mw), &zero, ~uint64_t{0},
                                              memory_order::acq_rel,
                                              memory_order::acquire)) {
            failed = true;
            break;
          }
          claimed_mid = mw + 1;
        }

        // phase 3: CAS last word
        if (!failed) {
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
          if (auto* hooks = detail::page_allocator_test_hooks_load();
              hooks && hooks->before_multi_last_claim)
            hooks->before_multi_last_claim(
                hooks->context, static_cast<size_t>(start_page), count);
#endif
          auto last_mask = make_mask(0, last_bits);
          auto old_last = atomic_load(l0_at(last_word), memory_order::acquire);
          for (;;) {
            if (old_last & last_mask) {
              failed = true;
              break;
            }
            if (atomic_compare_exchange_weak(
                    l0_at(last_word), &old_last,
                    static_cast<uint64_t>(old_last | last_mask),
                    memory_order::acq_rel, memory_order::acquire))
              break;
            detail::cpu_relax();
          }
        }

        if (failed) {
          // No page in this tentative range has been returned to a caller, and
          // set bits prevent any allocator from acquiring it.  Release the
          // exclusively claimed words, then repair best-effort hints.  As with
          // deallocation, future successful acquire/CAS operations observe the
          // publication; hint races cannot hide the released L0 state because
          // allocation has an unhinted fallback.
          atomic_fetch_and(l0_at(first_word), ~first_mask,
                           memory_order::release);
          for (size_t mw = first_word + 1; mw < claimed_mid; ++mw)
            atomic_store(l0_at(mw), uint64_t{0}, memory_order::release);
          for (size_t mw = first_word; mw < claimed_mid; ++mw) update_hints(mw);
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
          if (auto* hooks = detail::page_allocator_test_hooks_load();
              hooks && hooks->after_multi_rollback)
            hooks->after_multi_rollback(hooks->context,
                                        static_cast<size_t>(start_page), count);
#endif
          wi = first_word + 1;
          continue;
        }

        // success
        for (size_t mw = first_word; mw <= last_word; ++mw) update_hints(mw);
        return start_page;
      }
      return nil_page;
    };

    auto result = try_range(start_word, l0_words);
    if (result != nil_page) return result;
    return try_range(0, start_word);
  }

  // Claim one caller-selected page interval.  The L0 bitmap remains the only
  // authority: summaries are repaired after success or rollback and may be
  // stale while a cross-word transaction is in flight.  Pages claimed by an
  // incomplete attempt cannot be returned to another allocator caller, so
  // clearing precisely those masks is safe when a later word loses its CAS.
  bool claim_exact_pages(size_t start, size_t count) noexcept {
    auto first_word = start / 64;
    auto last_page = start + count - 1;
    auto last_word = last_page / 64;

    auto mask_for_word = [&](size_t word) noexcept {
      auto word_start = word * 64;
      auto interval_start = start > word_start ? start - word_start : 0;
      auto interval_end = last_page - word_start + 1;
      if (interval_end > 64) interval_end = 64;
      return make_mask(interval_start, interval_end - interval_start);
    };

    size_t claimed_end = first_word;
    for (size_t word = first_word; word <= last_word; ++word) {
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
      if (word == last_word && first_word != last_word) {
        if (auto* hooks = detail::page_allocator_test_hooks_load();
            hooks && hooks->before_multi_last_claim)
          hooks->before_multi_last_claim(hooks->context, start, count);
      }
#endif
      auto mask = mask_for_word(word);
      auto observed = atomic_load(l0_at(word), memory_order::acquire);
      bool failed = false;
      for (;;) {
        if ((observed & mask) != 0) {
          failed = true;
          break;
        }
        if (atomic_compare_exchange_weak(
                l0_at(word), &observed,
                static_cast<uint64_t>(observed | mask),
                memory_order::acq_rel, memory_order::acquire))
          break;
        detail::cpu_relax();
      }

      if (failed) {
        for (size_t rollback = first_word; rollback < claimed_end;
             ++rollback)
          atomic_fetch_and(l0_at(rollback), ~mask_for_word(rollback),
                           memory_order::release);
        for (size_t rollback = first_word; rollback < claimed_end;
             ++rollback)
          update_hints(rollback);
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
        if (claimed_end != first_word) {
          if (auto* hooks = detail::page_allocator_test_hooks_load();
              hooks && hooks->after_multi_rollback)
            hooks->after_multi_rollback(hooks->context, start, count);
        }
#endif
        return false;
      }
      claimed_end = word + 1;
    }

    for (size_t word = first_word; word <= last_word; ++word)
      update_hints(word);
    return true;
  }

  class advice_lock_scope {
    spinlock& lock_;

   public:
    explicit advice_lock_scope(spinlock& lock) noexcept : lock_{lock} {
      lock_.lock();
    }
    advice_lock_scope(advice_lock_scope const&) = delete;
    advice_lock_scope& operator=(advice_lock_scope const&) = delete;
    ~advice_lock_scope() noexcept { lock_.unlock(); }
  };

  void publish_deallocated_pages(size_t s, size_t c) noexcept {
    auto first_word = s / 64;
    auto first_bit = s % 64;
    auto last_page = s + c - 1;
    auto last_word = last_page / 64;
    auto last_bit = last_page % 64;

    if (first_word == last_word) {
      auto mask = make_mask(first_bit, c);
      atomic_fetch_and(l0_at(first_word), ~mask, memory_order::release);
      update_hints(first_word);
      return;
    }

    auto first_mask = make_mask(first_bit, 64 - first_bit);
    atomic_fetch_and(l0_at(first_word), ~first_mask, memory_order::release);
    update_hints(first_word);

    for (auto mw = first_word + 1; mw < last_word; ++mw) {
      atomic_store(l0_at(mw), uint64_t{0}, memory_order::release);
      update_hints(mw);
    }

    auto last_mask = make_mask(0, last_bit + 1);
    atomic_fetch_and(l0_at(last_word), ~last_mask, memory_order::release);
    update_hints(last_word);
  }

  void advise_pages(size_t s, size_t c) noexcept {
    detail::assert_that(base_ != nullptr && c > 0 && s + c <= num_pages);
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
    if (auto* hooks = detail::page_allocator_test_hooks_load();
        hooks && hooks->before_deallocate_advice)
      hooks->before_deallocate_advice(hooks->context, s, c);
#endif
    madvise<capi::ignore_policy>(page_addr(static_cast<page_t>(s)),
                                 c << PageShift, madv::free_);
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
    if (auto* hooks = detail::page_allocator_test_hooks_load();
        hooks && hooks->after_deallocate_advice)
      hooks->after_deallocate_advice(hooks->context, s, c);
#endif
    saturating_advice_add(&advice_call_count_);
    saturating_advice_add(&advised_page_count_, c);
  }

  size_t flush_deferred_advice_locked(bool pressure) noexcept {
    auto count = atomic_load(&quarantine_run_count_, memory_order::relaxed);
    if (count == 0) return 0;
    auto pages = atomic_load(&quarantine_page_count_, memory_order::relaxed);
    for (size_t i = 0; i < count; ++i) {
      auto const run = advice_options_.quarantine_runs[i];
      advise_pages(run.start, run.count);
      publish_deallocated_pages(run.start, run.count);
      advice_options_.quarantine_runs[i] = {};
    }
    atomic_store(&quarantine_run_count_, size_t{0}, memory_order::release);
    atomic_store(&quarantine_page_count_, size_t{0}, memory_order::release);
    saturating_advice_add(&advice_flush_count_);
    if (pressure) saturating_advice_add(&advice_pressure_flush_count_);
    return pages;
  }

  void quarantine_deallocated_pages(size_t s, size_t c) noexcept {
    advice_lock_scope guard{advice_lock_};
    auto* runs = advice_options_.quarantine_runs;
    auto run_count = atomic_load(&quarantine_run_count_, memory_order::relaxed);
    auto page_count =
        atomic_load(&quarantine_page_count_, memory_order::relaxed);

    // Remove and absorb every adjacent record.  Restarting the bounded scan
    // after a merge handles a new run that bridges two existing records.
    size_t merged_start = s;
    size_t merged_end = s + c;
    for (size_t i = 0; i < run_count;) {
      auto entry_start = runs[i].start;
      auto entry_end = entry_start + runs[i].count;
      bool overlaps = entry_start < merged_end && merged_start < entry_end;
      detail::assert_that(!overlaps);
      if (entry_end != merged_start && merged_end != entry_start) {
        ++i;
        continue;
      }
      if (entry_start < merged_start) merged_start = entry_start;
      if (entry_end > merged_end) merged_end = entry_end;
      for (size_t j = i + 1; j < run_count; ++j) runs[j - 1] = runs[j];
      --run_count;
      i = 0;
    }

    atomic_store(&quarantine_run_count_, run_count, memory_order::release);
    if (run_count == advice_options_.quarantine_capacity) {
      (void)flush_deferred_advice_locked(true);
      run_count = 0;
      page_count = 0;
    }

    size_t position = 0;
    while (position < run_count && runs[position].start < merged_start)
      ++position;
    for (size_t i = run_count; i > position; --i) runs[i] = runs[i - 1];
    runs[position] = {merged_start, merged_end - merged_start};
    ++run_count;
    page_count += c;
    // Publish the maxima before the corresponding current gauges.  An
    // acquire snapshot that observes the new current value must never see a
    // transient high-water value below it.
    update_advice_high_water(&quarantine_high_water_runs_, run_count);
    update_advice_high_water(&quarantine_high_water_pages_, page_count);
    atomic_store(&quarantine_run_count_, run_count, memory_order::release);
    atomic_store(&quarantine_page_count_, page_count, memory_order::release);

    if (page_count >= advice_options_.flush_threshold_pages)
      (void)flush_deferred_advice_locked(false);
  }

 public:
  explicit page_allocator(char* metadata, byte* base = nullptr,
                          page_advice_options advice = {}) noexcept
      : meta_{metadata}, base_{base}, advice_options_{advice} {
    switch (advice_options_.policy) {
      case page_advice_policy::immediate:
      case page_advice_policy::skip:
        detail::assert_that(advice_options_.quarantine_runs == nullptr &&
                            advice_options_.quarantine_capacity == 0 &&
                            advice_options_.flush_threshold_pages == 0);
        break;
      case page_advice_policy::deferred:
        detail::assert_that(base_ != nullptr &&
                            advice_options_.quarantine_runs != nullptr &&
                            advice_options_.quarantine_capacity > 0 &&
                            advice_options_.flush_threshold_pages > 0);
        for (size_t i = 0; i < advice_options_.quarantine_capacity; ++i)
          advice_options_.quarantine_runs[i] = {};
        break;
      default:
        trap();
    }
    memset(meta_, 0, l0_bytes);
    memset(meta_ + l1_offset, 64, l1_entries);
    memset(meta_ + l2_offset, 64, l2_entries);
    memset(meta_ + l3_offset, 64, l3_entries);
  }

#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
  static void saturating_advice_add_for_test(size_t* value,
                                             size_t count = 1) noexcept {
    saturating_advice_add(value, count);
  }

  // Externally serialized benchmark/test observation.  L0 remains the
  // authority; production code deliberately has no global free-run scan.
  size_t largest_free_run_for_test() const noexcept {
    size_t largest = 0;
    size_t current = 0;
    for (size_t word = 0; word < l0_words; ++word) {
      auto occupied = atomic_load(l0_at(word), memory_order::acquire);
      for (size_t bit = 0; bit < 64; ++bit) {
        if ((occupied & (uint64_t{1} << bit)) == 0) {
          ++current;
          if (current > largest) largest = current;
        } else {
          current = 0;
        }
      }
    }
    return largest;
  }
#endif

  page_allocator(const page_allocator&) = delete;
  page_allocator& operator=(const page_allocator&) = delete;

  byte* base() const noexcept { return base_; }

  [[nodiscard]] page_advice_policy advice_policy() const noexcept {
    return advice_options_.policy;
  }

  size_t flush_deferred_advice() noexcept {
    if (advice_options_.policy != page_advice_policy::deferred) return 0;
    advice_lock_scope guard{advice_lock_};
    return flush_deferred_advice_locked(false);
  }

  [[nodiscard]] page_advice_snapshot advice_snapshot() const noexcept {
    return {advice_options_.policy,
            advice_options_.quarantine_capacity,
            atomic_load(&quarantine_run_count_, memory_order::acquire),
            atomic_load(&quarantine_page_count_, memory_order::acquire),
            atomic_load(&quarantine_high_water_runs_, memory_order::acquire),
            atomic_load(&quarantine_high_water_pages_, memory_order::acquire),
            atomic_load(&advice_flush_count_, memory_order::acquire),
            atomic_load(&advice_pressure_flush_count_, memory_order::acquire),
            atomic_load(&advice_call_count_, memory_order::acquire),
            atomic_load(&advised_page_count_, memory_order::acquire),
            atomic_load(&skipped_page_count_, memory_order::acquire)};
  }

  page_t allocate(page_t count) noexcept {
    detail::assert_that(count > 0 && static_cast<size_t>(count) <= num_pages);
    auto n = static_cast<size_t>(count);
    auto page = n <= 64 ? allocate_single(n) : allocate_multi(n);
    if (page != nil_page && base_)
      OGI_UNPOISON(page_addr(page), n << PageShift);
    return page;
  }

  // Atomically claims a caller-selected run when it fits within one bitmap
  // word.  Cross-word runs use the allocator's bounded claim-and-rollback
  // protocol.  Invalid or unavailable intervals return false without changing
  // any successfully owned range.
  [[nodiscard]] bool try_allocate_exact(page_t start, page_t count) noexcept {
    auto s = static_cast<size_t>(start);
    auto c = static_cast<size_t>(count);
    if (c == 0 || s >= num_pages || c > num_pages - s) return false;
    if (!claim_exact_pages(s, c)) return false;
    if (base_) OGI_UNPOISON(page_addr(start), c << PageShift);
    return true;
  }

  // Claims only the suffix immediately to the right of a caller-owned prefix.
  // Ownership is deliberately not encoded in the bitmap; passing an interval
  // not owned by the caller violates the same contract as an invalid
  // deallocate.  Failure never releases or otherwise mutates the prefix.
  [[nodiscard]] bool try_expand_right(page_t start, page_t owned_count,
                                      page_t additional_count) noexcept {
    auto s = static_cast<size_t>(start);
    auto owned = static_cast<size_t>(owned_count);
    auto additional = static_cast<size_t>(additional_count);
    if (owned == 0 || additional == 0 || s >= num_pages ||
        owned > num_pages - s || additional > num_pages - s - owned)
      return false;
    auto suffix = s + owned;
    if (!claim_exact_pages(suffix, additional)) return false;
    if (base_)
      OGI_UNPOISON(page_addr(static_cast<page_t>(suffix)),
                   additional << PageShift);
    return true;
  }

  // ── scatter allocation ──────────────────────────────────────────────

  struct page_run {
    page_t start;
    page_t count;
  };

  // Allocate up to `count` pages into a compressed scatter list of
  // contiguous runs.  Each run in `out` is a {start, count} pair.
  // On return `count` holds the number of pages actually allocated,
  // and the return value is the number of runs written to `out`.
  // Lock-free: one CAS per contiguous run within a single L0 word.
  size_t allocate(size_t& count, page_run* out, size_t max_runs) noexcept {
    detail::assert_that(count > 0 && count <= num_pages && max_runs > 0);

    size_t remaining = count;
    size_t entries = 0;
    auto hint = zone_start();

    auto claim_word = [&](size_t wi) -> bool {
      auto word = atomic_load(l0_at(wi), memory_order::acquire);
      bool touched = false;

      while (remaining > 0) {
        auto free = ~word;
        if (free == 0) break;

        auto bit = static_cast<size_t>(
            countr_zero(static_cast<unsigned long long>(free)));
        auto inv = static_cast<unsigned long long>(~(free >> bit));
        auto run =
            inv == 0 ? (64 - bit) : static_cast<size_t>(countr_zero(inv));
        if (run > remaining) run = remaining;

        auto page = static_cast<page_t>(wi * 64 + bit);
        bool can_merge = entries > 0 &&
                         static_cast<size_t>(out[entries - 1].start) +
                                 static_cast<size_t>(out[entries - 1].count) ==
                             wi * 64 + bit;

        if (!can_merge && entries >= max_runs) return false;

        auto mask = make_mask(bit, run);
        if (atomic_compare_exchange_weak(
                l0_at(wi), &word, static_cast<uint64_t>(word | mask),
                memory_order::acq_rel, memory_order::acquire)) {
          touched = true;
          word |= mask;
          if (base_) OGI_UNPOISON(page_addr(page), run << PageShift);
          if (can_merge) {
            out[entries - 1].count = static_cast<page_t>(
                static_cast<size_t>(out[entries - 1].count) + run);
          } else {
            out[entries].start = page;
            out[entries].count = static_cast<page_t>(run);
            ++entries;
          }
          remaining -= run;
        } else {
          detail::cpu_relax();
        }
      }

      if (touched) update_hints(wi);
      return true;
    };

    auto try_range = [&](size_t from, size_t to, bool use_hints) -> bool {
      for (size_t wi = from; wi < to && remaining > 0;) {
#ifdef OGI_TEST_PAGE_ALLOCATOR_HOOKS
        if (auto* hooks = detail::page_allocator_test_hooks_load();
            hooks && hooks->before_single_word_scan)
          hooks->before_single_word_scan(hooks->context, wi);
#endif
        if (use_hints) {
          if constexpr (l3_entries > 1) {
            auto l3i = wi / (64 * 64);
            if (l3i < l3_entries) {
              auto l3h = atomic_load(l3_at(l3i), memory_order::relaxed);
              if (l3h == 0) {
                wi = (l3i + 1) * 64 * 64;
                continue;
              }
            }
          }
          auto l2i = wi / 64;
          if (l2i < l2_entries) {
            auto l2h = atomic_load(l2_at(l2i), memory_order::relaxed);
            if (l2h == 0) {
              wi = (l2i + 1) * 64;
              continue;
            }
          }
          auto l1h = atomic_load(l1_at(wi), memory_order::relaxed);
          if (l1h == 0) {
            ++wi;
            continue;
          }
        }

        if (!claim_word(wi)) return false;
        ++wi;
      }
      return true;
    };

    auto can_continue = try_range(hint, l0_words, true);
    if (can_continue) can_continue = try_range(0, hint, true);
    if (can_continue && remaining > 0) {
      // The output-run limit is authoritative, hints are not.  Only a
      // capacity-limited claim stops here; a hinted miss gets a complete
      // L0-only retry so stale zeros cannot turn free pages into exhaustion.
      can_continue = try_range(hint, l0_words, false);
      if (can_continue) try_range(0, hint, false);
    }

    count -= remaining;
    return entries;
  }

  void deallocate(page_t start, page_t count) noexcept {
    auto s = static_cast<size_t>(start);
    auto c = static_cast<size_t>(count);
    detail::assert_that(c > 0 && s + c <= num_pages);

    // Poisoning and advice are destructive operations on the old owner's
    // bytes.  The page bits stay claimed until the selected policy has either
    // completed advice or explicitly skipped it.  The later release
    // publication synchronizes with the acquire/CAS that transfers a page to
    // a new owner, so no old-owner backing-memory operation can follow reuse.
    if (base_) OGI_POISON(page_addr(start), c << PageShift);

    switch (advice_options_.policy) {
      case page_advice_policy::immediate:
        if (base_) advise_pages(s, c);
        publish_deallocated_pages(s, c);
        return;
      case page_advice_policy::deferred:
        quarantine_deallocated_pages(s, c);
        return;
      case page_advice_policy::skip:
        saturating_advice_add(&skipped_page_count_, c);
        publish_deallocated_pages(s, c);
        return;
      default:
        trap();
    }
  }

  void deallocate(void* ptr, size_t bytes) noexcept {
    auto offset = static_cast<size_t>(static_cast<byte*>(ptr) - base_);
    auto page = static_cast<page_t>(offset >> PageShift);
    auto pages = static_cast<page_t>((bytes + page_size - 1) >> PageShift);
    deallocate(page, pages);
  }

  // ── typed allocation ──────────────────────────────────────────────
  //
  // alloc_bytes: non-templated core — allocates enough pages for at
  // least `bytes` bytes.  Returns a byte span whose count is the
  // actual allocated size.  Returns {nullptr, 0} on failure or if
  // the result overflows the span index type.
  //
  // alloc_typed<T>: typed wrapper.  Returns a span whose count is
  // the number of T elements that fit in the allocated pages (>= n
  // on success).  Returns {nullptr, 0} on failure.
  // Deallocation: pa.deallocate(span.data, span.count * sizeof(T)).

  span<byte, Bits> alloc_bytes(size_t bytes) noexcept {
    using index_t = typename span<byte, Bits>::index_t;
    if (bytes == 0) return {nullptr, index_t{0}};
    if (bytes > ~size_t{0} - (page_size - 1)) return {nullptr, index_t{0}};
    auto pages = static_cast<page_t>((bytes + page_size - 1) >> PageShift);
    auto page = allocate(pages);
    if (page == nil_page) return {nullptr, index_t{0}};
    auto total = static_cast<size_t>(pages) << PageShift;
    if constexpr (sizeof(index_t) < sizeof(size_t)) {
      if (total > static_cast<size_t>(~index_t{0})) {
        deallocate(page, pages);
        return {nullptr, index_t{0}};
      }
    }
    return {page_addr(page), static_cast<index_t>(total)};
  }

  template <class T>
  span<T, Bits> alloc_typed(size_t n) noexcept {
    using index_t = typename span<T, Bits>::index_t;
    if (n == 0) return {nullptr, index_t{0}};
    if constexpr (sizeof(T) > 1) {
      if (n > ~size_t{0} / sizeof(T)) return {nullptr, index_t{0}};
    }
    auto mem = alloc_bytes(n * sizeof(T));
    if (!mem.data) return {nullptr, index_t{0}};
    return {reinterpret_cast<T*>(mem.data),
            static_cast<index_t>(static_cast<size_t>(mem.count) / sizeof(T))};
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<int, Policy> incore(page_t start, page_t count, char* vec,
                                     capi::detail::call_site cs = {"mincore"})
      const noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    detail::assert_that(base_ != nullptr);
    return mincore<Policy>(page_addr(start),
                           static_cast<size_t>(count) << PageShift, vec, cs);
  }

  template <class Policy = capi::trap_policy>
  capi::result_t<int, Policy> prefault(
      page_t start, page_t count,
      capi::detail::call_site cs = {
          "mlock"}) noexcept(!ogi::is_same_v<Policy, capi::throw_policy>) {
    detail::assert_that(base_ != nullptr);
    auto addr = page_addr(start);
    auto len = static_cast<size_t>(count) << PageShift;
    auto result = mlock<Policy>(addr, len, cs);
    if constexpr (ogi::is_same_v<Policy, capi::expected_policy>) {
      if (!result) return result;
    }
    munlock<capi::ignore_policy>(addr, len);
    return result;
  }
};

// ── concepts ──────────────────────────────────────────────────────────

template <class A>
concept PageAllocator = requires(A& a, typename A::page_t n) {
  typename A::page_t;
  { A::bits } -> SameAs<const size_t&>;
  { A::page_shift } -> SameAs<const size_t&>;
  { A::page_size } -> SameAs<const size_t&>;
  { a.base() } -> SameAs<byte*>;
  { a.allocate(n) } -> SameAs<typename A::page_t>;
  { a.deallocate(n, n) };
};

// ── allocator_ref ────────────────────────────────────────────────────
//
// Lightweight handle to a page allocator.  Satisfies PageAllocator so
// it can be used anywhere a page allocator is expected.

template <PageAllocator Alloc>
struct allocator_ref {
  using page_t = typename Alloc::page_t;
  static constexpr page_t nil_page = Alloc::nil_page;
  static constexpr size_t bits = Alloc::bits;
  static constexpr size_t page_shift = Alloc::page_shift;
  static constexpr size_t page_size = Alloc::page_size;

  Alloc* alloc_;

  allocator_ref(Alloc& a) noexcept : alloc_{&a} {}

  byte* base() const noexcept { return alloc_->base(); }
  page_t allocate(page_t count) noexcept { return alloc_->allocate(count); }
  void deallocate(page_t start, page_t count) noexcept {
    alloc_->deallocate(start, count);
  }
  void deallocate(void* ptr, size_t bytes) noexcept {
    alloc_->deallocate(ptr, bytes);
  }
  span<byte, bits> alloc_bytes(size_t bytes) noexcept {
    return alloc_->alloc_bytes(bytes);
  }
  template <class T>
  span<T, bits> alloc_typed(size_t n) noexcept {
    return alloc_->template alloc_typed<T>(n);
  }
};

template <class A>
concept ChainAllocator = requires(A& a, typename A::size_type n, byte* p,
                                  typename A::size_type len) {
  typename A::size_type;
  typename A::segment;
  { a.allocate(n) } -> SameAs<typename A::segment>;
  { a.deallocate(p, len) };
};

namespace detail {

// Prefer an allocator's value-returning admission point when it exposes one.
// Older/custom ChainAllocator implementations remain source-compatible: their
// allocate() result is still allowed to report exhaustion as {nullptr, 0}.
// All in-tree general-purpose chain allocators take the first branch, while
// bump_allocator's allocate() is itself fallible.
template <ChainAllocator A>
[[nodiscard]] typename A::segment try_chain_allocate(
    A& allocator, typename A::size_type bytes) noexcept {
  if constexpr (requires { allocator.try_allocate(bytes).memory; }) {
    auto attempt = allocator.try_allocate(bytes);
    if (!attempt) return {nullptr, 0};
    return attempt.memory;
  } else {
    return allocator.allocate(bytes);
  }
}

}  // namespace detail

// ── bump allocator ──────────────────────────────────────────────────
//
// Lightweight arena for transient scratch buffers.  Backed by any
// writable memory span — typically a mapped_region.  No metadata, no
// page arithmetic: just a bump pointer.
//
// Individual deallocate() calls are no-ops; use reset() to reclaim
// all memory at once.  Neither reset() nor the destructor runs object
// destructors — callers must destroy non-trivial objects manually.
// Satisfies ChainAllocator so it can substitute for chain_allocator
// in scratch-only paths.

template <size_t Bits = 32>
class bump_allocator {
 public:
  using size_type = decltype(detail::uint_for_bits<Bits>());
  using segment = writable_memory<Bits>;
  static constexpr size_t allocation_granularity = 1;

 private:
  byte* base_;
  byte* cursor_;
  byte* end_;

  static byte* align_up(byte* p, size_t align) noexcept {
    auto addr = reinterpret_cast<uintptr_t>(p);
    return reinterpret_cast<byte*>((addr + align - 1) & ~(align - 1));
  }

 public:
  explicit bump_allocator(writable_memory<Bits> region) noexcept
      : base_{region.data},
        cursor_{region.data},
        end_{region.data + region.count} {}

  bump_allocator(const bump_allocator&) = delete;
  bump_allocator& operator=(const bump_allocator&) = delete;

  // ── typed allocation ──────────────────────────────────────────────

  template <class T, class... Args>
  T* alloc(Args&&... args) noexcept {
    byte* aligned = align_up(cursor_, alignof(T));
    auto aligned_addr = reinterpret_cast<uintptr_t>(aligned);
    auto end_addr = reinterpret_cast<uintptr_t>(end_);
    if (aligned_addr > end_addr || sizeof(T) > end_addr - aligned_addr)
      return nullptr;
    byte* next = aligned + sizeof(T);
    cursor_ = next;
    return new (static_cast<void*>(aligned)) T(static_cast<Args&&>(args)...);
  }

  // Returns uninitialized memory; caller must construct objects.
  template <class T>
  T* alloc_array(size_type n) noexcept {
    if (n == 0) return nullptr;
    if constexpr (sizeof(size_type) > sizeof(size_t)) {
      if (n > static_cast<size_type>(~size_t{0})) return nullptr;
    }
    auto count = static_cast<size_t>(n);
    constexpr auto size_max = ~size_t{0};
    if (count > size_max / sizeof(T)) return nullptr;
    auto bytes = count * sizeof(T);
    byte* aligned = align_up(cursor_, alignof(T));
    auto aligned_addr = reinterpret_cast<uintptr_t>(aligned);
    auto end_addr = reinterpret_cast<uintptr_t>(end_);
    if (aligned_addr > end_addr || bytes > end_addr - aligned_addr)
      return nullptr;
    byte* next = aligned + bytes;
    cursor_ = next;
    return reinterpret_cast<T*>(aligned);
  }

  // Returns value-initialized (zeroed for trivial types) memory.
  template <class T>
  T* alloc_array_zero(size_type n) noexcept {
    T* p = alloc_array<T>(n);
    if (p) {
      for (size_type i = 0; i < n; ++i) new (static_cast<void*>(p + i)) T{};
    }
    return p;
  }

  // ── raw allocation (ChainAllocator interface) ─────────────────────

  segment allocate(size_type bytes) noexcept {
    if (bytes == 0) return {nullptr, 0};
    if constexpr (sizeof(size_type) > sizeof(size_t)) {
      if (bytes > static_cast<size_type>(~size_t{0})) return {nullptr, 0};
    }
    byte* aligned = align_up(cursor_, 16);
    auto aligned_addr = reinterpret_cast<uintptr_t>(aligned);
    auto end_addr = reinterpret_cast<uintptr_t>(end_);
    if (aligned_addr > end_addr ||
        static_cast<size_t>(bytes) > end_addr - aligned_addr)
      return {nullptr, 0};
    byte* next = aligned + static_cast<size_t>(bytes);
    cursor_ = next;
    return {aligned, bytes};
  }

  void deallocate(byte*, size_type) noexcept {}

  // ── arena control ─────────────────────────────────────────────────

  void reset() noexcept { cursor_ = base_; }

  size_type used() const noexcept {
    return static_cast<size_type>(cursor_ - base_);
  }

  // Conservative O(1) alias prefilter for containers backed by this arena.
  // False proves disjointness; true means the caller must inspect live ranges.
  bool backing_may_overlap(const void* pointer, size_t bytes) const noexcept {
    if (bytes == 0 || pointer == nullptr) return false;
    auto first = reinterpret_cast<uintptr_t>(pointer);
    if (bytes > UINTPTR_MAX - first) return true;
    auto last = first + bytes;
    auto backing_first = reinterpret_cast<uintptr_t>(base_);
    auto backing_last = reinterpret_cast<uintptr_t>(end_);
    return first < backing_last && backing_first < last;
  }

  size_type capacity() const noexcept {
    return static_cast<size_type>(end_ - base_);
  }
};

// ── chain allocator ───────────────────────────────────────────────────

struct chain_allocator_no_slab_policy {
  static constexpr bool enable_slabs = false;
  static constexpr size_t slot_alignment_bytes = 16;
  static constexpr size_t max_slot_bytes = 64 * 1024;
  static constexpr size_t min_slots_per_page = 4;
};

struct chain_allocator_slab_policy {
  static constexpr bool enable_slabs = true;
  static constexpr size_t slot_alignment_bytes =
      chain_allocator_no_slab_policy::slot_alignment_bytes;
  static constexpr size_t max_slot_bytes =
      chain_allocator_no_slab_policy::max_slot_bytes;
  static constexpr size_t min_slots_per_page =
      chain_allocator_no_slab_policy::min_slots_per_page;
};

struct chain_allocator_no_sub_min_bin_policy {
  static constexpr bool enable = false;
};

struct chain_allocator_sub_min_bin_policy {
  static constexpr bool enable = true;
};

// Per-request routing is deliberately separate from the compile-time slab
// geometry policy.  A caller that selects slab_only is asking for bounded
// size-class behavior and accepts rejection when no slab-compatible storage is
// available.  prefer_slab_then_extent permits a small request to consume a
// large/free-hole extent after the slab path has been exhausted.
enum class chain_allocation_policy : uint8_t {
  slab_only,
  prefer_slab_then_extent,
};

enum class chain_allocation_status : uint8_t {
  success,
  exhausted,
};

enum class chain_allocation_source : uint8_t {
  none,
  slab,
  extent,
};

#if defined(OGI_CHAIN_ALLOCATOR_DISABLE_DEFAULT_SLABS)
using chain_allocator_default_slab_policy = chain_allocator_no_slab_policy;
#else
using chain_allocator_default_slab_policy = chain_allocator_slab_policy;
#endif

#if !defined(OGI_CHAIN_ALLOCATOR_DEBUG)
#if !defined(NDEBUG) || defined(OGI_ALLOCATOR_DEBUG)
#define OGI_CHAIN_ALLOCATOR_DEBUG 1
#endif
#endif

template <PageAllocator A,
          class SlabPolicy = chain_allocator_default_slab_policy,
          class SubMinBinPolicy = chain_allocator_no_sub_min_bin_policy>
class chain_allocator {
 public:
  using page_t = typename A::page_t;
  using size_type = decltype(detail::uint_for_bits<A::bits>());
  using segment = writable_memory<A::bits>;
  static constexpr size_t allocation_granularity = A::page_size;
  static constexpr chain_allocation_policy default_routing_policy =
      chain_allocation_policy::prefer_slab_then_extent;

 private:
  static constexpr size_t backing_page_count = size_t{1}
                                               << (A::bits - A::page_shift);
  static constexpr size_t request_size_type_max =
      sizeof(size_type) < sizeof(size_t)
          ? static_cast<size_t>(static_cast<size_type>(~size_type{0}))
          : ~size_t{0};
  static constexpr size_t max_allocation_pages =
      (request_size_type_max >> A::page_shift) < backing_page_count
          ? (request_size_type_max >> A::page_shift)
          : backing_page_count;

 public:
  static constexpr size_t max_allocation_request_bytes = max_allocation_pages
                                                         << A::page_shift;
  static_assert(max_allocation_pages > 0,
                "chain_allocator request size_type cannot represent one "
                "backing page");

  struct debug_memory_stats {
    size_t current_live_requested_bytes;
    size_t current_live_actual_bytes;
    size_t current_live_slack_estimate;
    size_t total_requested_bytes;
    size_t total_actual_bytes;
    size_t total_trimmed_bytes;

    size_t active_slab_pages;
    size_t promoted_slab_pages;
    size_t large_page_count;
    size_t backing_live_page_count;
    size_t backing_live_page_bytes;
    size_t free_hole_count;
    size_t free_hole_bytes;
    size_t largest_free_hole_bytes;
    size_t sub_min_hole_waste_estimate;
    size_t reclaimed_sub_min_bytes;
    size_t unrecyclable_sub_min_hole_bytes;
    size_t reclaimed_page_count;
  };

  struct allocation_attempt {
    segment memory;
    chain_allocation_status status;
    chain_allocation_source source;

    explicit operator bool() const noexcept {
      return status == chain_allocation_status::success;
    }
  };

  struct scatter_allocation_attempt {
    size_t segment_count;
    chain_allocation_status status;
    chain_allocation_source source;

    explicit operator bool() const noexcept {
      return status == chain_allocation_status::success;
    }
  };

  // Per-call route observations.  chain_allocator is externally serialized,
  // so these counters deliberately have the same synchronization contract as
  // allocation itself.  Counters saturate instead of wrapping.
  struct routing_statistics {
    size_t slab_only_requests;
    size_t prefer_slab_then_extent_requests;
    size_t slab_route_successes;
    size_t extent_route_successes;
    size_t slab_to_extent_fallback_successes;
    size_t slab_only_exhaustions;
    size_t prefer_slab_then_extent_exhaustions;
  };

 private:
  using counter_t = decltype(detail::uint_for_bits<A::page_shift + 1>());

  static constexpr size_t pg_shift = A::page_shift;
  static constexpr size_t pg_size = A::page_size;
  static constexpr size_t num_pages = backing_page_count;
  static constexpr size_type color_bit = size_type{1}
                                         << (sizeof(size_type) * 8 - 1);
  static constexpr size_type size_mask = static_cast<size_type>(~color_bit);
  static constexpr size_type nil = size_mask;
  static constexpr page_t nil_page = static_cast<page_t>(~page_t{0});

  static constexpr size_type addr_nil = ~size_type{0};

  static constexpr size_t min_size(size_t a, size_t b) noexcept {
    return a < b ? a : b;
  }

  static constexpr size_t max_size(size_t a, size_t b) noexcept {
    return a > b ? a : b;
  }

  static constexpr bool checked_add(size_t a, size_t b, size_t& out) noexcept {
    if (a > ~size_t{0} - b) return false;
    out = a + b;
    return true;
  }

  static constexpr bool checked_mul(size_t a, size_t b, size_t& out) noexcept {
    if (b != 0 && a > ~size_t{0} / b) return false;
    out = a * b;
    return true;
  }

  static consteval size_t checked_add_consteval(size_t a, size_t b) {
    // A reached builtin is rejected during constant evaluation without
    // introducing an exception-runtime dependency in strict builds.
    if (a > ~size_t{0} - b) __builtin_abort();
    return a + b;
  }

  static consteval size_t checked_mul_consteval(size_t a, size_t b) {
    if (b != 0 && a > ~size_t{0} / b) __builtin_abort();
    return a * b;
  }

  static constexpr size_t floor_to_multiple(size_t v,
                                            size_t multiple) noexcept {
    if (multiple == 0) detail::assert_that(false);
    return v - (v % multiple);
  }

  static constexpr size_t ceil_to_multiple(size_t v, size_t multiple) noexcept {
    if (multiple == 0) detail::assert_that(false);
    auto rem = v % multiple;
    if (rem == 0) return v;
    if (v > ~size_t{0} - (multiple - rem)) detail::assert_that(false);
    return v + (multiple - rem);
  }

  static constexpr size_t align_up_size(size_t v, size_t alignment) noexcept {
    return ceil_to_multiple(v, alignment);
  }

  static constexpr size_type checked_narrow_page_offset(
      size_t offset) noexcept {
    detail::assert_that(offset <= request_size_type_max);
    return static_cast<size_type>(offset);
  }

  // ── free_node — stored intrusively in free holes ───────────────────
  // Large allocations may return and later free arbitrary byte subranges, so
  // an intrusive hole can begin at any byte offset.  Keep the on-hole record
  // byte-aligned; requiring natural size_type alignment here would make those
  // valid deallocations undefined behavior.
  struct __attribute__((packed)) free_node {
    size_type left;
    size_type right;
    size_type size_and_color;
    size_type addr_left;
    size_type addr_right;
    size_type addr_meta;  // bit 0 = address tree LLRB color
  };

  static_assert(alignof(free_node) == 1);

 public:
  static constexpr size_t min_hole_size = sizeof(free_node);

 private:
  struct alignas(alignof(size_type)) sub_min_bin_record {
    size_type next_offset;
    size_type size;
  };

 public:
  static constexpr size_t sub_min_bin_record_bytes = sizeof(sub_min_bin_record);

 private:
  static_assert(alignof(sub_min_bin_record) == alignof(size_type));
  static_assert(sub_min_bin_record_bytes < min_hole_size);
  static_assert(sub_min_bin_record_bytes * 3 == min_hole_size);
  static constexpr bool sub_min_bin_config_enabled = SubMinBinPolicy::enable;
  static constexpr size_t sub_min_bin_class_count = 2;

  static constexpr size_t sub_min_bin_class_index_for_size(
      size_t bytes) noexcept {
    if (bytes < sub_min_bin_record_bytes) return 0;
    auto idx = (bytes - sub_min_bin_record_bytes) / sub_min_bin_record_bytes;
    return idx < sub_min_bin_class_count ? idx : sub_min_bin_class_count - 1;
  }

  enum class page_kind : uint8_t { empty_page, large_page, slab_page };

  struct page_info {
    page_kind kind;
    uint16_t class_index;
    page_t prev_partial;
    page_t next_partial;
    size_type free_head;
    size_type next_uninit;
    size_type usable_end;
  };

  static constexpr size_t slab_slot_alignment =
      SlabPolicy::slot_alignment_bytes;
  static_assert(slab_slot_alignment > 0);
  static_assert((slab_slot_alignment & (slab_slot_alignment - 1)) == 0,
                "slab slot alignment must be a power of two");

  static constexpr size_t slab_min_slot_bytes_value = ceil_to_multiple(
      max_size(max_size(min_hole_size, sizeof(size_type)), sizeof(void*)),
      slab_slot_alignment);
  static constexpr size_t slab_policy_table_cap_bytes = 64 * 1024;
  static constexpr size_t slab_policy_max_slot_bytes =
      min_size(SlabPolicy::max_slot_bytes, slab_policy_table_cap_bytes);
  static constexpr size_t slab_page_fraction_cap = pg_size / 4;
  static constexpr size_t slab_max_candidate_bytes = floor_to_multiple(
      min_size(slab_policy_max_slot_bytes, slab_page_fraction_cap),
      slab_slot_alignment);
  static constexpr bool slab_bounds_candidate_enabled =
      SlabPolicy::enable_slabs &&
      slab_max_candidate_bytes >= slab_min_slot_bytes_value;

  inline static constexpr size_t slab_base_class_sizes[] = {
      32,   48,    64,    96,    128,   192,   256,  384,
      512,  768,   1024,  1536,  2048,  3072,  4096, 6144,
      8192, 12288, 16384, 24576, 32768, 49152, 65536};
  static constexpr size_t slab_base_class_count =
      sizeof(slab_base_class_sizes) / sizeof(slab_base_class_sizes[0]);

  static constexpr bool slab_class_size_is_candidate(size_t sz) noexcept {
    return slab_bounds_candidate_enabled && sz >= slab_min_slot_bytes_value &&
           sz <= slab_max_candidate_bytes && sz % slab_slot_alignment == 0;
  }

  static constexpr size_t compute_slab_candidate_class_count() noexcept {
    size_t n = 0;
    for (size_t i = 0; i < slab_base_class_count; ++i) {
      if (slab_class_size_is_candidate(slab_base_class_sizes[i])) ++n;
    }
    return n;
  }

  static constexpr size_t compute_slab_min_class_slot_bytes() noexcept {
    for (size_t i = 0; i < slab_base_class_count; ++i) {
      auto sz = slab_base_class_sizes[i];
      if (slab_class_size_is_candidate(sz)) return sz;
    }
    return 0;
  }

  static constexpr size_t compute_slab_max_class_slot_bytes() noexcept {
    size_t best = 0;
    for (size_t i = 0; i < slab_base_class_count; ++i) {
      auto sz = slab_base_class_sizes[i];
      if (slab_class_size_is_candidate(sz) && sz > best) best = sz;
    }
    return best;
  }

  static constexpr size_t slab_candidate_class_count_value =
      compute_slab_candidate_class_count();
  static constexpr size_t slab_min_class_slot_bytes_value =
      compute_slab_min_class_slot_bytes();
  static constexpr bool slab_page_holds_min_slots =
      slab_candidate_class_count_value != 0 &&
      pg_size / slab_min_class_slot_bytes_value >=
          SlabPolicy::min_slots_per_page;
  static constexpr bool slab_config_enabled =
      slab_candidate_class_count_value != 0 && slab_page_holds_min_slots;
  static constexpr size_t slab_class_count_value =
      slab_config_enabled ? slab_candidate_class_count_value : 0;
  static constexpr size_t slab_min_slot_bytes_effective =
      slab_config_enabled ? slab_min_class_slot_bytes_value : 0;
  static constexpr size_t slab_max_slot_bytes_value =
      slab_config_enabled ? compute_slab_max_class_slot_bytes() : 0;

  static constexpr bool slab_class_size_is_usable(size_t sz) noexcept {
    return slab_config_enabled && slab_class_size_is_candidate(sz);
  }

  static constexpr size_t slab_min_slot_bytes() noexcept {
    return slab_min_slot_bytes_effective;
  }

  static constexpr size_t slab_max_slot_bytes() noexcept {
    return slab_max_slot_bytes_value;
  }

  static constexpr size_t slab_class_size_at(size_t index) noexcept {
    size_t n = 0;
    for (size_t i = 0; i < slab_base_class_count; ++i) {
      auto sz = slab_base_class_sizes[i];
      if (!slab_class_size_is_usable(sz)) continue;
      if (n == index) return sz;
      ++n;
    }
    return 0;
  }

  static constexpr size_t slab_class_index_for_request(size_t bytes) noexcept {
    if (!slab_config_enabled) return 0;
    auto target = bytes < slab_min_slot_bytes_effective
                      ? slab_min_slot_bytes_effective
                      : ceil_to_multiple(bytes, slab_slot_alignment);
    for (size_t i = 0; i < slab_class_count_value; ++i) {
      if (slab_class_size_at(i) >= target) return i;
    }
    return slab_class_count_value;
  }

  static constexpr size_t slab_class_storage_count =
      slab_class_count_value == 0 ? 1 : slab_class_count_value;

#if OGI_CHAIN_ALLOCATOR_DEBUG
  struct debug_interval {
    size_type lo;
    size_type hi;
    size_type requested_bytes;
    size_type slack_bytes;
  };

  struct debug_state {
    size_t interval_count;
    size_t total_requested_bytes;
    size_t total_actual_bytes;
    size_t total_trimmed_bytes;
    size_t current_live_actual_bytes;
    size_t current_live_slack_estimate;
  };

#ifndef OGI_CHAIN_ALLOCATOR_DEBUG_INTERVALS_PER_PAGE
  static constexpr size_t debug_intervals_per_page = 8;
#else
  static constexpr size_t debug_intervals_per_page =
      static_cast<size_t>(OGI_CHAIN_ALLOCATOR_DEBUG_INTERVALS_PER_PAGE);
#endif
#ifndef OGI_CHAIN_ALLOCATOR_DEBUG_MIN_INTERVALS
  static constexpr size_t debug_min_intervals = 4096;
#else
  static constexpr size_t debug_min_intervals =
      static_cast<size_t>(OGI_CHAIN_ALLOCATOR_DEBUG_MIN_INTERVALS);
#endif
#ifndef OGI_CHAIN_ALLOCATOR_DEBUG_INTERVAL_CAPACITY
  static constexpr size_t debug_interval_capacity =
      max_size(checked_mul_consteval(num_pages, debug_intervals_per_page),
               debug_min_intervals);
#else
  static constexpr size_t debug_interval_capacity =
      static_cast<size_t>(OGI_CHAIN_ALLOCATOR_DEBUG_INTERVAL_CAPACITY);
#endif
  static_assert(debug_interval_capacity > 0);
#endif

  static constexpr size_t counter_metadata_size =
      checked_mul_consteval(num_pages, sizeof(counter_t));
  static constexpr size_t page_info_metadata_offset =
      align_up_size(counter_metadata_size, alignof(page_info));
  static constexpr size_t page_info_metadata_size =
      checked_mul_consteval(num_pages, sizeof(page_info));
  static constexpr size_t page_info_metadata_end =
      checked_add_consteval(page_info_metadata_offset, page_info_metadata_size);
#if OGI_CHAIN_ALLOCATOR_DEBUG
  static constexpr size_t debug_state_metadata_offset =
      align_up_size(page_info_metadata_end, alignof(debug_state));
  static constexpr size_t debug_intervals_metadata_offset = align_up_size(
      checked_add_consteval(debug_state_metadata_offset, sizeof(debug_state)),
      alignof(debug_interval));
  static constexpr size_t debug_intervals_metadata_size =
      checked_mul_consteval(debug_interval_capacity, sizeof(debug_interval));
  static constexpr size_t debug_metadata_end = checked_add_consteval(
      debug_intervals_metadata_offset, debug_intervals_metadata_size);
#endif

 public:
  static constexpr size_t metadata_alignment =
      max_size(max_size(alignof(counter_t), alignof(page_info)),
#if OGI_CHAIN_ALLOCATOR_DEBUG
               max_size(alignof(debug_state), alignof(debug_interval))
#else
               alignof(page_t)
#endif
      );

 private:
  static constexpr size_t metadata_end_before_final_align =
#if OGI_CHAIN_ALLOCATOR_DEBUG
      debug_metadata_end;
#else
      page_info_metadata_end;
#endif

  // ── node_view — LLRB accessor for free_node ────────────────────────
  struct node_view {
    using index_type = size_type;
    static constexpr index_type nil = static_cast<index_type>(
        ~(index_type{1} << (sizeof(index_type) * 8 - 1)));

    byte* base;

    free_node* at(index_type idx) const noexcept {
      return reinterpret_cast<free_node*>(base + idx);
    }
    index_type get_key(index_type idx) const noexcept {
      return idx == nil ? index_type{0} : (at(idx)->size_and_color & size_mask);
    }
    void set_key(index_type idx, index_type v) const noexcept {
      if (idx != nil)
        at(idx)->size_and_color =
            (at(idx)->size_and_color & color_bit) | (v & size_mask);
    }
    index_type get_left(index_type idx) const noexcept {
      return idx == nil ? nil : at(idx)->left;
    }
    void set_left(index_type idx, index_type v) const noexcept {
      if (idx != nil) at(idx)->left = v;
    }
    index_type get_right(index_type idx) const noexcept {
      return idx == nil ? nil : at(idx)->right;
    }
    void set_right(index_type idx, index_type v) const noexcept {
      if (idx != nil) at(idx)->right = v;
    }
    index_type get_color(index_type idx) const noexcept {
      return idx == nil
                 ? index_type{0}
                 : (at(idx)->size_and_color >> (sizeof(index_type) * 8 - 1));
    }
    void set_color(index_type idx, index_type c) const noexcept {
      if (idx != nil)
        at(idx)->size_and_color = (at(idx)->size_and_color & size_mask) |
                                  (c << (sizeof(index_type) * 8 - 1));
    }
  };

  // ── addr_node_view — LLRB accessor for address-keyed tree ─────────
  struct addr_node_view {
    using index_type = size_type;
    static constexpr index_type nil = ~index_type{0};

    byte* base;

    free_node* at(index_type idx) const noexcept {
      return reinterpret_cast<free_node*>(base + idx);
    }
    index_type get_key(index_type idx) const noexcept {
      return idx == nil ? index_type{0} : idx;
    }
    void set_key(index_type, index_type) const noexcept {}
    index_type get_left(index_type idx) const noexcept {
      return idx == nil ? nil : at(idx)->addr_left;
    }
    void set_left(index_type idx, index_type v) const noexcept {
      if (idx != nil) at(idx)->addr_left = v;
    }
    index_type get_right(index_type idx) const noexcept {
      return idx == nil ? nil : at(idx)->addr_right;
    }
    void set_right(index_type idx, index_type v) const noexcept {
      if (idx != nil) at(idx)->addr_right = v;
    }
    index_type get_color(index_type idx) const noexcept {
      return idx == nil ? index_type{0} : (at(idx)->addr_meta & 1);
    }
    void set_color(index_type idx, index_type c) const noexcept {
      if (idx != nil) at(idx)->addr_meta = c & 1;
    }
  };

  // ── data members ───────────────────────────────────────────────────
  A* alloc_;
  byte* base_;
  counter_t* counters_;
  page_info* page_infos_;
#if OGI_CHAIN_ALLOCATOR_DEBUG
  debug_state* debug_;
  debug_interval* debug_intervals_;
#endif
  page_t slab_partial_heads_[slab_class_storage_count];
  size_t promoted_slab_page_count_;
  size_t reclaimed_page_count_;
  size_t reclaimed_sub_min_bytes_;
  routing_statistics routing_stats_;
  detail::llrb_tree<node_view> tree_;
  detail::llrb_tree<addr_node_view> addr_tree_;

  // ── private helpers ────────────────────────────────────────────────

  static void saturating_increment(size_t& value) noexcept {
    if (value != ~size_t{0}) ++value;
  }

  void record_route_request(chain_allocation_policy policy) noexcept {
    if (policy == chain_allocation_policy::slab_only) {
      saturating_increment(routing_stats_.slab_only_requests);
    } else {
      saturating_increment(routing_stats_.prefer_slab_then_extent_requests);
    }
  }

  void record_route_success(chain_allocation_source source,
                            bool slab_to_extent_fallback) noexcept {
    if (source == chain_allocation_source::slab) {
      saturating_increment(routing_stats_.slab_route_successes);
    } else if (source == chain_allocation_source::extent) {
      saturating_increment(routing_stats_.extent_route_successes);
    }
    if (slab_to_extent_fallback)
      saturating_increment(routing_stats_.slab_to_extent_fallback_successes);
  }

  void record_route_exhaustion(chain_allocation_policy policy) noexcept {
    if (policy == chain_allocation_policy::slab_only) {
      saturating_increment(routing_stats_.slab_only_exhaustions);
    } else {
      saturating_increment(routing_stats_.prefer_slab_then_extent_exhaustions);
    }
  }

  size_type key_of(size_type idx) const noexcept {
    return reinterpret_cast<free_node*>(base_ + idx)->size_and_color &
           size_mask;
  }

  void mark_live(size_type offset, size_type size) noexcept {
    OGI_UNPOISON(base_ + offset, size);
  }

  void mark_free_hole(size_type offset, size_type size) noexcept {
    OGI_POISON(base_ + offset, size);
    if (size >= sizeof(free_node))
      OGI_UNPOISON(base_ + offset, sizeof(free_node));
  }

  void init_hole(size_type offset, size_type size) noexcept {
    mark_free_hole(offset, size);
    auto* node = reinterpret_cast<free_node*>(base_ + offset);
    node->left = nil;
    node->right = nil;
    node->size_and_color = size;
    node->addr_left = addr_nil;
    node->addr_right = addr_nil;
    node->addr_meta = 0;
  }

  bool sub_min_bin_record_aligned(size_type offset) const noexcept {
    auto addr = reinterpret_cast<uintptr_t>(base_ + offset);
    return addr % alignof(sub_min_bin_record) == 0;
  }

  sub_min_bin_record* sub_min_record_at(size_type offset) const noexcept {
    detail::assert_that(sub_min_bin_record_aligned(offset));
    return reinterpret_cast<sub_min_bin_record*>(base_ + offset);
  }

  bool sub_min_bin_len_recyclable(size_type len) const noexcept {
    return static_cast<size_t>(len) >= sub_min_bin_record_bytes &&
           static_cast<size_t>(len) < min_hole_size;
  }

  bool sub_min_bin_can_store(size_type offset, size_type len) const noexcept {
    if constexpr (!sub_min_bin_config_enabled) {
      (void)offset;
      (void)len;
      return false;
    } else {
      if (!sub_min_bin_len_recyclable(len)) return false;
      if (!sub_min_bin_record_aligned(offset)) return false;
      auto end_w = static_cast<size_t>(offset) + static_cast<size_t>(len);
      detail::assert_that(end_w > static_cast<size_t>(offset));
      auto first = static_cast<size_t>(offset >> pg_shift);
      auto last = static_cast<size_t>((end_w - 1) >> pg_shift);
      if (first != last) return false;
      detail::assert_that(first < num_pages);
      auto& info = page_infos_[first];
      return info.kind == page_kind::large_page && counters_[first] > 0;
    }
  }

  size_type sub_min_bin_head(page_info const& info,
                             size_t class_index) const noexcept {
    detail::assert_that(class_index < sub_min_bin_class_count);
    return class_index == 0 ? info.free_head : info.next_uninit;
  }

  void set_sub_min_bin_head(page_info& info, size_t class_index,
                            size_type head) noexcept {
    detail::assert_that(class_index < sub_min_bin_class_count);
    if (class_index == 0)
      info.free_head = head;
    else
      info.next_uninit = head;
  }

  void init_large_sub_min_bin_heads(page_info& info) noexcept {
    info.free_head = addr_nil;
    if constexpr (sub_min_bin_config_enabled)
      info.next_uninit = addr_nil;
    else
      info.next_uninit = 0;
  }

  void link_sub_min_bin_record(size_type offset, size_type len) noexcept {
    if constexpr (!sub_min_bin_config_enabled) {
      (void)offset;
      (void)len;
    } else {
      detail::assert_that(sub_min_bin_can_store(offset, len));
      auto page = static_cast<size_t>(offset >> pg_shift);
      auto page_base = static_cast<size_t>(page) << pg_shift;
      auto page_offset_w = static_cast<size_t>(offset) - page_base;
      detail::assert_that(page_offset_w <= request_size_type_max);
      auto page_offset = static_cast<size_type>(page_offset_w);
      auto& info = page_infos_[page];
      auto class_index =
          sub_min_bin_class_index_for_size(static_cast<size_t>(len));

      OGI_UNPOISON(base_ + offset, sub_min_bin_record_bytes);
      auto* rec = sub_min_record_at(offset);
      rec->size = len;

      auto prev = addr_nil;
      auto cur = sub_min_bin_head(info, class_index);
      size_t steps = 0;
      while (cur != addr_nil) {
        detail::assert_that(static_cast<size_t>(cur) < pg_size);
        auto cur_global =
            static_cast<size_type>(page_base + static_cast<size_t>(cur));
        auto* cur_rec = sub_min_record_at(cur_global);
        detail::assert_that(sub_min_bin_len_recyclable(cur_rec->size));
        detail::assert_that(sub_min_bin_class_index_for_size(
                                static_cast<size_t>(cur_rec->size)) ==
                            class_index);
        if (cur_rec->size >= len) break;
        prev = cur;
        cur = cur_rec->next_offset;
        detail::assert_that(++steps <= pg_size / sub_min_bin_record_bytes + 1);
      }

      rec->next_offset = cur;
      if (prev == addr_nil) {
        set_sub_min_bin_head(info, class_index, page_offset);
      } else {
        auto prev_global =
            static_cast<size_type>(page_base + static_cast<size_t>(prev));
        sub_min_record_at(prev_global)->next_offset = page_offset;
      }
    }
  }

#if OGI_CHAIN_ALLOCATOR_DEBUG
  static constexpr size_t debug_address_space_size() noexcept {
    if constexpr (A::bits < sizeof(size_t) * 8)
      return size_t{1} << A::bits;
    else
      return ~size_t{0};
  }

  size_t debug_hi_w(debug_interval interval) const noexcept {
    if constexpr (A::bits < sizeof(size_t) * 8) {
      if (interval.hi == 0 && interval.lo != 0)
        return debug_address_space_size();
    }
    return static_cast<size_t>(interval.hi);
  }

  [[noreturn]] static void debug_trap_interval_capacity(
      char const* action, size_t requested_count) noexcept {
    ::fprintf(stderr,
              "chain_allocator debug interval capacity exhausted during %s "
              "(requested=%zu, capacity=%zu)\n",
              action, requested_count, debug_interval_capacity);
    trap();
  }

  void debug_record_allocate(size_type offset, size_type actual_size,
                             size_type requested_size) noexcept {
    detail::assert_that(actual_size > 0);
    size_t end_w = 0;
    detail::assert_that(checked_add(static_cast<size_t>(offset),
                                    static_cast<size_t>(actual_size), end_w));
    detail::assert_that(end_w > static_cast<size_t>(offset));
    if constexpr (A::bits < sizeof(size_t) * 8)
      detail::assert_that(end_w <= debug_address_space_size());
    auto hi = static_cast<size_type>(end_w);

    auto n = debug_->interval_count;
    if (n >= debug_interval_capacity)
      debug_trap_interval_capacity("allocate", n + 1);

    size_t pos = 0;
    while (pos < n && debug_intervals_[pos].lo < offset) ++pos;

    if (pos > 0)
      detail::assert_that(debug_hi_w(debug_intervals_[pos - 1]) <=
                          static_cast<size_t>(offset));
    if (pos < n)
      detail::assert_that(end_w <=
                          static_cast<size_t>(debug_intervals_[pos].lo));

    auto slack = actual_size > requested_size
                     ? static_cast<size_type>(actual_size - requested_size)
                     : size_type{0};
    auto requested_live = static_cast<size_type>(actual_size - slack);

    for (auto i = n; i > pos; --i)
      debug_intervals_[i] = debug_intervals_[i - 1];
    debug_intervals_[pos] = {offset, hi, requested_live, slack};
    debug_->interval_count = n + 1;
    debug_->total_requested_bytes = debug_checked_add_size(
        debug_->total_requested_bytes, static_cast<size_t>(requested_size));
    debug_->total_actual_bytes = debug_checked_add_size(
        debug_->total_actual_bytes, static_cast<size_t>(actual_size));
    debug_->current_live_actual_bytes = debug_checked_add_size(
        debug_->current_live_actual_bytes, static_cast<size_t>(actual_size));
    debug_->current_live_slack_estimate = debug_checked_add_size(
        debug_->current_live_slack_estimate, static_cast<size_t>(slack));
  }

  static size_t debug_overlap_len(size_t a_lo, size_t a_hi, size_t b_lo,
                                  size_t b_hi) noexcept {
    auto lo = a_lo > b_lo ? a_lo : b_lo;
    auto hi = a_hi < b_hi ? a_hi : b_hi;
    return hi > lo ? hi - lo : 0;
  }

  static debug_interval debug_make_interval(size_t lo, size_t hi,
                                            size_t slack_lo,
                                            size_t slack_hi) noexcept {
    auto slack = debug_overlap_len(lo, hi, slack_lo, slack_hi);
    auto live = hi - lo;
    if (slack > live) slack = live;
    return {static_cast<size_type>(lo), static_cast<size_type>(hi),
            static_cast<size_type>(live - slack),
            static_cast<size_type>(slack)};
  }

  void debug_record_deallocate(size_type offset, size_type len) noexcept {
    detail::assert_that(len > 0);
    size_t end_w = 0;
    detail::assert_that(checked_add(static_cast<size_t>(offset),
                                    static_cast<size_t>(len), end_w));
    detail::assert_that(end_w > static_cast<size_t>(offset));
    if constexpr (A::bits < sizeof(size_t) * 8)
      detail::assert_that(end_w <= debug_address_space_size());

    auto n = debug_->interval_count;
    size_t pos = 0;
    while (pos < n) {
      auto interval_hi = debug_hi_w(debug_intervals_[pos]);
      if (debug_intervals_[pos].lo <= offset && end_w <= interval_hi) break;
      ++pos;
    }
    detail::assert_that(pos < n);

    auto interval = debug_intervals_[pos];
    auto interval_hi = debug_hi_w(interval);
    bool keep_left = interval.lo < offset;
    bool keep_right = end_w < interval_hi;
    auto new_count = n - 1 + (keep_left ? 1 : 0) + (keep_right ? 1 : 0);
    if (new_count > debug_interval_capacity)
      debug_trap_interval_capacity("deallocate", new_count);

    auto slack = static_cast<size_t>(interval.slack_bytes);
    auto slack_lo = interval_hi - slack;
    auto freed_slack = debug_overlap_len(static_cast<size_t>(offset), end_w,
                                         slack_lo, interval_hi);
    detail::assert_that(debug_->current_live_slack_estimate >= freed_slack);

    if (keep_left && keep_right) {
      for (auto i = n; i > pos + 1; --i)
        debug_intervals_[i] = debug_intervals_[i - 1];
      debug_intervals_[pos] = debug_make_interval(
          static_cast<size_t>(interval.lo), static_cast<size_t>(offset),
          slack_lo, interval_hi);
      debug_intervals_[pos + 1] =
          debug_make_interval(end_w, interval_hi, slack_lo, interval_hi);
    } else if (keep_left) {
      debug_intervals_[pos] = debug_make_interval(
          static_cast<size_t>(interval.lo), static_cast<size_t>(offset),
          slack_lo, interval_hi);
    } else if (keep_right) {
      debug_intervals_[pos] =
          debug_make_interval(end_w, interval_hi, slack_lo, interval_hi);
    } else {
      for (auto i = pos + 1; i < n; ++i)
        debug_intervals_[i - 1] = debug_intervals_[i];
    }
    debug_->interval_count = new_count;
    detail::assert_that(debug_->current_live_actual_bytes >=
                        static_cast<size_t>(len));
    debug_->current_live_actual_bytes -= static_cast<size_t>(len);
    detail::assert_that(debug_->current_live_slack_estimate >= freed_slack);
    debug_->current_live_slack_estimate -= freed_slack;
    if (keep_left || keep_right)
      debug_->total_trimmed_bytes = debug_checked_add_size(
          debug_->total_trimmed_bytes, static_cast<size_t>(len));
  }

  void debug_validate_counter_add(size_type page,
                                  size_type amount) const noexcept {
    detail::assert_that(amount <= pg_size);
    detail::assert_that(counters_[page] <= pg_size - amount);
  }

  void debug_validate_counter_sub(size_type page,
                                  size_type amount) const noexcept {
    detail::assert_that(amount <= pg_size);
    detail::assert_that(counters_[page] >= amount);
  }
#endif

  void add_used(size_type offset, size_type len) noexcept {
    auto end_w = static_cast<size_t>(offset) + static_cast<size_t>(len);
    for (auto p = offset >> pg_shift;
         (static_cast<size_t>(p) << pg_shift) < end_w; ++p) {
      auto pstart_w = static_cast<size_t>(p) << pg_shift;
      auto pend_w = pstart_w + pg_size;
      auto lo_w = static_cast<size_t>(offset) > pstart_w
                      ? static_cast<size_t>(offset)
                      : pstart_w;
      auto hi_w = end_w < pend_w ? end_w : pend_w;
      auto amount = static_cast<size_type>(hi_w - lo_w);
#if OGI_CHAIN_ALLOCATOR_DEBUG
      debug_validate_counter_add(p, amount);
#endif
      counters_[p] += static_cast<counter_t>(amount);
    }
  }

  static size_t page_count_for_request(size_type bytes) noexcept {
    auto bytes_w = static_cast<size_t>(bytes);
    detail::assert_that(bytes_w > 0);
    // Reject requests that could page-round past the backing address space or
    // past the representable rounded byte count before narrowing to page_t.
    detail::assert_that(bytes_w <= max_allocation_request_bytes);
    auto pages = (bytes_w + pg_size - 1) >> pg_shift;
    detail::assert_that(pages > 0 && pages <= max_allocation_pages &&
                        pages <= num_pages);
    return pages;
  }

  static size_t capped_page_count_for_request(size_type bytes) noexcept {
    auto bytes_w = static_cast<size_t>(bytes);
    detail::assert_that(bytes_w > 0);
    if (bytes_w > max_allocation_request_bytes) return max_allocation_pages;
    auto pages = (bytes_w + pg_size - 1) >> pg_shift;
    detail::assert_that(pages > 0 && pages <= max_allocation_pages &&
                        pages <= num_pages);
    return pages;
  }

  static size_type page_base_offset(page_t page) noexcept {
    return static_cast<size_type>(page) << pg_shift;
  }

  void clear_page_info(page_t page) noexcept {
    auto page_index = static_cast<size_t>(page);
    detail::assert_that(counters_[page_index] == 0);
    auto& info = page_infos_[page_index];
    info.kind = page_kind::empty_page;
    info.class_index = 0;
    info.prev_partial = nil_page;
    info.next_partial = nil_page;
    info.free_head = addr_nil;
    info.next_uninit = 0;
    info.usable_end = 0;
  }

  void mark_large_pages(page_t first, size_t pages) noexcept {
    auto start = static_cast<size_t>(first);
    detail::assert_that(pages > 0 && start <= num_pages &&
                        pages <= num_pages - start);
    for (size_t i = 0; i < pages; ++i) {
      auto p = start + i;
      detail::assert_that(counters_[p] == 0);
      detail::assert_that(page_infos_[p].kind == page_kind::empty_page);
      page_infos_[p].kind = page_kind::large_page;
      page_infos_[p].class_index = 0;
      page_infos_[p].prev_partial = nil_page;
      page_infos_[p].next_partial = nil_page;
      init_large_sub_min_bin_heads(page_infos_[p]);
      page_infos_[p].usable_end = 0;
    }
  }

  void reclaim_page(page_t p) noexcept {
    auto page_index = static_cast<size_t>(p);
    detail::assert_that(page_index < num_pages);
    detail::assert_that(page_infos_[page_index].kind == page_kind::large_page);
    detail::assert_that(counters_[page_index] == 0);

    auto page_lo_w = static_cast<size_t>(p) << pg_shift;
    auto page_hi_w = page_lo_w + static_cast<size_t>(pg_size);
    auto page_lo = static_cast<size_type>(page_lo_w);
    constexpr size_t max_offset = static_cast<size_t>(~size_type{0});
    bool page_hi_representable = page_hi_w <= max_offset;
    auto page_hi = static_cast<size_type>(page_hi_w);

    // Handle hole starting before page that extends into it (at most one).
    // The one-past address for the final page is 2^Bits and may not fit in
    // size_type; keep comparisons widened so final-page reclamation removes
    // the free-node from both trees before poisoning the page.
    auto pred = addr_tree_.predecessor(page_lo);
    if (pred != addr_nil) {
      auto sz = key_of(pred);
      auto hole_end_w = static_cast<size_t>(pred) + static_cast<size_t>(sz);
      if (hole_end_w > page_lo_w) {
        tree_.remove(sz, pred);
        addr_tree_.remove(pred, pred);
        if (pred < page_lo) {
          auto before = page_lo - pred;
          if (before >= min_hole_size) {
            init_hole(pred, before);
            tree_.insert(pred);
            addr_tree_.insert(pred);
          }
        }
        if (page_hi_representable && hole_end_w > page_hi_w) {
          auto after = static_cast<size_type>(hole_end_w - page_hi_w);
          if (after >= min_hole_size) {
            init_hole(page_hi, after);
            tree_.insert(page_hi);
            addr_tree_.insert(page_hi);
          }
        }
      }
    }

    // Handle holes starting within the page.
    for (;;) {
      auto idx = addr_tree_.lower_bound(page_lo);
      if (idx == addr_nil) break;
      if (page_hi_representable && static_cast<size_t>(idx) >= page_hi_w) break;

      auto sz = key_of(idx);
      tree_.remove(sz, idx);
      addr_tree_.remove(idx, idx);

      auto hole_end_w = static_cast<size_t>(idx) + static_cast<size_t>(sz);
      if (page_hi_representable && hole_end_w > page_hi_w) {
        auto after = static_cast<size_type>(hole_end_w - page_hi_w);
        if (after >= min_hole_size) {
          init_hole(page_hi, after);
          tree_.insert(page_hi);
          addr_tree_.insert(page_hi);
        }
      }
    }

    clear_page_info(p);
    alloc_->deallocate(p, static_cast<page_t>(1));
    ++reclaimed_page_count_;
  }

  segment allocate_large_hole(size_type idx,
                              size_type requested_bytes) noexcept {
    detail::assert_that(idx != nil);
    auto page = static_cast<size_type>(idx >> pg_shift);
    detail::assert_that(page < num_pages);
    detail::assert_that(page_infos_[page].kind == page_kind::large_page);

    auto sz = key_of(idx);
    assert_large_hole_pages(idx, sz);
    tree_.remove(sz, idx);
    addr_tree_.remove(idx, idx);
    mark_live(idx, sz);
    add_used(idx, sz);
#if OGI_CHAIN_ALLOCATOR_DEBUG
    debug_record_allocate(idx, sz, requested_bytes);
#endif
    return {base_ + idx, sz};
  }

  bool try_allocate_sub_min_bin(size_type requested_bytes,
                                segment& out) noexcept {
    if constexpr (!sub_min_bin_config_enabled) {
      (void)requested_bytes;
      out = {nullptr, 0};
      return false;
    } else {
      if (requested_bytes == 0 ||
          static_cast<size_t>(requested_bytes) >= min_hole_size) {
        out = {nullptr, 0};
        return false;
      }

      auto best_page = static_cast<size_t>(num_pages);
      auto best_class = sub_min_bin_class_count;
      auto best_prev = addr_nil;
      auto best_off = addr_nil;
      auto best_size = static_cast<size_type>(0);
      auto start_class = sub_min_bin_class_index_for_size(
          static_cast<size_t>(requested_bytes));

      for (size_t page = 0; page < num_pages; ++page) {
        auto& info = page_infos_[page];
        if (info.kind != page_kind::large_page) continue;
        auto page_base = page << pg_shift;
        for (size_t class_index = start_class;
             class_index < sub_min_bin_class_count; ++class_index) {
          auto prev = addr_nil;
          auto cur = sub_min_bin_head(info, class_index);
          size_t steps = 0;
          while (cur != addr_nil) {
            detail::assert_that(static_cast<size_t>(cur) < pg_size);
            auto global =
                static_cast<size_type>(page_base + static_cast<size_t>(cur));
            auto* rec = sub_min_record_at(global);
            auto rec_size = rec->size;
            detail::assert_that(sub_min_bin_len_recyclable(rec_size));
            detail::assert_that(sub_min_bin_class_index_for_size(
                                    static_cast<size_t>(rec_size)) ==
                                class_index);
            detail::assert_that(static_cast<size_t>(cur) +
                                    static_cast<size_t>(rec_size) <=
                                pg_size);
            if (rec_size >= requested_bytes &&
                (best_off == addr_nil || rec_size < best_size)) {
              best_page = page;
              best_class = class_index;
              best_prev = prev;
              best_off = cur;
              best_size = rec_size;
              if (rec_size == requested_bytes) break;
            }
            prev = cur;
            cur = rec->next_offset;
            detail::assert_that(++steps <=
                                pg_size / sub_min_bin_record_bytes + 1);
          }
          if (best_size == requested_bytes) break;
        }
        if (best_size == requested_bytes) break;
      }

      if (best_off == addr_nil) {
        out = {nullptr, 0};
        return false;
      }

      auto& info = page_infos_[best_page];
      auto page_base = best_page << pg_shift;
      auto global =
          static_cast<size_type>(page_base + static_cast<size_t>(best_off));
      auto* rec = sub_min_record_at(global);
      auto next = rec->next_offset;
      detail::assert_that(rec->size == best_size);
      if (best_prev == addr_nil) {
        set_sub_min_bin_head(info, best_class, next);
      } else {
        auto prev_global =
            static_cast<size_type>(page_base + static_cast<size_t>(best_prev));
        sub_min_record_at(prev_global)->next_offset = next;
      }

      mark_live(global, best_size);
      add_used(global, best_size);
#if OGI_CHAIN_ALLOCATOR_DEBUG
      debug_record_allocate(global, best_size, requested_bytes);
#endif
      reclaimed_sub_min_bytes_ = debug_checked_add_size(
          reclaimed_sub_min_bytes_, static_cast<size_t>(best_size));
      out = {base_ + global, best_size};
      return true;
    }
  }

  bool try_allocate_large(size_type min_bytes, segment& out) noexcept {
    auto requested_bytes = min_bytes;
    auto search_bytes = min_bytes;
    if (search_bytes < static_cast<size_type>(min_hole_size))
      search_bytes = static_cast<size_type>(min_hole_size);

    auto idx = tree_.lower_bound(search_bytes);
    if (idx != nil) {
      out = allocate_large_hole(idx, requested_bytes);
      return true;
    }

    if constexpr (sub_min_bin_config_enabled) {
      if (try_allocate_sub_min_bin(requested_bytes, out)) return true;
    }

    size_t pages = page_count_for_request(search_bytes);
    auto page = alloc_->allocate(static_cast<page_t>(pages));
    if (page == nil_page) {
      out = {nullptr, 0};
      return false;
    }
    mark_large_pages(page, pages);

    auto offset = page_base_offset(page);
    auto total = static_cast<size_type>(pages << pg_shift);
    mark_live(offset, total);
    add_used(offset, total);
#if OGI_CHAIN_ALLOCATOR_DEBUG
    debug_record_allocate(offset, total, requested_bytes);
#endif
    out = {base_ + offset, total};
    return true;
  }

  static constexpr size_t slab_small_reuse_limit_for_class(
      size_t class_index) noexcept {
    if constexpr (slab_class_count_value == 0) {
      return 0;
    } else {
      return class_index + 1 < slab_class_count_value
                 ? slab_class_size_at(class_index + 1)
                 : slab_class_size_at(class_index);
    }
  }

  size_type find_bounded_small_hole(size_t class_index,
                                    size_t slot_size) const noexcept {
    auto idx = tree_.lower_bound(static_cast<size_type>(slot_size));
    if (idx == nil) return nil;
    auto sz = static_cast<size_t>(key_of(idx));
    auto limit = slab_small_reuse_limit_for_class(class_index);
    if (sz <= limit && sz <= slab_max_slot_bytes_value) return idx;
    return nil;
  }

  bool slab_page_has_capacity(page_t page) const noexcept {
    auto& info = page_infos_[static_cast<size_t>(page)];
    detail::assert_that(info.kind == page_kind::slab_page);
    return info.free_head != addr_nil || info.next_uninit < info.usable_end;
  }

  bool slab_page_on_partial_list(page_t page) const noexcept {
    auto& info = page_infos_[static_cast<size_t>(page)];
    detail::assert_that(info.kind == page_kind::slab_page);
    auto class_index = static_cast<size_t>(info.class_index);
    return slab_partial_heads_[class_index] == page ||
           info.prev_partial != nil_page || info.next_partial != nil_page;
  }

  void link_slab_partial_page(size_t class_index, page_t page) noexcept {
    auto& info = page_infos_[static_cast<size_t>(page)];
    detail::assert_that(info.kind == page_kind::slab_page);
    detail::assert_that(static_cast<size_t>(info.class_index) == class_index);
    detail::assert_that(class_index < slab_class_count_value);
    detail::assert_that(slab_page_has_capacity(page));
    detail::assert_that(!slab_page_on_partial_list(page));

    auto old_head = slab_partial_heads_[class_index];
    info.prev_partial = nil_page;
    info.next_partial = old_head;
    if (old_head != nil_page)
      page_infos_[static_cast<size_t>(old_head)].prev_partial = page;
    slab_partial_heads_[class_index] = page;
  }

  void unlink_slab_partial_page(page_t page) noexcept {
    auto& info = page_infos_[static_cast<size_t>(page)];
    detail::assert_that(info.kind == page_kind::slab_page);
    auto class_index = static_cast<size_t>(info.class_index);
    detail::assert_that(class_index < slab_class_count_value);

    auto prev = info.prev_partial;
    auto next = info.next_partial;
    bool was_head = slab_partial_heads_[class_index] == page;
    if (prev == nil_page && !was_head && next == nil_page) return;

    if (prev != nil_page)
      page_infos_[static_cast<size_t>(prev)].next_partial = next;
    else
      slab_partial_heads_[class_index] = next;
    if (next != nil_page)
      page_infos_[static_cast<size_t>(next)].prev_partial = prev;
    info.prev_partial = nil_page;
    info.next_partial = nil_page;
  }

  void init_slab_page(page_t page, size_t class_index,
                      size_t slot_size) noexcept {
    detail::assert_that(class_index < slab_class_count_value);
    detail::assert_that(class_index <= static_cast<size_t>(~uint16_t{0}));
    auto page_index = static_cast<size_t>(page);
    detail::assert_that(counters_[page_index] == 0);
    auto& info = page_infos_[page_index];
    detail::assert_that(info.kind == page_kind::empty_page);
    info.kind = page_kind::slab_page;
    info.class_index = static_cast<uint16_t>(class_index);
    info.prev_partial = nil_page;
    info.next_partial = nil_page;
    info.free_head = addr_nil;
    info.next_uninit = 0;
    info.usable_end =
        checked_narrow_page_offset(floor_to_multiple(pg_size, slot_size));
    detail::assert_that(info.usable_end >= slot_size);
  }

  void write_slab_free_link(size_type global_offset, size_type slot_size,
                            size_type next) noexcept {
    OGI_UNPOISON(base_ + global_offset, sizeof(size_type));
    *reinterpret_cast<size_type*>(base_ + global_offset) = next;
    OGI_POISON(base_ + global_offset + sizeof(size_type),
               static_cast<size_t>(slot_size) - sizeof(size_type));
  }

  segment allocate_from_slab_page(page_t page, size_t class_index,
                                  size_t slot_size,
                                  size_type requested_bytes) noexcept {
    auto& info = page_infos_[static_cast<size_t>(page)];
    detail::assert_that(info.kind == page_kind::slab_page);
    detail::assert_that(static_cast<size_t>(info.class_index) == class_index);
    detail::assert_that(slab_page_has_capacity(page));

    size_type page_slot_offset;
    if (info.free_head != addr_nil) {
      page_slot_offset = info.free_head;
      detail::assert_that(page_slot_offset < info.usable_end);
      detail::assert_that(static_cast<size_t>(page_slot_offset) % slot_size ==
                          0);
      auto global = page_base_offset(page) + page_slot_offset;
      OGI_UNPOISON(base_ + global, sizeof(size_type));
      auto next = *reinterpret_cast<size_type*>(base_ + global);
      detail::assert_that(next == addr_nil ||
                          (next < info.usable_end &&
                           static_cast<size_t>(next) % slot_size == 0));
      info.free_head = next;
    } else {
      page_slot_offset = info.next_uninit;
      detail::assert_that(static_cast<size_t>(page_slot_offset) + slot_size <=
                          static_cast<size_t>(info.usable_end));
      info.next_uninit = static_cast<size_type>(
          static_cast<size_t>(info.next_uninit) + slot_size);
    }

    if (!slab_page_has_capacity(page)) unlink_slab_partial_page(page);

    auto global = page_base_offset(page) + page_slot_offset;
    auto slot_size_st = static_cast<size_type>(slot_size);
    mark_live(global, slot_size_st);
    add_used(global, slot_size_st);
#if OGI_CHAIN_ALLOCATOR_DEBUG
    debug_record_allocate(global, slot_size_st, requested_bytes);
#endif
    return {base_ + global, slot_size_st};
  }

  bool try_allocate_new_slab_page(size_t class_index, size_t slot_size,
                                  size_type requested_bytes,
                                  segment& out) noexcept {
    auto page = alloc_->allocate(static_cast<page_t>(1));
    if (page == nil_page) return false;
    init_slab_page(page, class_index, slot_size);
    OGI_POISON(base_ + page_base_offset(page), pg_size);
    link_slab_partial_page(class_index, page);
    out =
        allocate_from_slab_page(page, class_index, slot_size, requested_bytes);
    return true;
  }

  bool try_allocate_slab(size_type min_bytes, segment& out) noexcept {
    if constexpr (!slab_config_enabled) {
      (void)min_bytes;
      out = {nullptr, 0};
      return false;
    } else {
      if (static_cast<size_t>(min_bytes) > slab_max_slot_bytes()) {
        out = {nullptr, 0};
        return false;
      }

      auto class_index = slab_class_index_for_request(min_bytes);
      if (class_index >= slab_class_count_value) {
        out = {nullptr, 0};
        return false;
      }
      auto slot_size = slab_class_size_at(class_index);
      detail::assert_that(slot_size >= min_hole_size && slot_size >= min_bytes);

      auto idx = find_bounded_small_hole(class_index, slot_size);
      if (idx != nil) {
        out = allocate_large_hole(idx, min_bytes);
        return true;
      }

      if constexpr (sub_min_bin_config_enabled) {
        if (try_allocate_sub_min_bin(min_bytes, out)) return true;
      }

      auto page = slab_partial_heads_[class_index];
      if (page != nil_page) {
        out = allocate_from_slab_page(page, class_index, slot_size, min_bytes);
        return true;
      }
      return try_allocate_new_slab_page(class_index, slot_size, min_bytes, out);
    }
  }

  void subtract_used(size_type offset, size_type len) noexcept {
    auto end_w = static_cast<size_t>(offset) + static_cast<size_t>(len);
    auto first = offset >> pg_shift;
    auto last = static_cast<size_type>((end_w - 1) >> pg_shift);

    for (auto p = first; p <= last; ++p) {
      detail::assert_that(page_infos_[p].kind == page_kind::large_page);
      auto pstart_w = static_cast<size_t>(p) << pg_shift;
      auto pend_w = pstart_w + pg_size;
      auto lo_w = static_cast<size_t>(offset) > pstart_w
                      ? static_cast<size_t>(offset)
                      : pstart_w;
      auto hi_w = end_w < pend_w ? end_w : pend_w;
      auto amount = static_cast<size_type>(hi_w - lo_w);
#if OGI_CHAIN_ALLOCATOR_DEBUG
      debug_validate_counter_sub(p, amount);
#endif
      counters_[p] -= static_cast<counter_t>(amount);
    }
  }

  void assert_large_hole_pages(size_type offset, size_type len) const noexcept {
    detail::assert_that(len > 0);
    auto end_w = static_cast<size_t>(offset) + static_cast<size_t>(len);
    detail::assert_that(end_w > static_cast<size_t>(offset));
    auto first = static_cast<size_type>(offset >> pg_shift);
    auto last = static_cast<size_type>((end_w - 1) >> pg_shift);
    for (auto p = first; p <= last; ++p) {
      detail::assert_that(static_cast<size_t>(p) < num_pages);
      detail::assert_that(page_infos_[p].kind == page_kind::large_page);
    }
  }

  bool insert_large_hole_coalescing(size_type offset, size_type len) noexcept {
    auto hole_start = offset;
    auto hole_start_w = static_cast<size_t>(offset);
    auto hole_end_w = hole_start_w + static_cast<size_t>(len);
    detail::assert_that(hole_end_w > hole_start_w);

    bool hole_ends_at_address_space_end = false;
    if constexpr (A::bits < sizeof(size_t) * 8) {
      constexpr auto address_space_end_w = size_t{1} << A::bits;
      detail::assert_that(hole_end_w <= address_space_end_w);
      hole_ends_at_address_space_end = hole_end_w == address_space_end_w;
    }

    auto pred = addr_tree_.predecessor(hole_start);
    if (pred != addr_nil) {
      auto pred_sz = key_of(pred);
      auto pred_end_w =
          static_cast<size_t>(pred) + static_cast<size_t>(pred_sz);
      detail::assert_that(pred_end_w > static_cast<size_t>(pred));
      if (pred_end_w == hole_start_w) {
        tree_.remove(pred_sz, pred);
        addr_tree_.remove(pred, pred);
        hole_start = pred;
        hole_start_w = static_cast<size_t>(pred);
      }
    }

    if (!hole_ends_at_address_space_end) {
      detail::assert_that(hole_end_w <= request_size_type_max);
      auto succ_key = static_cast<size_type>(hole_end_w);
      auto succ = addr_tree_.lower_bound(succ_key);
      if (succ != addr_nil && static_cast<size_t>(succ) == hole_end_w) {
        auto succ_sz = key_of(succ);
        tree_.remove(succ_sz, succ);
        addr_tree_.remove(succ, succ);
        hole_end_w = static_cast<size_t>(succ) + static_cast<size_t>(succ_sz);
        detail::assert_that(hole_end_w > static_cast<size_t>(succ));
        if constexpr (A::bits < sizeof(size_t) * 8) {
          constexpr auto address_space_end_w = size_t{1} << A::bits;
          detail::assert_that(hole_end_w <= address_space_end_w);
        }
      }
    }

    auto hole_size_w = hole_end_w - hole_start_w;
    if (hole_size_w >= min_hole_size) {
      detail::assert_that(hole_size_w <= request_size_type_max);
      auto hole_size = static_cast<size_type>(hole_size_w);
      assert_large_hole_pages(hole_start, hole_size);
      init_hole(hole_start, hole_size);
      tree_.insert(hole_start);
      addr_tree_.insert(hole_start);
      return true;
    }
    return false;
  }

  void deallocate_large(byte* data, size_type len,
                        bool debug_already_recorded = false) noexcept {
    detail::assert_that(len > 0);
    auto offset = static_cast<size_type>(data - base_);
    auto end_w = static_cast<size_t>(offset) + static_cast<size_t>(len);
    detail::assert_that(end_w > static_cast<size_t>(offset));
#if OGI_CHAIN_ALLOCATOR_DEBUG
    if (!debug_already_recorded) debug_record_deallocate(offset, len);
#else
    (void)debug_already_recorded;
#endif
    OGI_POISON(data, len);
    auto first = offset >> pg_shift;
    auto last = static_cast<size_type>((end_w - 1) >> pg_shift);

    subtract_used(offset, len);
    auto represented = insert_large_hole_coalescing(offset, len);
    if (!represented && sub_min_bin_can_store(offset, len))
      link_sub_min_bin_record(offset, len);

    for (auto p = first; p <= last; ++p) {
      if (counters_[p] == 0) reclaim_page(static_cast<page_t>(p));
    }
  }

  bool slab_free_list_contains(page_t page, size_type slot_offset,
                               size_t slot_size) const noexcept {
    auto& info = page_infos_[static_cast<size_t>(page)];
    detail::assert_that(info.kind == page_kind::slab_page);
    detail::assert_that(slot_size > 0);

    auto cur = info.free_head;
    auto max_slots = static_cast<size_t>(info.usable_end) / slot_size;
    size_t steps = 0;
    while (cur != addr_nil) {
      detail::assert_that(cur < info.usable_end);
      detail::assert_that(static_cast<size_t>(cur) % slot_size == 0);
      detail::assert_that(static_cast<size_t>(cur) <
                          static_cast<size_t>(info.next_uninit));
      if (cur == slot_offset) return true;

      auto global = page_base_offset(page) + cur;
      OGI_UNPOISON(base_ + global, sizeof(size_type));
      cur = *reinterpret_cast<size_type*>(base_ + global);
      detail::assert_that(++steps <= max_slots);
    }
    return false;
  }

  void promote_slab_page(page_t page) noexcept {
    auto page_index = static_cast<size_t>(page);
    detail::assert_that(page_index < num_pages);
    auto& info = page_infos_[page_index];
    detail::assert_that(info.kind == page_kind::slab_page);
    detail::assert_that(counters_[page_index] > 0);

    auto class_index = static_cast<size_t>(info.class_index);
    detail::assert_that(class_index < slab_class_count_value);
    auto slot_size = slab_class_size_at(class_index);
    auto slot_size_st = static_cast<size_type>(slot_size);
    auto free_head = info.free_head;
    auto next_uninit = info.next_uninit;
    auto usable_end = info.usable_end;
    detail::assert_that(slot_size >= min_hole_size);
    detail::assert_that(static_cast<size_t>(usable_end) <= pg_size);
    detail::assert_that(next_uninit <= usable_end);
    detail::assert_that(static_cast<size_t>(next_uninit) % slot_size == 0);
    detail::assert_that(static_cast<size_t>(usable_end) % slot_size == 0);

    unlink_slab_partial_page(page);

    info.kind = page_kind::large_page;
    info.class_index = 0;
    info.prev_partial = nil_page;
    info.next_partial = nil_page;
    init_large_sub_min_bin_heads(info);
    info.usable_end = 0;
    ++promoted_slab_page_count_;

    auto page_base = page_base_offset(page);
    auto cur = free_head;
    auto max_slots = static_cast<size_t>(usable_end) / slot_size;
    size_t steps = 0;
    while (cur != addr_nil) {
      detail::assert_that(cur < usable_end);
      detail::assert_that(static_cast<size_t>(cur) % slot_size == 0);
      detail::assert_that(cur < next_uninit);

      auto global = page_base + cur;
      OGI_UNPOISON(base_ + global, sizeof(size_type));
      auto next = *reinterpret_cast<size_type*>(base_ + global);
      detail::assert_that(next == addr_nil ||
                          (next < usable_end && next < next_uninit &&
                           static_cast<size_t>(next) % slot_size == 0));
      insert_large_hole_coalescing(global, slot_size_st);
      cur = next;
      detail::assert_that(++steps <= max_slots);
    }

    if (next_uninit < usable_end) {
      auto tail = static_cast<size_type>(usable_end - next_uninit);
      if (tail >= min_hole_size)
        insert_large_hole_coalescing(page_base + next_uninit, tail);
    }

    if (static_cast<size_t>(usable_end) < pg_size) {
      auto page_tail =
          static_cast<size_type>(pg_size - static_cast<size_t>(usable_end));
      if (page_tail >= min_hole_size)
        insert_large_hole_coalescing(page_base + usable_end, page_tail);
    }
  }

  void deallocate_slab(byte* data, size_type len) noexcept {
    detail::assert_that(len > 0);
    auto offset = static_cast<size_type>(data - base_);
    auto page = static_cast<page_t>(offset >> pg_shift);
    auto page_index = static_cast<size_t>(page);
    detail::assert_that(page_index < num_pages);
    auto& info = page_infos_[page_index];
    detail::assert_that(info.kind == page_kind::slab_page);

    auto class_index = static_cast<size_t>(info.class_index);
    detail::assert_that(class_index < slab_class_count_value);
    auto slot_size = slab_class_size_at(class_index);
    auto slot_size_st = static_cast<size_type>(slot_size);
    auto page_offset = static_cast<size_type>(offset - page_base_offset(page));
    auto page_offset_w = static_cast<size_t>(page_offset);
    auto len_w = static_cast<size_t>(len);

    detail::assert_that(page_offset_w < static_cast<size_t>(info.usable_end));
    detail::assert_that(len_w <= pg_size - page_offset_w);
    auto slot_start_w = floor_to_multiple(page_offset_w, slot_size);
    auto slot_end_w = slot_start_w + slot_size;
    detail::assert_that(slot_start_w < static_cast<size_t>(info.usable_end));
    detail::assert_that(slot_end_w <= static_cast<size_t>(info.usable_end));
    detail::assert_that(page_offset_w + len_w <= slot_end_w);

    bool whole_slot = len == slot_size_st && page_offset_w == slot_start_w;
    if (!whole_slot) {
      auto slot_start = static_cast<size_type>(slot_start_w);
      detail::assert_that(slot_start < info.next_uninit);
      detail::assert_that(
          !slab_free_list_contains(page, slot_start, slot_size));
#if OGI_CHAIN_ALLOCATOR_DEBUG
      debug_record_deallocate(offset, len);
#endif
      promote_slab_page(page);
      deallocate_large(data, len, true);
      return;
    }

    detail::assert_that(page_offset < info.next_uninit);
#if OGI_CHAIN_ALLOCATOR_DEBUG
    debug_record_deallocate(offset, len);
    debug_validate_counter_sub(page, slot_size_st);
#endif
    detail::assert_that(counters_[page_index] >= slot_size_st);

    bool was_full = !slab_page_has_capacity(page);
    bool will_be_empty = counters_[page_index] == slot_size_st;
    counters_[page_index] =
        static_cast<counter_t>(counters_[page_index] - slot_size_st);

    if (will_be_empty) {
      unlink_slab_partial_page(page);
      clear_page_info(page);
      alloc_->deallocate(page, static_cast<page_t>(1));
      ++reclaimed_page_count_;
      return;
    }

    auto global = page_base_offset(page) + page_offset;
    write_slab_free_link(global, slot_size_st, info.free_head);
    info.free_head = page_offset;
    if (was_full) link_slab_partial_page(class_index, page);
  }

  size_t debug_count_slab_free_slots(page_t page,
                                     size_t slot_size) const noexcept {
    auto& info = page_infos_[static_cast<size_t>(page)];
    detail::assert_that(info.kind == page_kind::slab_page);
    detail::assert_that(slot_size > 0);
    detail::assert_that(static_cast<size_t>(info.usable_end) % slot_size == 0);

    auto cur = info.free_head;
    auto max_slots = static_cast<size_t>(info.usable_end) / slot_size;
    size_t count = 0;
    while (cur != addr_nil) {
      detail::assert_that(cur < info.usable_end);
      detail::assert_that(static_cast<size_t>(cur) % slot_size == 0);
      detail::assert_that(cur < info.next_uninit);
      auto global = page_base_offset(page) + cur;
      OGI_UNPOISON(base_ + global, sizeof(size_type));
      cur = *reinterpret_cast<size_type*>(base_ + global);
      detail::assert_that(++count <= max_slots);
    }
    return count;
  }

  bool debug_size_tree_node_less(size_type lhs, size_type rhs) const noexcept {
    auto lhs_key = key_of(lhs);
    auto rhs_key = key_of(rhs);
    return lhs_key < rhs_key || (lhs_key == rhs_key && lhs < rhs);
  }

  bool debug_addr_tree_contains_exact(size_type target,
                                      size_type size) const noexcept {
    auto cur = addr_tree_.root();
    while (cur != addr_nil) {
      if (cur == target) return key_of(cur) == size;
      auto* node = reinterpret_cast<free_node*>(base_ + cur);
      cur = target < cur ? node->addr_left : node->addr_right;
    }
    return false;
  }

  bool debug_size_tree_contains_exact(size_type target,
                                      size_type size) const noexcept {
    auto cur = tree_.root();
    while (cur != nil) {
      auto cur_size = key_of(cur);
      if (cur == target && cur_size == size) return true;
      auto* node = reinterpret_cast<free_node*>(base_ + cur);
      if (size < cur_size || (size == cur_size && target < cur))
        cur = node->left;
      else
        cur = node->right;
    }
    return false;
  }

  size_t debug_validate_size_tree_node(size_type idx) const noexcept {
    if (idx == nil) return 0;
    auto page = static_cast<size_t>(idx >> pg_shift);
    detail::assert_that(page < num_pages);
    auto sz = key_of(idx);
    detail::assert_that(sz >= min_hole_size);
    assert_large_hole_pages(idx, sz);
    detail::assert_that(debug_addr_tree_contains_exact(idx, sz));

    auto* node = reinterpret_cast<free_node*>(base_ + idx);
    if (node->left != nil) {
      detail::assert_that(debug_size_tree_node_less(node->left, idx));
    }
    if (node->right != nil) {
      detail::assert_that(debug_size_tree_node_less(idx, node->right));
    }
    return size_t{1} + debug_validate_size_tree_node(node->left) +
           debug_validate_size_tree_node(node->right);
  }

  size_t debug_validate_addr_tree_node(size_type idx) const noexcept {
    if (idx == addr_nil) return 0;
    auto page = static_cast<size_t>(idx >> pg_shift);
    detail::assert_that(page < num_pages);
    auto sz = key_of(idx);
    detail::assert_that(sz >= min_hole_size);
    assert_large_hole_pages(idx, sz);
    detail::assert_that(debug_size_tree_contains_exact(idx, sz));

    auto* node = reinterpret_cast<free_node*>(base_ + idx);
    if (node->addr_left != addr_nil) {
      detail::assert_that(node->addr_left < idx);
    }
    if (node->addr_right != addr_nil) {
      detail::assert_that(idx < node->addr_right);
    }
    return size_t{1} + debug_validate_addr_tree_node(node->addr_left) +
           debug_validate_addr_tree_node(node->addr_right);
  }

  static constexpr size_t stats_address_space_size() noexcept {
    if constexpr (A::bits < sizeof(size_t) * 8)
      return size_t{1} << A::bits;
    else
      return ~size_t{0};
  }

  static constexpr size_t debug_free_hole_node_limit() noexcept {
    return stats_address_space_size() / min_hole_size + size_t{1};
  }

  static size_t debug_checked_add_size(size_t a, size_t b) noexcept {
    size_t out = 0;
    detail::assert_that(checked_add(a, b, out));
    return out;
  }

  static size_t debug_checked_mul_size(size_t a, size_t b) noexcept {
    size_t out = 0;
    detail::assert_that(checked_mul(a, b, out));
    return out;
  }

  struct debug_free_hole_shape {
    size_t count;
    size_t bytes;
    size_t largest_bytes;
  };

  size_type debug_addr_tree_lower_bound_bounded(
      size_type key, size_t node_limit) const noexcept {
    auto best = addr_nil;
    auto cur = addr_tree_.root();
    size_t steps = 0;
    while (cur != addr_nil) {
      detail::assert_that(++steps <= node_limit);
      auto page = static_cast<size_t>(cur >> pg_shift);
      detail::assert_that(page < num_pages);
      auto sz = key_of(cur);
      detail::assert_that(sz >= min_hole_size);
      assert_large_hole_pages(cur, sz);
      auto* node = reinterpret_cast<free_node*>(base_ + cur);
      if (cur >= key) {
        best = cur;
        cur = node->addr_left;
      } else {
        cur = node->addr_right;
      }
    }
    return best;
  }

  debug_free_hole_shape debug_compute_free_hole_shape() const noexcept {
    debug_free_hole_shape shape{0, 0, 0};
    auto node_limit = debug_free_hole_node_limit();
    auto idx = debug_addr_tree_lower_bound_bounded(size_type{0}, node_limit);
    size_t steps = 0;
    while (idx != addr_nil) {
      detail::assert_that(++steps <= node_limit);
      auto page = static_cast<size_t>(idx >> pg_shift);
      detail::assert_that(page < num_pages);
      auto sz = key_of(idx);
      detail::assert_that(sz >= min_hole_size);
      assert_large_hole_pages(idx, sz);

      auto sz_w = static_cast<size_t>(sz);
      shape.count = debug_checked_add_size(shape.count, size_t{1});
      shape.bytes = debug_checked_add_size(shape.bytes, sz_w);
      if (sz_w > shape.largest_bytes) shape.largest_bytes = sz_w;

      size_t hole_end_w = 0;
      detail::assert_that(
          checked_add(static_cast<size_t>(idx), sz_w, hole_end_w));
      detail::assert_that(hole_end_w > static_cast<size_t>(idx));
      if constexpr (A::bits < sizeof(size_t) * 8)
        detail::assert_that(hole_end_w <= stats_address_space_size());
      if (hole_end_w > request_size_type_max) break;
      auto next = debug_addr_tree_lower_bound_bounded(
          static_cast<size_type>(hole_end_w), node_limit);
      if (next != addr_nil) detail::assert_that(next > idx);
      idx = next;
    }
    return shape;
  }

  size_t debug_count_addr_tree_nodes(size_type idx) const noexcept {
    if (idx == addr_nil) return 0;
    auto* node = reinterpret_cast<free_node*>(base_ + idx);
    return size_t{1} + debug_count_addr_tree_nodes(node->addr_left) +
           debug_count_addr_tree_nodes(node->addr_right);
  }

  void debug_count_backing_page_kinds(size_t& active_slab_pages,
                                      size_t& large_pages) const noexcept {
    active_slab_pages = 0;
    large_pages = 0;
    for (size_t i = 0; i < num_pages; ++i) {
      switch (page_infos_[i].kind) {
        case page_kind::empty_page:
          break;
        case page_kind::slab_page:
          active_slab_pages =
              debug_checked_add_size(active_slab_pages, size_t{1});
          break;
        case page_kind::large_page:
          large_pages = debug_checked_add_size(large_pages, size_t{1});
          break;
        default:
          detail::assert_that(false);
      }
    }
  }

  size_t debug_counter_live_actual_bytes() const noexcept {
    size_t bytes = 0;
    for (size_t i = 0; i < num_pages; ++i)
      bytes = debug_checked_add_size(bytes, static_cast<size_t>(counters_[i]));
    return bytes;
  }

  size_t debug_large_page_free_bytes() const noexcept {
    size_t bytes = 0;
    for (size_t i = 0; i < num_pages; ++i) {
      auto& info = page_infos_[i];
      if (info.kind != page_kind::large_page) continue;
      detail::assert_that(info.class_index == 0);
      detail::assert_that(info.prev_partial == nil_page);
      detail::assert_that(info.next_partial == nil_page);
      if constexpr (!sub_min_bin_config_enabled) {
        detail::assert_that(info.free_head == addr_nil);
        detail::assert_that(info.next_uninit == 0);
      }
      detail::assert_that(info.usable_end == 0);
      detail::assert_that(counters_[i] > 0);
      detail::assert_that(counters_[i] <= pg_size);
      bytes = debug_checked_add_size(
          bytes, pg_size - static_cast<size_t>(counters_[i]));
    }
    return bytes;
  }

  size_t debug_sub_min_hole_waste_from_free_holes(
      size_t free_hole_bytes) const noexcept {
    auto large_free = debug_large_page_free_bytes();
    detail::assert_that(large_free >= free_hole_bytes);
    return large_free - free_hole_bytes;
  }

  size_t debug_sub_min_bin_bytes() const noexcept {
    if constexpr (!sub_min_bin_config_enabled) {
      return 0;
    } else {
      size_t bytes = 0;
      for (size_t page = 0; page < num_pages; ++page) {
        auto& info = page_infos_[page];
        if (info.kind != page_kind::large_page) continue;
        auto page_base = page << pg_shift;
        for (size_t class_index = 0; class_index < sub_min_bin_class_count;
             ++class_index) {
          auto cur = sub_min_bin_head(info, class_index);
          size_t steps = 0;
          while (cur != addr_nil) {
            detail::assert_that(static_cast<size_t>(cur) < pg_size);
            auto global =
                static_cast<size_type>(page_base + static_cast<size_t>(cur));
            auto* rec = sub_min_record_at(global);
            detail::assert_that(sub_min_bin_len_recyclable(rec->size));
            detail::assert_that(sub_min_bin_class_index_for_size(
                                    static_cast<size_t>(rec->size)) ==
                                class_index);
            detail::assert_that(static_cast<size_t>(cur) +
                                    static_cast<size_t>(rec->size) <=
                                pg_size);
            bytes =
                debug_checked_add_size(bytes, static_cast<size_t>(rec->size));
            cur = rec->next_offset;
            detail::assert_that(++steps <=
                                pg_size / sub_min_bin_record_bytes + 1);
          }
        }
      }
      return bytes;
    }
  }

  size_t debug_validate_partial_lists() const noexcept {
    size_t reachable = 0;
    if constexpr (slab_class_count_value != 0) {
      for (size_t class_index = 0; class_index < slab_class_count_value;
           ++class_index) {
        auto prev = nil_page;
        auto page = slab_partial_heads_[class_index];
        size_t steps = 0;
        while (page != nil_page) {
          auto page_index = static_cast<size_t>(page);
          detail::assert_that(page_index < num_pages);
          auto& info = page_infos_[page_index];
          detail::assert_that(info.kind == page_kind::slab_page);
          detail::assert_that(static_cast<size_t>(info.class_index) ==
                              class_index);
          detail::assert_that(info.prev_partial == prev);
          detail::assert_that(slab_page_has_capacity(page));
          if (info.next_partial != nil_page) {
            auto next_index = static_cast<size_t>(info.next_partial);
            detail::assert_that(next_index < num_pages);
            detail::assert_that(page_infos_[next_index].prev_partial == page);
          }
          ++reachable;
          prev = page;
          page = info.next_partial;
          detail::assert_that(++steps <= num_pages);
        }
      }
    }
    return reachable;
  }

  size_t debug_validate_sub_min_bin_list(size_t page) const noexcept {
    if constexpr (!sub_min_bin_config_enabled) {
      (void)page;
      return 0;
    } else {
      auto& info = page_infos_[page];
      detail::assert_that(info.kind == page_kind::large_page);
      auto page_base = page << pg_shift;
      size_t count = 0;
      for (size_t class_index = 0; class_index < sub_min_bin_class_count;
           ++class_index) {
        auto cur = sub_min_bin_head(info, class_index);
        size_type prev_size = 0;
        size_t steps = 0;
        while (cur != addr_nil) {
          detail::assert_that(static_cast<size_t>(cur) < pg_size);
          auto global =
              static_cast<size_type>(page_base + static_cast<size_t>(cur));
          auto* rec = sub_min_record_at(global);
          detail::assert_that(sub_min_bin_len_recyclable(rec->size));
          detail::assert_that(sub_min_bin_class_index_for_size(
                                  static_cast<size_t>(rec->size)) ==
                              class_index);
          detail::assert_that(static_cast<size_t>(cur) +
                                  static_cast<size_t>(rec->size) <=
                              pg_size);
          detail::assert_that(steps == 0 || rec->size >= prev_size);
          prev_size = rec->size;
          cur = rec->next_offset;
          ++count;
          detail::assert_that(++steps <=
                              pg_size / sub_min_bin_record_bytes + 1);
        }
      }
      return count;
    }
  }

  size_t debug_validate_page_metadata() const noexcept {
    size_t slab_pages_with_capacity = 0;
    for (size_t p = 0; p < num_pages; ++p) {
      auto& info = page_infos_[p];
      switch (info.kind) {
        case page_kind::empty_page:
          detail::assert_that(counters_[p] == 0);
          detail::assert_that(info.class_index == 0);
          detail::assert_that(info.prev_partial == nil_page);
          detail::assert_that(info.next_partial == nil_page);
          detail::assert_that(info.free_head == addr_nil);
          detail::assert_that(info.next_uninit == 0);
          detail::assert_that(info.usable_end == 0);
          break;
        case page_kind::large_page:
          detail::assert_that(info.class_index == 0);
          detail::assert_that(info.prev_partial == nil_page);
          detail::assert_that(info.next_partial == nil_page);
          if constexpr (sub_min_bin_config_enabled) {
            debug_validate_sub_min_bin_list(p);
          } else {
            detail::assert_that(info.free_head == addr_nil);
            detail::assert_that(info.next_uninit == 0);
          }
          detail::assert_that(info.usable_end == 0);
          detail::assert_that(counters_[p] > 0);
          detail::assert_that(counters_[p] <= pg_size);
          break;
        case page_kind::slab_page: {
          auto class_index = static_cast<size_t>(info.class_index);
          detail::assert_that(class_index < slab_class_count_value);
          auto slot_size = slab_class_size_at(class_index);
          detail::assert_that(slot_size >= min_hole_size);
          detail::assert_that(static_cast<size_t>(info.usable_end) <= pg_size);
          detail::assert_that(
              static_cast<size_t>(info.usable_end) % slot_size == 0);
          detail::assert_that(info.next_uninit <= info.usable_end);
          detail::assert_that(
              static_cast<size_t>(info.next_uninit) % slot_size == 0);
          auto free_slots =
              debug_count_slab_free_slots(static_cast<page_t>(p), slot_size);
          auto handed_slots = static_cast<size_t>(info.next_uninit) / slot_size;
          detail::assert_that(free_slots <= handed_slots);
          auto live_slots = handed_slots - free_slots;
          detail::assert_that(live_slots > 0);
          detail::assert_that(static_cast<size_t>(counters_[p]) ==
                              live_slots * slot_size);
          auto has_capacity = slab_page_has_capacity(static_cast<page_t>(p));
          if (has_capacity) {
            ++slab_pages_with_capacity;
          } else {
            detail::assert_that(info.prev_partial == nil_page);
            detail::assert_that(info.next_partial == nil_page);
            detail::assert_that(slab_partial_heads_[class_index] !=
                                static_cast<page_t>(p));
          }
          break;
        }
        default:
          detail::assert_that(false);
      }
    }
    return slab_pages_with_capacity;
  }

 public:
  static constexpr size_t metadata_size =
      align_up_size(metadata_end_before_final_align, metadata_alignment);

  static constexpr bool debug_slab_enabled() noexcept {
    return slab_config_enabled;
  }

  static constexpr size_t debug_slab_slot_alignment() noexcept {
    return slab_slot_alignment;
  }

  static constexpr size_t debug_slab_min_slot_bytes() noexcept {
    return slab_min_slot_bytes();
  }

  static constexpr size_t debug_slab_class_count() noexcept {
    return slab_class_count_value;
  }

  static constexpr size_t debug_slab_class_size(size_t index) noexcept {
    return index < slab_class_count_value ? slab_class_size_at(index) : 0;
  }

  static constexpr size_t debug_slab_class_index_for(size_t bytes) noexcept {
    return slab_class_index_for_request(bytes);
  }

  static constexpr size_t debug_slab_max_slot_bytes() noexcept {
    return slab_max_slot_bytes();
  }

  static constexpr bool debug_sub_min_bin_enabled() noexcept {
    return sub_min_bin_config_enabled;
  }

  static constexpr size_t debug_sub_min_bin_record_bytes() noexcept {
    return sub_min_bin_record_bytes;
  }

  static constexpr size_t debug_floor_to_multiple(size_t v,
                                                  size_t multiple) noexcept {
    return floor_to_multiple(v, multiple);
  }

  static constexpr size_t debug_ceil_to_multiple(size_t v,
                                                 size_t multiple) noexcept {
    return ceil_to_multiple(v, multiple);
  }

  size_t debug_active_slab_pages() const noexcept {
    size_t active_slab_pages = 0;
    size_t large_pages = 0;
    debug_count_backing_page_kinds(active_slab_pages, large_pages);
    (void)large_pages;
    return active_slab_pages;
  }

  size_t debug_promoted_slab_pages() const noexcept {
    return promoted_slab_page_count_;
  }

  size_t debug_large_page_count() const noexcept {
    size_t active_slab_pages = 0;
    size_t large_pages = 0;
    debug_count_backing_page_kinds(active_slab_pages, large_pages);
    (void)active_slab_pages;
    return large_pages;
  }

  size_t debug_free_hole_count() const noexcept {
    return debug_compute_free_hole_shape().count;
  }

  size_t debug_reclaimed_page_count() const noexcept {
    return reclaimed_page_count_;
  }

  static constexpr size_t debug_interval_capacity_limit() noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
    return debug_interval_capacity;
#else
    return 0;
#endif
  }

  size_t debug_current_live_actual_bytes() const noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
    return static_cast<size_t>(debug_->current_live_actual_bytes);
#else
    return debug_counter_live_actual_bytes();
#endif
  }

  size_t debug_current_live_requested_bytes() const noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
    detail::assert_that(debug_->current_live_actual_bytes >=
                        debug_->current_live_slack_estimate);
    return static_cast<size_t>(debug_->current_live_actual_bytes -
                               debug_->current_live_slack_estimate);
#else
    return 0;
#endif
  }

  size_t debug_total_requested_bytes() const noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
    return static_cast<size_t>(debug_->total_requested_bytes);
#else
    return 0;
#endif
  }

  size_t debug_total_actual_bytes() const noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
    return static_cast<size_t>(debug_->total_actual_bytes);
#else
    return 0;
#endif
  }

  size_t debug_total_trimmed_bytes() const noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
    return static_cast<size_t>(debug_->total_trimmed_bytes);
#else
    return 0;
#endif
  }

  size_t debug_current_live_slack_estimate() const noexcept {
#if OGI_CHAIN_ALLOCATOR_DEBUG
    return static_cast<size_t>(debug_->current_live_slack_estimate);
#else
    return 0;
#endif
  }

  debug_memory_stats debug_memory_stats_snapshot() const noexcept {
    debug_memory_stats out{};
    out.current_live_requested_bytes = debug_current_live_requested_bytes();
    out.current_live_actual_bytes = debug_current_live_actual_bytes();
    out.current_live_slack_estimate = debug_current_live_slack_estimate();
    out.total_requested_bytes = debug_total_requested_bytes();
    out.total_actual_bytes = debug_total_actual_bytes();
    out.total_trimmed_bytes = debug_total_trimmed_bytes();

    size_t active_slab_pages = 0;
    size_t large_pages = 0;
    debug_count_backing_page_kinds(active_slab_pages, large_pages);
    out.active_slab_pages = active_slab_pages;
    out.promoted_slab_pages = promoted_slab_page_count_;
    out.large_page_count = large_pages;
    out.backing_live_page_count =
        debug_checked_add_size(active_slab_pages, large_pages);
    out.backing_live_page_bytes =
        debug_checked_mul_size(out.backing_live_page_count, pg_size);

    auto holes = debug_compute_free_hole_shape();
    out.free_hole_count = holes.count;
    out.free_hole_bytes = holes.bytes;
    out.largest_free_hole_bytes = holes.largest_bytes;
    out.sub_min_hole_waste_estimate =
        debug_sub_min_hole_waste_from_free_holes(holes.bytes);
    out.reclaimed_sub_min_bytes = reclaimed_sub_min_bytes_;
    auto binned_sub_min_bytes = debug_sub_min_bin_bytes();
    detail::assert_that(out.sub_min_hole_waste_estimate >=
                        binned_sub_min_bytes);
    out.unrecyclable_sub_min_hole_bytes =
        out.sub_min_hole_waste_estimate - binned_sub_min_bytes;
    out.reclaimed_page_count = reclaimed_page_count_;
    return out;
  }

  bool debug_validate_state() const noexcept {
    auto reachable_partial_pages = debug_validate_partial_lists();
    auto capacity_slab_pages = debug_validate_page_metadata();
    auto size_tree_nodes = debug_validate_size_tree_node(tree_.root());
    auto addr_tree_nodes = debug_validate_addr_tree_node(addr_tree_.root());
    detail::assert_that(reachable_partial_pages == capacity_slab_pages);
    detail::assert_that(size_tree_nodes == addr_tree_nodes);
    return true;
  }

  explicit chain_allocator(A& alloc, char* metadata) noexcept
      : alloc_{&alloc},
        base_{alloc.base()},
        counters_{reinterpret_cast<counter_t*>(metadata)},
        page_infos_{
            reinterpret_cast<page_info*>(metadata + page_info_metadata_offset)},
#if OGI_CHAIN_ALLOCATOR_DEBUG
        debug_{reinterpret_cast<debug_state*>(metadata +
                                              debug_state_metadata_offset)},
        debug_intervals_{reinterpret_cast<debug_interval*>(
            metadata + debug_intervals_metadata_offset)},
#endif
        slab_partial_heads_{},
        promoted_slab_page_count_{0},
        reclaimed_page_count_{0},
        reclaimed_sub_min_bytes_{0},
        routing_stats_{},
        tree_{node_view{alloc.base()}},
        addr_tree_{addr_node_view{alloc.base()}} {
    detail::assert_that(metadata != nullptr);
    detail::assert_that(
        reinterpret_cast<uintptr_t>(metadata) % metadata_alignment == 0);
    memset(metadata, 0, metadata_size);
    for (size_t p = 0; p < num_pages; ++p)
      clear_page_info(static_cast<page_t>(p));
    for (size_t i = 0; i < slab_class_storage_count; ++i)
      slab_partial_heads_[i] = nil_page;
  }

  chain_allocator(const chain_allocator&) = delete;
  chain_allocator& operator=(const chain_allocator&) = delete;

  routing_statistics routing_statistics_snapshot() const noexcept {
    return routing_stats_;
  }

  // Conservative O(1) alias prefilter for containers using this allocator.
  // The backing extent is fixed by the page allocator's Bits parameter.
  bool backing_may_overlap(const void* pointer, size_t bytes) const noexcept {
    if (bytes == 0 || pointer == nullptr) return false;
    auto first = reinterpret_cast<uintptr_t>(pointer);
    if (bytes > UINTPTR_MAX - first) return true;
    auto last = first + bytes;
    auto backing_first = reinterpret_cast<uintptr_t>(base_);
    if constexpr (A::bits >= sizeof(size_t) * 8) {
      return true;
    } else {
      constexpr size_t backing_bytes = size_t{1} << A::bits;
      if (backing_bytes > UINTPTR_MAX - backing_first) return true;
      auto backing_last = backing_first + backing_bytes;
      return first < backing_last && backing_first < last;
    }
  }

  // Fallible single allocation.  The returned source makes any allowed
  // slab-to-extent fallback visible to the caller.  Requests outside the slab
  // size-class domain are rejected under slab_only.
  allocation_attempt try_allocate(
      size_type min_bytes,
      chain_allocation_policy policy = default_routing_policy) noexcept {
    record_route_request(policy);
    bool slab_eligible =
        slab_config_enabled &&
        static_cast<size_t>(min_bytes) <= slab_max_slot_bytes();
    if (slab_eligible) {
      segment out{nullptr, 0};
      if (try_allocate_slab(min_bytes, out)) {
        record_route_success(chain_allocation_source::slab, false);
        return {out, chain_allocation_status::success,
                chain_allocation_source::slab};
      }
      if (policy == chain_allocation_policy::slab_only) {
        record_route_exhaustion(policy);
        return {{nullptr, 0},
                chain_allocation_status::exhausted,
                chain_allocation_source::none};
      }
      if (try_allocate_large(min_bytes, out)) {
        record_route_success(chain_allocation_source::extent, true);
        return {out, chain_allocation_status::success,
                chain_allocation_source::extent};
      }
      record_route_exhaustion(policy);
      return {{nullptr, 0},
              chain_allocation_status::exhausted,
              chain_allocation_source::none};
    }

    if (policy == chain_allocation_policy::slab_only) {
      record_route_exhaustion(policy);
      return {{nullptr, 0},
              chain_allocation_status::exhausted,
              chain_allocation_source::none};
    }

    segment out{nullptr, 0};
    if (try_allocate_large(min_bytes, out)) {
      record_route_success(chain_allocation_source::extent, false);
      return {out, chain_allocation_status::success,
              chain_allocation_source::extent};
    }
    record_route_exhaustion(policy);
    return {{nullptr, 0},
            chain_allocation_status::exhausted,
            chain_allocation_source::none};
  }

  // Allocate at least min_bytes.  Returns the full hole, slab slot, or
  // page span — the caller may receive more than requested and can deallocate
  // the excess.  The default explicitly permits slab-to-extent fallback.
  // Traps only after the same typed routing path reports exhaustion.
  segment allocate(size_type min_bytes) noexcept {
    return allocate(min_bytes, default_routing_policy);
  }

  segment allocate(size_type min_bytes,
                   chain_allocation_policy policy) noexcept {
    auto attempt = try_allocate(min_bytes, policy);
    detail::assert_that(attempt.status == chain_allocation_status::success);
    return attempt.memory;
  }

  // Typed scatter allocation.  On return `bytes` is the unfulfilled
  // remainder.  A partial extent result reports exhausted while preserving the
  // successfully transferred segments.  Small requests obey the same route
  // policy as try_allocate().
  scatter_allocation_attempt try_allocate_scatter(
      size_type& bytes, segment* out, size_t max_segs,
      chain_allocation_policy policy = default_routing_policy) noexcept {
    record_route_request(policy);
    if (bytes == 0)
      return {0, chain_allocation_status::success,
              chain_allocation_source::none};
    if (max_segs == 0) {
      record_route_exhaustion(policy);
      return {0, chain_allocation_status::exhausted,
              chain_allocation_source::none};
    }
    detail::assert_that(out != nullptr);

    bool slab_eligible = slab_config_enabled &&
                         static_cast<size_t>(bytes) <= slab_max_slot_bytes();
    bool slab_to_extent_fallback = false;
    if (slab_eligible) {
      segment seg{nullptr, 0};
      if (try_allocate_slab(bytes, seg)) {
        out[0] = seg;
        bytes = 0;
        record_route_success(chain_allocation_source::slab, false);
        return {1, chain_allocation_status::success,
                chain_allocation_source::slab};
      }
      if (policy == chain_allocation_policy::slab_only) {
        record_route_exhaustion(policy);
        return {0, chain_allocation_status::exhausted,
                chain_allocation_source::none};
      }
      slab_to_extent_fallback = true;
    } else if (policy == chain_allocation_policy::slab_only) {
      record_route_exhaustion(policy);
      return {0, chain_allocation_status::exhausted,
              chain_allocation_source::none};
    }

    size_t filled = 0;
    auto remaining = bytes;

    while (remaining > 0 && filled < max_segs) {
      auto idx = tree_.lower_bound(remaining);
      if (idx != nil) {
        out[filled++] = allocate_large_hole(idx, remaining);
        remaining = 0;
        break;
      }
      idx = tree_.max();
      if (idx == nil) {
        if constexpr (sub_min_bin_config_enabled) {
          if (static_cast<size_t>(remaining) < min_hole_size) {
            segment seg{nullptr, 0};
            if (try_allocate_sub_min_bin(remaining, seg)) {
              out[filled++] = seg;
              remaining = 0;
            }
          }
        }
        break;
      }
      auto sz = key_of(idx);
      out[filled++] = allocate_large_hole(idx, sz);
      remaining -= sz;
    }

    while (remaining > 0 && filled < max_segs) {
      size_t pages = capped_page_count_for_request(remaining);
      auto page = alloc_->allocate(static_cast<page_t>(pages));
      if (page == nil_page) {
        page = alloc_->allocate(static_cast<page_t>(1));
        if (page == nil_page) break;
        pages = 1;
      }
      mark_large_pages(page, pages);
      auto offset = page_base_offset(page);
      auto total = static_cast<size_type>(pages << pg_shift);
      mark_live(offset, total);
      add_used(offset, total);
#if OGI_CHAIN_ALLOCATOR_DEBUG
      debug_record_allocate(offset, total,
                            remaining < total ? remaining : total);
#endif
      out[filled++] = {base_ + offset, total};
      remaining = remaining > total ? remaining - total : 0;
    }

    bytes = remaining;
    if (filled != 0)
      record_route_success(chain_allocation_source::extent,
                           slab_to_extent_fallback);
    auto status = remaining == 0 ? chain_allocation_status::success
                                 : chain_allocation_status::exhausted;
    if (status == chain_allocation_status::exhausted)
      record_route_exhaustion(policy);
    return {filled, status,
            filled == 0 ? chain_allocation_source::none
                        : chain_allocation_source::extent};
  }

  // Compatibility count-returning scatter surface.  Policy-sensitive callers
  // should use try_allocate_scatter() so exhaustion and the selected route are
  // explicit.
  size_t allocate(size_type& bytes, segment* out, size_t max_segs) noexcept {
    return try_allocate_scatter(bytes, out, max_segs, default_routing_policy)
        .segment_count;
  }

  size_t allocate(size_type& bytes, segment* out, size_t max_segs,
                  chain_allocation_policy policy) noexcept {
    return try_allocate_scatter(bytes, out, max_segs, policy).segment_count;
  }

  // Free a segment.  Adjacent free holes are coalesced.  By default,
  // segments that remain smaller than min_hole_size after coalescing are
  // recovered only when their entire page is reclaimed; the opt-in sub-min
  // bin can recycle the representable subset of those tiny holes.
  void deallocate(byte* data, size_type len) noexcept {
    detail::assert_that(len > 0);
    auto offset = static_cast<size_type>(data - base_);
    auto page = static_cast<size_t>(offset >> pg_shift);
    detail::assert_that(page < num_pages);
    if constexpr (slab_config_enabled) {
      if (page_infos_[page].kind == page_kind::slab_page) {
        deallocate_slab(data, len);
        return;
      }
    }
    deallocate_large(data, len);
  }
};

}  // namespace ogi
