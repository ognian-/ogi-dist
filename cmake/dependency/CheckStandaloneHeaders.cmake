cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS
    SOURCE_DIR BINARY_DIR CXX GENERATED_INCLUDE STRICT_WAIVERS)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "CheckStandaloneHeaders.cmake requires ${_required}")
  endif()
endforeach()

set(_probe_dir "${BINARY_DIR}/standalone-header-probes")
file(REMOVE_RECURSE "${_probe_dir}")
file(MAKE_DIRECTORY "${_probe_dir}/diagnostics")

file(GLOB_RECURSE _common_headers RELATIVE "${SOURCE_DIR}/common/include"
  LIST_DIRECTORIES FALSE "${SOURCE_DIR}/common/include/*")
file(GLOB_RECURSE _cppmagic_headers RELATIVE "${SOURCE_DIR}/cppmagic/include"
  LIST_DIRECTORIES FALSE "${SOURCE_DIR}/cppmagic/include/*")

set(_headers ${_common_headers} ${_cppmagic_headers} ogi/config.hpp)
list(REMOVE_DUPLICATES _headers)
list(SORT _headers)

set(_base_flags
  -std=c++26
  -freflection
  -nostdinc++
  -pthread
  -D_GNU_SOURCE
  "-I${SOURCE_DIR}/cppmagic/include"
  "-I${SOURCE_DIR}/common/include"
  "-I${GENERATED_INCLUDE}")

set(_normal_failures "")
set(_strict_failures "")
foreach(_header IN LISTS _headers)
  string(REPLACE "/" "__" _stem "${_header}")
  string(REPLACE "." "_" _stem "${_stem}")
  set(_source "${_probe_dir}/${_stem}.cpp")
  file(WRITE "${_source}" "#include <${_header}>\nint main() { return 0; }\n")

  execute_process(
    COMMAND "${CXX}" ${_base_flags} -fsyntax-only "${_source}"
    RESULT_VARIABLE _normal_result
    OUTPUT_VARIABLE _normal_stdout
    ERROR_VARIABLE _normal_stderr)
  if(NOT _normal_result EQUAL 0)
    list(APPEND _normal_failures "${_header}")
    file(WRITE "${_probe_dir}/diagnostics/${_stem}.normal.txt"
      "${_normal_stdout}${_normal_stderr}")
    continue()
  endif()

  execute_process(
    COMMAND "${CXX}" ${_base_flags} -fno-exceptions -fno-rtti
            -DOGI_STRICT_RUNTIME=1
            -fsyntax-only "${_source}"
    RESULT_VARIABLE _strict_result
    OUTPUT_VARIABLE _strict_stdout
    ERROR_VARIABLE _strict_stderr)
  if(NOT _strict_result EQUAL 0)
    list(APPEND _strict_failures "${_header}")
    file(WRITE "${_probe_dir}/diagnostics/${_stem}.strict.txt"
      "${_strict_stdout}${_strict_stderr}")
  endif()
endforeach()

if(_normal_failures)
  string(REPLACE ";" "\n  " _normal_text "${_normal_failures}")
  message(FATAL_ERROR
    "Public headers that are not standalone under -nostdinc++:\n  ${_normal_text}\n"
    "See ${_probe_dir}/diagnostics")
endif()

file(STRINGS "${STRICT_WAIVERS}" _strict_allowed)
list(FILTER _strict_allowed EXCLUDE REGEX "^[ \t]*(#|$)")
list(SORT _strict_allowed)
list(SORT _strict_failures)

if(NOT _strict_failures STREQUAL _strict_allowed)
  string(REPLACE ";" "\n  " _failed_text "${_strict_failures}")
  string(REPLACE ";" "\n  " _allowed_text "${_strict_allowed}")
  message(FATAL_ERROR
    "Strict public-header waiver set changed. Waivers must only shrink and "
    "new failures are forbidden.\nObserved failures:\n  ${_failed_text}\n"
    "Committed waivers:\n  ${_allowed_text}\n"
    "See ${_probe_dir}/diagnostics")
endif()

list(LENGTH _headers _header_count)
list(LENGTH _strict_failures _strict_failure_count)
file(WRITE "${_probe_dir}/summary.json"
  "{\n"
  "  \"schema\": 1,\n"
  "  \"public_headers\": ${_header_count},\n"
  "  \"nostdincxx_failures\": 0,\n"
  "  \"strict_waivers\": ${_strict_failure_count}\n"
  "}\n")

message(STATUS
  "Standalone header audit passed: ${_header_count} headers; "
  "${_strict_failure_count} pre-Phase-22 strict waivers")
