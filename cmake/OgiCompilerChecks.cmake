include_guard(GLOBAL)

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  message(FATAL_ERROR
    "libogi requires a GNU C++ compiler with C++26 reflection support. "
    "Current compiler is '${CMAKE_CXX_COMPILER_ID}' at '${CMAKE_CXX_COMPILER}'.")
endif()

include(CheckCXXSourceCompiles)

set(_ogi_saved_cmake_required_flags "${CMAKE_REQUIRED_FLAGS}")
set(_ogi_saved_cmake_required_includes "${CMAKE_REQUIRED_INCLUDES}")
set(CMAKE_REQUIRED_FLAGS
  "${CMAKE_REQUIRED_FLAGS} -std=c++26 -freflection -nostdinc++")
set(CMAKE_REQUIRED_INCLUDES "${PROJECT_SOURCE_DIR}/cppmagic/include")

check_cxx_source_compiles([=[
#if !defined(__GNUC__)
#  error "GNU compiler required"
#endif
#include <meta>

consteval bool ogi_reflection_probe() {
  constexpr auto reflected = ^^int;
  return std::meta::is_type(reflected) &&
         std::meta::is_fundamental_type(reflected);
}

static_assert(ogi_reflection_probe());

int main() { return ogi_reflection_probe() ? 0 : 1; }
]=] OGI_COMPILER_SUPPORTS_IN_TREE_CXX26_REFLECTION)

set(CMAKE_REQUIRED_FLAGS "${_ogi_saved_cmake_required_flags}")
set(CMAKE_REQUIRED_INCLUDES "${_ogi_saved_cmake_required_includes}")
unset(_ogi_saved_cmake_required_flags)
unset(_ogi_saved_cmake_required_includes)

if(NOT OGI_COMPILER_SUPPORTS_IN_TREE_CXX26_REFLECTION)
  message(FATAL_ERROR
    "libogi requires GCC trunk with support for '-std=c++26 -freflection'. "
    "Compiler '${CMAKE_CXX_COMPILER}' did not compile an actual ^^int / "
    "std::meta query through the in-tree <meta> surface under -nostdinc++.")
endif()

message(STATUS
  "libogi compiler check: ${CMAKE_CXX_COMPILER_ID} "
  "${CMAKE_CXX_COMPILER_VERSION} compiled the in-tree C++26 reflection probe")
