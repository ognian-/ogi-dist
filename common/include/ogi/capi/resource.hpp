#pragma once

#include <ogi/utility.hpp>

#include <ogi/capi/error.hpp>

#if __has_include(<meta>)
#include <meta>
#include <string>
#include <string_view>
#include <vector>

// cppmagic's string_view lacks operator==; provide one for P2996 code.
inline bool operator==(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (ogi::size_t i = 0; i < a.size(); ++i) {
    if (a[i] != b[i]) return false;
  }
  return true;
}
#endif

namespace ogi::capi {

// ── c_resource ──────────────────────────────────────────────────────

template <class Handle, class Deleter, Handle NullVal = Handle{}>
class c_resource {
  Handle handle_{NullVal};
  [[no_unique_address]] Deleter deleter_{};

 public:
  c_resource() noexcept = default;
  explicit c_resource(Handle h) noexcept : handle_{h} {}

  c_resource(Handle h, Deleter d) noexcept
      : handle_{h}, deleter_{ogi::move(d)} {}

  ~c_resource() noexcept {
    if (handle_ != NullVal) deleter_(handle_);
  }

  c_resource(c_resource&& other) noexcept
      : handle_{other.release()}, deleter_{ogi::move(other.deleter_)} {}

  c_resource& operator=(c_resource&& other) noexcept {
    if (this != &other) {
      reset();
      deleter_ = ogi::move(other.deleter_);
      handle_ = other.release();
    }
    return *this;
  }

  c_resource(const c_resource&) = delete;
  c_resource& operator=(const c_resource&) = delete;

  Handle get() const noexcept { return handle_; }

  Handle release() noexcept {
    Handle h{handle_};
    handle_ = NullVal;
    return h;
  }

  void reset(Handle h = NullVal) noexcept {
    if (handle_ != NullVal) deleter_(handle_);
    handle_ = h;
  }

  void swap(c_resource& other) noexcept {
    ogi::swap(handle_, other.handle_);
    ogi::swap(deleter_, other.deleter_);
  }

  explicit operator bool() const noexcept { return handle_ != NullVal; }

  template <class Policy, class Source, class Fn, class... Args>
  static auto adopt(Source src, detail::call_site cs, Fn&& fn, Args&&... args) {
    return detail::adopt_impl<Policy, c_resource>(static_cast<Source&&>(src),
                                                  cs, static_cast<Fn&&>(fn),
                                                  static_cast<Args&&>(args)...);
  }
};

// ── c_ref ───────────────────────────────────────────────────────────

template <class Handle, Handle NullVal = Handle{}>
struct c_ref {
  Handle handle{NullVal};

  constexpr c_ref() noexcept = default;
  constexpr explicit c_ref(Handle h) noexcept : handle{h} {}

  template <class Deleter>
  constexpr c_ref(const c_resource<Handle, Deleter, NullVal>& res) noexcept
      : handle{res.get()} {}

  constexpr Handle get() const noexcept { return handle; }

  constexpr explicit operator bool() const noexcept {
    return handle != NullVal;
  }

  constexpr bool operator==(const c_ref&) const = default;
};

// ── resource_factory ────────────────────────────────────────────────

template <class Handle, class Deleter, Handle NullVal = Handle{}>
struct resource_factory {
  using base = c_resource<Handle, Deleter, NullVal>;
  using bare = base;

  template <template <class> class... Mixins>
  struct with : base, Mixins<with<Mixins...>>... {
    using base::base;
  };
};

// ── reflect_resource (P2996) ────────────────────────────────────────

namespace detail {

template <size_t N>
struct fixed_string {
  char data[N]{};

  consteval fixed_string(const char (&str)[N]) noexcept {
    for (size_t i{0}; i < N; ++i) data[i] = str[i];
  }

  consteval size_t size() const noexcept { return N - 1; }

  template <size_t M>
  consteval bool operator==(const fixed_string<M>& other) const noexcept {
    if constexpr (N != M)
      return false;
    else {
      for (size_t i{0}; i < N; ++i) {
        if (data[i] != other.data[i]) return false;
      }
      return true;
    }
  }
};

}  // namespace detail

template <detail::fixed_string Name, auto Fn>
struct method {
  static constexpr auto name = Name;
  static constexpr auto fn = Fn;
};

#if __has_include(<meta>)

namespace detail {

template <auto Fn, class Handle>
struct bound_method {
  Handle* handle_ptr;
  auto operator()(auto&&... args) const {
    return Fn(*handle_ptr, static_cast<decltype(args)>(args)...);
  }
};

template <class Handle, class... Methods>
consteval void define_reflected_resource(std::meta::info target) {
  std::vector<std::meta::info> members;
  members.push_back(
      std::meta::data_member_spec(^^Handle, {
                                                .name = "handle_"}));

  auto add = [&]<class M>() {
    using bm_t = bound_method<M::fn, Handle>;
    members.push_back(std::meta::data_member_spec(
        ^^bm_t, {
                    .name = std::string(M::name.data, M::name.size())}));
  };
  (add.template operator()<Methods>(), ...);

  std::meta::define_aggregate(target, members);
}

template <class T, class M>
consteval std::meta::info find_field() {
  for (auto dm : std::meta::nonstatic_data_members_of(
           ^^T, std::meta::access_context::unchecked())) {
    if (std::meta::has_identifier(dm) &&
        std::meta::identifier_of(dm) ==
            std::string_view(M::name.data, M::name.size())) {
      return dm;
    }
  }
#if __has_builtin(__builtin_constexpr_diag)
  __builtin_constexpr_diag(2, "", "reflect_resource: method field not found");
#else
  __asm__("");
#endif
  return {};
}

template <class T, class Handle, class... Methods>
void bind_methods(T& obj) noexcept {
  (([&]<class M>() {
     constexpr auto dm = find_field<T, M>();
     obj.[:dm:].handle_ptr = &obj.handle_;
   }.template operator()<Methods>()),
   ...);
}

}  // namespace detail

#define CAPI_REFLECT_RESOURCE(TypeName, Handle, ...)                       \
  struct TypeName;                                                         \
  consteval {                                                              \
    ::ogi::capi::detail::define_reflected_resource<Handle, __VA_ARGS__>(   \
        ^^TypeName);                                                       \
  }                                                                        \
  inline auto make_##TypeName(Handle h)->TypeName {                        \
    TypeName obj{};                                                        \
    obj.handle_ = h;                                                       \
    ::ogi::capi::detail::bind_methods<TypeName, Handle, __VA_ARGS__>(obj); \
    return obj;                                                            \
  }

#endif  // __has_include(<meta>)

// ── make_resource ───────────────────────────────────────────────────

template <class Handle, class Deleter, Handle NullVal = Handle{},
          class Policy = expected_policy, class Source, class Fn,
          class... Args>
auto make_resource(Source src, detail::call_site cs, Fn&& fn, Args&&... args) {
  return detail::adopt_impl<Policy, c_resource<Handle, Deleter, NullVal>>(
      static_cast<Source&&>(src), cs, static_cast<Fn&&>(fn),
      static_cast<Args&&>(args)...);
}

}  // namespace ogi::capi
