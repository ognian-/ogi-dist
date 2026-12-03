#include <ogi/ranges.hpp>
#include <ogi/interval.hpp>  // ogi::range struct for ad-hoc test ranges

#include <stdio.h>
#include <stdlib.h>

#include <ogi/test.hpp>

using ogi::any_of;
using ogi::copy;
using ogi::count_if;
using ogi::find;
using ogi::find_if;
using ogi::for_each;
using ogi::range;
using ogi::transform;
using ogi::size_t;

// ── find ───────────────────────────────────────────────────────────

static void test_find_present() {
  int  arr[] = {1, 2, 3, 4, 5};
  auto it    = find(range{arr, arr + 5}, 3);
  CHECK(it != arr + 5);
  CHECK(*it == 3);

  printf("  find_present: ok\n");
}

static void test_find_first_match() {
  // Multiple matches: should return the first one.
  int  arr[] = {1, 2, 3, 2, 5};
  auto it    = find(range{arr, arr + 5}, 2);
  CHECK(it == arr + 1);

  printf("  find_first_match: ok\n");
}

static void test_find_absent() {
  int  arr[] = {1, 2, 3, 4, 5};
  auto it    = find(range{arr, arr + 5}, 99);
  CHECK(it == arr + 5);

  printf("  find_absent: ok\n");
}

static void test_find_empty() {
  int  arr[1] = {0};
  auto it     = find(range{arr, arr}, 99);
  CHECK(it == arr);

  printf("  find_empty: ok\n");
}

// ── find_if ────────────────────────────────────────────────────────

static void test_find_if_present() {
  int  arr[] = {1, 2, 3, 4, 5};
  auto it    = find_if(range{arr, arr + 5}, [](int x) { return x > 3; });
  CHECK(it != arr + 5);
  CHECK(*it == 4);

  printf("  find_if_present: ok\n");
}

static void test_find_if_absent() {
  int  arr[] = {1, 2, 3, 4, 5};
  auto it    = find_if(range{arr, arr + 5}, [](int x) { return x > 99; });
  CHECK(it == arr + 5);

  printf("  find_if_absent: ok\n");
}

// ── any_of ─────────────────────────────────────────────────────────

static void test_any_of_true() {
  int arr[] = {1, 2, 3};
  CHECK(any_of(range{arr, arr + 3}, [](int x) { return x == 2; }));

  printf("  any_of_true: ok\n");
}

static void test_any_of_false() {
  int arr[] = {1, 2, 3};
  CHECK(!any_of(range{arr, arr + 3}, [](int x) { return x == 99; }));

  printf("  any_of_false: ok\n");
}

static void test_any_of_empty() {
  int arr[1] = {0};
  CHECK(!any_of(range{arr, arr}, [](int) { return true; }));

  printf("  any_of_empty: ok\n");
}

// ── count_if ───────────────────────────────────────────────────────

static void test_count_if_some() {
  int    arr[] = {1, 2, 3, 4, 5, 2, 2};
  size_t n     = count_if(range{arr, arr + 7}, [](int x) { return x == 2; });
  CHECK(n == 3);

  printf("  count_if_some: ok\n");
}

static void test_count_if_zero() {
  int    arr[] = {1, 2, 3};
  size_t n     = count_if(range{arr, arr + 3}, [](int x) { return x > 99; });
  CHECK(n == 0);

  printf("  count_if_zero: ok\n");
}

static void test_count_if_all() {
  int    arr[] = {1, 2, 3};
  size_t n     = count_if(range{arr, arr + 3}, [](int) { return true; });
  CHECK(n == 3);

  printf("  count_if_all: ok\n");
}

// ── for_each ───────────────────────────────────────────────────────

static void test_for_each_sum() {
  int arr[] = {1, 2, 3, 4};
  int sum   = 0;
  for_each(range{arr, arr + 4}, [&](int x) { sum += x; });
  CHECK(sum == 10);

  printf("  for_each_sum: ok\n");
}

static void test_for_each_empty() {
  int arr[1] = {0};
  int n      = 0;
  for_each(range{arr, arr}, [&](int) { ++n; });
  CHECK(n == 0);

  printf("  for_each_empty: ok\n");
}

// ── copy ───────────────────────────────────────────────────────────

static void test_copy_basic() {
  int  src[] = {1, 2, 3, 4};
  int  dst[] = {0, 0, 0, 0};
  auto out   = copy(range{src, src + 4}, dst);
  CHECK(out == dst + 4);
  CHECK(dst[0] == 1);
  CHECK(dst[1] == 2);
  CHECK(dst[2] == 3);
  CHECK(dst[3] == 4);

  printf("  copy_basic: ok\n");
}

static void test_copy_empty() {
  int  src[1] = {0};
  int  dst[]  = {7, 7, 7};
  auto out    = copy(range{src, src}, dst);
  CHECK(out == dst);
  CHECK(dst[0] == 7);  // unchanged

  printf("  copy_empty: ok\n");
}

// ── transform ──────────────────────────────────────────────────────

static void test_transform_square() {
  int  src[] = {1, 2, 3, 4};
  int  dst[] = {0, 0, 0, 0};
  auto out   = transform(range{src, src + 4}, dst, [](int x) { return x * x; });
  CHECK(out == dst + 4);
  CHECK(dst[0] == 1);
  CHECK(dst[1] == 4);
  CHECK(dst[2] == 9);
  CHECK(dst[3] == 16);

  printf("  transform_square: ok\n");
}

