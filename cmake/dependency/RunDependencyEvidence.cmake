cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS
    COMPONENT BINARY MAP LINK_COMMAND LINK_WORKING_DIR OUTPUT_ROOT PLATFORM_ID
    SYMBOL_ALLOWLIST LINK_INPUT_ALLOWLIST LANGUAGE_ABI_ALLOWLIST CXX NM READELF
    STRIP AR)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "RunDependencyEvidence.cmake requires ${_required}")
  endif()
endforeach()

foreach(_artifact IN ITEMS
    BINARY MAP LINK_COMMAND SYMBOL_ALLOWLIST LINK_INPUT_ALLOWLIST
    LANGUAGE_ABI_ALLOWLIST)
  if(NOT EXISTS "${${_artifact}}")
    message(FATAL_ERROR "${_artifact} does not exist: ${${_artifact}}")
  endif()
endforeach()

set(_source_mode FALSE)
if(DEFINED SOURCE AND NOT SOURCE STREQUAL "")
  set(_source_mode TRUE)
  foreach(_required IN ITEMS
      OBJECT SUPPORT_OBJECT ARCHIVE COMPILE_COMMANDS PROPERTIES CPP_INCLUDE
      COMMON_INCLUDE GENERATED_INCLUDE)
    if(NOT DEFINED ${_required} OR NOT EXISTS "${${_required}}")
      message(FATAL_ERROR
        "Source dependency evidence requires existing ${_required}: '${${_required}}'")
    endif()
  endforeach()
endif()

file(STRINGS "${SYMBOL_ALLOWLIST}" _symbol_rows)
list(FILTER _symbol_rows EXCLUDE REGEX "^[ \t]*(#|$)")
set(_allowed_symbols "")
foreach(_row IN LISTS _symbol_rows)
  if(NOT _row MATCHES "^([^\t]+)\t([^\t]+)\t(.+)$")
    message(FATAL_ERROR "Malformed strict symbol policy row: ${_row}")
  endif()
  list(APPEND _allowed_symbols "${CMAKE_MATCH_1}")
endforeach()
list(REMOVE_DUPLICATES _allowed_symbols)
list(SORT _allowed_symbols)

file(STRINGS "${LINK_INPUT_ALLOWLIST}" _link_policy_rows)
list(FILTER _link_policy_rows EXCLUDE REGEX "^[ \t]*(#|$)")
set(_allowed_load_names "")
set(_allowed_dso_names "")
foreach(_row IN LISTS _link_policy_rows)
  if(NOT _row MATCHES "^([^\t]+)\t([^\t]+)\t(.+)$")
    message(FATAL_ERROR "Malformed strict link-input policy row: ${_row}")
  endif()
  set(_input_kind "${CMAKE_MATCH_1}")
  set(_input_name "${CMAKE_MATCH_2}")
  if(NOT _input_kind MATCHES "^(startup|archive|dso)$")
    message(FATAL_ERROR "Unknown strict link-input kind '${_input_kind}'")
  endif()
  list(APPEND _allowed_load_names "${_input_name}")
  if(_input_kind STREQUAL "dso")
    list(APPEND _allowed_dso_names "${_input_name}")
  endif()
endforeach()
list(REMOVE_DUPLICATES _allowed_load_names)
list(REMOVE_DUPLICATES _allowed_dso_names)

file(STRINGS "${LANGUAGE_ABI_ALLOWLIST}" _language_abi_rows)
list(FILTER _language_abi_rows EXCLUDE REGEX "^[ \t]*(#|$)")
set(_allowed_std_regexes "")
foreach(_row IN LISTS _language_abi_rows)
  if(NOT _row MATCHES "^([^\t]+)\t([^\t]+)\t(.+)$")
    message(FATAL_ERROR "Malformed language-ABI policy row: ${_row}")
  endif()
  list(APPEND _allowed_std_regexes "${CMAKE_MATCH_1}")
endforeach()

