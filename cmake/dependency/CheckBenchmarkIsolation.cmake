cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS SOURCE_DIR BINARY_DIR CXX)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "CheckBenchmarkIsolation.cmake requires ${_required}")
  endif()
endforeach()

set(_work "${BINARY_DIR}/stdlib-baseline-isolation")
set(_default_build "${_work}/default-build")
set(_build "${_work}/build")
set(_install "${_work}/install")
file(REMOVE_RECURSE "${_work}")
file(MAKE_DIRECTORY "${_work}")

execute_process(
  COMMAND "${CMAKE_COMMAND}"
          -S "${SOURCE_DIR}" -B "${_default_build}"
          -G "Unix Makefiles"
          "-DCMAKE_CXX_COMPILER=${CXX}"
          -DCMAKE_BUILD_TYPE=Debug
          -DBUILD_TESTING=OFF
  RESULT_VARIABLE _default_result
  OUTPUT_VARIABLE _default_stdout
  ERROR_VARIABLE _default_stderr)
if(NOT _default_result EQUAL 0)
  message(FATAL_ERROR
    "Default-option configure failed:\n${_default_stdout}${_default_stderr}")
endif()
file(READ "${_default_build}/CMakeCache.txt" _default_cache)
if(NOT _default_cache MATCHES "OGI_ENABLE_STDLIB_BASELINES:BOOL=OFF")
  message(FATAL_ERROR
    "A fresh default configuration does not set the stdlib baseline OFF")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}"
          -S "${SOURCE_DIR}" -B "${_build}"
          -G "Unix Makefiles"
          "-DCMAKE_CXX_COMPILER=${CXX}"
          -DCMAKE_BUILD_TYPE=Debug
          -DBUILD_TESTING=ON
          -DOGI_ENABLE_STDLIB_BASELINES=ON
  RESULT_VARIABLE _configure_result
  OUTPUT_VARIABLE _configure_stdout
  ERROR_VARIABLE _configure_stderr)
if(NOT _configure_result EQUAL 0)
  message(FATAL_ERROR
    "Opt-in stdlib baseline configure failed:\n"
    "${_configure_stdout}${_configure_stderr}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${_build}" --target help
  RESULT_VARIABLE _help_result
  OUTPUT_VARIABLE _help_output
  ERROR_VARIABLE _help_error)
if(NOT _help_result EQUAL 0 OR
   NOT _help_output MATCHES "ogi_common_bench_alloc_baselines")
  message(FATAL_ERROR
    "Opt-in stdlib baseline targets are not explicitly addressable:\n"
    "${_help_output}${_help_error}")
endif()

file(READ "${_build}/common/stdlib-baseline-properties.txt" _properties)
if(NOT _properties MATCHES "ogi.exclude=TRUE" OR
   NOT _properties MATCHES "std.exclude=TRUE" OR
   NOT _properties MATCHES "binary.exclude=TRUE")
  message(FATAL_ERROR
    "One or more hosted baseline targets are not EXCLUDE_FROM_ALL:\n"
    "${_properties}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${_build}" --prefix "${_install}"
  RESULT_VARIABLE _install_result
  OUTPUT_VARIABLE _install_stdout
  ERROR_VARIABLE _install_stderr)
if(NOT _install_result EQUAL 0)
  message(FATAL_ERROR
    "Opt-in configuration install failed:\n${_install_stdout}${_install_stderr}")
endif()

file(GLOB_RECURSE _installed_files RELATIVE "${_install}"
  LIST_DIRECTORIES FALSE "${_install}/*")
string(REPLACE ";" "\n" _manifest "${_installed_files}")
if(_manifest MATCHES "bench_alloc_baselines|stdlib-baseline")
  message(FATAL_ERROR
    "Opt-in hosted benchmark leaked into the installed package")
endif()
file(WRITE "${_work}/install-manifest.txt" "${_manifest}\n")
file(WRITE "${_work}/summary.json" [=[
{
  "schema": 1,
  "option_default": false,
  "opt_in_targets_present": true,
  "exclude_from_all": true,
  "installed": false
}
]=])

message(STATUS
  "Hosted stdlib benchmark is opt-in, EXCLUDE_FROM_ALL, and noninstalled")
