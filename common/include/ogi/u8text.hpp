#pragma once

#include <ogi/chain.hpp>
#include <ogi/view.hpp>

namespace ogi {

// ── tag ──────────────────────────────────────────────────────────────

template <PageAllocator A, ChainAllocator ChainAlloc = chain_allocator<A>>
struct u8text {
  using allocator = A;
  using chain_allocator_type = ChainAlloc;
};

template <typename T>
concept TextView = View<T, ^^u8text>;

// ── storage ──────────────────────────────────────────────────────────

template <Specialization<^^u8text> T>
struct storage<T> {
  using A = typename T::allocator;
  using CA = typename T::chain_allocator_type;
  using code_unit = uint8_t;
  using chain_t = chain<code_unit, CA>;

 private:
  struct metadata_handle {
    A* alloc_{};
    char* ptr_{};

    explicit metadata_handle(A& alloc) noexcept
        : alloc_{&alloc},
          ptr_{alloc.template alloc_typed<char>(CA::metadata_size).data} {
      detail::assert_that(ptr_ != nullptr);
    }

    ~metadata_handle() noexcept {
      if (ptr_) alloc_->deallocate(ptr_, CA::metadata_size);
    }

    metadata_handle(metadata_handle&& o) noexcept
        : alloc_{o.alloc_}, ptr_{o.ptr_} {
      o.alloc_ = nullptr;
      o.ptr_ = nullptr;
    }

    metadata_handle& operator=(metadata_handle&&) = delete;
    metadata_handle(const metadata_handle&) = delete;
    metadata_handle& operator=(const metadata_handle&) = delete;

    char* get() const noexcept { return ptr_; }
  };

 public:
  A* alloc_;
  metadata_handle meta_;
  CA chain_alloc_;
  chain_t data_;

  explicit storage(A& alloc) noexcept
      : alloc_{&alloc},
        meta_{alloc},
        chain_alloc_{alloc, meta_.get()},
        data_{chain_alloc_} {}

  ~storage() noexcept = default;

  // The nested chain stores pointers into this storage's allocator members;
  // a memberwise move would leave those pointers referring to the source.
  storage(storage&&) = delete;
  storage& operator=(storage&&) = delete;
  storage(const storage&) = delete;
  storage& operator=(const storage&) = delete;
};

// ── interface ────────────────────────────────────────────────────────

template <Specialization<^^u8text> T>
struct interface<T> {
  using A = typename T::allocator;
  using code_unit = uint8_t;
  using code_point = uint32_t;

 private:
  using storage_t = storage<T>;
  using chain_t = typename storage_t::chain_t;

  static size_t seq_len(code_unit lead) noexcept {
    if ((lead & 0x80) == 0) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    return 4;
  }

  static size_t encode(code_point cp, code_unit* buf) noexcept {
    if (cp < 0x80) {
      buf[0] = static_cast<code_unit>(cp);
      return 1;
    }
    if (cp < 0x800) {
      buf[0] = static_cast<code_unit>(0xC0 | (cp >> 6));
      buf[1] = static_cast<code_unit>(0x80 | (cp & 0x3F));
      return 2;
    }
    if (cp < 0x10000) {
      buf[0] = static_cast<code_unit>(0xE0 | (cp >> 12));
      buf[1] = static_cast<code_unit>(0x80 | ((cp >> 6) & 0x3F));
      buf[2] = static_cast<code_unit>(0x80 | (cp & 0x3F));
      return 3;
    }
    buf[0] = static_cast<code_unit>(0xF0 | (cp >> 18));
    buf[1] = static_cast<code_unit>(0x80 | ((cp >> 12) & 0x3F));
    buf[2] = static_cast<code_unit>(0x80 | ((cp >> 6) & 0x3F));
    buf[3] = static_cast<code_unit>(0x80 | (cp & 0x3F));
    return 4;
  }

 public:
  // ── iter ──────────────────────────────────────────────────────────

