# Native qualification lanes require a provisioned workflow and evidence lock.
if(EXISTS "${PROJECT_SOURCE_DIR}/cmake/native-matrix.tsv" AND
   EXISTS "${PROJECT_SOURCE_DIR}/.github/workflows/native.yml" AND
   EXISTS "${PROJECT_SOURCE_DIR}/cmake/release/toolchain-lock.tsv")
  add_test(NAME dependency.native.matrix
    COMMAND "${PROJECT_SOURCE_DIR}/cmake/validate-native-matrix.sh"
      "${PROJECT_SOURCE_DIR}")
  set_tests_properties(dependency.native.matrix PROPERTIES
    LABELS "dependency;native;matrix"
    TIMEOUT 30)
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/cmake/release/toolchain-lock.tsv")
  add_test(NAME dependency.release.toolchain_lock
    COMMAND "${CMAKE_COMMAND}"
      "-DLOCK_FILE=${PROJECT_SOURCE_DIR}/cmake/release/toolchain-lock.tsv"
      "-DSOURCE_ROOT=${PROJECT_SOURCE_DIR}"
      -P "${PROJECT_SOURCE_DIR}/cmake/release/CheckToolchainLock.cmake")
  set_tests_properties(dependency.release.toolchain_lock PROPERTIES
    LABELS "dependency;release;provenance"
    TIMEOUT 30)
endif()
add_test(NAME dependency.release.third_party_provenance
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_ROOT=${PROJECT_SOURCE_DIR}"
    -P "${PROJECT_SOURCE_DIR}/cmake/release/CheckThirdPartyProvenance.cmake")
set_tests_properties(dependency.release.third_party_provenance PROPERTIES
  LABELS "dependency;release;provenance"
  TIMEOUT 30)

# Strict dependency evidence deliberately remains an unsanitized proof.  A
# sanitizer runtime brings its own hosted link dependencies, so combining the
# profiles could never qualify the strict boundary.
if(OGI_STRICT_RUNTIME AND
   NOT OGI_SANITIZER_EFFECTIVE STREQUAL "none")
  message(FATAL_ERROR
    "OGI_STRICT_RUNTIME cannot be combined with OGI_SANITIZER='${OGI_SANITIZER_EFFECTIVE}'; strict dependency evidence must be unsanitized")
endif()

set(OGI_DEPENDENCY_EVIDENCE_DIR
  "${CMAKE_CURRENT_BINARY_DIR}/evidence" CACHE INTERNAL
  "Machine-readable source and binary dependency evidence")

set(_ogi_dependency_components
  cppmagic core threading executor coroutine reactor common)

string(TOLOWER "${CMAKE_SYSTEM_NAME}" _ogi_policy_system)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_ogi_policy_platform "${_ogi_policy_system}-${OGI_LINUX_LIBC}")
else()
  set(_ogi_policy_platform "${_ogi_policy_system}")
endif()
set(_ogi_symbol_allowlist
  "${CMAKE_CURRENT_SOURCE_DIR}/strict-symbol-allowlist-${_ogi_policy_platform}.tsv")
set(_ogi_link_allowlist
  "${CMAKE_CURRENT_SOURCE_DIR}/strict-link-input-allowlist-${_ogi_policy_platform}.tsv")
set(_ogi_language_abi_allowlist
  "${CMAKE_CURRENT_SOURCE_DIR}/strict-language-abi-allowlist.tsv")

