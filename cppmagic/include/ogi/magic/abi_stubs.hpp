#ifndef OGI_MAGIC_ABI_STUBS_HPP
#define OGI_MAGIC_ABI_STUBS_HPP

namespace std {

// Minimal allocator stub for ABI name-mangling compatibility.
// GCC's vector and basic_string mangle with allocator<T> as a
// template parameter; this stub exists solely to match that mangled name.
template <class T>
struct allocator {
  using value_type = T;
};

// Minimal char_traits stub for ABI name-mangling compatibility.
// GCC's basic_string_view and basic_string mangle with char_traits<CharT>
// as a template parameter; this stub exists solely to match that mangled name.
template <class CharT>
struct char_traits {
  using char_type = CharT;
};

}  // namespace std

#endif  // OGI_MAGIC_ABI_STUBS_HPP
