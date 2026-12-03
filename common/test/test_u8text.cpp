#include <ogi/u8text.hpp>

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

// Small page allocator for testing: 4 GiB region, 16 KiB pages.
using alloc_t = ogi::page_allocator<32, 14>;
using txt_t = ogi::u8text<alloc_t>;
using storage_t = ogi::storage<txt_t>;
using locator_t = ogi::locate_ref<storage_t>;
using view_t = ogi::view<txt_t, locator_t>;

static_assert(!ogi::is_constructible_v<storage_t, storage_t&&>);

struct test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<alloc_t> metadata;
  alloc_t alloc;
  storage_t st;

  test_env() noexcept
      : region{ogi::size_t{1} << 32},
        metadata{},
        alloc{metadata.data(), region.as_span().data},
        st{alloc} {}
};

template <class Inner>
struct counting_chain_allocator {
  using size_type = typename Inner::size_type;
  using segment = typename Inner::segment;

  static constexpr ogi::size_t min_hole_size = Inner::min_hole_size;
  static constexpr ogi::size_t allocation_granularity =
      Inner::allocation_granularity;
  static constexpr ogi::size_t max_allocation_request_bytes =
      Inner::max_allocation_request_bytes;
  static constexpr ogi::size_t metadata_alignment = Inner::metadata_alignment;
  static constexpr ogi::size_t metadata_size = Inner::metadata_size;

  Inner inner;
  ogi::size_t allocate_calls{};
  ogi::size_t deallocate_calls{};

  template <class PageAlloc>
  counting_chain_allocator(PageAlloc& alloc, char* metadata) noexcept
      : inner{alloc, metadata} {}

  segment allocate(size_type n) noexcept {
    ++allocate_calls;
    return inner.allocate(n);
  }

  void deallocate(ogi::byte* p, size_type n) noexcept {
    ++deallocate_calls;
    inner.deallocate(p, n);
  }

  void reset_counts() noexcept {
    allocate_calls = 0;
    deallocate_calls = 0;
  }
};

using small_page_alloc_t = ogi::page_allocator<32, 12>;
using base_chain_alloc_t = ogi::chain_allocator<small_page_alloc_t>;
using counting_chain_alloc_t = counting_chain_allocator<base_chain_alloc_t>;
static_assert(ogi::ChainAllocator<counting_chain_alloc_t>);

using counted_txt_t = ogi::u8text<small_page_alloc_t, counting_chain_alloc_t>;
using counted_storage_t = ogi::storage<counted_txt_t>;
using counted_locator_t = ogi::locate_ref<counted_storage_t>;
using counted_view_t = ogi::view<counted_txt_t, counted_locator_t>;

struct counting_test_env {
  ogi::mapped_region<32> region;
  ogi::test::metadata_buffer<small_page_alloc_t> metadata;
  small_page_alloc_t alloc;
  counted_storage_t st;

  counting_test_env() noexcept
      : region{ogi::size_t{1} << 32},
        metadata{},
        alloc{metadata.data(), region.as_span().data},
        st{alloc} {}
};

// ── tag: allocator alias ────────────────────────────────────────────

static void test_allocator_alias() {
  CHECK((ogi::is_same_v<txt_t::allocator, alloc_t>));
  printf("  allocator_alias: ok\n");
}

// ── tag: Specialization concept ─────────────────────────────────────

static void test_specialization_concept() {
  static_assert(ogi::Specialization<txt_t, ^^ogi::u8text>);
  printf("  specialization_concept: ok\n");
}

// ── View concept ────────────────────────────────────────────────────

static void test_view_concept() {
  static_assert(ogi::View<txt_t, ^^ogi::u8text<alloc_t>>);  // exact type
  static_assert(ogi::View<txt_t, ^^ogi::u8text>);           // template
  static_assert(!ogi::View<int, ^^ogi::u8text>);           // non-specialization
  static_assert(!ogi::View<int, ^^ogi::u8text<alloc_t>>);  // wrong type
  printf("  view_concept: ok\n");
}