set(_output "${OUTPUT_ROOT}/${COMPONENT}")
file(MAKE_DIRECTORY "${_output}")

file(COPY_FILE "${BINARY}" "${_output}/${COMPONENT}.final"
  ONLY_IF_DIFFERENT)
set(_final "${_output}/${COMPONENT}.final")
if(NOT STRIP STREQUAL "" AND EXISTS "${STRIP}")
  execute_process(
    COMMAND "${STRIP}" --strip-debug "${_final}"
    RESULT_VARIABLE _strip_result
    OUTPUT_VARIABLE _strip_stdout
    ERROR_VARIABLE _strip_stderr)
  if(NOT _strip_result EQUAL 0)
    message(FATAL_ERROR
      "Could not strip final ${COMPONENT} evidence artifact:\n"
      "${_strip_stdout}${_strip_stderr}")
  endif()
endif()

file(READ "${LINK_COMMAND}" _driver_link_command)
string(STRIP "${_driver_link_command}" _driver_link_command)
file(WRITE "${_output}/driver-link-command.txt"
  "${_driver_link_command}\n")

foreach(_required_fragment IN ITEMS
    "-nodefaultlibs" "-Wl,-z,defs" "-z,now" "--no-undefined" "-lgcc" "-lc")
  string(FIND "${_driver_link_command}" "${_required_fragment}"
    _required_position)
  if(_required_position EQUAL -1)
    message(FATAL_ERROR
      "${COMPONENT} strict link command lacks '${_required_fragment}'")
  endif()
endforeach()

execute_process(
  COMMAND /bin/sh -c "${_driver_link_command} -###"
  WORKING_DIRECTORY "${LINK_WORKING_DIR}"
  RESULT_VARIABLE _driver_result
  OUTPUT_VARIABLE _driver_stdout
  ERROR_VARIABLE _driver_stderr)
set(_driver_expansion "${_driver_stdout}${_driver_stderr}")
if(NOT _driver_result EQUAL 0)
  message(FATAL_ERROR
    "Compiler-driver expansion failed for ${COMPONENT}:\n${_driver_expansion}")
endif()
file(WRITE "${_output}/driver-final-link.txt" "${_driver_expansion}")

foreach(_forbidden_input IN ITEMS
    -lstdc++ -lsupc++ -lc++ -lc++abi -lunwind -lgcc_s
    -static-libstdc++ -static-libgcc -stdlib=libc++
    -latomic -latomic_asneeded -lm -lrt -ldl)
  string(FIND " ${_driver_expansion} " " ${_forbidden_input} "
    _forbidden_position)
  if(NOT _forbidden_position EQUAL -1)
    message(FATAL_ERROR
      "${COMPONENT} driver selected forbidden input '${_forbidden_input}'")
  endif()
endforeach()
if(_driver_expansion MATCHES
   "(^|[ \t\"'])[^ \t\"']*/lib(stdc\\+\\+|supc\\+\\+|c\\+\\+|c\\+\\+abi|unwind|gcc_s|atomic|m|rt|dl)\\.(a|so)([^ \t\"']*)?([ \t\"']|$)")
  message(FATAL_ERROR
    "${COMPONENT} final driver directly names a forbidden runtime library")
endif()

set(_declared_load_names "")
foreach(_declared IN ITEMS OBJECT SUPPORT_OBJECT ARCHIVE)
  if(DEFINED ${_declared} AND NOT "${${_declared}}" STREQUAL "")
    get_filename_component(_declared_name "${${_declared}}" NAME)
    list(APPEND _declared_load_names "${_declared_name}")
  endif()
endforeach()

