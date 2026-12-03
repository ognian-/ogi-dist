cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS
    SOURCE_DIR PROJECT_BINARY_DIR BINARY_DIR CXX NM READELF STRIP AR BUILD_TYPE
    PLATFORM_ID SYMBOL_ALLOWLIST LINK_INPUT_ALLOWLIST LANGUAGE_ABI_ALLOWLIST)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "TestInstalledPackage.cmake requires ${_required}")
  endif()
endforeach()

set(_work "${BINARY_DIR}/relocated-package-probe")
set(_package_build "${_work}/isolated-package-build")
set(_stage "${_work}/stage-that-must-disappear")
set(_relocated "${_work}/relocated-prefix")
set(_custom_root "sdk")
set(_custom_libdir "${_custom_root}/lib")
set(_custom_includedir "${_custom_root}/include")
set(_custom_datadir "${_custom_root}/share")
set(_package_root "${_relocated}/${_custom_root}")
set(_consumer_source "${_work}/consumer-source")
set(_core_build "${_work}/core-build")
set(_default_consumer_build "${_work}/default-consumer-build")
set(_full_build "${_work}/full-build")
set(_version_build "${_work}/incompatible-version-build")
set(_threading_negative_build "${_work}/threading-disabled-build")

file(REMOVE_RECURSE "${_work}")
file(MAKE_DIRECTORY "${_work}" "${_consumer_source}")

execute_process(
  COMMAND "${CMAKE_COMMAND}"
          -S "${SOURCE_DIR}" -B "${_package_build}"
          -G "Unix Makefiles"
          "-DCMAKE_CXX_COMPILER=${CXX}"
          "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}"
          -DBUILD_TESTING=OFF
          -DOGI_ENABLE_STDLIB_BASELINES=OFF
          "-DCMAKE_INSTALL_LIBDIR=${_custom_libdir}"
          "-DCMAKE_INSTALL_INCLUDEDIR=${_custom_includedir}"
          "-DCMAKE_INSTALL_DATAROOTDIR=${_custom_datadir}"
  RESULT_VARIABLE _package_configure_result
  OUTPUT_VARIABLE _package_configure_stdout
  ERROR_VARIABLE _package_configure_stderr)
if(NOT _package_configure_result EQUAL 0)
  message(FATAL_ERROR
    "Isolated custom-layout package configure failed:\n"
    "${_package_configure_stdout}${_package_configure_stderr}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${_package_build}"
          --prefix "${_stage}"
  RESULT_VARIABLE _install_result
  OUTPUT_VARIABLE _install_stdout
  ERROR_VARIABLE _install_stderr)
if(NOT _install_result EQUAL 0)
  message(FATAL_ERROR
    "Staging install failed:\n${_install_stdout}${_install_stderr}")
endif()
file(RENAME "${_stage}" "${_relocated}")
if(EXISTS "${_stage}")
  message(FATAL_ERROR "Original staging prefix still exists after relocation")
endif()

file(COPY "${SOURCE_DIR}/cmake/dependency/installed"
  DESTINATION "${_consumer_source}")
file(COPY "${SOURCE_DIR}/cmake/dependency/consumers"
  DESTINATION "${_consumer_source}")

set(_common_configure_args
  -G "Unix Makefiles"
  "-DCMAKE_CXX_COMPILER=${CXX}"
  "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}"
  "-DOgi_ROOT=${_package_root}"
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=FALSE
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=FALSE)

execute_process(
  COMMAND "${CMAKE_COMMAND}"
          -S "${_consumer_source}/installed" -B "${_core_build}"
          ${_common_configure_args}
          -DOGI_CORE_ONLY=ON
          -DCMAKE_DISABLE_FIND_PACKAGE_Threads=TRUE
  RESULT_VARIABLE _core_configure_result
  OUTPUT_VARIABLE _core_configure_stdout
  ERROR_VARIABLE _core_configure_stderr)
if(NOT _core_configure_result EQUAL 0)
  message(FATAL_ERROR
    "Relocated core-only configure failed with Threads disabled:\n"
    "${_core_configure_stdout}${_core_configure_stderr}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${_core_build}" -j2
  RESULT_VARIABLE _core_build_result
  OUTPUT_VARIABLE _core_build_stdout
  ERROR_VARIABLE _core_build_stderr)
