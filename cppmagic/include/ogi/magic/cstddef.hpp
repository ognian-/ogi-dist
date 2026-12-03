#ifndef OGI_MAGIC_CSTDDEF_HPP
#define OGI_MAGIC_CSTDDEF_HPP

namespace ogi::magic {

using size_t = decltype(sizeof(0));
using ptrdiff_t =
    decltype(static_cast<int*>(nullptr) - static_cast<int*>(nullptr));
using nullptr_t = decltype(nullptr);

union max_align_t {
  long long ll;
  long double ld;
};

enum class byte : unsigned char {};

constexpr byte operator|(byte l, byte r) noexcept {
  return byte(static_cast<unsigned char>(l) | static_cast<unsigned char>(r));
}
constexpr byte operator&(byte l, byte r) noexcept {
  return byte(static_cast<unsigned char>(l) & static_cast<unsigned char>(r));
}
constexpr byte operator^(byte l, byte r) noexcept {
  return byte(static_cast<unsigned char>(l) ^ static_cast<unsigned char>(r));
}
constexpr byte operator~(byte b) noexcept {
  return byte(~static_cast<unsigned char>(b));
}
constexpr byte& operator|=(byte& l, byte r) noexcept { return l = l | r; }
constexpr byte& operator&=(byte& l, byte r) noexcept { return l = l & r; }
constexpr byte& operator^=(byte& l, byte r) noexcept { return l = l ^ r; }

template <class IntType>
constexpr byte operator<<(byte b, IntType shift) noexcept {
  return byte(static_cast<unsigned char>(b) << shift);
}
template <class IntType>
constexpr byte operator>>(byte b, IntType shift) noexcept {
  return byte(static_cast<unsigned char>(b) >> shift);
}
template <class IntType>
constexpr byte& operator<<=(byte& b, IntType shift) noexcept {
  return b = b << shift;
}
template <class IntType>
constexpr byte& operator>>=(byte& b, IntType shift) noexcept {
  return b = b >> shift;
}

template <class IntType>
constexpr IntType to_integer(byte b) noexcept {
  return static_cast<IntType>(b);
}

// ── builtin wrappers ────────────────────────────────────────────────

[[noreturn]] inline void trap() noexcept { __builtin_trap(); }
[[noreturn]] inline void unreachable() noexcept { __builtin_unreachable(); }

template <class T>
constexpr T* launder(T* p) noexcept {
  return __builtin_launder(p);
}

inline void* memset(void* dest, int ch, size_t count) noexcept {
  return __builtin_memset(dest, ch, count);
}

inline void* memcpy(void* dest, const void* src, size_t count) noexcept {
  return __builtin_memcpy(dest, src, count);
}

inline void* memmove(void* dest, const void* src, size_t count) noexcept {
  return __builtin_memmove(dest, src, count);
}

inline int memcmp(const void* left, const void* right, size_t count) noexcept {
  return __builtin_memcmp(left, right, count);
}

}  // namespace ogi::magic

#define ogi_offsetof(type, member) __builtin_offsetof(type, member)

#endif  // OGI_MAGIC_CSTDDEF_HPP