file(STRINGS "${MAP}" _map_load_lines REGEX "^LOAD[ \t]+")
set(_link_input_evidence "kind\tbasename\tpath\n")
foreach(_load_line IN LISTS _map_load_lines)
  string(REGEX REPLACE "^LOAD[ \t]+" "" _load_path "${_load_line}")
  string(STRIP "${_load_path}" _load_path)
  get_filename_component(_load_name "${_load_path}" NAME)
  if(_load_name IN_LIST _declared_load_names)
    set(_load_kind project)
  elseif(_load_name IN_LIST _allowed_load_names)
    set(_load_kind reviewed-platform)
  else()
    message(FATAL_ERROR
      "${COMPONENT} link map contains unreviewed input '${_load_path}'")
  endif()
  string(APPEND _link_input_evidence
    "${_load_kind}\t${_load_name}\t${_load_path}\n")
endforeach()
if(NOT _map_load_lines)
  message(FATAL_ERROR "${COMPONENT} link map contains no LOAD inventory")
endif()
file(WRITE "${_output}/link-inputs.tsv" "${_link_input_evidence}")
file(COPY_FILE "${MAP}" "${_output}/link-map.txt" ONLY_IF_DIFFERENT)

file(READ "${MAP}" _map_text)
string(REGEX MATCHALL "[^ \t\n]+\\.a\\([^\)\n]+\\)"
  _archive_member_tokens "${_map_text}")
list(REMOVE_DUPLICATES _archive_member_tokens)
list(SORT _archive_member_tokens)
set(_archive_member_evidence "archive-member\n")
foreach(_member IN LISTS _archive_member_tokens)
  string(REGEX REPLACE "\\(.*$" "" _member_archive "${_member}")
  get_filename_component(_member_archive_name "${_member_archive}" NAME)
  if(NOT DEFINED ARCHIVE OR ARCHIVE STREQUAL "")
    message(FATAL_ERROR
      "${COMPONENT} unexpectedly extracted archive member '${_member}'")
  endif()
  get_filename_component(_project_archive_name "${ARCHIVE}" NAME)
  if(NOT _member_archive_name STREQUAL _project_archive_name)
    message(FATAL_ERROR
      "${COMPONENT} extracted unreviewed archive member '${_member}'")
  endif()
  string(APPEND _archive_member_evidence "${_member}\n")
endforeach()
file(WRITE "${_output}/archive-extraction.txt"
  "${_archive_member_evidence}")

if(DEFINED ARCHIVE AND NOT ARCHIVE STREQUAL "")
  if(NOT _archive_member_tokens)
    message(FATAL_ERROR
      "${COMPONENT} link map does not prove project archive extraction")
  endif()
  execute_process(
    COMMAND "${AR}" t "${ARCHIVE}"
    RESULT_VARIABLE _ar_result
    OUTPUT_VARIABLE _ar_stdout
    ERROR_VARIABLE _ar_stderr)
  if(NOT _ar_result EQUAL 0 OR _ar_stdout STREQUAL "")
    message(FATAL_ERROR
      "Archive inventory failed for ${COMPONENT}:\n${_ar_stdout}${_ar_stderr}")
  endif()
  file(WRITE "${_output}/archive-members.txt" "${_ar_stdout}")
endif()

