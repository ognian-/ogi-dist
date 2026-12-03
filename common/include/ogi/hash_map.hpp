#pragma once

#include <ogi/comparison.hpp>
#include <ogi/hash.hpp>
#include <ogi/memory.hpp>
#include <ogi/new.hpp>
#include <ogi/optional.hpp>
#include <ogi/pair.hpp>
#include <ogi/resource.hpp>
#include <ogi/sanitizer.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// The `hash<T>` trait and `Hashable` concept live in <ogi/hash.hpp>
// and are picked up via the include above.  They used to be defined
// inline here; FRICTION #16 moved them out so user-side containers
// and standalone callers can share the same specializations without
// pulling in the full hash_map header.

// ── hash_map ─────────────────────────────────────────────────────────
//
// Open-addressing hash table backed directly by page_allocator.
// When Key == Value (default), operates as a hash_set.

namespace detail {

struct hash_set_tag {};

template <class Key, class Entry>
struct hash_map_key {
  static const Key& get(const Entry& e) noexcept { return e.first; }
};

template <class Key>
struct hash_map_key<Key, Key> {
  static const Key& get(const Key& e) noexcept { return e; }
};

}  // namespace detail

template <class Key, class Value = detail::hash_set_tag,
          PageAllocator Alloc = page_allocator<32, 14>>
  requires Hashable<Key>
class hash_map {
 public:
  using key_type = Key;
  using value_type =
      conditional_t<is_same_v<Value, detail::hash_set_tag>, Key, Value>;
  using allocator_t = Alloc;
  using page_t = typename Alloc::page_t;

  static constexpr bool is_set = is_same_v<Value, detail::hash_set_tag>;
  using entry_t = conditional_t<is_set, Key, pair<const Key, Value>>;

  class iterator;
  class const_iterator;

 private:
  using key_of = detail::hash_map_key<Key, entry_t>;

  static constexpr uint8_t ctrl_empty = 0x80;
  static constexpr uint8_t ctrl_deleted = 0xFE;
  static constexpr size_t initial_cap = 16;

  Alloc* alloc_;
  uint8_t* ctrl_;
  entry_t* entries_;
  size_t size_;
  size_t capacity_;
  size_t tombstones_;
  size_t alloc_bytes_;
  bool growth_allowed_;
#if OGI_CONTAINER_OBSERVABILITY
  mutable size_t probe_step_count_{};
#endif

  // ── hash helpers ────────────────────────────────────────────────────

  struct hash_result {
    uint64_t value;
    size_t index;
    uint8_t fingerprint;
  };

  static constexpr uint64_t finalize_hash(uint64_t value) noexcept {
    if constexpr (hash_is_avalanching<Key>::value)
      return value;
    else
      return detail::splitmix64(value);
  }

  hash_result derive_hash(uint64_t value) const noexcept {
    return {value, static_cast<size_t>(value) & (capacity_ - 1),
            static_cast<uint8_t>((value >> 57) & 0x7F)};
  }

  hash_result compute_hash(const Key& key) const noexcept {
    return derive_hash(finalize_hash(hash<Key>{}(key)));
  }

  // ── page management ─────────────────────────────────────────────────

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

  static constexpr bool checked_align_up(size_t value, size_t alignment,
                                         size_t& out) noexcept {
    auto mask = alignment - 1;
    if (value > ~size_t{0} - mask) return false;
    out = (value + mask) & ~mask;
    return true;
  }

  static constexpr expected<size_t, resource_errc> try_bytes_for(
      size_t cap) noexcept {
    size_t ctrl_padded{};
    size_t entry_bytes{};
    size_t total{};
    if (!checked_align_up(cap, alignof(entry_t), ctrl_padded) ||
        !checked_mul(cap, sizeof(entry_t), entry_bytes) ||
        !checked_add(ctrl_padded, entry_bytes, total))
      return unexpected{resource_errc::arithmetic_overflow};
    return total;
  }

  static constexpr expected<size_t, resource_errc> try_page_rounded_bytes_for(
      size_t cap) noexcept {
    auto bytes = try_bytes_for(cap);
    if (!bytes) return unexpected{bytes.error()};
    size_t rounded{};
    if (!checked_align_up(*bytes, Alloc::page_size, rounded))
      return unexpected{resource_errc::arithmetic_overflow};
    return rounded;
  }