if(NOT _core_build_result EQUAL 0)
  message(FATAL_ERROR
    "Relocated core-only build failed:\n${_core_build_stdout}${_core_build_stderr}")
endif()
execute_process(
  COMMAND "${_core_build}/ogi_installed_core"
  RESULT_VARIABLE _core_run_result)
if(NOT _core_run_result EQUAL 0)
  message(FATAL_ERROR "Relocated core-only consumer returned ${_core_run_result}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}"
          -S "${_consumer_source}/installed"
          -B "${_threading_negative_build}"
          ${_common_configure_args}
          -DOGI_THREADING_ONLY=ON
          -DCMAKE_DISABLE_FIND_PACKAGE_Threads=TRUE
  RESULT_VARIABLE _threading_negative_result
  OUTPUT_VARIABLE _threading_negative_stdout
  ERROR_VARIABLE _threading_negative_stderr)
if(_threading_negative_result EQUAL 0)
  message(FATAL_ERROR
    "Threading component configured even though its required Threads package "
    "was explicitly disabled")
endif()
set(_threading_negative_output
  "${_threading_negative_stdout}${_threading_negative_stderr}")
if(NOT _threading_negative_output MATCHES
   "Threads.*disabled|find_package for module Threads")
  message(FATAL_ERROR
    "Threading/Threads negative probe failed for an unexpected reason:\n"
    "${_threading_negative_output}")
endif()
file(WRITE "${_work}/threading-disabled.diagnostic.txt"
  "${_threading_negative_output}")

execute_process(
  COMMAND "${CMAKE_COMMAND}"
          -S "${_consumer_source}/installed"
          -B "${_default_consumer_build}"
          ${_common_configure_args}
          -DOGI_DEFAULT_ONLY=ON
  RESULT_VARIABLE _default_consumer_configure_result
  OUTPUT_VARIABLE _default_consumer_configure_stdout
  ERROR_VARIABLE _default_consumer_configure_stderr)
if(NOT _default_consumer_configure_result EQUAL 0)
  message(FATAL_ERROR
    "Default-component compatibility configure failed:\n"
    "${_default_consumer_configure_stdout}${_default_consumer_configure_stderr}")
endif()
execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${_default_consumer_build}" -j2
  RESULT_VARIABLE _default_consumer_build_result
  OUTPUT_VARIABLE _default_consumer_build_stdout
  ERROR_VARIABLE _default_consumer_build_stderr)
if(NOT _default_consumer_build_result EQUAL 0)
  message(FATAL_ERROR
    "Default-component compatibility build failed:\n"
    "${_default_consumer_build_stdout}${_default_consumer_build_stderr}")
endif()
execute_process(
  COMMAND "${_default_consumer_build}/ogi_installed_common"
  RESULT_VARIABLE _default_consumer_run_result)
if(NOT _default_consumer_run_result EQUAL 0)
  message(FATAL_ERROR
    "Default-component compatibility consumer returned ${_default_consumer_run_result}")
endif()

file(READ "${_core_build}/target-properties.txt" _core_properties)
file(READ "${_core_build}/compile_commands.json" _core_compile_commands)
string(JSON _core_command_count LENGTH "${_core_compile_commands}")
set(_core_compile_command "")
math(EXPR _core_command_last "${_core_command_count} - 1")
foreach(_command_index RANGE 0 ${_core_command_last})
  string(JSON _command_source GET "${_core_compile_commands}"
    ${_command_index} file)
  if(_command_source MATCHES "/consumers/core\\.cpp$")
    string(JSON _core_compile_command GET "${_core_compile_commands}"
      ${_command_index} command)
  endif()
endforeach()
if(_core_properties MATCHES "Threads::Threads" OR
   _core_compile_command MATCHES "(^|[ ;])-pthread([ ;]|$)")
  message(FATAL_ERROR
    "Core-only installed consumer acquired an unintended Threads requirement")