if(_source_mode)
  execute_process(
    COMMAND "${CXX}" -std=c++26 -freflection -nostdinc++ -fno-exceptions
            -fno-rtti -pthread -DOGI_STRICT_RUNTIME=1 -D_GNU_SOURCE
            "-I${CPP_INCLUDE}" "-I${COMMON_INCLUDE}" "-I${GENERATED_INCLUDE}"
            -E -H "${SOURCE}" -o /dev/null
    RESULT_VARIABLE _trace_result
    OUTPUT_VARIABLE _trace_stdout
    ERROR_VARIABLE _trace_stderr)
  if(NOT _trace_result EQUAL 0)
    message(FATAL_ERROR
      "Include trace failed for ${COMPONENT}:\n${_trace_stdout}${_trace_stderr}")
  endif()
  set(_include_trace "${_trace_stdout}${_trace_stderr}")
  file(WRITE "${_output}/include-trace.txt" "${_include_trace}")
  if(_include_trace MATCHES
     "(/usr/include/c\\+\\+|/include/c\\+\\+/[0-9]|/c\\+\\+/v1/|/libcxx/include/)")
    message(FATAL_ERROR
      "${COMPONENT} resolved a hosted C++ header despite -nostdinc++")
  endif()

  execute_process(
    COMMAND "${CXX}" -std=c++26 -freflection -nostdinc++ -fno-exceptions
            -fno-rtti -pthread -DOGI_STRICT_RUNTIME=1 -D_GNU_SOURCE
            "-I${CPP_INCLUDE}" "-I${COMMON_INCLUDE}" "-I${GENERATED_INCLUDE}"
            -M "${SOURCE}"
    RESULT_VARIABLE _deps_result
    OUTPUT_VARIABLE _deps_stdout
    ERROR_VARIABLE _deps_stderr)
  if(NOT _deps_result EQUAL 0)
    message(FATAL_ERROR
      "Dependency trace failed for ${COMPONENT}:\n${_deps_stdout}${_deps_stderr}")
  endif()
  file(WRITE "${_output}/compiler-dependencies.d" "${_deps_stdout}")

  file(READ "${COMPILE_COMMANDS}" _compile_commands)
  string(JSON _compile_command_count LENGTH "${_compile_commands}")
  set(_surface_compile_command "")
  if(_compile_command_count GREATER 0)
    math(EXPR _last_compile_command "${_compile_command_count} - 1")
    foreach(_command_index RANGE 0 ${_last_compile_command})
      string(JSON _command_source GET "${_compile_commands}"
        ${_command_index} file)
      if(_command_source STREQUAL SOURCE)
        string(JSON _surface_compile_command GET "${_compile_commands}"
          ${_command_index} command)
        break()
      endif()
    endforeach()
  endif()
  foreach(_required_compile_flag IN ITEMS
      -nostdinc++ -freflection -fno-exceptions -fno-rtti
      -DOGI_STRICT_RUNTIME=1)
    string(FIND "${_surface_compile_command}" "${_required_compile_flag}"
      _compile_flag_position)
    if(_surface_compile_command STREQUAL "" OR
       _compile_flag_position EQUAL -1)
      message(FATAL_ERROR
        "compile_commands.json lacks ${COMPONENT} or exported "
        "'${_required_compile_flag}'")
    endif()
  endforeach()
  file(READ "${PROPERTIES}" _source_properties)
  if("${_surface_compile_command}\n${_source_properties}" MATCHES
     "(/usr/include/c\\+\\+|/include/c\\+\\+/[0-9]|/c\\+\\+/v1/|/libcxx/include/)")
    message(FATAL_ERROR
      "${COMPONENT} compile command or target property injects a hosted C++ root")
  endif()
  file(WRITE "${_output}/compile-commands.json" "${_compile_commands}")
  file(WRITE "${_output}/compiler-command.txt"
    "${_surface_compile_command}\n")
  file(WRITE "${_output}/source-target-properties.txt" "${_source_properties}")
endif()

set(_forbidden_facts "")
set(_observed_undefined "")
set(_identified_std "")
set(_manifest "kind\tstage\tsize\tsha256\tpath\n")
set(_artifact_count 0)