// ── empty view ──────────────────────────────────────────────────────

static void test_empty() {
  test_env env;
  view_t v{locator_t{env.st}};
  CHECK(v.empty());
  CHECK(v.size() == 0);
  CHECK(v.begin() == v.end());
  printf("  empty: ok\n");
}

// ── push_back + size (ASCII) ────────────────────────────────────────

static void test_push_ascii() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back('h');
  v.push_back('i');
  CHECK(!v.empty());
  CHECK(v.size() == 2);
  printf("  push_ascii: ok\n");
}

// ── iterate ASCII code points ───────────────────────────────────────

static void test_iter_ascii() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back('A');
  v.push_back('B');
  v.push_back('C');

  auto it = v.begin();
  CHECK(*it == 0x41);
  ++it;
  CHECK(*it == 0x42);
  ++it;
  CHECK(*it == 0x43);
  ++it;
  CHECK(it == v.end());
  printf("  iter_ascii: ok\n");
}

// ── 2-byte UTF-8 (U+00F1 = ñ) ──────────────────────────────────────

static void test_iter_2byte() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back(0xC3);
  v.push_back(0xB1);

  auto it = v.begin();
  CHECK(*it == 0x00F1);
  ++it;
  CHECK(it == v.end());
  CHECK(v.size() == 2);
  printf("  iter_2byte: ok\n");
}

// ── 3-byte UTF-8 (U+20AC = euro sign) ──────────────────────────────

static void test_iter_3byte() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back(0xE2);
  v.push_back(0x82);
  v.push_back(0xAC);

  auto it = v.begin();
  CHECK(*it == 0x20AC);
  ++it;
  CHECK(it == v.end());
  printf("  iter_3byte: ok\n");
}

// ── 4-byte UTF-8 (U+1F389 = party popper) ──────────────────────────

static void test_iter_4byte() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back(0xF0);
  v.push_back(0x9F);
  v.push_back(0x8E);
  v.push_back(0x89);

  auto it = v.begin();
  CHECK(*it == 0x1F389);
  ++it;
  CHECK(it == v.end());
  printf("  iter_4byte: ok\n");
}

// ── mixed 1/2/3/4-byte sequences ────────────────────────────────────

static void test_iter_mixed() {
  test_env env;
  view_t v{locator_t{env.st}};

  v.push_back(0x41);  // A        (1 byte)
  v.push_back(0xC3);  // ñ        (2 bytes)
  v.push_back(0xB1);
  v.push_back(0xE2);  // euro     (3 bytes)
  v.push_back(0x82);
  v.push_back(0xAC);
  v.push_back(0xF0);  // U+1F389  (4 bytes)
  v.push_back(0x9F);
  v.push_back(0x8E);
  v.push_back(0x89);

  auto it = v.begin();
  CHECK(*it == 0x41);
  ++it;
  CHECK(*it == 0x00F1);
  ++it;
  CHECK(*it == 0x20AC);
  ++it;
  CHECK(*it == 0x1F389);
  ++it;
  CHECK(it == v.end());
  CHECK(v.size() == 10);
  printf("  iter_mixed: ok\n");
}

// ── backward iteration ──────────────────────────────────────────────

static void test_iter_backward() {
  test_env env;
  view_t v{locator_t{env.st}};

  v.push_back(0x41);  // A
  v.push_back(0xC3);  // ñ
  v.push_back(0xB1);
  v.push_back(0x42);  // B

  auto it = v.end();
  --it;
  CHECK(*it == 0x42);
  --it;
  CHECK(*it == 0x00F1);
  --it;
  CHECK(*it == 0x41);
  CHECK(it == v.begin());
  printf("  iter_backward: ok\n");
}

// ── post-increment ──────────────────────────────────────────────────

static void test_post_increment() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back('X');
  v.push_back('Y');

  auto it = v.begin();
  auto prev = it++;
  CHECK(*prev == 'X');
  CHECK(*it == 'Y');
  printf("  post_increment: ok\n");
}

