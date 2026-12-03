cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS SOURCE_DIR MANIFEST OUTPUT)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR
      "CheckStrictInstantiationManifest.cmake requires ${_required}")
  endif()
endforeach()
if(NOT EXISTS "${MANIFEST}")
  message(FATAL_ERROR "Strict instantiation manifest does not exist: ${MANIFEST}")
endif()

file(STRINGS "${MANIFEST}" _rows)
list(FILTER _rows EXCLUDE REGEX "^[ \t]*(#|$)")
set(_ids "")
set(_components "")
foreach(_row IN LISTS _rows)
  if(NOT _row MATCHES
     "^([^\t]+)\t([^\t]+)\t([^\t]+)\t([^\t]+)\t([^\t]+)\t(.+)$")
    message(FATAL_ERROR "Malformed strict instantiation row: ${_row}")
  endif()
  set(_id "${CMAKE_MATCH_1}")
  set(_kind "${CMAKE_MATCH_2}")
  set(_component "${CMAKE_MATCH_3}")
  set(_source "${CMAKE_MATCH_4}")
  if(_id IN_LIST _ids)
    message(FATAL_ERROR "Duplicate strict instantiation id: ${_id}")
  endif()
  list(APPEND _ids "${_id}")
  if(_kind STREQUAL "component")
    list(APPEND _components "${_component}")
  endif()
  if(NOT _source STREQUAL "-" AND
     NOT EXISTS "${SOURCE_DIR}/${_source}")
    message(FATAL_ERROR
      "Strict instantiation '${_id}' names missing source '${_source}'")
  endif()
endforeach()

set(_required_ids
  out-of-line-entrypoints placement-new global-allocation throw-policy
  exception-capture throwing-queue hosted-mixed-policy atomic-helper
  nonlockfree-atomic coroutine-frame process-key timer-surface
  compiler-helper-members)
foreach(_required_id IN LISTS _required_ids)
  if(NOT _required_id IN_LIST _ids)
    message(FATAL_ERROR
      "Strict instantiation manifest lacks '${_required_id}'")
  endif()
endforeach()

set(_required_components
  cppmagic core strict hosted threading executor coroutine reactor common)
list(REMOVE_DUPLICATES _components)
list(SORT _components)
list(SORT _required_components)
if(NOT _components STREQUAL _required_components)
  message(FATAL_ERROR
    "Strict manifest component coverage differs from exports: ${_components}")
endif()

list(LENGTH _rows _row_count)
list(LENGTH _components _component_count)
file(SHA256 "${MANIFEST}" _manifest_sha)
file(WRITE "${OUTPUT}"
  "{\n"
  "  \"schema\": 1,\n"
  "  \"rows\": ${_row_count},\n"
  "  \"exported_components\": ${_component_count},\n"
  "  \"manifest_sha256\": \"${_manifest_sha}\",\n"
  "  \"missing_required_families\": 0\n"
  "}\n")

message(STATUS
  "Strict instantiation manifest covers ${_row_count} rows and "
  "${_component_count} exported components")
