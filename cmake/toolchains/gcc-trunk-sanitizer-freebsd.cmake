# Native FreeBSD toolchain for the local GCC trunk sanitizer install.
# Do not set CMAKE_SYSTEM_NAME here; this is a native build and CMake should
# detect the host platform normally.

set(_ogi_gcc_prefix "$ENV{HOME}/install/gcc-trunk-sanitizer" CACHE PATH "GCC trunk sanitizer prefix")

set(CMAKE_C_COMPILER "${_ogi_gcc_prefix}/bin/gcc-trunk-san" CACHE FILEPATH "")
set(CMAKE_CXX_COMPILER "${_ogi_gcc_prefix}/bin/g++-trunk-san" CACHE FILEPATH "")
set(CMAKE_AR "${_ogi_gcc_prefix}/bin/gcc-ar-trunk-san" CACHE FILEPATH "")
set(CMAKE_RANLIB "${_ogi_gcc_prefix}/bin/gcc-ranlib-trunk-san" CACHE FILEPATH "")