  static constexpr expected<size_t, resource_errc> capacity_for_entries(
      size_t entries) noexcept {
    if (entries == 0) return size_t{0};
    size_t scaled{};
    size_t rounded{};
    if (!checked_mul(entries, size_t{4}, scaled) ||
        !checked_add(scaled, size_t{2}, rounded))
      return unexpected{resource_errc::arithmetic_overflow};
    auto needed = rounded / 3;
    size_t cap = initial_cap;
    while (cap < needed) {
      if (cap > ~size_t{0} / 2)
        return unexpected{resource_errc::arithmetic_overflow};
      cap *= 2;
    }
    auto bytes = try_bytes_for(cap);
    if (!bytes) return unexpected{bytes.error()};
    return cap;
  }

  struct table_storage {
    uint8_t* ctrl{};
    entry_t* entries{};
    size_t alloc_bytes{};
  };

  expected<table_storage, resource_errc> try_allocate_table(
      size_t new_cap) noexcept {
    auto bytes = try_bytes_for(new_cap);
    if (!bytes) return unexpected{bytes.error()};
    auto mem = alloc_->template alloc_typed<byte>(*bytes);
    if (!mem.data) return unexpected{resource_errc::capacity_exhausted};

    auto* new_ctrl = reinterpret_cast<uint8_t*>(mem.data);
    memset(new_ctrl, ctrl_empty, new_cap);
    size_t ctrl_padded{};
    bool aligned = checked_align_up(new_cap, alignof(entry_t), ctrl_padded);
    detail::assert_that(aligned);
    auto* new_entries = reinterpret_cast<entry_t*>(mem.data + ctrl_padded);
    OGI_POISON(new_entries, new_cap * sizeof(entry_t));
    return table_storage{new_ctrl, new_entries, static_cast<size_t>(mem.count)};
  }

  void deallocate_table() noexcept {
    if (!ctrl_) return;
    destroy_live_entries();
    OGI_POISON(entries_, capacity_ * sizeof(entry_t));
    alloc_->deallocate(ctrl_, alloc_bytes_);
    ctrl_ = nullptr;
    entries_ = nullptr;
    capacity_ = 0;
    alloc_bytes_ = 0;
  }

  void destroy_slot(size_t i) noexcept {
    if constexpr (!is_trivially_destructible_v<entry_t>) {
      entries_[i].~entry_t();
    }
    OGI_POISON(entries_ + i, sizeof(entry_t));
  }

  void destroy_live_entries() noexcept {
    for (size_t i = 0; i < capacity_; ++i) {
      if (ctrl_[i] < 0x80) destroy_slot(i);
    }
  }

  // ── growth ──────────────────────────────────────────────────────────

  bool needs_rehash() const noexcept {
    if (capacity_ == 0) return true;
    size_t occupied{};
    size_t occupied_scaled{};
    size_t capacity_scaled{};
    if (!checked_add(size_, tombstones_, occupied) ||
        !checked_mul(occupied, size_t{4}, occupied_scaled) ||
        !checked_mul(capacity_, size_t{3}, capacity_scaled))
      return true;
    return occupied_scaled >= capacity_scaled;
  }

  expected<size_t, resource_errc> grow_capacity() const noexcept {
    if (capacity_ == 0) return initial_cap;
    if (capacity_ > ~size_t{0} / 2)
      return unexpected{resource_errc::arithmetic_overflow};
    auto next = capacity_ * 2;
    auto bytes = try_bytes_for(next);
    if (!bytes) return unexpected{bytes.error()};
    return next;
  }