function(ogi_add_dependency_consumer name component)
  set(_object "ogi_dependency_${name}_object")
  set(_archive "ogi_dependency_${name}_archive")
  set(_binary "ogi_dependency_${name}")
  set(_map "${OGI_DEPENDENCY_EVIDENCE_DIR}/${name}/${name}.map")
  file(MAKE_DIRECTORY "${OGI_DEPENDENCY_EVIDENCE_DIR}/${name}")

  add_library(${_object} OBJECT "consumers/${name}.cpp")
  target_link_libraries(${_object} PRIVATE "ogi::${component}" ogi::strict)

  add_library(${_archive} STATIC $<TARGET_OBJECTS:${_object}>)
  target_link_libraries(${_archive} PUBLIC "ogi::${component}" ogi::strict)

  add_executable(${_binary} consumers/main.cpp)
  target_compile_definitions(${_binary} PRIVATE
    "OGI_DEPENDENCY_PROBE=ogi_dependency_${name}_probe")
  target_link_libraries(${_binary} PRIVATE ${_archive})
  target_link_options(${_binary} PRIVATE
    "LINKER:-Map,${_map},--cref")

  add_test(NAME "dependency.consumer.${name}" COMMAND ${_binary})
  set_tests_properties("dependency.consumer.${name}" PROPERTIES
    LABELS "dependency;consumer"
    TIMEOUT 120)

  add_test(NAME "dependency.evidence.${name}"
    COMMAND "${CMAKE_COMMAND}"
      "-DCOMPONENT=${name}"
      "-DOBJECT=$<TARGET_OBJECTS:${_object}>"
      "-DSUPPORT_OBJECT=${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/${_binary}.dir/consumers/main.cpp.o"
      "-DARCHIVE=$<TARGET_FILE:${_archive}>"
      "-DBINARY=$<TARGET_FILE:${_binary}>"
      "-DMAP=${_map}"
      "-DLINK_COMMAND=${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/${_binary}.dir/link.txt"
      "-DLINK_WORKING_DIR=${CMAKE_CURRENT_BINARY_DIR}"
      "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/consumers/${name}.cpp"
      "-DCOMPILE_COMMANDS=${PROJECT_BINARY_DIR}/compile_commands.json"
      "-DPROPERTIES=${OGI_DEPENDENCY_EVIDENCE_DIR}/source-target-properties.txt"
      "-DOUTPUT_ROOT=${OGI_DEPENDENCY_EVIDENCE_DIR}"
      "-DPLATFORM_ID=${_ogi_policy_platform}"
      "-DSYMBOL_ALLOWLIST=${_ogi_symbol_allowlist}"
      "-DLINK_INPUT_ALLOWLIST=${_ogi_link_allowlist}"
      "-DLANGUAGE_ABI_ALLOWLIST=${_ogi_language_abi_allowlist}"
      "-DCXX=${CMAKE_CXX_COMPILER}"
      "-DNM=${CMAKE_NM}"
      "-DREADELF=${CMAKE_READELF}"
      "-DSTRIP=${CMAKE_STRIP}"
      "-DAR=${CMAKE_AR}"
      "-DCPP_INCLUDE=${PROJECT_SOURCE_DIR}/cppmagic/include"
      "-DCOMMON_INCLUDE=${PROJECT_SOURCE_DIR}/common/include"
      "-DGENERATED_INCLUDE=${OGI_GENERATED_INCLUDE_DIR}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/RunDependencyEvidence.cmake")
  set_tests_properties("dependency.evidence.${name}" PROPERTIES
    LABELS "dependency;evidence"
    DEPENDS "dependency.consumer.${name}"
    TIMEOUT 120)
endfunction()

# These consumers and their object/archive/link audits intentionally link the
# strict target.  Do not register their unsanitized binaries as sanitizer-lane
# evidence.  The header, source, compatibility, package, and inventory checks
# below remain registered in sanitizer profiles.
if(OGI_SANITIZER_EFFECTIVE STREQUAL "none")
  foreach(_ogi_dependency_component IN LISTS _ogi_dependency_components)
    ogi_add_dependency_consumer(
      "${_ogi_dependency_component}" "${_ogi_dependency_component}")
  endforeach()
else()
  message(STATUS
    "Strict consumer/link evidence is not registered in the '${OGI_SANITIZER_EFFECTIVE}' sanitizer profile")
endif()

if(NOT OGI_STRICT_RUNTIME)
  add_executable(ogi_dependency_hosted_compat consumers/hosted.cpp)
  target_link_libraries(ogi_dependency_hosted_compat PRIVATE
    ogi::coroutine ogi::hosted ogi_test_options)
  ogi_test_command(_ogi_dependency_hosted_command
    ogi_dependency_hosted_compat)
  add_test(NAME dependency.hosted.compatibility
    COMMAND ${_ogi_dependency_hosted_command})
  set_tests_properties(dependency.hosted.compatibility PROPERTIES
    LABELS "dependency;hosted;compatibility"
    TIMEOUT 120)
  unset(_ogi_dependency_hosted_command)
endif()

set(_ogi_source_property_rows "")
foreach(_ogi_target IN ITEMS
    cppmagic core strict hosted threading executor coroutine reactor common)
  string(APPEND _ogi_source_property_rows
    "${_ogi_target}.includes=$<TARGET_PROPERTY:ogi::${_ogi_target},INTERFACE_INCLUDE_DIRECTORIES>\n"
    "${_ogi_target}.links=$<TARGET_PROPERTY:ogi::${_ogi_target},INTERFACE_LINK_LIBRARIES>\n"
    "${_ogi_target}.options=$<TARGET_PROPERTY:ogi::${_ogi_target},INTERFACE_COMPILE_OPTIONS>\n"
    "${_ogi_target}.definitions=$<TARGET_PROPERTY:ogi::${_ogi_target},INTERFACE_COMPILE_DEFINITIONS>\n")