endif()
if(NOT _core_compile_command MATCHES "-nostdinc\\+\\+" OR
   NOT _core_compile_command MATCHES "-freflection" OR
   NOT _core_compile_command MATCHES "-fno-exceptions" OR
   NOT _core_compile_command MATCHES "-fno-rtti" OR
   NOT _core_compile_command MATCHES "OGI_STRICT_RUNTIME=1")
  message(FATAL_ERROR
    "Core-only installed consumer did not receive the requested strict profile")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}"
          -S "${_consumer_source}/installed" -B "${_full_build}"
          ${_common_configure_args}
          "-DOGI_INSTALLED_EXAMPLE=${_relocated}/${_custom_datadir}/doc/libogi/examples/planned_runtime.cpp"
  RESULT_VARIABLE _full_configure_result
  OUTPUT_VARIABLE _full_configure_stdout
  ERROR_VARIABLE _full_configure_stderr)
if(NOT _full_configure_result EQUAL 0)
  message(FATAL_ERROR
    "Relocated all-component configure failed:\n"
    "${_full_configure_stdout}${_full_configure_stderr}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${_full_build}" -j2
  RESULT_VARIABLE _full_build_result
  OUTPUT_VARIABLE _full_build_stdout
  ERROR_VARIABLE _full_build_stderr)
if(NOT _full_build_result EQUAL 0)
  message(FATAL_ERROR
    "Relocated all-component build failed:\n${_full_build_stdout}${_full_build_stderr}")
endif()

foreach(_consumer IN ITEMS
    cppmagic core threading executor coroutine reactor common
    strict_new_surface)
  execute_process(
    COMMAND "${_full_build}/ogi_installed_${_consumer}"
    RESULT_VARIABLE _consumer_result)
  if(NOT _consumer_result EQUAL 0)
    message(FATAL_ERROR
      "Installed ${_consumer} consumer returned ${_consumer_result}")
  endif()
endforeach()
execute_process(
  COMMAND "${_full_build}/ogi_installed_planned_runtime"
  RESULT_VARIABLE _planned_runtime_result)
if(NOT _planned_runtime_result EQUAL 0)
  message(FATAL_ERROR
    "Installed planned-runtime example returned ${_planned_runtime_result}")
endif()
execute_process(
  COMMAND "${_full_build}/ogi_installed_hosted_compat"
  RESULT_VARIABLE _hosted_consumer_result)
if(NOT _hosted_consumer_result EQUAL 0)
  message(FATAL_ERROR
    "Installed hosted compatibility consumer returned ${_hosted_consumer_result}")
endif()

file(READ "${_full_build}/target-properties.txt" _full_properties)
file(READ "${_full_build}/compile_commands.json" _full_compile_commands)
if(NOT _full_properties MATCHES "Threads::Threads")
  message(FATAL_ERROR
    "System-component export does not expose its Threads dependency")
endif()
if(_full_properties MATCHES "strict\\.links=[^\n]*ogi::hosted")
  message(FATAL_ERROR
    "Installed strict policy acquired the hosted compatibility target")
endif()
string(JSON _full_command_count LENGTH "${_full_compile_commands}")
math(EXPR _full_command_last "${_full_command_count} - 1")
set(_normal_sources_seen "")
set(_strict_command "")
set(_hosted_command "")
set(_planned_runtime_command "")
foreach(_command_index RANGE 0 ${_full_command_last})
  string(JSON _command_source GET "${_full_compile_commands}"
    ${_command_index} file)
  string(JSON _command_line GET "${_full_compile_commands}"
    ${_command_index} command)
  if(_command_source MATCHES "/consumers/(cppmagic|core|threading|executor|coroutine|reactor|common)\\.cpp$")
    set(_normal_component "${CMAKE_MATCH_1}")
    if(NOT _command_line MATCHES "-nostdinc\\+\\+" OR
       NOT _command_line MATCHES "-freflection" OR
       NOT _command_line MATCHES "-fno-exceptions" OR
       NOT _command_line MATCHES "-fno-rtti" OR
       NOT _command_line MATCHES "OGI_STRICT_RUNTIME=1" OR
       _command_line MATCHES "OGI_HOSTED_CXX_RUNTIME=1")
      message(FATAL_ERROR
        "Installed ${_normal_component} command lacks the isolated strict policy")
    endif()
    list(APPEND _normal_sources_seen "${_normal_component}")
  elseif(_command_source MATCHES "/consumers/strict_new_surface\\.cpp$")
    set(_strict_command "${_command_line}")
  elseif(_command_source MATCHES "/consumers/hosted\\.cpp$")
    set(_hosted_command "${_command_line}")
  elseif(_command_source STREQUAL
         "${_relocated}/${_custom_datadir}/doc/libogi/examples/planned_runtime.cpp")
    set(_planned_runtime_command "${_command_line}")
  endif()
