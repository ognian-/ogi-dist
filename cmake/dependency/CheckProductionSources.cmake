cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS SOURCE_DIR ALLOWLIST)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "CheckProductionSources.cmake requires ${_required}")
  endif()
endforeach()

file(GLOB_RECURSE _headers LIST_DIRECTORIES FALSE
  "${SOURCE_DIR}/common/include/*")
list(SORT _headers)

set(_observed "")
foreach(_header IN LISTS _headers)
  file(RELATIVE_PATH _relative "${SOURCE_DIR}" "${_header}")
  file(STRINGS "${_header}" _lines)
  foreach(_line IN LISTS _lines)
    string(STRIP "${_line}" _trimmed)
    if(_trimmed MATCHES
       "(^|[^A-Za-z0-9_])std::(vector|string|optional)([^A-Za-z0-9_]|$)" OR
       _trimmed MATCHES
       "^#[ \t]*include[ \t]*[<\"](vector|string|optional)[>\"]")
      string(REPLACE ";" "<semicolon>" _normalized "${_trimmed}")
      list(APPEND _observed "${_relative}|${_normalized}")
    endif()
  endforeach()
endforeach()
list(SORT _observed)

file(STRINGS "${ALLOWLIST}" _allowed)
list(FILTER _allowed EXCLUDE REGEX "^[ \t]*(#|$)")
list(SORT _allowed)

if(NOT _observed STREQUAL _allowed)
  string(REPLACE ";" "\n  " _observed_text "${_observed}")
  string(REPLACE ";" "\n  " _allowed_text "${_allowed}")
  message(FATAL_ERROR
    "Production uses of consteval-only hosted replacements changed.\n"
    "Observed:\n  ${_observed_text}\n"
    "Allowlist:\n  ${_allowed_text}\n"
    "Runtime use is forbidden; only reviewed consteval reflection code belongs "
    "in the allowlist.")
endif()

list(LENGTH _observed _observed_count)
message(STATUS
  "Production consteval-only replacement scan passed (${_observed_count} reviewed rows)")
