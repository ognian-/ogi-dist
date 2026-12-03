cmake_minimum_required(VERSION 3.31)

project(OgiInstalledConsumers LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(OGI_FIND_VERSION "0.1" CACHE STRING "Ogi package version requested by probe")

if(OGI_CORE_ONLY)
  find_package(Ogi ${OGI_FIND_VERSION} REQUIRED COMPONENTS
    cppmagic core strict)
  add_executable(ogi_installed_core
    "${CMAKE_CURRENT_LIST_DIR}/../consumers/main.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/../consumers/core.cpp")
  target_compile_definitions(ogi_installed_core PRIVATE
    OGI_DEPENDENCY_PROBE=ogi_dependency_core_probe)
  target_link_libraries(ogi_installed_core PRIVATE ogi::core ogi::strict)
  target_link_options(ogi_installed_core PRIVATE
    "LINKER:-Map,${CMAKE_CURRENT_BINARY_DIR}/ogi_installed_core.map,--cref")
  set(_ogi_core_property_rows
    "core.includes=$<TARGET_PROPERTY:ogi::core,INTERFACE_INCLUDE_DIRECTORIES>\n")
  string(APPEND _ogi_core_property_rows
    "core.links=$<TARGET_PROPERTY:ogi::core,INTERFACE_LINK_LIBRARIES>\n"
    "core.options=$<TARGET_PROPERTY:ogi::core,INTERFACE_COMPILE_OPTIONS>\n")
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/target-properties.txt"
    CONTENT "${_ogi_core_property_rows}")
  return()
endif()

if(OGI_DEFAULT_ONLY)
  find_package(Ogi ${OGI_FIND_VERSION} REQUIRED)
  add_executable(ogi_installed_common
    "${CMAKE_CURRENT_LIST_DIR}/../consumers/main.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/../consumers/common.cpp")
  target_compile_definitions(ogi_installed_common PRIVATE
    OGI_DEPENDENCY_PROBE=ogi_dependency_common_probe)
  target_link_libraries(ogi_installed_common PRIVATE ogi::common)
  return()
endif()

if(OGI_THREADING_ONLY)
  find_package(Ogi ${OGI_FIND_VERSION} REQUIRED COMPONENTS threading)
  add_executable(ogi_installed_threading
    "${CMAKE_CURRENT_LIST_DIR}/../consumers/main.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/../consumers/threading.cpp")
  target_compile_definitions(ogi_installed_threading PRIVATE
    OGI_DEPENDENCY_PROBE=ogi_dependency_threading_probe)
  target_link_libraries(ogi_installed_threading PRIVATE ogi::threading)
  return()
endif()

find_package(Ogi ${OGI_FIND_VERSION} REQUIRED COMPONENTS
  cppmagic core strict hosted threading executor coroutine reactor common)

if(NOT DEFINED OGI_INSTALLED_EXAMPLE OR
   NOT EXISTS "${OGI_INSTALLED_EXAMPLE}")
  message(FATAL_ERROR
    "OGI_INSTALLED_EXAMPLE must name the installed planned_runtime.cpp")
endif()

function(ogi_add_installed_consumer name component)
  add_executable("ogi_installed_${name}"
    "${CMAKE_CURRENT_LIST_DIR}/../consumers/main.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/../consumers/${name}.cpp")
  target_compile_definitions("ogi_installed_${name}" PRIVATE
    "OGI_DEPENDENCY_PROBE=ogi_dependency_${name}_probe")
  target_link_libraries("ogi_installed_${name}" PRIVATE
    "ogi::${component}" ogi::strict)
  target_link_options("ogi_installed_${name}" PRIVATE
    "LINKER:-Map,${CMAKE_CURRENT_BINARY_DIR}/ogi_installed_${name}.map,--cref")
endfunction()

ogi_add_installed_consumer(cppmagic cppmagic)
ogi_add_installed_consumer(core core)
ogi_add_installed_consumer(threading threading)
ogi_add_installed_consumer(executor executor)
ogi_add_installed_consumer(coroutine coroutine)
ogi_add_installed_consumer(reactor reactor)
ogi_add_installed_consumer(common common)

add_executable(ogi_installed_strict_new_surface
  "${CMAKE_CURRENT_LIST_DIR}/../consumers/strict_new_surface.cpp")
target_link_libraries(ogi_installed_strict_new_surface PRIVATE
  ogi::core ogi::strict)
target_link_options(ogi_installed_strict_new_surface PRIVATE
  "LINKER:-Map,${CMAKE_CURRENT_BINARY_DIR}/ogi_installed_strict_new_surface.map,--cref")

add_executable(ogi_installed_hosted_compat
  "${CMAKE_CURRENT_LIST_DIR}/../consumers/hosted.cpp")
target_link_libraries(ogi_installed_hosted_compat PRIVATE
  ogi::coroutine ogi::hosted)

add_executable(ogi_installed_planned_runtime "${OGI_INSTALLED_EXAMPLE}")
target_link_libraries(ogi_installed_planned_runtime PRIVATE
  ogi::common ogi::strict)
target_compile_definitions(ogi_installed_planned_runtime PRIVATE
  OGI_RUNTIME_TEST_HOOKS=1)
target_link_options(ogi_installed_planned_runtime PRIVATE
  "LINKER:-Map,${CMAKE_CURRENT_BINARY_DIR}/ogi_installed_planned_runtime.map,--cref")

set(_ogi_property_rows "")
foreach(_ogi_target IN ITEMS
    cppmagic core strict hosted threading executor coroutine reactor common)
  string(APPEND _ogi_property_rows
    "${_ogi_target}.includes=$<TARGET_PROPERTY:ogi::${_ogi_target},INTERFACE_INCLUDE_DIRECTORIES>\n"
    "${_ogi_target}.links=$<TARGET_PROPERTY:ogi::${_ogi_target},INTERFACE_LINK_LIBRARIES>\n"
    "${_ogi_target}.options=$<TARGET_PROPERTY:ogi::${_ogi_target},INTERFACE_COMPILE_OPTIONS>\n"
    "${_ogi_target}.definitions=$<TARGET_PROPERTY:ogi::${_ogi_target},INTERFACE_COMPILE_DEFINITIONS>\n")
endforeach()
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/target-properties.txt"
  CONTENT "${_ogi_property_rows}")