endforeach()
list(REMOVE_DUPLICATES _normal_sources_seen)
list(LENGTH _normal_sources_seen _normal_sources_seen_count)
if(NOT _normal_sources_seen_count EQUAL 7 OR
   _strict_command STREQUAL "" OR
   NOT _strict_command MATCHES "-nostdinc\\+\\+" OR
   NOT _strict_command MATCHES "-freflection" OR
   NOT _strict_command MATCHES "-fno-exceptions" OR
   NOT _strict_command MATCHES "-fno-rtti" OR
   NOT _strict_command MATCHES "OGI_STRICT_RUNTIME=1" OR
   _hosted_command STREQUAL "" OR
   NOT _hosted_command MATCHES "OGI_HOSTED_CXX_RUNTIME=1" OR
   _hosted_command MATCHES "OGI_STRICT_RUNTIME=1" OR
   _planned_runtime_command STREQUAL "" OR
   NOT _planned_runtime_command MATCHES "-nostdinc\\+\\+" OR
   NOT _planned_runtime_command MATCHES "-freflection" OR
   NOT _planned_runtime_command MATCHES "-fno-exceptions" OR
   NOT _planned_runtime_command MATCHES "-fno-rtti" OR
   NOT _planned_runtime_command MATCHES "OGI_STRICT_RUNTIME=1" OR
   NOT _planned_runtime_command MATCHES "OGI_RUNTIME_TEST_HOOKS=1")
  message(FATAL_ERROR
    "Installed commands do not prove isolated strict and hosted policies")
endif()
if(_full_compile_commands MATCHES
   "(/usr/include/c\\+\\+|/include/c\\+\\+/[0-9]|/c\\+\\+/v1/|/libcxx/include/)")
  message(FATAL_ERROR
    "Installed consumer command injects a hosted C++ include root")
endif()

function(_ogi_find_installed_object target source_name output)
  file(GLOB_RECURSE _object_candidates LIST_DIRECTORIES FALSE
    "${_full_build}/CMakeFiles/${target}.dir/*.o")
  set(_match "")
  foreach(_candidate IN LISTS _object_candidates)
    if(_candidate MATCHES "/${source_name}\\.cpp\\.o$")
      if(NOT _match STREQUAL "")
        message(FATAL_ERROR
          "Found duplicate ${source_name}.cpp objects for ${target}")
      endif()
      set(_match "${_candidate}")
    endif()
  endforeach()
  if(_match STREQUAL "")
    message(FATAL_ERROR
      "Could not find ${source_name}.cpp object for ${target}")
  endif()
  set(${output} "${_match}" PARENT_SCOPE)
endfunction()

set(_installed_evidence_root "${_work}/strict-installed-evidence")
foreach(_consumer IN ITEMS
    cppmagic core threading executor coroutine reactor common)
  set(_target "ogi_installed_${_consumer}")
  _ogi_find_installed_object("${_target}" "${_consumer}" _component_object)
  _ogi_find_installed_object("${_target}" main _support_object)
  execute_process(
    COMMAND "${CMAKE_COMMAND}"
      "-DCOMPONENT=installed-${_consumer}"
      "-DOBJECT=${_component_object}"
      "-DSUPPORT_OBJECT=${_support_object}"
      "-DBINARY=${_full_build}/${_target}"
      "-DMAP=${_full_build}/${_target}.map"
      "-DLINK_COMMAND=${_full_build}/CMakeFiles/${_target}.dir/link.txt"
      "-DLINK_WORKING_DIR=${_full_build}"
      "-DOUTPUT_ROOT=${_installed_evidence_root}"
      "-DPLATFORM_ID=${PLATFORM_ID}"
      "-DSYMBOL_ALLOWLIST=${SYMBOL_ALLOWLIST}"
      "-DLINK_INPUT_ALLOWLIST=${LINK_INPUT_ALLOWLIST}"
      "-DLANGUAGE_ABI_ALLOWLIST=${LANGUAGE_ABI_ALLOWLIST}"
      "-DCXX=${CXX}"
      "-DNM=${NM}"
      "-DREADELF=${READELF}"
      "-DSTRIP=${STRIP}"
      "-DAR=${AR}"
      -P "${SOURCE_DIR}/cmake/dependency/RunDependencyEvidence.cmake"
    RESULT_VARIABLE _audit_result
    OUTPUT_VARIABLE _audit_stdout
    ERROR_VARIABLE _audit_stderr)
  if(NOT _audit_result EQUAL 0)
    message(FATAL_ERROR
      "Installed ${_consumer} strict artifact audit failed:\n"
      "${_audit_stdout}${_audit_stderr}")
  endif()