  expected<void, resource_errc> try_rehash(size_t new_cap) noexcept {
    if (new_cap < initial_cap || (new_cap & (new_cap - 1)) != 0)
      return unexpected{resource_errc::policy_mismatch};
    auto storage = try_allocate_table(new_cap);
    if (!storage) return unexpected{storage.error()};

    auto old_ctrl = ctrl_;
    auto old_entries = entries_;
    auto old_cap = capacity_;
    auto old_bytes = alloc_bytes_;

    for (size_t i = 0; i < old_cap; ++i) {
      if (old_ctrl[i] >= 0x80) continue;
      uint64_t hash_value =
          finalize_hash(hash<Key>{}(key_of::get(old_entries[i])));
      auto idx = static_cast<size_t>(hash_value) & (new_cap - 1);
      auto fp = static_cast<uint8_t>((hash_value >> 57) & 0x7F);
      size_t mask = new_cap - 1;
      size_t pos = idx;
      while (storage->ctrl[pos] != ctrl_empty) pos = (pos + 1) & mask;

      OGI_UNPOISON(storage->entries + pos, sizeof(entry_t));
      ::new (&storage->entries[pos]) entry_t{ogi::move(old_entries[i])};
      if constexpr (!is_trivially_destructible_v<entry_t>) {
        old_entries[i].~entry_t();
      }
      OGI_POISON(old_entries + i, sizeof(entry_t));
      storage->ctrl[pos] = fp;
    }

    ctrl_ = storage->ctrl;
    entries_ = storage->entries;
    capacity_ = new_cap;
    tombstones_ = 0;
    alloc_bytes_ = storage->alloc_bytes;
    if (old_ctrl) {
      OGI_POISON(old_entries, old_cap * sizeof(entry_t));
      alloc_->deallocate(old_ctrl, old_bytes);
    }
    return {};
  }

  void rehash_or_trap(size_t new_cap) noexcept {
    auto result = try_rehash(new_cap);
    detail::assert_that(result.has_value());
  }

  // ── probing core ────────────────────────────────────────────────────

  optional<size_t> find_slot(const Key& key, size_t hash_index,
                             uint8_t fp) const noexcept {
    auto [pos, found] = probe(key, hash_index, fp);
    return found ? optional<size_t>{pos} : nullopt;
  }

  // Single-pass probe: finds existing key or the best insertion slot.
  // Returns {slot, true} if the key was found, {slot, false} if not.
  // When not found, slot is the first tombstone encountered during the
  // probe, or the terminating empty slot if no tombstone was seen.
  pair<size_t, bool> probe(const Key& key, size_t hash_index,
                           uint8_t fp) const noexcept {
    size_t mask = capacity_ - 1;
    optional<size_t> first_del;

    for (size_t i = 0;; ++i) {
#if OGI_CONTAINER_OBSERVABILITY
      ++probe_step_count_;
#endif
      size_t pos = (hash_index + i) & mask;
      uint8_t c = ctrl_[pos];
      if (c == ctrl_empty) return {first_del ? *first_del : pos, false};
      if (c == ctrl_deleted) {
        if (!first_del) first_del = pos;
      } else if (c == fp && key_of::get(entries_[pos]) == key) {
        return {pos, true};
      }
    }
  }

  void close_one_tombstone(size_t hole) noexcept {
    detail::assert_that(ctrl_[hole] == ctrl_deleted);
    auto mask = capacity_ - 1;
    auto scan = (hole + 1) & mask;
    while (ctrl_[scan] != ctrl_empty) {
      if (ctrl_[scan] < 0x80) {
        auto home = static_cast<size_t>(finalize_hash(
                        hash<Key>{}(key_of::get(entries_[scan])))) &
                    mask;
        auto hole_distance = (hole - home) & mask;
        auto scan_distance = (scan - home) & mask;
        if (hole_distance < scan_distance) {
          OGI_UNPOISON(entries_ + hole, sizeof(entry_t));
          ::new (&entries_[hole]) entry_t{ogi::move(entries_[scan])};
          if constexpr (!is_trivially_destructible_v<entry_t>)
            entries_[scan].~entry_t();
          OGI_POISON(entries_ + scan, sizeof(entry_t));
          ctrl_[hole] = ctrl_[scan];
          ctrl_[scan] = ctrl_deleted;
          hole = scan;
        }
      }
      scan = (scan + 1) & mask;
    }
    ctrl_[hole] = ctrl_empty;
    detail::assert_that(tombstones_ != 0);
    --tombstones_;
  }