// ── post-decrement ──────────────────────────────────────────────────

static void test_post_decrement() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back('X');
  v.push_back('Y');

  auto it = v.end();
  --it;
  auto prev = it--;
  CHECK(*prev == 'Y');
  CHECK(*it == 'X');
  printf("  post_decrement: ok\n");
}

// ── const iteration ─────────────────────────────────────────────────

static void test_const_iter() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back('Z');

  const auto& cv = v;
  auto it = cv.begin();
  CHECK(*it == 'Z');
  ++it;
  CHECK(it == cv.end());
  printf("  const_iter: ok\n");
}

// ── mutable-to-const iterator conversion ────────────────────────────

static void test_iter_conversion() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back('A');

  view_t::iterator mit = v.begin();
  view_t::const_iterator cit = mit;
  CHECK(*cit == 'A');
  printf("  iter_conversion: ok\n");
}

// ── clear ───────────────────────────────────────────────────────────

static void test_clear() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.push_back('a');
  v.push_back('b');
  CHECK(!v.empty());

  v.clear();
  CHECK(v.empty());
  CHECK(v.size() == 0);
  CHECK(v.begin() == v.end());
  printf("  clear: ok\n");
}

// ── append(code_point): ASCII ────────────────────────────────────────

static void test_append_cp_ascii() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x41));  // 'A'
  v.append(static_cast<ogi::uint32_t>(0x42));  // 'B'

  CHECK(v.size() == 2);
  CHECK(v.length() == 2);
  auto it = v.begin();
  CHECK(*it == 0x41);
  ++it;
  CHECK(*it == 0x42);
  ++it;
  CHECK(it == v.end());
  printf("  append_cp_ascii: ok\n");
}

// ── append(code_point): 2-byte ──────────────────────────────────────

static void test_append_cp_2byte() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x00F1));  // ñ

  CHECK(v.size() == 2);
  CHECK(v.length() == 1);
  CHECK(*v.begin() == 0x00F1);
  printf("  append_cp_2byte: ok\n");
}

// ── append(code_point): 3-byte ──────────────────────────────────────

static void test_append_cp_3byte() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x20AC));  // euro

  CHECK(v.size() == 3);
  CHECK(v.length() == 1);
  CHECK(*v.begin() == 0x20AC);
  printf("  append_cp_3byte: ok\n");
}

// ── append(code_point): 4-byte ──────────────────────────────────────

static void test_append_cp_4byte() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x1F389));  // party popper

  CHECK(v.size() == 4);
  CHECK(v.length() == 1);
  CHECK(*v.begin() == 0x1F389);
  printf("  append_cp_4byte: ok\n");
}

// ── append(code_point): mixed sizes ─────────────────────────────────

static void test_append_cp_mixed() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x41));     // A       (1 byte)
  v.append(static_cast<ogi::uint32_t>(0x00F1));   // ñ       (2 bytes)
  v.append(static_cast<ogi::uint32_t>(0x20AC));   // euro    (3 bytes)
  v.append(static_cast<ogi::uint32_t>(0x1F389));  // U+1F389 (4 bytes)

  CHECK(v.size() == 10);
  CHECK(v.length() == 4);

  auto it = v.begin();
  CHECK(*it == 0x41);
  ++it;
  CHECK(*it == 0x00F1);
  ++it;
  CHECK(*it == 0x20AC);
  ++it;
  CHECK(*it == 0x1F389);
  ++it;
  CHECK(it == v.end());
  printf("  append_cp_mixed: ok\n");
}

// ── append(const char*) ─────────────────────────────────────────────

static void test_append_str() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append("hello");

  CHECK(v.size() == 5);
  CHECK(v.length() == 5);

  auto it = v.begin();
  CHECK(*it == 'h');
  ++it;
  CHECK(*it == 'e');
  ++it;
  CHECK(*it == 'l');
  ++it;
  CHECK(*it == 'l');
  ++it;
  CHECK(*it == 'o');
  ++it;
  CHECK(it == v.end());
  printf("  append_str: ok\n");
}