endforeach()
file(GENERATE
  OUTPUT "${OGI_DEPENDENCY_EVIDENCE_DIR}/source-target-properties.txt"
  CONTENT "${_ogi_source_property_rows}")

add_test(NAME dependency.headers.standalone
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
    "-DCXX=${CMAKE_CXX_COMPILER}"
    "-DGENERATED_INCLUDE=${OGI_GENERATED_INCLUDE_DIR}"
    "-DSTRICT_WAIVERS=${CMAKE_CURRENT_SOURCE_DIR}/strict-header-waivers.txt"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckStandaloneHeaders.cmake")
set_tests_properties(dependency.headers.standalone PROPERTIES
  LABELS "dependency;headers;strict"
  TIMEOUT 600)

add_test(NAME dependency.sources.consteval_only
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DALLOWLIST=${CMAKE_CURRENT_SOURCE_DIR}/consteval-stdlib-allowlist.txt"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckProductionSources.cmake")
set_tests_properties(dependency.sources.consteval_only PROPERTIES
  LABELS "dependency;source"
  TIMEOUT 120)

add_test(NAME dependency.cppmagic.runtime_guards
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
    "-DCXX=${CMAKE_CXX_COMPILER}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckConstevalReplacements.cmake")
set_tests_properties(dependency.cppmagic.runtime_guards PROPERTIES
  LABELS "dependency;source;strict"
  TIMEOUT 120)

add_test(NAME dependency.strict.representative_sources
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
    "-DCXX=${CMAKE_CXX_COMPILER}"
    "-DGENERATED_INCLUDE=${OGI_GENERATED_INCLUDE_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckStrictConsumers.cmake")
set_tests_properties(dependency.strict.representative_sources PROPERTIES
  LABELS "dependency;consumer;strict"
  TIMEOUT 180)

add_test(NAME dependency.strict.compatibility_boundaries
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
    "-DCXX=${CMAKE_CXX_COMPILER}"
    "-DGENERATED_INCLUDE=${OGI_GENERATED_INCLUDE_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckStrictCompatibility.cmake")
set_tests_properties(dependency.strict.compatibility_boundaries PROPERTIES
  LABELS "dependency;consumer;strict;negative"
  TIMEOUT 120)

add_test(NAME dependency.strict.instantiation_manifest
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DMANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/strict-instantiation-manifest.tsv"
    "-DOUTPUT=${OGI_DEPENDENCY_EVIDENCE_DIR}/strict-instantiation-summary.json"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckStrictInstantiationManifest.cmake")
set_tests_properties(dependency.strict.instantiation_manifest PROPERTIES
  LABELS "dependency;consumer;strict;manifest"
  TIMEOUT 120)

add_test(NAME dependency.package.relocated
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DPROJECT_BINARY_DIR=${PROJECT_BINARY_DIR}"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
    "-DCXX=${CMAKE_CXX_COMPILER}"
    "-DNM=${CMAKE_NM}"
    "-DREADELF=${CMAKE_READELF}"
    "-DSTRIP=${CMAKE_STRIP}"
    "-DAR=${CMAKE_AR}"
    "-DBUILD_TYPE=${CMAKE_BUILD_TYPE}"
    "-DPLATFORM_ID=${_ogi_policy_platform}"
    "-DSYMBOL_ALLOWLIST=${_ogi_symbol_allowlist}"
    "-DLINK_INPUT_ALLOWLIST=${_ogi_link_allowlist}"
    "-DLANGUAGE_ABI_ALLOWLIST=${_ogi_language_abi_allowlist}"
    "-DINSTALL_LIBDIR=${CMAKE_INSTALL_LIBDIR}"
    "-DINSTALL_INCLUDEDIR=${CMAKE_INSTALL_INCLUDEDIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/TestInstalledPackage.cmake")
set_tests_properties(dependency.package.relocated PROPERTIES
  LABELS "dependency;package;installed"
  TIMEOUT 300)

add_test(NAME dependency.benchmark.stdlib_isolation
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
    "-DCXX=${CMAKE_CXX_COMPILER}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckBenchmarkIsolation.cmake")
set_tests_properties(dependency.benchmark.stdlib_isolation PROPERTIES
  LABELS "dependency;benchmark;package"
  TIMEOUT 180)

unset(_ogi_dependency_component)
unset(_ogi_dependency_components)
unset(_ogi_language_abi_allowlist)
unset(_ogi_link_allowlist)
unset(_ogi_policy_platform)
unset(_ogi_policy_system)
unset(_ogi_symbol_allowlist)
unset(_ogi_source_property_rows)
