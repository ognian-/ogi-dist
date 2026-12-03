cmake_minimum_required(VERSION 3.31)

if(NOT DEFINED SOURCE_ROOT)
  get_filename_component(SOURCE_ROOT
    "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
endif()
cmake_path(ABSOLUTE_PATH SOURCE_ROOT NORMALIZE OUTPUT_VARIABLE _source_root)

if(NOT DEFINED PROVENANCE_MANIFEST)
  set(PROVENANCE_MANIFEST
    "${_source_root}/cmake/release/third-party-provenance.tsv")
endif()
if(NOT EXISTS "${PROVENANCE_MANIFEST}")
  message(FATAL_ERROR "Missing provenance manifest: ${PROVENANCE_MANIFEST}")
endif()

if(DEFINED IMPORT_HISTORY_ROOT)
  cmake_path(ABSOLUTE_PATH IMPORT_HISTORY_ROOT NORMALIZE
    OUTPUT_VARIABLE _import_history_root)
else()
  set(_import_history_root "${_source_root}")
endif()
if(REQUIRE_IMPORT_HISTORY AND NOT EXISTS "${_import_history_root}/.git")
  message(FATAL_ERROR "REQUIRE_IMPORT_HISTORY needs a Git checkout with the original import")
endif()

if(DEFINED GIT)
  if(NOT EXISTS "${GIT}" OR NOT IS_EXECUTABLE "${GIT}")
    message(FATAL_ERROR "Explicit GIT is not executable: ${GIT}")
  endif()
  set(_git "${GIT}")
elseif(REQUIRE_IMPORT_HISTORY OR DEFINED GCC_SOURCE_ROOT)
  find_program(_git git REQUIRED)
endif()

function(_ogi_git_blob_sha256 repository object expected label)
  if(DEFINED ENV{TMPDIR} AND IS_DIRECTORY "$ENV{TMPDIR}")
    set(_temporary_root "$ENV{TMPDIR}")
  else()
    set(_temporary_root "${CMAKE_CURRENT_BINARY_DIR}")
  endif()
  string(RANDOM LENGTH 24 ALPHABET 0123456789abcdef _nonce)
  set(_temporary_file "${_temporary_root}/libogi-provenance-${_nonce}")
  execute_process(
    COMMAND "${_git}" -C "${repository}" show "${object}"
    RESULT_VARIABLE _show_result
    ERROR_VARIABLE _show_error
    OUTPUT_FILE "${_temporary_file}")
  if(NOT _show_result EQUAL 0)
    file(REMOVE "${_temporary_file}")
    message(FATAL_ERROR "${label}: cannot read Git object: ${_show_error}")
  endif()
  file(SHA256 "${_temporary_file}" _observed)
  file(REMOVE "${_temporary_file}")
  if(NOT _observed STREQUAL expected)
    message(FATAL_ERROR
      "${label}: Git object SHA-256 mismatch\n"
      "expected=${expected}\nobserved=${_observed}")
  endif()
endfunction()

set(_header
  "schema_version\titem_id\tlocal_path\tlocal_sha256\tupstream_url\tupstream_tree_commit\tupstream_path\tupstream_blob_sha1\tupstream_sha256\tupstream_last_change\timport_commit\timport_blob_sha1\timport_sha256\trelation\tspdx_expression\tnotice_file\tlicense_files\tverification")
file(STRINGS "${PROVENANCE_MANIFEST}" _rows ENCODING UTF-8)
list(LENGTH _rows _row_count_with_header)
if(_row_count_with_header LESS 2)
  message(FATAL_ERROR "Provenance manifest has no data rows")
endif()
list(POP_FRONT _rows _observed_header)
if(NOT _observed_header STREQUAL _header)
  message(FATAL_ERROR "Unexpected provenance schema header")
endif()

set(_registered_paths "")
set(_item_ids "")
set(_checked_rows 0)
set(_upstream_checked false)
set(_import_checked false)

foreach(_row IN LISTS _rows)
  if(_row STREQUAL "" OR _row MATCHES "^#")
    continue()
  endif()
  string(REPLACE "\t" ";" _fields "${_row}")
  list(LENGTH _fields _field_count)
  if(NOT _field_count EQUAL 18)
    message(FATAL_ERROR
      "Provenance row has ${_field_count} fields instead of 18: ${_row}")
  endif()

  list(GET _fields 0 _schema_version)
  list(GET _fields 1 _item_id)
  list(GET _fields 2 _local_path)
  list(GET _fields 3 _local_sha256)
  list(GET _fields 4 _upstream_url)
  list(GET _fields 5 _upstream_tree_commit)
  list(GET _fields 6 _upstream_path)
  list(GET _fields 7 _upstream_blob_sha1)
  list(GET _fields 8 _upstream_sha256)
  list(GET _fields 9 _upstream_last_change)
  list(GET _fields 10 _import_commit)
  list(GET _fields 11 _import_blob_sha1)
  list(GET _fields 12 _import_sha256)
  list(GET _fields 13 _relation)
  list(GET _fields 14 _spdx_expression)
  list(GET _fields 15 _notice_file)
  list(GET _fields 16 _license_files)
  list(GET _fields 17 _verification)

  if(NOT _schema_version STREQUAL "1")
    message(FATAL_ERROR "Unsupported provenance schema: ${_schema_version}")
  endif()
  foreach(_identifier IN ITEMS
      _local_sha256 _upstream_sha256 _import_sha256)
    string(LENGTH "${${_identifier}}" _digest_length)
    if(NOT _digest_length EQUAL 64 OR
       NOT "${${_identifier}}" MATCHES "^[0-9a-f]+$")
      message(FATAL_ERROR "${_item_id}: invalid ${_identifier}")
    endif()
  endforeach()
  foreach(_identifier IN ITEMS
      _upstream_tree_commit _upstream_last_change _import_commit)
    string(LENGTH "${${_identifier}}" _commit_length)
    if(NOT _commit_length EQUAL 40 OR
       NOT "${${_identifier}}" MATCHES "^[0-9a-f]+$")
      message(FATAL_ERROR "${_item_id}: invalid ${_identifier}")
    endif()
  endforeach()
  foreach(_identifier IN ITEMS _upstream_blob_sha1 _import_blob_sha1)
    string(LENGTH "${${_identifier}}" _blob_length)
    if(NOT _blob_length EQUAL 40 OR
       NOT "${${_identifier}}" MATCHES "^[0-9a-f]+$")
      message(FATAL_ERROR "${_item_id}: invalid ${_identifier}")
    endif()
  endforeach()
  if(_local_path MATCHES "(^/|(^|/)\.\.(/|$))" OR
     _notice_file MATCHES "(^/|(^|/)\.\.(/|$))")
    message(FATAL_ERROR "${_item_id}: repository paths must be relative")
  endif()

  list(FIND _item_ids "${_item_id}" _duplicate_item)
  list(FIND _registered_paths "${_local_path}" _duplicate_path)
  if(NOT _duplicate_item EQUAL -1 OR NOT _duplicate_path EQUAL -1)
    message(FATAL_ERROR "Duplicate provenance item or local path: ${_item_id}")
  endif()
  list(APPEND _item_ids "${_item_id}")
  list(APPEND _registered_paths "${_local_path}")

  set(_local_file "${_source_root}/${_local_path}")
  if(NOT EXISTS "${_local_file}" OR IS_DIRECTORY "${_local_file}")
    message(FATAL_ERROR "${_item_id}: missing local file ${_local_path}")
  endif()
  file(SHA256 "${_local_file}" _observed_local_sha256)
  if(NOT _observed_local_sha256 STREQUAL _local_sha256)
    message(FATAL_ERROR
      "${_item_id}: local SHA-256 drift\n"
      "expected=${_local_sha256}\nobserved=${_observed_local_sha256}")
  endif()
  file(READ "${_local_file}" _local_content)
  string(FIND "${_local_content}"
    "SPDX-License-Identifier: ${_spdx_expression}" _spdx_offset)
  if(_spdx_offset EQUAL -1)
    message(FATAL_ERROR "${_item_id}: missing exact SPDX expression")
  endif()

  set(_notice_path "${_source_root}/${_notice_file}")
  if(NOT EXISTS "${_notice_path}")
    message(FATAL_ERROR "${_item_id}: missing notice file ${_notice_file}")
  endif()
  file(READ "${_notice_path}" _notice_content)
  foreach(_needle IN ITEMS
      "${_upstream_url}" "${_upstream_tree_commit}"
      "${_upstream_blob_sha1}" "${_upstream_sha256}"
      "${_upstream_last_change}" "${_import_commit}"
      "${_import_blob_sha1}" "${_import_sha256}" "${_local_sha256}"
      "${_relation}" "${_spdx_expression}")
    string(FIND "${_notice_content}" "${_needle}" _notice_offset)
    if(_notice_offset EQUAL -1)
      message(FATAL_ERROR
        "${_item_id}: notice omits required provenance value ${_needle}")
    endif()
  endforeach()

  string(REPLACE "," ";" _license_paths "${_license_files}")
  foreach(_license_path IN LISTS _license_paths)
    if(_license_path MATCHES "(^/|(^|/)\.\.(/|$))" OR
       NOT EXISTS "${_source_root}/${_license_path}")
      message(FATAL_ERROR
        "${_item_id}: invalid or missing license ${_license_path}")
    endif()
  endforeach()

  if(REQUIRE_IMPORT_HISTORY)
    execute_process(
      COMMAND "${_git}" -C "${_import_history_root}" rev-parse
              "${_import_commit}:${_local_path}"
      RESULT_VARIABLE _import_result
      OUTPUT_VARIABLE _observed_import_blob
      ERROR_VARIABLE _import_error
      OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _import_result EQUAL 0 OR
       NOT _observed_import_blob STREQUAL _import_blob_sha1)
      message(FATAL_ERROR
        "${_item_id}: import blob mismatch: ${_import_error}")
    endif()
    _ogi_git_blob_sha256("${_import_history_root}"
      "${_import_commit}:${_local_path}" "${_import_sha256}"
      "${_item_id}/import")
    set(_import_checked true)
  endif()

  if(DEFINED GCC_SOURCE_ROOT)
    cmake_path(ABSOLUTE_PATH GCC_SOURCE_ROOT NORMALIZE
      OUTPUT_VARIABLE _gcc_source_root)
    execute_process(
      COMMAND "${_git}" -C "${_gcc_source_root}" rev-parse
              "${_upstream_tree_commit}:${_upstream_path}"
      RESULT_VARIABLE _upstream_result
      OUTPUT_VARIABLE _observed_upstream_blob
      ERROR_VARIABLE _upstream_error
      OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _upstream_result EQUAL 0 OR
       NOT _observed_upstream_blob STREQUAL _upstream_blob_sha1)
      message(FATAL_ERROR
        "${_item_id}: upstream tree/blob mismatch: ${_upstream_error}")
    endif()
    _ogi_git_blob_sha256("${_gcc_source_root}"
      "${_upstream_tree_commit}:${_upstream_path}" "${_upstream_sha256}"
      "${_item_id}/upstream")
    execute_process(
      COMMAND "${_git}" -C "${_gcc_source_root}" log -1 --format=%H
              "${_upstream_tree_commit}" -- "${_upstream_path}"
      RESULT_VARIABLE _last_change_result
      OUTPUT_VARIABLE _observed_last_change
      ERROR_VARIABLE _last_change_error
      OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _last_change_result EQUAL 0 OR
       NOT _observed_last_change STREQUAL _upstream_last_change)
      message(FATAL_ERROR
        "${_item_id}: last-change mismatch: ${_last_change_error}")
    endif()
    set(_upstream_checked true)
  elseif(REQUIRE_UPSTREAM)
    message(FATAL_ERROR "REQUIRE_UPSTREAM needs GCC_SOURCE_ROOT")
  endif()

  if(NOT _relation STREQUAL "adapted-not-byte-identical" OR
     NOT _verification MATCHES "maintainer-acquisition-attestation-required")
    message(FATAL_ERROR
      "${_item_id}: adaptation/acquisition status was weakened")
  endif()
  math(EXPR _checked_rows "${_checked_rows} + 1")
endforeach()

file(SHA256 "${_source_root}/LICENSE" _project_license_sha256)
file(SHA256 "${_source_root}/LICENSES/BSD-2-Clause.txt"
  _bundled_project_license_sha256)
if(NOT _project_license_sha256 STREQUAL _bundled_project_license_sha256)
  message(FATAL_ERROR "Bundled BSD-2-Clause text differs from LICENSE")
endif()
file(SHA256 "${_source_root}/LICENSES/GPL-3.0-or-later.txt" _gpl_sha256)
file(SHA256 "${_source_root}/LICENSES/GCC-exception-3.1.txt" _exception_sha256)
if(NOT _gpl_sha256 STREQUAL
     "8ceb4b9ee5adedde47b31e975c1d90c73ad27b6b165a1dcd80c7c545eb65b903" OR
   NOT _exception_sha256 STREQUAL
     "9d6b43ce4d8de0c878bf16b54d8e7a10d9bd42b75178153e3af6a815bdc90f74")
  message(FATAL_ERROR "Bundled GCC license text drift")
endif()

file(GLOB_RECURSE _public_files RELATIVE "${_source_root}"
  "${_source_root}/common/include/*"
  "${_source_root}/cppmagic/include/*")
foreach(_public_file IN LISTS _public_files)
  if(IS_DIRECTORY "${_source_root}/${_public_file}")
    continue()
  endif()
  file(READ "${_source_root}/${_public_file}" _prefix LIMIT 4096)
  string(REGEX MATCH
    "SPDX-License-Identifier:[ ]*([^\r\n]+)" _spdx_match "${_prefix}")
  if(_spdx_match AND NOT CMAKE_MATCH_1 STREQUAL "BSD-2-Clause")
    list(FIND _registered_paths "${_public_file}" _registered_index)
    if(_registered_index EQUAL -1)
      message(FATAL_ERROR
        "Non-BSD public file lacks a provenance row: ${_public_file}")
    endif()
  endif()
endforeach()

message(STATUS
  "Third-party provenance passed: rows=${_checked_rows}; "
  "import_check=${_import_checked}; upstream_check=${_upstream_checked}")