macro(_ogi_scan_artifact _kind _stage _path _dynamic _support)
  math(EXPR _artifact_count "${_artifact_count} + 1")
  file(SIZE "${_path}" _artifact_size)
  file(SHA256 "${_path}" _artifact_sha)
  string(APPEND _manifest
    "${_kind}\t${_stage}\t${_artifact_size}\t${_artifact_sha}\t${_path}\n")

  foreach(_nm_mode IN ITEMS defined undefined)
    if(_nm_mode STREQUAL "defined")
      set(_nm_flag --defined-only)
    else()
      set(_nm_flag --undefined-only)
    endif()
    execute_process(
      COMMAND "${NM}" ${_nm_flag} --format=posix "${_path}"
      RESULT_VARIABLE _nm_raw_result
      OUTPUT_VARIABLE _nm_raw
      ERROR_VARIABLE _nm_raw_error)
    execute_process(
      COMMAND "${NM}" -C ${_nm_flag} --format=posix "${_path}"
      RESULT_VARIABLE _nm_demangled_result
      OUTPUT_VARIABLE _nm_demangled
      ERROR_VARIABLE _nm_demangled_error)
    if(NOT _nm_raw_result EQUAL 0 OR NOT _nm_demangled_result EQUAL 0)
      message(FATAL_ERROR
        "nm failed for ${COMPONENT} ${_kind}/${_stage}/${_nm_mode}:\n"
        "${_nm_raw_error}${_nm_demangled_error}")
    endif()
    file(WRITE "${_output}/${_kind}-${_stage}-${_nm_mode}.raw.tsv"
      "${_nm_raw}")
    file(WRITE "${_output}/${_kind}-${_stage}-${_nm_mode}.demangled.tsv"
      "${_nm_demangled}")

    string(REPLACE "\n" ";" _symbol_lines "${_nm_raw}")
    foreach(_symbol_line IN LISTS _symbol_lines)
      if(NOT _symbol_line MATCHES "^([^ ]+) +([A-Za-z?])")
        continue()
      endif()
      set(_symbol "${CMAKE_MATCH_1}")
      set(_type "${CMAKE_MATCH_2}")

      set(_is_forbidden FALSE)
      if(_symbol MATCHES
         "^(__cxa_|__gxx_personality|_Unwind_|DW\\.ref\\.__gxx_personality|atexit$|__atomic_)" OR
         _symbol MATCHES "^_ZT(I|S)" OR
         _symbol MATCHES "__cxxabiv1" OR
         _symbol MATCHES "^_ZNSt13exception_ptr" OR
         _symbol MATCHES "^_ZSt(17current_exception|17rethrow_exception)")
        set(_is_forbidden TRUE)
      endif()
      # GCC's reviewed crtbegin object defines this reserved anchor even when
      # no project object references it. It is forbidden everywhere except as
      # a resolved definition in the final executable image.
      if(_symbol STREQUAL "__dso_handle" AND
         (NOT "${_kind}" STREQUAL "binary" OR
          _nm_mode STREQUAL "undefined"))
        set(_is_forbidden TRUE)
      endif()
      if(_symbol MATCHES "^_Z(n[aw]|d[la])" AND
         NOT _symbol MATCHES "^(_ZnwmPv|_ZnamPv|_ZdlPvS_|_ZdaPvS_)$")
        set(_is_forbidden TRUE)
      endif()
      if(_is_forbidden)
        list(APPEND _forbidden_facts
          "${_kind}\t${_stage}\t${_nm_mode}\t${_symbol}")
      endif()

      set(_is_std_symbol FALSE)
      if(_symbol MATCHES "^_Z(St|N[KOR]?St|T[IVST]St)")
        set(_is_std_symbol TRUE)
      endif()
      if(_is_std_symbol)
        if(_nm_mode STREQUAL "undefined")
          list(APPEND _forbidden_facts
            "${_kind}\t${_stage}\tundefined-std\t${_symbol}")
        else()
          set(_std_allowed FALSE)
          foreach(_std_regex IN LISTS _allowed_std_regexes)
            if(_symbol MATCHES "${_std_regex}")
              set(_std_allowed TRUE)
              break()
            endif()
          endforeach()
          if(_std_allowed)
            list(APPEND _identified_std
              "${_kind}\t${_stage}\t${_symbol}")
          else()
            list(APPEND _forbidden_facts
              "${_kind}\t${_stage}\tunidentified-std\t${_symbol}")
          endif()
        endif()
      endif()

      if(_nm_mode STREQUAL "undefined" AND _type STREQUAL "U")
        set(_undefined_allowed FALSE)
        if(${_support} AND
           _symbol MATCHES "^ogi_dependency_[A-Za-z0-9_]+_probe$")
          set(_undefined_allowed TRUE)
        elseif(_symbol IN_LIST _allowed_symbols)
          set(_undefined_allowed TRUE)
        endif()
        if(NOT _undefined_allowed)
          list(APPEND _forbidden_facts
            "${_kind}\t${_stage}\tunreviewed-undefined\t${_symbol}")
        else()
          list(APPEND _observed_undefined
            "${_kind}\t${_stage}\t${_symbol}")
        endif()
      endif()
    endforeach()
  endforeach()

  execute_process(
    COMMAND "${READELF}" -Ws "${_path}"
    RESULT_VARIABLE _readelf_symbols_result
    OUTPUT_VARIABLE _readelf_symbols
    ERROR_VARIABLE _readelf_symbols_error)
  if(NOT _readelf_symbols_result EQUAL 0)
    message(FATAL_ERROR
      "readelf -Ws failed for ${COMPONENT} ${_kind}/${_stage}: "
      "${_readelf_symbols_error}")
  endif()
  file(WRITE "${_output}/${_kind}-${_stage}-readelf-symbols.txt"
    "${_readelf_symbols}")

  if(${_dynamic})
    execute_process(
      COMMAND "${NM}" -D --undefined-only --format=posix "${_path}"
      RESULT_VARIABLE _nm_dynamic_result
      OUTPUT_VARIABLE _nm_dynamic_raw
      ERROR_VARIABLE _nm_dynamic_error)
    execute_process(
      COMMAND "${NM}" -D -C --undefined-only --format=posix "${_path}"
      RESULT_VARIABLE _nm_dynamic_demangled_result
      OUTPUT_VARIABLE _nm_dynamic_demangled
      ERROR_VARIABLE _nm_dynamic_demangled_error)
    if(NOT _nm_dynamic_result EQUAL 0 OR
       NOT _nm_dynamic_demangled_result EQUAL 0)
      message(FATAL_ERROR
        "Dynamic nm failed for ${COMPONENT} ${_stage}:\n"
        "${_nm_dynamic_error}${_nm_dynamic_demangled_error}")
    endif()
    file(WRITE "${_output}/${_kind}-${_stage}-dynamic-undefined.raw.tsv"
      "${_nm_dynamic_raw}")
    file(WRITE "${_output}/${_kind}-${_stage}-dynamic-undefined.demangled.tsv"
      "${_nm_dynamic_demangled}")

    execute_process(
      COMMAND "${READELF}" -d "${_path}"
      RESULT_VARIABLE _readelf_dynamic_result
      OUTPUT_VARIABLE _readelf_dynamic
      ERROR_VARIABLE _readelf_dynamic_error)
    execute_process(
      COMMAND "${READELF}" --version-info "${_path}"
      RESULT_VARIABLE _readelf_version_result
      OUTPUT_VARIABLE _readelf_version
      ERROR_VARIABLE _readelf_version_error)
    if(NOT _readelf_dynamic_result EQUAL 0 OR
       NOT _readelf_version_result EQUAL 0)
      message(FATAL_ERROR
        "readelf dynamic scan failed for ${COMPONENT} ${_stage}:\n"
        "${_readelf_dynamic_error}${_readelf_version_error}")
    endif()
    file(WRITE "${_output}/${_kind}-${_stage}-dynamic.txt"
      "${_readelf_dynamic}")
    file(WRITE "${_output}/${_kind}-${_stage}-versions.txt"
      "${_readelf_version}")

    if(_readelf_dynamic MATCHES "\\((RPATH|RUNPATH)\\)")
      list(APPEND _forbidden_facts
        "${_kind}\t${_stage}\tdynamic-path\tRPATH/RUNPATH")
    endif()
    if(NOT _readelf_dynamic MATCHES "BIND_NOW|Flags: NOW")
      list(APPEND _forbidden_facts
        "${_kind}\t${_stage}\tdynamic-policy\tmissing-BIND_NOW")
    endif()
    if(_readelf_version MATCHES "(GLIBCXX|CXXABI|GCC)_[0-9]")
      list(APPEND _forbidden_facts
        "${_kind}\t${_stage}\tversion\thosted-or-shared-helper")
    endif()

    string(REPLACE "\n" ";" _dynamic_lines "${_readelf_dynamic}")
    foreach(_dynamic_line IN LISTS _dynamic_lines)
      if(_dynamic_line MATCHES "Shared library: \\[([^]]+)\\]")
        set(_needed "${CMAKE_MATCH_1}")
        if(NOT _needed IN_LIST _allowed_dso_names)
          list(APPEND _forbidden_facts
            "${_kind}\t${_stage}\tneeded\t${_needed}")
        endif()
      endif()
    endforeach()
  endif()