// ── append(const char*) with UTF-8 content ──────────────────────────

static void test_append_str_utf8() {
  test_env env;
  view_t v{locator_t{env.st}};
  // "Añ" = 0x41, 0xC3, 0xB1
  v.append("A\xC3\xB1");

  CHECK(v.size() == 3);
  CHECK(v.length() == 2);

  auto it = v.begin();
  CHECK(*it == 0x41);
  ++it;
  CHECK(*it == 0x00F1);
  ++it;
  CHECK(it == v.end());
  printf("  append_str_utf8: ok\n");
}

// ── append("") ──────────────────────────────────────────────────────

static void test_append_str_empty() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append("");

  CHECK(v.empty());
  CHECK(v.size() == 0);
  printf("  append_str_empty: ok\n");
}

// ── append(const char*, n) ──────────────────────────────────────────

static void test_append_str_n() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append("hello world", static_cast<ogi::size_t>(5));

  CHECK(v.size() == 5);
  CHECK(v.length() == 5);

  auto it = v.begin();
  CHECK(*it == 'h');
  ++it;
  CHECK(*it == 'e');
  ++it;
  CHECK(*it == 'l');
  ++it;
  CHECK(*it == 'l');
  ++it;
  CHECK(*it == 'o');
  ++it;
  CHECK(it == v.end());
  printf("  append_str_n: ok\n");
}

// ── append large ASCII buffer through counted overload ──────────────

static void test_append_large_ascii_buffer() {
  test_env env;
  view_t v{locator_t{env.st}};

  constexpr ogi::size_t n = 12000;
  char buf[n]{};
  for (ogi::size_t i{0}; i < n; ++i) buf[i] = static_cast<char>('a' + (i % 26));

  v.append(buf, n);

  CHECK(v.size() == n);
  CHECK(v.length() == n);

  ogi::size_t i{0};
  for (auto it = v.begin(); it != v.end(); ++it, ++i)
    CHECK(*it == static_cast<ogi::uint32_t>('a' + (i % 26)));
  CHECK(i == n);
  printf("  append_large_ascii_buffer: ok\n");
}

// ── append(const char*, n) with embedded NUL ────────────────────────

static void test_append_str_n_embedded_nul() {
  test_env env;
  view_t v{locator_t{env.st}};
  char const buf[] = {'A', '\0', 'B', 'C'};

  v.append(buf, static_cast<ogi::size_t>(sizeof(buf)));

  CHECK(v.size() == 4);
  CHECK(v.length() == 4);
  auto it = v.begin();
  CHECK(*it == 'A');
  ++it;
  CHECK(*it == 0);
  ++it;
  CHECK(*it == 'B');
  ++it;
  CHECK(*it == 'C');
  ++it;
  CHECK(it == v.end());
  printf("  append_str_n_embedded_nul: ok\n");
}

// ── append(const char*, n) with multi-byte UTF-8 ────────────────────

static void test_append_str_n_multibyte_utf8() {
  test_env env;
  view_t v{locator_t{env.st}};
  char const bytes[] = {'A',
                        static_cast<char>(0xC3),
                        static_cast<char>(0xB1),
                        static_cast<char>(0xE2),
                        static_cast<char>(0x82),
                        static_cast<char>(0xAC),
                        static_cast<char>(0xF0),
                        static_cast<char>(0x9F),
                        static_cast<char>(0x8E),
                        static_cast<char>(0x89)};

  v.append(bytes, static_cast<ogi::size_t>(sizeof(bytes)));

  CHECK(v.size() == sizeof(bytes));
  CHECK(v.length() == 4);
  auto it = v.begin();
  CHECK(*it == 0x41);
  ++it;
  CHECK(*it == 0x00F1);
  ++it;
  CHECK(*it == 0x20AC);
  ++it;
  CHECK(*it == 0x1F389);
  ++it;
  CHECK(it == v.end());
  printf("  append_str_n_multibyte_utf8: ok\n");
}

