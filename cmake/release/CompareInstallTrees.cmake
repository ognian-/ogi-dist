cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS ROOT_A ROOT_B)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "CompareInstallTrees.cmake requires -D${_required}=...")
  endif()
endforeach()
if(NOT DEFINED MANIFEST)
  set(MANIFEST "${CMAKE_CURRENT_LIST_DIR}/expected-install-manifest.txt")
endif()

foreach(_label IN ITEMS A B)
  execute_process(
    COMMAND "${CMAKE_COMMAND}"
      "-DROOT=${ROOT_${_label}}"
      "-DMANIFEST=${MANIFEST}"
      "-DFORBIDDEN_PREFIXES=${FORBIDDEN_PREFIXES}"
      -P "${CMAKE_CURRENT_LIST_DIR}/CheckInstallTree.cmake"
    RESULT_VARIABLE _check_result
    OUTPUT_VARIABLE _check_stdout
    ERROR_VARIABLE _check_stderr)
  if(NOT _check_result EQUAL 0)
    message(FATAL_ERROR
      "Install tree ${_label} failed qualification:\n"
      "${_check_stdout}${_check_stderr}")
  endif()
endforeach()

file(STRINGS "${MANIFEST}" _paths ENCODING UTF-8)
set(_comparison_material "")
set(_differences "")
set(_compared 0)
foreach(_path IN LISTS _paths)
  if(_path STREQUAL "" OR _path MATCHES "^#")
    continue()
  endif()
  file(SHA256 "${ROOT_A}/${_path}" _sha_a)
  file(SHA256 "${ROOT_B}/${_path}" _sha_b)
  if(NOT _sha_a STREQUAL _sha_b)
    list(APPEND _differences "${_path}: ${_sha_a} != ${_sha_b}")
  endif()
  string(APPEND _comparison_material "${_path}\t${_sha_a}\n")
  math(EXPR _compared "${_compared} + 1")
endforeach()
if(_differences)
  string(JOIN "\n" _difference_lines ${_differences})
  message(FATAL_ERROR "Install trees differ:\n${_difference_lines}")
endif()
string(SHA256 _tree_sha256 "${_comparison_material}")
if(DEFINED REPORT_FILE)
  get_filename_component(_report_directory "${REPORT_FILE}" DIRECTORY)
  if(NOT _report_directory STREQUAL "")
    file(MAKE_DIRECTORY "${_report_directory}")
  endif()
  file(WRITE "${REPORT_FILE}"
    "schema_version\t1\n"
    "files_compared\t${_compared}\n"
    "identical\ttrue\n"
    "tree_sha256\t${_tree_sha256}\n")
endif()
message(STATUS
  "Install trees are byte-identical: files=${_compared}; tree_sha256=${_tree_sha256}")