endmacro()

if(DEFINED OBJECT AND NOT OBJECT STREQUAL "")
  _ogi_scan_artifact(object pre "${OBJECT}" FALSE FALSE)
endif()
if(DEFINED SUPPORT_OBJECT AND NOT SUPPORT_OBJECT STREQUAL "")
  _ogi_scan_artifact(support-object pre "${SUPPORT_OBJECT}" FALSE TRUE)
endif()
if(DEFINED ARCHIVE AND NOT ARCHIVE STREQUAL "")
  _ogi_scan_artifact(archive pre "${ARCHIVE}" FALSE FALSE)
endif()
_ogi_scan_artifact(binary pre "${BINARY}" TRUE FALSE)
_ogi_scan_artifact(binary final "${_final}" TRUE FALSE)

list(REMOVE_DUPLICATES _forbidden_facts)
list(SORT _forbidden_facts)
string(REPLACE ";" "\n" _forbidden_text "${_forbidden_facts}")
file(WRITE "${_output}/forbidden-facts.tsv" "${_forbidden_text}\n")
if(_forbidden_facts)
  string(REPLACE ";" "\n  " _forbidden_message "${_forbidden_facts}")
  message(FATAL_ERROR
    "${COMPONENT} violates the waiver-free strict dependency policy:\n"
    "  ${_forbidden_message}")