// ── append(nullptr, 0) is a no-op ───────────────────────────────────

static void test_append_nullptr_zero() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append("prefix");
  auto size = v.size();
  auto length = v.length();
  auto capacity = env.st.data_.capacity();

  v.append(nullptr, static_cast<ogi::size_t>(0));

  CHECK(v.size() == size);
  CHECK(v.length() == length);
  CHECK(env.st.data_.capacity() == capacity);
  printf("  append_nullptr_zero: ok\n");
}

// ── known-length append uses chain bulk allocation behavior ─────────

static void test_append_str_n_bulk_allocator_behavior() {
  constexpr ogi::size_t n = 12000;
  char buf[n]{};
  for (ogi::size_t i{0}; i < n; ++i) buf[i] = static_cast<char>('a' + (i % 26));

  ogi::size_t scalar_allocs{};
  ogi::size_t scalar_blocks{};
  {
    counting_test_env scalar_env;
    counted_view_t scalar{counted_locator_t{scalar_env.st}};
    scalar_env.st.chain_alloc_.reset_counts();
    for (ogi::size_t i{0}; i < n; ++i)
      scalar.push_back(static_cast<ogi::uint8_t>(buf[i]));
    scalar_allocs = scalar_env.st.chain_alloc_.allocate_calls;
    scalar_blocks = scalar_env.st.data_.debug_block_count();
    CHECK(scalar.size() == n);
  }

  ogi::size_t bulk_allocs{};
  ogi::size_t bulk_blocks{};
  {
    counting_test_env bulk_env;
    counted_view_t bulk{counted_locator_t{bulk_env.st}};
    bulk_env.st.chain_alloc_.reset_counts();
    bulk.append(buf, n);
    bulk_allocs = bulk_env.st.chain_alloc_.allocate_calls;
    bulk_blocks = bulk_env.st.data_.debug_block_count();

    CHECK(bulk.size() == n);
    CHECK(bulk.length() == n);

    ogi::size_t i{0};
    for (auto it = bulk.begin(); it != bulk.end(); ++it, ++i)
      CHECK(*it == static_cast<ogi::uint32_t>('a' + (i % 26)));
    CHECK(i == n);
  }

  CHECK(bulk_allocs > 0);
  CHECK(scalar_allocs > bulk_allocs);
  CHECK(scalar_blocks > bulk_blocks);
  printf("  append_str_n_bulk_allocator_behavior: ok\n");
}

// ── length: empty ───────────────────────────────────────────────────

static void test_length_empty() {
  test_env env;
  view_t v{locator_t{env.st}};
  CHECK(v.length() == 0);
  printf("  length_empty: ok\n");
}

// ── length: ASCII (== size) ─────────────────────────────────────────

static void test_length_ascii() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append("abc");
  CHECK(v.length() == 3);
  CHECK(v.size() == 3);
  CHECK(v.length() == v.size());
  printf("  length_ascii: ok\n");
}

// ── length: multibyte (< size) ──────────────────────────────────────

static void test_length_multibyte() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x00F1));   // 2 bytes
  v.append(static_cast<ogi::uint32_t>(0x20AC));   // 3 bytes
  v.append(static_cast<ogi::uint32_t>(0x1F389));  // 4 bytes

  CHECK(v.length() == 3);
  CHECK(v.size() == 9);
  printf("  length_multibyte: ok\n");
}

// ── front / back ────────────────────────────────────────────────────

static void test_front_back() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x00F1));   // ñ
  v.append(static_cast<ogi::uint32_t>(0x41));     // A
  v.append(static_cast<ogi::uint32_t>(0x1F389));  // party popper

  CHECK(v.front() == 0x00F1);
  CHECK(v.back() == 0x1F389);
  printf("  front_back: ok\n");
}

// ── pop_back ────────────────────────────────────────────────────────