endforeach()

set(_planned_runtime_target ogi_installed_planned_runtime)
_ogi_find_installed_object("${_planned_runtime_target}" planned_runtime
  _planned_runtime_object)
execute_process(
  COMMAND "${CMAKE_COMMAND}"
    "-DCOMPONENT=installed-planned-runtime"
    "-DOBJECT=${_planned_runtime_object}"
    "-DBINARY=${_full_build}/${_planned_runtime_target}"
    "-DMAP=${_full_build}/${_planned_runtime_target}.map"
    "-DLINK_COMMAND=${_full_build}/CMakeFiles/${_planned_runtime_target}.dir/link.txt"
    "-DLINK_WORKING_DIR=${_full_build}"
    "-DOUTPUT_ROOT=${_installed_evidence_root}"
    "-DPLATFORM_ID=${PLATFORM_ID}"
    "-DSYMBOL_ALLOWLIST=${SYMBOL_ALLOWLIST}"
    "-DLINK_INPUT_ALLOWLIST=${LINK_INPUT_ALLOWLIST}"
    "-DLANGUAGE_ABI_ALLOWLIST=${LANGUAGE_ABI_ALLOWLIST}"
    "-DCXX=${CXX}"
    "-DNM=${NM}"
    "-DREADELF=${READELF}"
    "-DSTRIP=${STRIP}"
    "-DAR=${AR}"
    -P "${SOURCE_DIR}/cmake/dependency/RunDependencyEvidence.cmake"
  RESULT_VARIABLE _planned_runtime_audit_result
  OUTPUT_VARIABLE _planned_runtime_audit_stdout
  ERROR_VARIABLE _planned_runtime_audit_stderr)
if(NOT _planned_runtime_audit_result EQUAL 0)
  message(FATAL_ERROR
    "Installed planned-runtime strict artifact audit failed:\n"
    "${_planned_runtime_audit_stdout}${_planned_runtime_audit_stderr}")
endif()

set(_strict_target ogi_installed_strict_new_surface)
_ogi_find_installed_object("${_strict_target}" strict_new_surface
  _strict_object)
execute_process(
  COMMAND "${CMAKE_COMMAND}"
    "-DCOMPONENT=installed-strict-new-surface"
    "-DOBJECT=${_strict_object}"
    "-DBINARY=${_full_build}/${_strict_target}"
    "-DMAP=${_full_build}/${_strict_target}.map"
    "-DLINK_COMMAND=${_full_build}/CMakeFiles/${_strict_target}.dir/link.txt"
    "-DLINK_WORKING_DIR=${_full_build}"
    "-DOUTPUT_ROOT=${_installed_evidence_root}"
    "-DPLATFORM_ID=${PLATFORM_ID}"
    "-DSYMBOL_ALLOWLIST=${SYMBOL_ALLOWLIST}"
    "-DLINK_INPUT_ALLOWLIST=${LINK_INPUT_ALLOWLIST}"
    "-DLANGUAGE_ABI_ALLOWLIST=${LANGUAGE_ABI_ALLOWLIST}"
    "-DCXX=${CXX}"
    "-DNM=${NM}"
    "-DREADELF=${READELF}"
    "-DSTRIP=${STRIP}"
    "-DAR=${AR}"
    -P "${SOURCE_DIR}/cmake/dependency/RunDependencyEvidence.cmake"
  RESULT_VARIABLE _strict_audit_result
  OUTPUT_VARIABLE _strict_audit_stdout
  ERROR_VARIABLE _strict_audit_stderr)
if(NOT _strict_audit_result EQUAL 0)
  message(FATAL_ERROR
    "Installed strict-new-surface artifact audit failed:\n"
    "${_strict_audit_stdout}${_strict_audit_stderr}")
endif()

