cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS
    PROBE_URL EXPECTED_SHA256 PROBE_OUTPUT STARTED_FILE STATUS_FILE
    COMPLETED_FILE)
  if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
    message(FATAL_ERROR "Network probe requires -D${_required}=...")
  endif()
endforeach()

if(NOT PROBE_URL MATCHES "^https://")
  message(FATAL_ERROR "Network probe URL must use https")
endif()
string(LENGTH "${EXPECTED_SHA256}" _digest_length)
if(NOT _digest_length EQUAL 64 OR
   NOT EXPECTED_SHA256 MATCHES "^[0-9a-f]+$")
  message(FATAL_ERROR "EXPECTED_SHA256 must be 64 lowercase hexadecimal digits")
endif()

foreach(_path IN ITEMS PROBE_OUTPUT STARTED_FILE STATUS_FILE COMPLETED_FILE)
  cmake_path(ABSOLUTE_PATH ${_path} NORMALIZE OUTPUT_VARIABLE _absolute_path)
  if(NOT "${_absolute_path}" STREQUAL "${${_path}}")
    message(FATAL_ERROR "${_path} must be an absolute normalized path")
  endif()
endforeach()

file(REMOVE
  "${PROBE_OUTPUT}" "${STARTED_FILE}" "${STATUS_FILE}" "${COMPLETED_FILE}")
file(WRITE "${STARTED_FILE}" "network probe started\n")
file(DOWNLOAD "${PROBE_URL}" "${PROBE_OUTPUT}"
  STATUS _download_status
  TLS_VERIFY ON
  TIMEOUT 15
  INACTIVITY_TIMEOUT 5)
list(GET _download_status 0 _download_code)
list(GET _download_status 1 _download_message)
string(REPLACE "\t" " " _download_message "${_download_message}")
string(REPLACE "\r" " " _download_message "${_download_message}")
string(REPLACE "\n" " " _download_message "${_download_message}")
file(WRITE "${STATUS_FILE}"
  "schema_version\t1\n"
  "download_code\t${_download_code}\n"
  "download_message\t${_download_message}\n")
if(NOT _download_code EQUAL 0)
  file(REMOVE "${PROBE_OUTPUT}")
  message(FATAL_ERROR
    "Network probe download failed: ${_download_code}: ${_download_message}")
endif()

file(SHA256 "${PROBE_OUTPUT}" _observed_sha256)
if(NOT _observed_sha256 STREQUAL EXPECTED_SHA256)
  file(REMOVE "${PROBE_OUTPUT}")
  message(FATAL_ERROR
    "Network probe content mismatch: expected=${EXPECTED_SHA256}; "
    "observed=${_observed_sha256}")
endif()
file(WRITE "${COMPLETED_FILE}"
  "network probe completed\nsha256\t${_observed_sha256}\n")
message(STATUS "Network probe reached the pinned HTTPS object")