  void rebuild_tombstones_no_grow_impl() noexcept {
    while (tombstones_ != 0) {
      size_t hole = 0;
      while (hole < capacity_ && ctrl_[hole] != ctrl_deleted) ++hole;
      detail::assert_that(hole < capacity_);
      close_one_tombstone(hole);
    }
  }

  struct insertion_slot {
    size_t index{};
    uint8_t fingerprint{};
    bool found{};
  };

  expected<insertion_slot, resource_errc> try_prepare_insertion(
      const Key& key, bool permit_growth) noexcept {
    if (capacity_ == 0) {
      if (!permit_growth || !growth_allowed_)
        return unexpected{resource_errc::capacity_exhausted};
      auto prepared = try_rehash(initial_cap);
      if (!prepared) return unexpected{prepared.error()};
    }

    auto prepared_hash = compute_hash(key);
    auto fp = prepared_hash.fingerprint;
    auto [slot, found] = probe(key, prepared_hash.index, fp);
    if (found) return insertion_slot{slot, fp, true};

    if (needs_rehash() && tombstones_ != 0) {
      rebuild_tombstones_no_grow_impl();
      auto refreshed = probe(key, prepared_hash.index, fp);
      slot = refreshed.first;
      found = refreshed.second;
      if (found) return insertion_slot{slot, fp, true};
    }

    if (needs_rehash()) {
      if (!permit_growth || !growth_allowed_)
        return unexpected{resource_errc::capacity_exhausted};
      auto next = grow_capacity();
      if (!next) return unexpected{next.error()};
      auto grown = try_rehash(*next);
      if (!grown) return unexpected{grown.error()};
      auto refreshed = derive_hash(prepared_hash.value);
      fp = refreshed.fingerprint;
      auto reprobed = probe(key, refreshed.index, fp);
      slot = reprobed.first;
      found = reprobed.second;
    }
    return insertion_slot{slot, fp, found};
  }

 public:
  // ── lifetime ────────────────────────────────────────────────────────

  explicit hash_map(Alloc& alloc) noexcept
      : alloc_{&alloc},
        ctrl_{nullptr},
        entries_{nullptr},
        size_{0},
        capacity_{0},
        tombstones_{0},
        alloc_bytes_{0},
        growth_allowed_{true} {}

  hash_map(hash_map&& o) noexcept
      : alloc_{o.alloc_},
        ctrl_{ogi::exchange(o.ctrl_, nullptr)},
        entries_{ogi::exchange(o.entries_, nullptr)},
        size_{ogi::exchange(o.size_, 0)},
        capacity_{ogi::exchange(o.capacity_, 0)},
        tombstones_{ogi::exchange(o.tombstones_, 0)},
        alloc_bytes_{ogi::exchange(o.alloc_bytes_, size_t{0})},
        growth_allowed_{ogi::exchange(o.growth_allowed_, true)} {}

  hash_map& operator=(hash_map&& o) noexcept {
    if (this != &o) {
      deallocate_table();
      alloc_ = o.alloc_;
      ctrl_ = ogi::exchange(o.ctrl_, nullptr);
      entries_ = ogi::exchange(o.entries_, nullptr);
      size_ = ogi::exchange(o.size_, 0);
      capacity_ = ogi::exchange(o.capacity_, 0);
      tombstones_ = ogi::exchange(o.tombstones_, 0);
      alloc_bytes_ = ogi::exchange(o.alloc_bytes_, size_t{0});
      growth_allowed_ = ogi::exchange(o.growth_allowed_, true);
    }
    return *this;
  }

  hash_map(const hash_map&) = delete;
  hash_map& operator=(const hash_map&) = delete;

  ~hash_map() noexcept { deallocate_table(); }

  // ── capacity ────────────────────────────────────────────────────────

  bool empty() const noexcept { return size_ == 0; }
  size_t size() const noexcept { return size_; }
  size_t capacity() const noexcept { return capacity_; }
  size_t tombstone_count() const noexcept { return tombstones_; }
  bool growth_allowed() const noexcept { return growth_allowed_; }