endif()

list(REMOVE_DUPLICATES _observed_undefined)
list(SORT _observed_undefined)
string(REPLACE ";" "\n" _observed_undefined_text "${_observed_undefined}")
file(WRITE "${_output}/observed-undefined.tsv"
  "kind\tstage\tsymbol\n${_observed_undefined_text}\n")
list(REMOVE_DUPLICATES _identified_std)
list(SORT _identified_std)
string(REPLACE ";" "\n" _identified_std_text "${_identified_std}")
file(WRITE "${_output}/identified-std-symbols.tsv"
  "kind\tstage\tsymbol\n${_identified_std_text}\n")
file(WRITE "${_output}/artifact-manifest.tsv" "${_manifest}")

list(LENGTH _observed_undefined _undefined_count)
list(LENGTH _identified_std _std_count)
list(LENGTH _archive_member_tokens _archive_member_count)
file(WRITE "${_output}/summary.json"
  "{\n"
  "  \"schema\": 2,\n"
  "  \"component\": \"${COMPONENT}\",\n"
  "  \"platform_policy\": \"${PLATFORM_ID}\",\n"
  "  \"artifacts\": ${_artifact_count},\n"
  "  \"forbidden_facts\": 0,\n"
  "  \"observed_undefined_rows\": ${_undefined_count},\n"
  "  \"identified_std_rows\": ${_std_count},\n"
  "  \"compiler_helper_members\": 0,\n"
  "  \"project_archive_member_rows\": ${_archive_member_count},\n"
  "  \"nodefaultlibs\": true,\n"
  "  \"eager_binding\": true,\n"
  "  \"pre_strip_scanned\": true,\n"
  "  \"final_scanned\": true\n"
  "}\n")

message(STATUS
  "${COMPONENT} passed waiver-free strict dependency policy ${PLATFORM_ID}")