  template <bool Const>
  class iter {
    using unit_iter = conditional_t<Const, typename chain_t::const_iterator,
                                    typename chain_t::iterator>;
    unit_iter pos_;

    friend struct interface;
    friend class iter<!Const>;
    explicit iter(unit_iter p) noexcept : pos_{p} {}

   public:
    using value_type = code_point;

    iter() noexcept : pos_{} {}

    template <bool C2, class = enable_if_t<Const && !C2>>
    iter(const iter<C2>& o) noexcept : pos_{o.pos_} {}

    code_point operator*() const noexcept {
      auto it = pos_;
      code_unit lead = *it;
      if ((lead & 0x80) == 0) return static_cast<code_point>(lead);

      code_point cp;
      size_t len;
      if ((lead & 0xE0) == 0xC0) {
        cp = lead & 0x1F;
        len = 2;
      } else if ((lead & 0xF0) == 0xE0) {
        cp = lead & 0x0F;
        len = 3;
      } else {
        cp = lead & 0x07;
        len = 4;
      }

      for (size_t i = 1; i < len; ++i) {
        ++it;
        cp = (cp << 6) | (*it & 0x3F);
      }
      return cp;
    }

    iter& operator++() noexcept {
      auto n = seq_len(*pos_);
      for (size_t i = 0; i < n; ++i) ++pos_;
      return *this;
    }

    iter operator++(int) noexcept {
      auto t = *this;
      ++*this;
      return t;
    }

    iter& operator--() noexcept {
      --pos_;
      while ((*pos_ & 0xC0) == 0x80) --pos_;
      return *this;
    }

    iter operator--(int) noexcept {
      auto t = *this;
      --*this;
      return t;
    }

    bool operator==(const iter& o) const noexcept { return pos_ == o.pos_; }
    bool operator!=(const iter& o) const noexcept { return pos_ != o.pos_; }
  };

  using iterator = iter<false>;
  using const_iterator = iter<true>;

  // ── capacity ─────────────────────────────────────────────────────

  bool empty(this const auto& self) noexcept {
    return self.locator_.locate().data_.empty();
  }

  size_t size(this const auto& self) noexcept {
    return self.locator_.locate().data_.size();
  }

  size_t capacity(this const auto& self) noexcept {
    return self.locator_.locate().data_.capacity();
  }

  [[nodiscard]] static expected<resource_requirements, resource_errc>
  requirements_for_capacity(size_t byte_count) noexcept {
    return chain_t::requirements_for_append_capacity(byte_count);
  }

  [[nodiscard]] expected<void, resource_errc> try_reserve(
      this auto& self, size_t byte_count) noexcept {
    return self.locator_.locate().data_.try_reserve(byte_count);
  }

  void reserve_or_trap(this auto& self, size_t byte_count) noexcept {
    auto admitted = self.try_reserve(byte_count);
    detail::assert_that(admitted.has_value());
  }

  void reserve(this auto& self, size_t byte_count) noexcept {
    self.reserve_or_trap(byte_count);
  }

  size_t length(this const auto& self) noexcept {
    size_t count{0};
    auto& data = self.locator_.locate().data_;
    for (auto it = data.begin(); it != data.end(); ++it)
      if ((*it & 0xC0) != 0x80) ++count;
    return count;
  }

  // ── element access ───────────────────────────────────────────────────

  code_point front(this const auto& self) noexcept { return *self.begin(); }

  code_point back(this const auto& self) noexcept {
    auto it = self.end();
    --it;
    return *it;
  }

  // ── iterators ────────────────────────────────────────────────────

  auto begin(this auto& self) noexcept {
    constexpr bool C = is_const_v<remove_reference_t<decltype(self)>>;
    return iter<C>{self.locator_.locate().data_.begin()};
  }

  auto end(this auto& self) noexcept {
    constexpr bool C = is_const_v<remove_reference_t<decltype(self)>>;
    return iter<C>{self.locator_.locate().data_.end()};
  }

  // ── modifiers ────────────────────────────────────────────────────

