cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS
    OUTPUT_DIR PROJECT_VERSION PROJECT_REF TOOLCHAIN_IDS ARTIFACTS GIT)
  if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
    message(FATAL_ERROR
      "GenerateReleaseMetadata.cmake requires -D${_required}=...")
  endif()
endforeach()
if(NOT DEFINED ENV{SOURCE_DATE_EPOCH} OR
   NOT "$ENV{SOURCE_DATE_EPOCH}" MATCHES "^[0-9]+$")
  message(FATAL_ERROR "A numeric SOURCE_DATE_EPOCH is required")
endif()
if(NOT PROJECT_VERSION MATCHES "^[0-9]+\.[0-9]+\.[0-9]+([-.][0-9A-Za-z.-]+)?$" OR
   NOT PROJECT_REF MATCHES "^[0-9a-f]+$")
  message(FATAL_ERROR "PROJECT_VERSION or PROJECT_REF has a noncanonical form")
endif()
string(LENGTH "${PROJECT_REF}" _ref_length)
if(NOT _ref_length EQUAL 40)
  message(FATAL_ERROR "PROJECT_REF must be a full 40-hex commit")
endif()

if(NOT DEFINED SOURCE_ROOT)
  get_filename_component(SOURCE_ROOT
    "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
endif()
cmake_path(ABSOLUTE_PATH SOURCE_ROOT NORMALIZE OUTPUT_VARIABLE _source_root)
if(NOT EXISTS "${GIT}" OR NOT IS_EXECUTABLE "${GIT}")
  message(FATAL_ERROR "GIT must name the explicit locked Git executable")
endif()
execute_process(
  COMMAND "${GIT}" -C "${_source_root}" rev-parse HEAD
  RESULT_VARIABLE _head_result
  OUTPUT_VARIABLE _head_commit
  ERROR_VARIABLE _head_error
  OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT _head_result EQUAL 0 OR
   NOT "${_head_commit}" STREQUAL "${PROJECT_REF}")
  message(FATAL_ERROR
    "PROJECT_REF is not the checked-out source HEAD: ${_head_error}")
endif()
execute_process(
  COMMAND "${GIT}" -C "${_source_root}" status
          --porcelain=v1 --untracked-files=all
  RESULT_VARIABLE _status_result
  OUTPUT_VARIABLE _worktree_status
  ERROR_VARIABLE _status_error
  OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT _status_result EQUAL 0 OR NOT _worktree_status STREQUAL "")
  message(FATAL_ERROR
    "Release metadata requires a clean source checkout: ${_status_error}")
endif()
file(READ "${_source_root}/CMakeLists.txt" _root_cmake)
string(REGEX MATCH
  "project\\([ \t\r\n]*libogi[ \t\r\n]+VERSION[ \t\r\n]+([0-9]+\\.[0-9]+\\.[0-9]+)"
  _project_declaration "${_root_cmake}")
if(NOT "${CMAKE_MATCH_1}" STREQUAL "${PROJECT_VERSION}")
  message(FATAL_ERROR
    "PROJECT_VERSION does not equal the root project VERSION")
endif()
if(NOT DEFINED TOOLCHAIN_LOCK)
  set(TOOLCHAIN_LOCK "${CMAKE_CURRENT_LIST_DIR}/toolchain-lock.tsv")
endif()
cmake_path(ABSOLUTE_PATH OUTPUT_DIR NORMALIZE OUTPUT_VARIABLE _output_dir)
file(MAKE_DIRECTORY "${_output_dir}")

set(_git_argument "-DGIT=${GIT}")

execute_process(
  COMMAND "${CMAKE_COMMAND}" "-DSOURCE_ROOT=${_source_root}"
    ${_git_argument}
    -DREQUIRE_IMPORT_HISTORY=ON
    -P "${CMAKE_CURRENT_LIST_DIR}/CheckThirdPartyProvenance.cmake"
  RESULT_VARIABLE _provenance_result
  OUTPUT_VARIABLE _provenance_stdout
  ERROR_VARIABLE _provenance_stderr)
if(NOT _provenance_result EQUAL 0)
  message(FATAL_ERROR
    "Provenance check failed:\n${_provenance_stdout}${_provenance_stderr}")
endif()

file(STRINGS "${_source_root}/cmake/release/third-party-provenance.tsv"
  _provenance_rows ENCODING UTF-8)
list(POP_FRONT _provenance_rows)
list(FILTER _provenance_rows EXCLUDE REGEX "^[ \t]*(#|$)")
list(LENGTH _provenance_rows _provenance_row_count)
if(NOT _provenance_row_count EQUAL 1)
  message(FATAL_ERROR
    "SBOM generator currently requires exactly the reviewed GCC <meta> row; "
    "extend its package emission before adding other third-party material")
endif()
list(GET _provenance_rows 0 _provenance_row)
string(REPLACE "\t" ";" _provenance_fields "${_provenance_row}")
list(GET _provenance_fields 1 _third_party_id)
list(GET _provenance_fields 4 _third_party_url)
list(GET _provenance_fields 5 _third_party_revision)
list(GET _provenance_fields 14 _third_party_license)
if(NOT _third_party_id STREQUAL "gcc-libstdcxx-meta")
  message(FATAL_ERROR "Unexpected reviewed third-party item: ${_third_party_id}")
endif()
set(_release_license
  "BSD-2-Clause AND (${_third_party_license})")

set(_seen_toolchains "")
foreach(_toolchain_id IN LISTS TOOLCHAIN_IDS)
  list(FIND _seen_toolchains "${_toolchain_id}" _duplicate_toolchain)
  if(NOT _duplicate_toolchain EQUAL -1)
    message(FATAL_ERROR "Duplicate toolchain id: ${_toolchain_id}")
  endif()
  list(APPEND _seen_toolchains "${_toolchain_id}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}"
      "-DLOCK_FILE=${TOOLCHAIN_LOCK}"
      "-DSOURCE_ROOT=${_source_root}"
      ${_git_argument}
      "-DTOOLCHAIN_ID=${_toolchain_id}"
      -DREQUIRE_LOCKED=ON
      -DVERIFY_OBSERVED=OFF
      -P "${CMAKE_CURRENT_LIST_DIR}/CheckToolchainLock.cmake"
    RESULT_VARIABLE _lock_result
    OUTPUT_VARIABLE _lock_stdout
    ERROR_VARIABLE _lock_stderr)
  if(NOT _lock_result EQUAL 0)
    message(FATAL_ERROR
      "Toolchain ${_toolchain_id} is not release-locked:\n"
      "${_lock_stdout}${_lock_stderr}")
  endif()
endforeach()
list(SORT _seen_toolchains)
string(JOIN "," _toolchain_summary ${_seen_toolchains})

set(_artifact_records "")
set(_artifact_names "")
foreach(_artifact IN LISTS ARTIFACTS)
  if(NOT IS_ABSOLUTE "${_artifact}" OR
     NOT EXISTS "${_artifact}" OR IS_DIRECTORY "${_artifact}")
    message(FATAL_ERROR "Artifact must be an existing absolute file: ${_artifact}")
  endif()
  cmake_path(GET _artifact FILENAME _artifact_name)
  cmake_path(GET _artifact PARENT_PATH _artifact_directory)
  cmake_path(ABSOLUTE_PATH _artifact_directory NORMALIZE
    OUTPUT_VARIABLE _artifact_directory)
  if(NOT _artifact_directory STREQUAL _output_dir)
    message(FATAL_ERROR
      "Artifact must reside directly in OUTPUT_DIR: ${_artifact}")
  endif()
  if(NOT _artifact_name MATCHES "^[0-9A-Za-z][0-9A-Za-z._+-]*$" OR
     _artifact_name STREQUAL "SHA256SUMS" OR
     _artifact_name MATCHES "\\.spdx\\.json$")
    message(FATAL_ERROR "Unsafe or reserved artifact name: ${_artifact_name}")
  endif()
  list(FIND _artifact_names "${_artifact_name}" _duplicate_artifact)
  if(NOT _duplicate_artifact EQUAL -1)
    message(FATAL_ERROR "Duplicate artifact basename: ${_artifact_name}")
  endif()
  list(APPEND _artifact_names "${_artifact_name}")
  file(SHA256 "${_artifact}" _artifact_sha256)
  list(APPEND _artifact_records
    "${_artifact_name}|${_artifact_sha256}|${_artifact}")
endforeach()
list(SORT _artifact_records)
set(_expected_artifact_names
  "libogi-${PROJECT_VERSION}.tar"
  "libogi-sdk-${PROJECT_VERSION}.tar"
  "libogi-evidence-${PROJECT_VERSION}.tar"
  "libogi-qualification-${PROJECT_VERSION}.tsv")
list(SORT _expected_artifact_names)
set(_sorted_artifact_names "${_artifact_names}")
list(SORT _sorted_artifact_names)
if(NOT "${_sorted_artifact_names}" STREQUAL "${_expected_artifact_names}")
  message(FATAL_ERROR
    "ARTIFACTS must be the exact source, SDK, evidence, and qualification set")
endif()

function(_ogi_json_escape input output)
  set(_value "${input}")
  string(REPLACE "\\" "\\\\" _value "${_value}")
  string(REPLACE "\"" "\\\"" _value "${_value}")
  string(REPLACE "\n" "\\n" _value "${_value}")
  string(REPLACE "\r" "\\r" _value "${_value}")
  string(REPLACE "\t" "\\t" _value "${_value}")
  set(${output} "${_value}" PARENT_SCOPE)
endfunction()

string(TIMESTAMP _created "%Y-%m-%dT%H:%M:%SZ" UTC)
_ogi_json_escape("${PROJECT_VERSION}" _json_version)
_ogi_json_escape("${PROJECT_REF}" _json_ref)
_ogi_json_escape("${_toolchain_summary}" _json_toolchains)
_ogi_json_escape("${_third_party_id}" _json_third_party_id)
_ogi_json_escape("${_third_party_url}" _json_third_party_url)
_ogi_json_escape("${_third_party_revision}" _json_third_party_revision)
_ogi_json_escape("${_third_party_license}" _json_third_party_license)
_ogi_json_escape("${_release_license}" _json_release_license)
set(_files_json "")
set(_file_relationships "")
set(_first_file ON)
set(_artifact_index 0)
foreach(_record IN LISTS _artifact_records)
  string(REPLACE "|" ";" _parts "${_record}")
  list(GET _parts 0 _artifact_name)
  list(GET _parts 1 _artifact_sha256)
  math(EXPR _artifact_index "${_artifact_index} + 1")
  string(REGEX REPLACE "[^0-9A-Za-z.-]" "-" _artifact_id "${_artifact_name}")
  set(_artifact_id "SPDXRef-Artifact-${_artifact_index}-${_artifact_id}")
  _ogi_json_escape("${_artifact_name}" _json_artifact_name)
  if(NOT _first_file)
    string(APPEND _files_json ",\n")
    string(APPEND _file_relationships ",\n")
  endif()
  set(_first_file OFF)
  string(APPEND _files_json
    "    {\n"
    "      \"fileName\": \"./${_json_artifact_name}\",\n"
    "      \"SPDXID\": \"${_artifact_id}\",\n"
    "      \"checksums\": [{\"algorithm\": \"SHA256\", \"checksumValue\": \"${_artifact_sha256}\"}],\n"
    "      \"licenseConcluded\": \"${_json_release_license}\",\n"
    "      \"copyrightText\": \"NOASSERTION\"\n"
    "    }")
  string(APPEND _file_relationships
    "    {\"spdxElementId\": \"${_artifact_id}\", "
    "\"relationshipType\": \"GENERATED_FROM\", "
    "\"relatedSpdxElement\": \"SPDXRef-Package-libogi\"}")
endforeach()

set(_sbom_name "libogi-${PROJECT_VERSION}.spdx.json")
set(_sbom_path "${_output_dir}/${_sbom_name}")
file(WRITE "${_sbom_path}"
  "{\n"
  "  \"spdxVersion\": \"SPDX-2.3\",\n"
  "  \"dataLicense\": \"CC0-1.0\",\n"
  "  \"SPDXID\": \"SPDXRef-DOCUMENT\",\n"
  "  \"name\": \"libogi-${_json_version}\",\n"
  "  \"documentNamespace\": \"https://github.com/ognian-/libogi/spdx/${_json_version}/${_json_ref}\",\n"
  "  \"creationInfo\": {\n"
  "    \"created\": \"${_created}\",\n"
  "    \"creators\": [\"Tool: libogi-GenerateReleaseMetadata.cmake-1\"]\n"
  "  },\n"
  "  \"documentDescribes\": [\"SPDXRef-Package-libogi\"],\n"
  "  \"packages\": [\n"
  "    {\n"
  "      \"name\": \"libogi\",\n"
  "      \"SPDXID\": \"SPDXRef-Package-libogi\",\n"
  "      \"versionInfo\": \"${_json_version}\",\n"
  "      \"downloadLocation\": \"git+https://github.com/ognian-/libogi.git@${_json_ref}\",\n"
  "      \"filesAnalyzed\": false,\n"
  "      \"licenseConcluded\": \"${_json_release_license}\",\n"
  "      \"licenseDeclared\": \"${_json_release_license}\",\n"
  "      \"copyrightText\": \"Copyright (c) 2026 Ognian Milanov and GCC material copyright Free Software Foundation, Inc.\",\n"
  "      \"comment\": \"Qualified toolchains: ${_json_toolchains}\"\n"
  "    },\n"
  "    {\n"
  "      \"name\": \"${_json_third_party_id}\",\n"
  "      \"SPDXID\": \"SPDXRef-Package-GCC-libstdcxx-meta\",\n"
  "      \"versionInfo\": \"${_json_third_party_revision}\",\n"
  "      \"downloadLocation\": \"git+${_json_third_party_url}@${_json_third_party_revision}\",\n"
  "      \"filesAnalyzed\": false,\n"
  "      \"licenseConcluded\": \"${_json_third_party_license}\",\n"
  "      \"licenseDeclared\": \"${_json_third_party_license}\",\n"
  "      \"copyrightText\": \"Copyright (C) 2025-2026 Free Software Foundation, Inc.\"\n"
  "    }\n"
  "  ],\n"
  "  \"files\": [\n${_files_json}\n  ],\n"
  "  \"relationships\": [\n"
  "    {\"spdxElementId\": \"SPDXRef-DOCUMENT\", \"relationshipType\": \"DESCRIBES\", \"relatedSpdxElement\": \"SPDXRef-Package-libogi\"},\n"
  "    {\"spdxElementId\": \"SPDXRef-Package-libogi\", \"relationshipType\": \"CONTAINS\", \"relatedSpdxElement\": \"SPDXRef-Package-GCC-libstdcxx-meta\"},\n"
  "${_file_relationships}\n"
  "  ]\n"
  "}\n")

file(SHA256 "${_sbom_path}" _sbom_sha256)
set(_checksum_rows "")
foreach(_record IN LISTS _artifact_records)
  string(REPLACE "|" ";" _parts "${_record}")
  list(GET _parts 0 _artifact_name)
  list(GET _parts 1 _artifact_sha256)
  string(APPEND _checksum_rows "${_artifact_sha256}  ${_artifact_name}\n")
endforeach()
string(APPEND _checksum_rows "${_sbom_sha256}  ${_sbom_name}\n")
file(WRITE "${_output_dir}/SHA256SUMS" "${_checksum_rows}")
file(SHA256 "${_output_dir}/SHA256SUMS" _checksums_sha256)

message(STATUS
  "Release metadata generated: sbom=${_sbom_name}:${_sbom_sha256}; SHA256SUMS=${_checksums_sha256}")
