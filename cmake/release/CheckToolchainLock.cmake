cmake_minimum_required(VERSION 3.31)

if(NOT DEFINED LOCK_FILE)
  set(LOCK_FILE "${CMAKE_CURRENT_LIST_DIR}/toolchain-lock.tsv")
endif()
if(NOT EXISTS "${LOCK_FILE}")
  message(FATAL_ERROR "Missing toolchain lock: ${LOCK_FILE}")
endif()
if(NOT DEFINED REQUIRE_LOCKED)
  set(REQUIRE_LOCKED OFF)
endif()
if(NOT DEFINED VERIFY_OBSERVED)
  set(VERIFY_OBSERVED "${REQUIRE_LOCKED}")
endif()

set(_header
  "schema_version\ttoolchain_id\tstatus\tsystem\tprocessor\tlibc\tlibc_version\ttarget_triple\tcompiler_id\tcompiler_version\tgcc_source_url\tgcc_source_commit\tgcc_source_status\tcompiler_bundle_sha256\tinstalled_tree_sha256\tinstalled_file_count\tinstalled_symlink_count\tinstalled_bytes\tcxx_basename\tcxx_sha256\tcc_basename\tcc_sha256\tbinutils_version\tld_sha256\tar_sha256\tranlib_sha256\tnm_sha256\treadelf_sha256\tstrip_sha256\tsysroot_identity\tsysroot_sha256\tcmake_version\tcmake_sha256\tgit_version\tgit_sha256\tarchive_tool_version\tarchive_tool_sha256\trunner_image_digest\tprovenance_file\tqualification_note")
file(STRINGS "${LOCK_FILE}" _rows ENCODING UTF-8)
list(LENGTH _rows _row_count_with_header)
if(_row_count_with_header LESS 2)
  message(FATAL_ERROR "Toolchain lock has no rows")
endif()
list(POP_FRONT _rows _observed_header)
if(NOT _observed_header STREQUAL _header)
  message(FATAL_ERROR "Unexpected toolchain-lock schema header")
endif()

function(_ogi_digest_shape value label allow_missing)
  if(value STREQUAL "MISSING" AND allow_missing)
    return()
  endif()
  string(REGEX REPLACE "^sha256:" "" _plain "${value}")
  string(LENGTH "${_plain}" _length)
  if(NOT _length EQUAL 64 OR NOT _plain MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "Invalid SHA-256 for ${label}: ${value}")
  endif()
endfunction()