  void push_back(this auto& self, code_unit v) {
    self.locator_.locate().data_.push_back(v);
  }

  [[nodiscard]] expected<void, resource_errc> try_push_back_no_grow(
      this auto& self, code_unit value) noexcept {
    auto admitted = self.locator_.locate().data_.try_push_back_no_grow(value);
    if (!admitted) return unexpected{admitted.error()};
    return {};
  }

  void clear(this auto& self) noexcept { self.locator_.locate().data_.clear(); }

  void append(this auto& self, code_point cp) {
    detail::assert_that(cp <= 0x10FFFF && (cp < 0xD800 || cp > 0xDFFF));
    code_unit buf[4];
    auto len = encode(cp, buf);
    auto& data = self.locator_.locate().data_;
    for (size_t i{0}; i < len; ++i) data.push_back(buf[i]);
  }

  [[nodiscard]] expected<void, resource_errc> try_append_no_grow(
      this auto& self, code_point cp) noexcept {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
      return unexpected{resource_errc::policy_mismatch};
    code_unit buf[4];
    auto len = encode(cp, buf);
    return self.locator_.locate().data_.try_append_range_no_grow(buf, len);
  }

  void append(this auto& self, const char* s) {
    detail::assert_that(s != nullptr);
    size_t n{0};
    while (s[n] != '\0') ++n;
    self.append(s, n);
  }

  [[nodiscard]] expected<void, resource_errc> try_append_no_grow(
      this auto& self, const char* text) noexcept {
    if (text == nullptr) return unexpected{resource_errc::invalid_region};
    size_t count{};
    while (text[count] != '\0') {
      if (count == ~size_t{0})
        return unexpected{resource_errc::arithmetic_overflow};
      ++count;
    }
    return self.try_append_no_grow(text, count);
  }

  void append(this auto& self, const char* s, size_t n) {
    static_assert(sizeof(code_unit) == 1);
    detail::assert_that(s != nullptr || n == 0);
    if (n == 0) return;
    auto* bytes = reinterpret_cast<code_unit const*>(s);
    self.locator_.locate().data_.append_range(bytes, n);
  }

  [[nodiscard]] expected<void, resource_errc> try_append_no_grow(
      this auto& self, const char* text, size_t count) noexcept {
    static_assert(sizeof(code_unit) == 1);
    if (count != 0 && text == nullptr)
      return unexpected{resource_errc::invalid_region};
    auto* bytes = reinterpret_cast<code_unit const*>(text);
    return self.locator_.locate().data_.try_append_range_no_grow(bytes, count);
  }

  void pop_back(this auto& self) noexcept { self.erase(--self.end()); }

  void pop_front(this auto& self) noexcept { self.erase(self.begin()); }

  iterator erase(this auto& self, iterator pos) noexcept {
    auto& data = self.locator_.locate().data_;
    auto byte_start = pos.pos_;
    auto len = seq_len(static_cast<code_unit>(*byte_start));
    auto byte_end = byte_start;
    for (size_t i{0}; i < len; ++i) ++byte_end;
    auto result = data.erase_range(
        range<typename chain_t::const_iterator>{byte_start, byte_end});
    return iterator{result};
  }

  iterator erase(this auto& self, iterator first, iterator last) noexcept {
    auto& data = self.locator_.locate().data_;
    auto result = data.erase_range(
        range<typename chain_t::const_iterator>{first.pos_, last.pos_});
    return iterator{result};
  }

  // ── comparison ───────────────────────────────────────────────────────

  template <Locator<storage<T>> L1, Locator<storage<T>> L2>
  friend bool operator==(const view<T, L1>& a, const view<T, L2>& b) noexcept {
    if (a.size() != b.size()) return false;
    auto& da = a.locator_.locate().data_;
    auto& db = b.locator_.locate().data_;
    auto ai = da.begin(), ae = da.end();
    auto bi = db.begin();
    for (; ai != ae; ++ai, ++bi)
      if (*ai != *bi) return false;
    return true;
  }
};

}  // namespace ogi