set(_forbidden_origins
  "${SOURCE_DIR}/common/include"
  "${SOURCE_DIR}/cppmagic/include"
  "${PROJECT_BINARY_DIR}/generated/include"
  "${_package_build}/generated/include"
  "${_stage}")
foreach(_origin IN LISTS _forbidden_origins)
  string(FIND "${_core_properties}${_full_properties}" "${_origin}"
    _origin_position)
  if(NOT _origin_position EQUAL -1)
    message(FATAL_ERROR
      "Installed target properties retain forbidden origin '${_origin}'")
  endif()
endforeach()

set(_expected_package_dir
  "${_relocated}/${_custom_libdir}/cmake/Ogi")
foreach(_cache IN ITEMS
    "${_core_build}/CMakeCache.txt"
    "${_default_consumer_build}/CMakeCache.txt"
    "${_full_build}/CMakeCache.txt")
  file(READ "${_cache}" _cache_text)
  if(NOT _cache_text MATCHES
     "Ogi_DIR:PATH=${_expected_package_dir}")
    message(FATAL_ERROR
      "Consumer did not select the relocated package: ${_cache}")
  endif()
endforeach()

execute_process(
  COMMAND "${CMAKE_COMMAND}"
          -S "${_consumer_source}/installed" -B "${_version_build}"
          ${_common_configure_args}
          -DOGI_CORE_ONLY=ON
          -DOGI_FIND_VERSION=0.2
          -DCMAKE_DISABLE_FIND_PACKAGE_Threads=TRUE
  RESULT_VARIABLE _version_result
  OUTPUT_VARIABLE _version_stdout
  ERROR_VARIABLE _version_stderr)
if(_version_result EQUAL 0)
  message(FATAL_ERROR
    "Pre-1.0 package incorrectly accepted incompatible requested version 0.2")
endif()
file(WRITE "${_work}/incompatible-version.diagnostic.txt"
  "${_version_stdout}${_version_stderr}")

file(GLOB_RECURSE _installed_files RELATIVE "${_relocated}"
  LIST_DIRECTORIES FALSE "${_relocated}/*")
list(SORT _installed_files)
string(REPLACE ";" "\n" _installed_manifest "${_installed_files}")
file(WRITE "${_work}/install-manifest.txt" "${_installed_manifest}\n")
set(_expected_manifest_file
  "${SOURCE_DIR}/cmake/release/expected-install-manifest.txt")
if(NOT EXISTS "${_expected_manifest_file}")
  message(FATAL_ERROR
    "Closed install manifest is missing: ${_expected_manifest_file}")
endif()
file(STRINGS "${_expected_manifest_file}" _expected_installed_files)
list(FILTER _expected_installed_files EXCLUDE REGEX "^[ \t]*(#|$)")
list(SORT _expected_installed_files)
if(NOT _installed_files STREQUAL _expected_installed_files)
  string(REPLACE ";" "\n" _expected_manifest "${_expected_installed_files}")
  file(WRITE "${_work}/expected-install-manifest.txt"
    "${_expected_manifest}\n")
  message(FATAL_ERROR
    "Installed files do not exactly match the closed manifest; compare "
    "${_work}/install-manifest.txt and "
    "${_work}/expected-install-manifest.txt")
endif()
if(_installed_manifest MATCHES
   "ogi_common_bench_alloc_baselines|bench_alloc_baselines_std")
  message(FATAL_ERROR "Hosted benchmark baseline leaked into the install")
endif()
foreach(_required_file IN ITEMS
    "${_custom_includedir}/ogi/config.hpp"
    "${_custom_libdir}/cmake/Ogi/OgiConfig.cmake"
    "${_custom_libdir}/cmake/Ogi/OgiConfigVersion.cmake"
    "${_custom_libdir}/cmake/Ogi/OgiCoreTargets.cmake"
    "${_custom_libdir}/cmake/Ogi/OgiSystemTargets.cmake")
  if(NOT _required_file IN_LIST _installed_files)
    message(FATAL_ERROR "Install manifest lacks ${_required_file}")
  endif()
endforeach()

set(_package_text "")
foreach(_package_file IN LISTS _installed_files)
  file(READ "${_relocated}/${_package_file}" _package_file_text)
  string(APPEND _package_text "${_package_file_text}")