set(_seen_ids "")
set(_selected_found OFF)
set(_validated_rows 0)
foreach(_row IN LISTS _rows)
  if(_row STREQUAL "" OR _row MATCHES "^#")
    continue()
  endif()
  string(REPLACE "\t" ";" _fields "${_row}")
  list(LENGTH _fields _field_count)
  if(NOT _field_count EQUAL 40)
    message(FATAL_ERROR
      "Toolchain row has ${_field_count} fields instead of 40: ${_row}")
  endif()
  list(GET _fields 0 _schema)
  list(GET _fields 1 _id)
  list(GET _fields 2 _status)
  list(GET _fields 7 _target)
  list(GET _fields 11 _source_commit)
  list(GET _fields 12 _source_status)
  list(GET _fields 13 _bundle_sha)
  list(GET _fields 14 _tree_sha)
  list(GET _fields 15 _installed_file_count)
  list(GET _fields 16 _installed_symlink_count)
  list(GET _fields 17 _installed_bytes)
  list(GET _fields 18 _cxx_basename)
  list(GET _fields 19 _cxx_sha)
  list(GET _fields 20 _cc_basename)
  list(GET _fields 21 _cc_sha)
  list(GET _fields 23 _ld_sha)
  list(GET _fields 24 _ar_sha)
  list(GET _fields 25 _ranlib_sha)
  list(GET _fields 26 _nm_sha)
  list(GET _fields 27 _readelf_sha)
  list(GET _fields 28 _strip_sha)
  list(GET _fields 29 _sysroot_identity)
  list(GET _fields 30 _sysroot_sha)
  list(GET _fields 31 _locked_cmake_version)
  list(GET _fields 32 _cmake_sha)
  list(GET _fields 33 _git_version)
  list(GET _fields 34 _git_sha)
  list(GET _fields 35 _archive_tool_version)
  list(GET _fields 36 _archive_tool_sha)
  list(GET _fields 37 _runner_digest)
  list(GET _fields 38 _provenance_file)

  if(NOT _schema STREQUAL "1" OR
     NOT _status MATCHES "^(locked|candidate|unavailable)$")
    message(FATAL_ERROR "Invalid schema/status for toolchain ${_id}")
  endif()
  list(FIND _seen_ids "${_id}" _duplicate_index)
  if(NOT _duplicate_index EQUAL -1)
    message(FATAL_ERROR "Duplicate toolchain id: ${_id}")
  endif()
  list(APPEND _seen_ids "${_id}")

  if(NOT _source_commit STREQUAL "MISSING")
    string(LENGTH "${_source_commit}" _source_commit_length)
    if(NOT _source_commit_length EQUAL 40 OR
       NOT _source_commit MATCHES "^[0-9a-f]+$")
      message(FATAL_ERROR "Invalid GCC source commit for ${_id}")
    endif()
  endif()
  foreach(_numeric_field IN ITEMS
      _installed_file_count _installed_symlink_count _installed_bytes)
    if(NOT "${${_numeric_field}}" STREQUAL "MISSING" AND
       NOT "${${_numeric_field}}" MATCHES "^[0-9]+$")
      message(FATAL_ERROR "Invalid numeric field ${_numeric_field} for ${_id}")
    endif()
  endforeach()

  set(_allow_missing ON)
  if(_status STREQUAL "locked")
    set(_allow_missing OFF)
  endif()
  foreach(_digest_field IN ITEMS
      _bundle_sha _tree_sha _cxx_sha _cc_sha _ld_sha _ar_sha _ranlib_sha
      _nm_sha _readelf_sha _strip_sha _sysroot_sha _cmake_sha _git_sha
      _archive_tool_sha _runner_digest)
    _ogi_digest_shape("${${_digest_field}}" "${_id}/${_digest_field}"
      "${_allow_missing}")
  endforeach()
  if(_status STREQUAL "locked")
    if(NOT _source_status STREQUAL "verified" OR
       _source_commit STREQUAL "MISSING" OR
       _target STREQUAL "MISSING" OR
       _locked_cmake_version STREQUAL "MISSING" OR
       _git_version STREQUAL "MISSING" OR
       _archive_tool_version STREQUAL "MISSING" OR
       _installed_file_count STREQUAL "MISSING" OR
       _installed_symlink_count STREQUAL "MISSING" OR
       _installed_bytes STREQUAL "MISSING")
      message(FATAL_ERROR "Locked toolchain ${_id} has unverified identity")
    endif()
    foreach(_required_value IN ITEMS
        _bundle_sha _tree_sha _cxx_sha _cc_sha _ld_sha _ar_sha _ranlib_sha
        _nm_sha _readelf_sha _strip_sha _sysroot_sha _cmake_sha _git_sha
        _archive_tool_sha _runner_digest)
      if("${${_required_value}}" STREQUAL "MISSING")
        message(FATAL_ERROR "Locked toolchain ${_id} contains MISSING")
      endif()
    endforeach()
  endif()
  if(DEFINED SOURCE_ROOT)
    cmake_path(ABSOLUTE_PATH SOURCE_ROOT NORMALIZE
      OUTPUT_VARIABLE _source_root)
  else()
    get_filename_component(_lock_dir "${LOCK_FILE}" DIRECTORY)
    get_filename_component(_source_root "${_lock_dir}/../.." ABSOLUTE)
  endif()
  if(NOT _provenance_file STREQUAL "MISSING" AND
     NOT EXISTS "${_source_root}/${_provenance_file}")
    message(FATAL_ERROR
      "Toolchain ${_id} lacks provenance file ${_provenance_file}")
  endif()

  if(DEFINED TOOLCHAIN_ID AND _id STREQUAL TOOLCHAIN_ID)
    set(_selected_found ON)
    if(REQUIRE_LOCKED AND NOT _status STREQUAL "locked")
      message(FATAL_ERROR
        "Toolchain ${_id} is ${_status}, not release-locked")
    endif()

    foreach(_tool_pair IN ITEMS
        "CXX;${_cxx_sha};${_cxx_basename}"
        "CC;${_cc_sha};${_cc_basename}"
        "LD;${_ld_sha};"
        "AR;${_ar_sha};"
        "RANLIB;${_ranlib_sha};"
        "NM;${_nm_sha};"
        "READELF;${_readelf_sha};"
        "STRIP;${_strip_sha};"
        "GIT;${_git_sha};"
        "ARCHIVE_TOOL;${_archive_tool_sha};")
      list(GET _tool_pair 0 _variable)
      list(GET _tool_pair 1 _expected_sha)
      list(GET _tool_pair 2 _expected_basename)
      if(DEFINED ${_variable})
        if(NOT EXISTS "${${_variable}}")
          message(FATAL_ERROR "${_variable} does not exist: ${${_variable}}")
        endif()
        file(SHA256 "${${_variable}}" _observed_sha)
        if(NOT _expected_sha STREQUAL "MISSING" AND
           NOT _observed_sha STREQUAL _expected_sha)
          message(FATAL_ERROR "${_id}: ${_variable} hash mismatch")
        endif()
        if(NOT _expected_basename STREQUAL "")
          get_filename_component(_observed_basename "${${_variable}}" NAME)
          if(NOT _observed_basename STREQUAL _expected_basename)
            message(FATAL_ERROR "${_id}: ${_variable} basename mismatch")
          endif()
        endif()
      elseif(VERIFY_OBSERVED)
        message(FATAL_ERROR "Release verification requires -D${_variable}=...")
      endif()
    endforeach()

    if(DEFINED CXX)
      execute_process(COMMAND "${CXX}" -dumpmachine
        RESULT_VARIABLE _target_result OUTPUT_VARIABLE _observed_target
        ERROR_VARIABLE _target_error OUTPUT_STRIP_TRAILING_WHITESPACE)
      if(NOT _target_result EQUAL 0 OR NOT _observed_target STREQUAL _target)
        message(FATAL_ERROR
          "${_id}: compiler target mismatch: ${_observed_target} ${_target_error}")
      endif()
    endif()
    if(DEFINED OBSERVED_GCC_SOURCE_COMMIT AND
       NOT OBSERVED_GCC_SOURCE_COMMIT STREQUAL _source_commit)
      message(FATAL_ERROR "${_id}: GCC source commit mismatch")
    elseif(VERIFY_OBSERVED AND NOT DEFINED OBSERVED_GCC_SOURCE_COMMIT)
      message(FATAL_ERROR "Release verification requires GCC source commit")
    endif()
    if(DEFINED GCC_SOURCE_ROOT)
      if(DEFINED GIT)
        set(_source_git "${GIT}")
      else()
        find_program(_source_git git REQUIRED)
      endif()
      execute_process(
        COMMAND "${_source_git}" -C "${GCC_SOURCE_ROOT}" rev-parse HEAD
        RESULT_VARIABLE _source_result
        OUTPUT_VARIABLE _observed_source_commit
        ERROR_VARIABLE _source_error
        OUTPUT_STRIP_TRAILING_WHITESPACE)
      if(NOT _source_result EQUAL 0 OR
         NOT _observed_source_commit STREQUAL _source_commit)
        message(FATAL_ERROR
          "${_id}: GCC source checkout mismatch: ${_source_error}")
      endif()
      execute_process(
        COMMAND "${_source_git}" -C "${GCC_SOURCE_ROOT}" status
                --porcelain=v1 --untracked-files=all
        RESULT_VARIABLE _source_status_result
        OUTPUT_VARIABLE _observed_source_status
        ERROR_VARIABLE _source_status_error
        OUTPUT_STRIP_TRAILING_WHITESPACE)
      if(NOT _source_status_result EQUAL 0 OR
         NOT _observed_source_status STREQUAL "")
        message(FATAL_ERROR
          "${_id}: GCC source checkout is not clean: ${_source_status_error}")
      endif()
    elseif(VERIFY_OBSERVED)
      message(FATAL_ERROR "Release verification requires GCC_SOURCE_ROOT")
    endif()
    if(DEFINED OBSERVED_SYSROOT_IDENTITY AND
       NOT OBSERVED_SYSROOT_IDENTITY STREQUAL _sysroot_identity)
      message(FATAL_ERROR "${_id}: sysroot identity mismatch")
    elseif(VERIFY_OBSERVED AND NOT DEFINED OBSERVED_SYSROOT_IDENTITY)
      message(FATAL_ERROR "Release verification requires sysroot identity")
    endif()
    if(DEFINED OBSERVED_COMPILER_BUNDLE_SHA256 AND
       NOT OBSERVED_COMPILER_BUNDLE_SHA256 STREQUAL _bundle_sha)
      message(FATAL_ERROR "${_id}: compiler bundle digest mismatch")
    elseif(VERIFY_OBSERVED AND NOT DEFINED OBSERVED_COMPILER_BUNDLE_SHA256)
      message(FATAL_ERROR "Release verification requires compiler bundle digest")
    endif()
    if(DEFINED OBSERVED_SYSROOT_SHA256 AND
       NOT OBSERVED_SYSROOT_SHA256 STREQUAL _sysroot_sha)
      message(FATAL_ERROR "${_id}: sysroot digest mismatch")
    elseif(VERIFY_OBSERVED AND NOT DEFINED OBSERVED_SYSROOT_SHA256)
      message(FATAL_ERROR "Release verification requires sysroot digest")
    endif()
    if(DEFINED OBSERVED_RUNNER_IMAGE_DIGEST AND
       NOT OBSERVED_RUNNER_IMAGE_DIGEST STREQUAL _runner_digest)
      message(FATAL_ERROR "${_id}: runner image digest mismatch")
    elseif(VERIFY_OBSERVED AND NOT DEFINED OBSERVED_RUNNER_IMAGE_DIGEST)
      message(FATAL_ERROR "Release verification requires runner image digest")
    endif()
    if(VERIFY_OBSERVED AND NOT CMAKE_VERSION VERSION_EQUAL _locked_cmake_version)
      message(FATAL_ERROR
        "${_id}: CMake ${CMAKE_VERSION} != ${_locked_cmake_version}")
    endif()
    if(VERIFY_OBSERVED)
      file(SHA256 "${CMAKE_COMMAND}" _observed_cmake_sha)
      if(NOT _observed_cmake_sha STREQUAL _cmake_sha)
        message(FATAL_ERROR "${_id}: CMake executable hash mismatch")
      endif()
    endif()
    message(STATUS "Selected toolchain ${_id}: status=${_status}")
  endif()
  math(EXPR _validated_rows "${_validated_rows} + 1")
endforeach()

if(DEFINED TOOLCHAIN_ID AND NOT _selected_found)
  message(FATAL_ERROR "Unknown toolchain id: ${TOOLCHAIN_ID}")
endif()
message(STATUS "Toolchain lock schema passed: rows=${_validated_rows}")