static void test_pop_back() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x41));     // A  (1 byte)
  v.append(static_cast<ogi::uint32_t>(0x1F389));  // U+1F389 (4 bytes)
  v.append(static_cast<ogi::uint32_t>(0x42));     // B  (1 byte)

  CHECK(v.length() == 3);
  v.pop_back();
  CHECK(v.length() == 2);
  CHECK(v.back() == 0x1F389);

  v.pop_back();
  CHECK(v.length() == 1);
  CHECK(v.back() == 0x41);
  printf("  pop_back: ok\n");
}

// ── pop_front ───────────────────────────────────────────────────────

static void test_pop_front() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x1F389));  // U+1F389 (4 bytes)
  v.append(static_cast<ogi::uint32_t>(0x41));     // A  (1 byte)
  v.append(static_cast<ogi::uint32_t>(0x42));     // B  (1 byte)

  CHECK(v.length() == 3);
  v.pop_front();
  CHECK(v.length() == 2);
  CHECK(v.front() == 0x41);

  v.pop_front();
  CHECK(v.length() == 1);
  CHECK(v.front() == 0x42);
  printf("  pop_front: ok\n");
}

// ── pop to empty ────────────────────────────────────────────────────

static void test_pop_to_empty() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x00F1));  // ñ (2 bytes)
  v.append(static_cast<ogi::uint32_t>(0x42));    // B (1 byte)

  v.pop_back();
  CHECK(v.length() == 1);
  v.pop_back();
  CHECK(v.empty());
  CHECK(v.size() == 0);
  CHECK(v.begin() == v.end());
  printf("  pop_to_empty: ok\n");
}

// ── erase single ────────────────────────────────────────────────────

static void test_erase_single() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x41));    // A
  v.append(static_cast<ogi::uint32_t>(0x20AC));  // euro (3 bytes)
  v.append(static_cast<ogi::uint32_t>(0x42));    // B

  auto it = v.begin();
  ++it;  // points to euro
  auto next = v.erase(it);
  CHECK(*next == 0x42);
  CHECK(v.length() == 2);
  CHECK(v.size() == 2);  // A + B = 2 bytes
  CHECK(v.front() == 0x41);
  CHECK(v.back() == 0x42);
  printf("  erase_single: ok\n");
}

// ── erase range ─────────────────────────────────────────────────────

static void test_erase_range() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x41));    // A
  v.append(static_cast<ogi::uint32_t>(0x00F1));  // ñ
  v.append(static_cast<ogi::uint32_t>(0x20AC));  // euro
  v.append(static_cast<ogi::uint32_t>(0x42));    // B

  auto first = v.begin();
  ++first;  // ñ
  auto last = first;
  ++last;  // euro
  ++last;  // B

  auto next = v.erase(first, last);
  CHECK(*next == 0x42);
  CHECK(v.length() == 2);
  CHECK(v.front() == 0x41);
  CHECK(v.back() == 0x42);
  printf("  erase_range: ok\n");
}

// ── equality ────────────────────────────────────────────────────────

static void test_equal() {
  test_env env;
  view_t a{locator_t{env.st}};
  a.append(static_cast<ogi::uint32_t>(0x41));
  a.append(static_cast<ogi::uint32_t>(0x00F1));

  test_env env2;
  view_t b{locator_t{env2.st}};
  b.append(static_cast<ogi::uint32_t>(0x41));
  b.append(static_cast<ogi::uint32_t>(0x00F1));

  CHECK(a == b);
  printf("  equal: ok\n");
}

// ── inequality: different content ───────────────────────────────────

static void test_not_equal_content() {
  test_env env;
  view_t a{locator_t{env.st}};
  a.append(static_cast<ogi::uint32_t>(0x41));

  test_env env2;
  view_t b{locator_t{env2.st}};
  b.append(static_cast<ogi::uint32_t>(0x42));

  CHECK(!(a == b));
  printf("  not_equal_content: ok\n");
}

// ── inequality: different size (fast path) ──────────────────────────