static void test_transform_to_different_type() {
  // Source ints → destination chars (ASCII offset).
  int  src[] = {65, 66, 67};
  char dst[] = {0, 0, 0};
  auto out   = transform(range{src, src + 3}, dst,
                       [](int x) -> char { return static_cast<char>(x); });
  CHECK(out == dst + 3);
  CHECK(dst[0] == 'A');
  CHECK(dst[1] == 'B');
  CHECK(dst[2] == 'C');

  printf("  transform_to_different_type: ok\n");
}

// Equality requires neither common sentinels nor copying element values.
namespace equal_test {
template<unsigned Tag> struct stop { const int* at{}; };
template<unsigned Tag> struct cursor {
  const int* at{};
  constexpr const int& operator*()const noexcept{return *at;}
  constexpr cursor& operator++()noexcept{++at;return *this;}
  friend constexpr bool operator==(cursor a,stop<Tag> b)noexcept{return a.at==b.at;}
  friend bool operator!=(cursor,stop<Tag>)=delete;
};
template<unsigned Tag> struct view {
  const int* first{};const int* last{};
  constexpr cursor<Tag> begin()const noexcept{return {first};}
  constexpr stop<Tag> end()const noexcept{return {last};}
};
constexpr bool constants(){
  const int a[]{3,5,8},b[]{3,5,8},c[]{3,7,8};
  return ogi::equal(view<0>{a,a+3},view<1>{b,b+3})&&
    !ogi::equal(view<0>{a,a+3},view<1>{c,c+3})&&
    !ogi::equal(view<0>{a,a+2},view<1>{b,b+3})&&
    ogi::equal(view<0>{},view<1>{})&&!ogi::equal(view<0>{},view<1>{b,b+3});
}
static_assert(constants());
static_assert(noexcept(ogi::equal(view<0>{},view<1>{})));
struct counts {unsigned pairs{},left_reads{},right_reads{},left_steps{},right_steps{};bool overread{};};
struct value {
  int key;unsigned* comparisons;
  value(int k,unsigned* c)noexcept:key(k),comparisons(c){}
  value(const value&)=delete;value& operator=(const value&)=delete;
  bool operator==(const value& other)const noexcept{++*comparisons;return key==other.key;}
  bool operator!=(const value&)const=delete;
};
template<unsigned Tag> struct observed_stop {size_t at;};
template<unsigned Tag> struct observed_cursor {
  const value* const* slots;size_t at,limit;unsigned* reads;unsigned* steps;bool* bad;const value* guard;
  const value& operator*()const noexcept{
    ++*reads;if(at>=limit){*bad=true;return *guard;}return *slots[at];
  }
  observed_cursor& operator++()noexcept{++*steps;if(at>=limit)*bad=true;++at;return *this;}
  friend bool operator==(observed_cursor a,observed_stop<Tag> b)noexcept{return a.at==b.at;}
  friend bool operator!=(observed_cursor,observed_stop<Tag>)=delete;
};
template<unsigned Tag> struct observed_view {
  observed_cursor<Tag> first;observed_stop<Tag> last;
  observed_cursor<Tag> begin()const noexcept{return first;}
  observed_stop<Tag> end()const noexcept{return last;}
};
void run(const value* const* left,size_t ln,const value* const* right,size_t rn,
         const value& guard,counts& c,bool expected,unsigned comparisons,unsigned steps){
  c={};
  const observed_view<0> a{{left,0,ln,&c.left_reads,&c.left_steps,&c.overread,&guard},{ln}};
  const observed_view<1> b{{right,0,rn,&c.right_reads,&c.right_steps,&c.overread,&guard},{rn}};
  CHECK(ogi::equal(a,b)==expected);
  CHECK(!c.overread&&c.pairs==comparisons&&c.left_reads==comparisons&&c.right_reads==comparisons&&
    c.left_steps==steps&&c.right_steps==steps);
}
void noncommon_and_multipart(){
  counts c{};value guard{-1,&c.pairs};
  // Values live in separate arrays, split at DIFFERENT logical positions.
  // The cursor exposes no flat data/size, subtraction or cross-iterator ==.
  value left_first[]{{1,&c.pairs},{2,&c.pairs}},left_second[]{{3,&c.pairs}};
  value right_first[]{{1,&c.pairs}},right_second[]{{2,&c.pairs},{3,&c.pairs}};
  const value* left[]{&left_first[0],&left_first[1],&left_second[0]};
  const value* right[]{&right_first[0],&right_second[0],&right_second[1]};
  run(left,3,right,3,guard,c,true,3,3);
  right_first[0].key=9;run(left,3,right,3,guard,c,false,1,0);right_first[0].key=1;
  right_second[0].key=9;run(left,3,right,3,guard,c,false,2,1);right_second[0].key=2;
  run(left,2,right,3,guard,c,false,2,2);run(left,3,right,2,guard,c,false,2,2);
  run(nullptr,0,right,3,guard,c,false,0,0);run(left,3,nullptr,0,guard,c,false,0,0);
  run(nullptr,0,nullptr,0,guard,c,true,0,0);
}
} // namespace equal_test

// ── main ───────────────────────────────────────────────────────────

int main() {
  test_find_present();
  test_find_first_match();
  test_find_absent();
  test_find_empty();

  test_find_if_present();
  test_find_if_absent();

  test_any_of_true();
  test_any_of_false();
  test_any_of_empty();

  test_count_if_some();
  test_count_if_zero();
  test_count_if_all();

  test_for_each_sum();
  test_for_each_empty();

  test_copy_basic();
  test_copy_empty();

  test_transform_square();
  test_transform_to_different_type();

  equal_test::noncommon_and_multipart();

  return ::ogi::test::report("test_ranges");
}
