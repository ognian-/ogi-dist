#pragma once

#include <ogi/concepts.hpp>
#include <ogi/utility.hpp>

namespace ogi {

// ---------------------------------------------------------------------------
// locate_ref<T> — stores a reference; locate() returns it.
// ---------------------------------------------------------------------------

template <typename T>
  requires is_object_v<T>
struct locate_ref {
  using located_type = T;

  explicit locate_ref(T& ref) noexcept : ref_{ref} {}

  T& locate() noexcept { return ref_; }
  T& locate() const noexcept { return ref_; }

 private:
  T& ref_;
};

// ---------------------------------------------------------------------------
// locate_own<T> — owns a T; locate() returns a reference to it.
// ---------------------------------------------------------------------------

template <typename T>
  requires is_object_v<T>
struct locate_own {
  using located_type = T;

  locate_own()
    requires DefaultInitializable<T>
      : value_{} {}

  template <typename... Args>
    requires ConstructibleFrom<T, Args...> && (sizeof...(Args) > 0)
  explicit locate_own(Args&&... args) : value_{forward<Args>(args)...} {}

  T& locate() noexcept { return value_; }
  T const& locate() const noexcept { return value_; }

 private:
  T value_;
};

// ---------------------------------------------------------------------------
// locate_arg<T> — stateless; the caller passes T& to locate().
// ---------------------------------------------------------------------------

template <typename T>
  requires is_object_v<T>
struct locate_arg {
  using located_type = T;

  locate_arg() = default;

  T& locate(T& ref) const noexcept { return ref; }
};

// ---------------------------------------------------------------------------
// Locator<L, T> — L is a locator for T.
// ---------------------------------------------------------------------------

template <typename L, typename T>
concept Locator =
    is_same_v<typename remove_cvref_t<L>::located_type, T> &&
    (requires(L& l)       { { l.locate()  } -> ConvertibleTo<T&>; } ||
     requires(L& l, T& t) { { l.locate(t) } -> ConvertibleTo<T&>; });

// ---------------------------------------------------------------------------
// Locatable<L, Args...> — l.locate(args...) is valid and returns T&.
//
// This is the constraint users put on their methods: it adapts to whichever
// locator is in use, requiring zero extra args for ref/own and one for arg.
// ---------------------------------------------------------------------------

template <typename L, typename... Args>
concept Locatable = requires(L& l, Args&&... args) {
  {
    l.locate(forward<Args>(args)...)
  } -> ConvertibleTo<typename remove_cvref_t<L>::located_type&>;
};

}  // namespace ogi