static void test_not_equal_size() {
  test_env env;
  view_t a{locator_t{env.st}};
  a.append("hi");

  test_env env2;
  view_t b{locator_t{env2.st}};
  b.append("hello");

  CHECK(!(a == b));
  printf("  not_equal_size: ok\n");
}

// ── boundary code points ────────────────────────────────────────────

static void test_boundary_codepoints() {
  test_env env;
  view_t v{locator_t{env.st}};

  // 1-byte boundaries
  v.append(static_cast<ogi::uint32_t>(0x00));  // U+0000 (NUL)
  v.append(static_cast<ogi::uint32_t>(0x7F));  // U+007F (last ASCII)
  // 2-byte boundaries
  v.append(static_cast<ogi::uint32_t>(0x80));   // U+0080 (first 2-byte)
  v.append(static_cast<ogi::uint32_t>(0x7FF));  // U+07FF (last 2-byte)
  // 3-byte boundaries
  v.append(static_cast<ogi::uint32_t>(0x800));   // U+0800 (first 3-byte)
  v.append(static_cast<ogi::uint32_t>(0xFFFF));  // U+FFFF (last 3-byte)
  // 4-byte boundaries
  v.append(static_cast<ogi::uint32_t>(0x10000));   // U+10000 (first 4-byte)
  v.append(static_cast<ogi::uint32_t>(0x10FFFF));  // U+10FFFF (max)

  CHECK(v.length() == 8);
  CHECK(v.size() == 1 + 1 + 2 + 2 + 3 + 3 + 4 + 4);  // = 20

  auto it = v.begin();
  CHECK(*it == 0x00);
  ++it;
  CHECK(*it == 0x7F);
  ++it;
  CHECK(*it == 0x80);
  ++it;
  CHECK(*it == 0x7FF);
  ++it;
  CHECK(*it == 0x800);
  ++it;
  CHECK(*it == 0xFFFF);
  ++it;
  CHECK(*it == 0x10000);
  ++it;
  CHECK(*it == 0x10FFFF);
  ++it;
  CHECK(it == v.end());
  printf("  boundary_codepoints: ok\n");
}

// ── clear and reuse ─────────────────────────────────────────────────

static void test_clear_reuse() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append(static_cast<ogi::uint32_t>(0x1F389));
  v.append("hello");

  v.clear();
  CHECK(v.empty());

  v.append(static_cast<ogi::uint32_t>(0x42));
  CHECK(v.length() == 1);
  CHECK(v.front() == 0x42);
  printf("  clear_reuse: ok\n");
}

// ── format integration ──────────────────────────────────────────────

static void test_format_integration() {
  test_env env;
  view_t v{locator_t{env.st}};
  v.append("x=");
  v.append(static_cast<ogi::uint32_t>(0x34));  // '4'
  v.append(static_cast<ogi::uint32_t>(0x32));  // '2'

  CHECK(v.length() == 4);
  auto it = v.begin();
  CHECK(*it == 'x');
  ++it;
  CHECK(*it == '=');
  ++it;
  CHECK(*it == '4');
  ++it;
  CHECK(*it == '2');
  ++it;
  CHECK(it == v.end());
  printf("  format_integration: ok\n");
}

// ── multi-page growth ────────────────────────────────────────────────

static void test_growth() {
  test_env env;
  view_t v{locator_t{env.st}};

  // Push enough 4-byte code points to exceed a single chain block.
  // chain's preferred_block_bytes is at least header + 64*sizeof(T) + 2*64
  // = ~256 bytes minimum.  Push 8192 code points = 32 KiB of UTF-8,
  // well past 16 KiB page size, forcing multi-page allocation.
  constexpr ogi::size_t count = 8192;
  for (ogi::size_t i{0}; i < count; ++i)
    v.append(static_cast<ogi::uint32_t>(0x10000 + (i & 0xFFF)));

  CHECK(v.size() == count * 4);
  CHECK(v.length() == count);

  // Verify iteration round-trips correctly across page boundaries.
  ogi::size_t idx{0};
  for (auto it = v.begin(); it != v.end(); ++it, ++idx)
    CHECK(*it == static_cast<ogi::uint32_t>(0x10000 + (idx & 0xFFF)));
  CHECK(idx == count);

  // Backward iteration across pages.
  auto it = v.end();
  for (ogi::size_t i{count}; i > 0; --i) {
    --it;
    CHECK(*it == static_cast<ogi::uint32_t>(0x10000 + ((i - 1) & 0xFFF)));
  }
  CHECK(it == v.begin());

  printf("  growth: ok\n");
}

