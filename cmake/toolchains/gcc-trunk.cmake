# Native GCC trunk toolchain with a configurable installation prefix.
# Do not set CMAKE_SYSTEM_NAME here; this file is intended for native builds
# on Linux or other hosts where GCC trunk is installed out of tree.

set(OGI_GCC_TRUNK_PREFIX "$ENV{HOME}/install/gcc-trunk" CACHE PATH "GCC trunk installation prefix")

set(CMAKE_C_COMPILER "${OGI_GCC_TRUNK_PREFIX}/bin/gcc-trunk" CACHE FILEPATH "")
set(CMAKE_CXX_COMPILER "${OGI_GCC_TRUNK_PREFIX}/bin/g++-trunk" CACHE FILEPATH "")
set(CMAKE_AR "${OGI_GCC_TRUNK_PREFIX}/bin/gcc-ar-trunk" CACHE FILEPATH "")
set(CMAKE_RANLIB "${OGI_GCC_TRUNK_PREFIX}/bin/gcc-ranlib-trunk" CACHE FILEPATH "")

if(DEFINED OGI_SANITIZER)
  string(TOLOWER "${OGI_SANITIZER}" _ogi_gcc_trunk_sanitizer)
  if(_ogi_gcc_trunk_sanitizer MATCHES "^(asan|tsan|ubsan)$")
    if(EXISTS "${OGI_GCC_TRUNK_PREFIX}/lib64")
      set(_ogi_gcc_trunk_runtime_dir "${OGI_GCC_TRUNK_PREFIX}/lib64")
    elseif(EXISTS "${OGI_GCC_TRUNK_PREFIX}/lib")
      set(_ogi_gcc_trunk_runtime_dir "${OGI_GCC_TRUNK_PREFIX}/lib")
    endif()

    if(DEFINED _ogi_gcc_trunk_runtime_dir AND
       (NOT DEFINED CMAKE_BUILD_RPATH OR CMAKE_BUILD_RPATH STREQUAL ""))
      set(CMAKE_BUILD_RPATH "${_ogi_gcc_trunk_runtime_dir}" CACHE STRING
        "Runtime path for GCC trunk sanitizer runtimes")
    endif()
    unset(_ogi_gcc_trunk_runtime_dir)
  endif()
  unset(_ogi_gcc_trunk_sanitizer)
endif()
