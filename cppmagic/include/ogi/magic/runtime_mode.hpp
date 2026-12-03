#ifndef OGI_MAGIC_RUNTIME_MODE_HPP
#define OGI_MAGIC_RUNTIME_MODE_HPP

#ifndef OGI_STRICT_RUNTIME
#define OGI_STRICT_RUNTIME 0
#endif

#ifndef OGI_HOSTED_CXX_RUNTIME
#define OGI_HOSTED_CXX_RUNTIME 0
#endif

#if (OGI_STRICT_RUNTIME != 0 && OGI_STRICT_RUNTIME != 1)
#error "OGI_STRICT_RUNTIME must be 0 or 1"
#endif

#if (OGI_HOSTED_CXX_RUNTIME != 0 && OGI_HOSTED_CXX_RUNTIME != 1)
#error "OGI_HOSTED_CXX_RUNTIME must be 0 or 1"
#endif

#if OGI_STRICT_RUNTIME && OGI_HOSTED_CXX_RUNTIME
#error "ogi strict and hosted C++ runtime policies are mutually exclusive"
#endif

namespace ogi::magic {

inline constexpr bool strict_runtime = OGI_STRICT_RUNTIME != 0;
inline constexpr bool hosted_cxx_runtime = OGI_HOSTED_CXX_RUNTIME != 0;

}  // namespace ogi::magic

#endif  // OGI_MAGIC_RUNTIME_MODE_HPP