endforeach()
foreach(_origin IN LISTS _forbidden_origins)
  string(FIND "${_package_text}" "${_origin}" _package_origin_position)
  if(NOT _package_origin_position EQUAL -1)
    message(FATAL_ERROR
      "Installed package embeds forbidden origin '${_origin}'")
  endif()
endforeach()

set(_binary_evidence "component\tneeded-and-path-evidence\n")
execute_process(
  COMMAND "${READELF}" -d
          "${_default_consumer_build}/ogi_installed_common"
  RESULT_VARIABLE _default_readelf_result
  OUTPUT_VARIABLE _default_readelf_output
  ERROR_VARIABLE _default_readelf_error)
if(NOT _default_readelf_result EQUAL 0 OR
   _default_readelf_output MATCHES "\\((RPATH|RUNPATH)\\)")
  message(FATAL_ERROR
    "Default installed common consumer has invalid dynamic metadata: "
    "${_default_readelf_error}")
endif()
string(REPLACE "\n" " " _default_readelf_one_line
  "${_default_readelf_output}")
string(APPEND _binary_evidence
  "default-common\t${_default_readelf_one_line}\n")
foreach(_consumer IN ITEMS
    cppmagic core threading executor coroutine reactor common
    strict_new_surface planned_runtime)
  set(_binary "${_full_build}/ogi_installed_${_consumer}")
  execute_process(
    COMMAND "${READELF}" -d "${_binary}"
    RESULT_VARIABLE _readelf_result
    OUTPUT_VARIABLE _readelf_output
    ERROR_VARIABLE _readelf_error)
  if(NOT _readelf_result EQUAL 0)
    message(FATAL_ERROR
      "readelf failed for installed ${_consumer}: ${_readelf_error}")
  endif()
  if(_readelf_output MATCHES "\\((RPATH|RUNPATH)\\)")
    message(FATAL_ERROR
      "Installed ${_consumer} has unintended RPATH/RUNPATH")
  endif()
  string(REPLACE "\n" " " _readelf_one_line "${_readelf_output}")
  string(APPEND _binary_evidence
    "${_consumer}\t${_readelf_one_line}\n")
endforeach()
execute_process(
  COMMAND "${READELF}" -d
          "${_full_build}/ogi_installed_hosted_compat"
  RESULT_VARIABLE _hosted_readelf_result
  OUTPUT_VARIABLE _hosted_readelf_output
  ERROR_VARIABLE _hosted_readelf_error)
if(NOT _hosted_readelf_result EQUAL 0 OR
   _hosted_readelf_output MATCHES "\\((RPATH|RUNPATH)\\)" OR
   NOT _hosted_readelf_output MATCHES
       "Shared library: \\[libstdc\\+\\+\\.so")
  message(FATAL_ERROR
    "Installed hosted compatibility artifact is not isolated as expected: "
    "${_hosted_readelf_error}")
endif()
string(REPLACE "\n" " " _hosted_readelf_one_line
  "${_hosted_readelf_output}")
string(APPEND _binary_evidence
  "hosted-compat\t${_hosted_readelf_one_line}\n")
file(WRITE "${_work}/packaged-binaries.tsv" "${_binary_evidence}")
file(WRITE "${_work}/consumer-compile-commands.json"
  "${_full_compile_commands}")
file(WRITE "${_work}/consumer-target-properties.txt"
  "${_full_properties}")

list(LENGTH _installed_files _installed_count)
file(WRITE "${_work}/summary.json"
  "{\n"
  "  \"schema\": 2,\n"
  "  \"relocated_prefix\": \"${_relocated}\",\n"
  "  \"custom_package_root\": \"${_package_root}\",\n"
  "  \"installed_files\": ${_installed_count},\n"
  "  \"core_threads_disabled\": true,\n"
  "  \"threading_requires_threads\": true,\n"
  "  \"package_registry_unavailable\": true,\n"
  "  \"incompatible_minor_rejected\": true,\n"
  "  \"strict_audited_consumers\": 9,\n"
  "  \"planned_runtime_sealed_backing_hooks\": true,\n"
  "  \"hosted_compatibility_consumers\": 1,\n"
  "  \"rpath_free_consumers\": 11\n"
  "}\n")

message(STATUS
  "Relocated package passed nine hard strict audits plus isolated hosted compatibility")