// ── move: storage is not movable ─────────────────────────────────────
// chain_allocator deletes copy and has no move constructor, so
// storage(storage&&) = default is implicitly deleted.  Verify the
// trait so this assumption does not silently break.

static void test_not_movable() {
  static_assert(!__is_constructible(storage_t, storage_t&&));
  printf("  not_movable: ok\n");
}

static void test_planned_no_grow_contract() {
  counting_test_env env;
  counted_view_t text{counted_locator_t{env.st}};
  auto required = counted_view_t::requirements_for_capacity(16);
  CHECK(required.has_value());
  CHECK(required->slot_count == 16);
  CHECK(text.try_reserve(16).has_value());
  CHECK(text.capacity() >= 16);

  env.st.chain_alloc_.reset_counts();
  CHECK(text.try_append_no_grow("hello", 5).has_value());
  CHECK(
      text.try_append_no_grow(static_cast<ogi::uint32_t>(0x20AC)).has_value());
  CHECK(text.size() == 8);
  CHECK(env.st.chain_alloc_.allocate_calls == 0);

  auto old_size = text.size();
  auto invalid = text.try_append_no_grow(static_cast<ogi::uint32_t>(0xD800));
  CHECK(!invalid.has_value());
  CHECK(invalid.error() == ogi::resource_errc::policy_mismatch);
  CHECK(text.size() == old_size);

  while (text.size() < text.capacity())
    CHECK(text.try_push_back_no_grow('x').has_value());
  auto full_size = text.size();
  auto full_capacity = text.capacity();
  auto full = text.try_append_no_grow("z", 1);
  CHECK(!full.has_value());
  CHECK(full.error() == ogi::resource_errc::capacity_exhausted);
  CHECK(text.size() == full_size);
  CHECK(text.capacity() == full_capacity);
  CHECK(env.st.chain_alloc_.allocate_calls == 0);

  printf("  planned_no_grow_contract: ok\n");
}

// ── main ────────────────────────────────────────────────────────────

int main() {
  printf("u8text:\n");

  test_allocator_alias();
  test_specialization_concept();
  test_view_concept();
  test_empty();
  test_push_ascii();
  test_iter_ascii();
  test_iter_2byte();
  test_iter_3byte();
  test_iter_4byte();
  test_iter_mixed();
  test_iter_backward();
  test_post_increment();
  test_post_decrement();
  test_const_iter();
  test_iter_conversion();
  test_clear();

  test_append_cp_ascii();
  test_append_cp_2byte();
  test_append_cp_3byte();
  test_append_cp_4byte();
  test_append_cp_mixed();
  test_append_str();
  test_append_str_utf8();
  test_append_str_empty();
  test_append_str_n();
  test_append_large_ascii_buffer();
  test_append_str_n_embedded_nul();
  test_append_str_n_multibyte_utf8();
  test_append_nullptr_zero();
  test_append_str_n_bulk_allocator_behavior();
  test_length_empty();
  test_length_ascii();
  test_length_multibyte();
  test_front_back();
  test_pop_back();
  test_pop_front();
  test_pop_to_empty();
  test_erase_single();
  test_erase_range();
  test_equal();
  test_not_equal_content();
  test_not_equal_size();
  test_boundary_codepoints();
  test_clear_reuse();
  test_format_integration();
  test_growth();
  test_not_movable();
  test_planned_no_grow_contract();

  return ::ogi::test::report("test_u8text");
}