  size_t debug_probe_step_count() const noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    return probe_step_count_;
#else
    return 0;
#endif
  }

  void debug_reset_probe_step_count() noexcept {
#if OGI_CONTAINER_OBSERVABILITY
    probe_step_count_ = 0;
#endif
  }

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements_for_entries(size_t entries) noexcept {
    auto cap = capacity_for_entries(entries);
    if (!cap) return unexpected{cap.error()};
    if (*cap == 0) return resource_requirements{};
    auto bytes = try_page_rounded_bytes_for(*cap);
    if (!bytes) return unexpected{bytes.error()};
    constexpr size_t required_alignment = Alloc::page_size > alignof(entry_t)
                                              ? Alloc::page_size
                                              : alignof(entry_t);
    return resource_requirements{
        .backing_bytes = *bytes,
        .committed_bytes = *bytes,
        .object_count = *cap,
        .slot_count = entries,
        .alignment = required_alignment,
    };
  }

  // ── reserve ─────────────────────────────────────────────────────────

  [[nodiscard]] expected<void, resource_errc> try_reserve(size_t n) noexcept {
    auto cap = capacity_for_entries(n);
    if (!cap) return unexpected{cap.error()};
    if (*cap <= capacity_) return {};
    if (!growth_allowed_) return unexpected{resource_errc::capacity_exhausted};
    return try_rehash(*cap);
  }

  void reserve_or_trap(size_t n) noexcept {
    auto result = try_reserve(n);
    detail::assert_that(result.has_value());
  }

  void reserve(size_t n) noexcept { reserve_or_trap(n); }

  void seal_capacity() noexcept { growth_allowed_ = false; }

  void allow_growth() noexcept { growth_allowed_ = true; }

  [[nodiscard]] static expected<hash_map, resource_errc> try_fixed(
      Alloc& alloc, size_t maximum_entries) noexcept {
    hash_map result{alloc};
    auto reserved = result.try_reserve(maximum_entries);
    if (!reserved) return unexpected{reserved.error()};
    result.seal_capacity();
    return result;
  }

  void rebuild_tombstones_same_capacity() noexcept {
    if (tombstones_ != 0) rebuild_tombstones_no_grow_impl();
  }

  // ── iterator ────────────────────────────────────────────────────────

  class iterator {
    friend class hash_map;
    uint8_t* ctrl_;
    entry_t* entry_;
    size_t remaining_;

    void skip() noexcept {
      while (remaining_ > 0 && *ctrl_ >= 0x80) {
        ++ctrl_;
        ++entry_;
        --remaining_;
      }
    }

    iterator(uint8_t* c, entry_t* e, size_t r) noexcept
        : ctrl_{c}, entry_{e}, remaining_{r} {
      skip();
    }

   public:
    using reference = conditional_t<is_set, const entry_t&, entry_t&>;
    using pointer = conditional_t<is_set, const entry_t*, entry_t*>;
    reference operator*() const noexcept { return *entry_; }
    pointer operator->() const noexcept { return entry_; }

    iterator& operator++() noexcept {
      ++ctrl_;
      ++entry_;
      --remaining_;
      skip();
      return *this;
    }

    bool operator==(const iterator& o) const noexcept {
      return remaining_ == o.remaining_;
    }
    bool operator!=(const iterator& o) const noexcept {
      return remaining_ != o.remaining_;
    }
  };

  class const_iterator {
    friend class hash_map;
    const uint8_t* ctrl_;
    const entry_t* entry_;
    size_t remaining_;

    void skip() noexcept {
      while (remaining_ > 0 && *ctrl_ >= 0x80) {
        ++ctrl_;
        ++entry_;
        --remaining_;
      }
    }

    const_iterator(const uint8_t* c, const entry_t* e, size_t r) noexcept
        : ctrl_{c}, entry_{e}, remaining_{r} {
      skip();
    }

   public:
    const entry_t& operator*() const noexcept { return *entry_; }
    const entry_t* operator->() const noexcept { return entry_; }

    const_iterator& operator++() noexcept {
      ++ctrl_;
      ++entry_;
      --remaining_;
      skip();
      return *this;
    }

    bool operator==(const const_iterator& o) const noexcept {
      return remaining_ == o.remaining_;
    }
    bool operator!=(const const_iterator& o) const noexcept {
      return remaining_ != o.remaining_;
    }
  };

  iterator begin() noexcept { return {ctrl_, entries_, capacity_}; }
  iterator end() noexcept {
    if (capacity_ == 0) return {nullptr, nullptr, 0};
    return {ctrl_ + capacity_, entries_ + capacity_, 0};
  }
  const_iterator begin() const noexcept { return {ctrl_, entries_, capacity_}; }
  const_iterator end() const noexcept {
    if (capacity_ == 0) return {nullptr, nullptr, 0};
    return {ctrl_ + capacity_, entries_ + capacity_, 0};
  }
  const_iterator cbegin() const noexcept { return begin(); }
  const_iterator cend() const noexcept { return end(); }

  // ── lookup ──────────────────────────────────────────────────────────

  iterator find(const Key& key) noexcept {
    if (capacity_ == 0) return end();
    auto [hash_value, idx, fp] = compute_hash(key);
    (void)hash_value;
    auto pos = find_slot(key, idx, fp);
    if (!pos) return end();
    return {ctrl_ + *pos, entries_ + *pos, capacity_ - *pos};
  }

  const_iterator find(const Key& key) const noexcept {
    if (capacity_ == 0) return end();
    auto [hash_value, idx, fp] = compute_hash(key);
    (void)hash_value;
    auto pos = find_slot(key, idx, fp);
    if (!pos) return end();
    return {ctrl_ + *pos, entries_ + *pos, capacity_ - *pos};
  }

  bool contains(const Key& key) const noexcept {
    if (capacity_ == 0) return false;
    auto [hash_value, idx, fp] = compute_hash(key);
    (void)hash_value;
    return find_slot(key, idx, fp).has_value();
  }

  // ── modifiers (set mode) ────────────────────────────────────────────

  [[nodiscard]] expected<pair<iterator, bool>, resource_errc> try_insert(
      const Key& key)
    requires is_set
  {
    auto admitted = try_prepare_insertion(key, true);
    if (!admitted) return unexpected{admitted.error()};
    auto const slot = admitted->index;
    if (admitted->found)
      return pair<iterator, bool>{
          iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, false};
    if (ctrl_[slot] == ctrl_deleted) --tombstones_;
    OGI_UNPOISON(entries_ + slot, sizeof(entry_t));
    ::new (&entries_[slot]) entry_t{key};
    ctrl_[slot] = admitted->fingerprint;
    ++size_;
    return pair<iterator, bool>{
        iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, true};
  }

  [[nodiscard]] expected<pair<iterator, bool>, resource_errc>
  try_insert_no_grow(const Key& key)
    requires is_set
  {
    auto admitted = try_prepare_insertion(key, false);
    if (!admitted) return unexpected{admitted.error()};
    auto const slot = admitted->index;
    if (admitted->found)
      return pair<iterator, bool>{
          iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, false};
    if (ctrl_[slot] == ctrl_deleted) --tombstones_;
    OGI_UNPOISON(entries_ + slot, sizeof(entry_t));
    ::new (&entries_[slot]) entry_t{key};
    ctrl_[slot] = admitted->fingerprint;
    ++size_;
    return pair<iterator, bool>{
        iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, true};
  }

  pair<iterator, bool> insert_or_trap(const Key& key)
    requires is_set
  {
    auto result = try_insert(key);
    detail::assert_that(result.has_value());
    return ogi::move(*result);
  }

  pair<iterator, bool> insert(const Key& key)
    requires is_set
  {
    return insert_or_trap(key);
  }

  // ── modifiers (map mode) ────────────────────────────────────────────

  [[nodiscard]] expected<pair<iterator, bool>, resource_errc> try_insert(
      const Key& key, const Value& value)
    requires(!is_set)
  {
    auto admitted = try_prepare_insertion(key, true);
    if (!admitted) return unexpected{admitted.error()};
    auto const slot = admitted->index;
    if (admitted->found)
      return pair<iterator, bool>{
          iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, false};
    if (ctrl_[slot] == ctrl_deleted) --tombstones_;
    OGI_UNPOISON(entries_ + slot, sizeof(entry_t));
    ::new (&entries_[slot]) entry_t{key, value};
    ctrl_[slot] = admitted->fingerprint;
    ++size_;
    return pair<iterator, bool>{
        iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, true};
  }

  [[nodiscard]] expected<pair<iterator, bool>, resource_errc>
  try_insert_no_grow(const Key& key, const Value& value)
    requires(!is_set)
  {
    auto admitted = try_prepare_insertion(key, false);
    if (!admitted) return unexpected{admitted.error()};
    auto const slot = admitted->index;
    if (admitted->found)
      return pair<iterator, bool>{
          iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, false};
    if (ctrl_[slot] == ctrl_deleted) --tombstones_;
    OGI_UNPOISON(entries_ + slot, sizeof(entry_t));
    ::new (&entries_[slot]) entry_t{key, value};
    ctrl_[slot] = admitted->fingerprint;
    ++size_;
    return pair<iterator, bool>{
        iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, true};
  }

  pair<iterator, bool> insert_or_trap(const Key& key, const Value& value)
    requires(!is_set)
  {
    auto result = try_insert(key, value);
    detail::assert_that(result.has_value());
    return ogi::move(*result);
  }

  pair<iterator, bool> insert(const Key& key, const Value& value)
    requires(!is_set)
  {
    return insert_or_trap(key, value);
  }

  template <class... Args>
  [[nodiscard]] expected<pair<iterator, bool>, resource_errc> try_emplace(
      const Key& key, Args&&... args)
    requires(!is_set)
  {
    auto admitted = try_prepare_insertion(key, true);
    if (!admitted) return unexpected{admitted.error()};
    auto const slot = admitted->index;
    if (admitted->found)
      return pair<iterator, bool>{
          iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, false};
    if (ctrl_[slot] == ctrl_deleted) --tombstones_;
    OGI_UNPOISON(entries_ + slot, sizeof(entry_t));
    ::new (&entries_[slot]) entry_t{key, Value{ogi::forward<Args>(args)...}};
    ctrl_[slot] = admitted->fingerprint;
    ++size_;
    return pair<iterator, bool>{
        iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, true};
  }

  template <class... Args>
  [[nodiscard]] expected<pair<iterator, bool>, resource_errc>
  try_emplace_no_grow(const Key& key, Args&&... args)
    requires(!is_set)
  {
    auto admitted = try_prepare_insertion(key, false);
    if (!admitted) return unexpected{admitted.error()};
    auto const slot = admitted->index;
    if (admitted->found)
      return pair<iterator, bool>{
          iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, false};
    if (ctrl_[slot] == ctrl_deleted) --tombstones_;
    OGI_UNPOISON(entries_ + slot, sizeof(entry_t));
    ::new (&entries_[slot]) entry_t{key, Value{ogi::forward<Args>(args)...}};
    ctrl_[slot] = admitted->fingerprint;
    ++size_;
    return pair<iterator, bool>{
        iterator{ctrl_ + slot, entries_ + slot, capacity_ - slot}, true};
  }

  template <class... Args>
  pair<iterator, bool> emplace_or_trap(const Key& key, Args&&... args)
    requires(!is_set)
  {
    auto result = try_emplace(key, ogi::forward<Args>(args)...);
    detail::assert_that(result.has_value());
    return ogi::move(*result);
  }

  // ── erase ───────────────────────────────────────────────────────────

  bool erase(const Key& key) noexcept {
    if (capacity_ == 0) return false;
    auto [hash_value, idx, fp] = compute_hash(key);
    (void)hash_value;
    auto pos = find_slot(key, idx, fp);
    if (!pos) return false;

    destroy_slot(*pos);
    ctrl_[*pos] = ctrl_deleted;
    --size_;
    ++tombstones_;
    return true;
  }

  void clear() noexcept {
    if (capacity_ == 0) return;
    destroy_live_entries();
    memset(ctrl_, ctrl_empty, capacity_);
    size_ = 0;
    tombstones_ = 0;
  }
};

// ── set alias ────────────────────────────────────────────────────────

template <class Key, PageAllocator Alloc = page_allocator<32, 14>>
  requires Hashable<Key>
using hash_set = hash_map<Key, detail::hash_set_tag, Alloc>;

}  // namespace ogi
