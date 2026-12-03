cmake_minimum_required(VERSION 3.31)

project(libogi VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Presets set this before linkable targets exist in the phase-2 skeleton; read it
# here so CMake does not report the standard cache variable as unused.
if(DEFINED CMAKE_BUILD_RPATH)
  set(CMAKE_BUILD_RPATH "${CMAKE_BUILD_RPATH}" CACHE STRING "Runtime path for build-tree binaries")
endif()

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(OGI_STRICT_RUNTIME
  "Apply the no-exceptions/no-RTTI strict compile profile transitively" OFF)
option(OGI_ENABLE_STDLIB_BASELINES
  "Build opt-in benchmark baselines that use the hosted C++ standard library" OFF)
option(OGI_BUILD_IO
  "Build the optional compiled POSIX buffered output component" OFF)
option(OGI_BUILD_NATURAL
  "Build the optional compiled bounded natural arithmetic component" OFF)
option(OGI_BUILD_MEMORY
  "Build compiled memory ownership (also required implicitly by natural)" OFF)

add_library(ogi_strict INTERFACE)
add_library(ogi::strict ALIAS ogi_strict)
set_target_properties(ogi_strict PROPERTIES
  EXPORT_NAME strict
  EXPORT_NO_SYSTEM TRUE
)
target_compile_options(ogi_strict INTERFACE
  $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-exceptions>
  $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-rtti>
  $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-nostdinc++>
)
target_compile_definitions(ogi_strict INTERFACE OGI_STRICT_RUNTIME=1)
target_link_options(ogi_strict INTERFACE
  $<$<LINK_LANG_AND_ID:CXX,GNU>:-nodefaultlibs>
  $<$<LINK_LANG_AND_ID:CXX,GNU>:LINKER:-z,defs,-z,now,--no-undefined>
)
# Strict executables retain the platform C ABI and may resolve compiler-builtins
# from GCC's static helper archive.  The dependency gate audits both inputs and
# any extracted helper members; no hosted C++ or shared unwinder is admitted.
target_link_libraries(ogi_strict INTERFACE gcc c)

add_library(ogi_hosted INTERFACE)
add_library(ogi::hosted ALIAS ogi_hosted)
set_target_properties(ogi_hosted PROPERTIES
  EXPORT_NAME hosted
  EXPORT_NO_SYSTEM TRUE
)
target_compile_definitions(ogi_hosted INTERFACE OGI_HOSTED_CXX_RUNTIME=1)

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/OgiCompilerChecks.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/OgiPlatformChecks.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/OgiSanitizers.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/OgiAddTest.cmake")

add_subdirectory(cppmagic)
add_subdirectory(common)

if(BUILD_TESTING)
  add_subdirectory(cmake/dependency)
endif()

install(DIRECTORY cppmagic/include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(DIRECTORY common/include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES "${OGI_GENERATED_INCLUDE_DIR}/ogi/config.hpp"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ogi")

install(TARGETS ogi_cppmagic ogi_core ogi_strict ogi_hosted
  EXPORT OgiCoreTargets
)
if(OGI_BUILD_IO)
  install(TARGETS ogi_io EXPORT OgiCoreTargets)
endif()
if(OGI_BUILD_NATURAL)
  install(TARGETS ogi_natural EXPORT OgiCoreTargets)
endif()
if(OGI_BUILD_MEMORY OR OGI_BUILD_NATURAL)
  install(TARGETS ogi_memory EXPORT OgiCoreTargets)
endif()

install(TARGETS
    ogi_threading
    ogi_executor
    ogi_coroutine
    ogi_reactor
    ogi_common
  EXPORT OgiSystemTargets
)

install(EXPORT OgiCoreTargets
  FILE OgiCoreTargets.cmake
  NAMESPACE ogi::
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Ogi"
)

install(EXPORT OgiSystemTargets
  FILE OgiSystemTargets.cmake
  NAMESPACE ogi::
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Ogi"
)

configure_package_config_file(
  "${CMAKE_CURRENT_LIST_DIR}/cmake/OgiConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/OgiConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Ogi"
)

write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/OgiConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMinorVersion
)

install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/OgiConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/OgiConfigVersion.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Ogi"
)

install(FILES
  "${CMAKE_CURRENT_LIST_DIR}/LICENSES/BSD-2-Clause.txt"
  "${CMAKE_CURRENT_LIST_DIR}/LICENSES/GPL-3.0-or-later.txt"
  "${CMAKE_CURRENT_LIST_DIR}/LICENSES/GCC-exception-3.1.txt"
  DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/licenses/libogi"
)

install(FILES
  "${CMAKE_CURRENT_LIST_DIR}/THIRD_PARTY_NOTICES.md"
  "${CMAKE_CURRENT_LIST_DIR}/cmake/release/third-party-provenance.tsv"
  DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/doc/libogi"
)

install(FILES
  "${CMAKE_CURRENT_LIST_DIR}/common/examples/planned_runtime.cpp"
  DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/doc/libogi/examples"
)
