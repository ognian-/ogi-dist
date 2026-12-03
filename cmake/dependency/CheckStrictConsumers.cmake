cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS SOURCE_DIR BINARY_DIR CXX GENERATED_INCLUDE)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "CheckStrictConsumers.cmake requires ${_required}")
  endif()
endforeach()

set(_probe_dir "${BINARY_DIR}/strict-consumer-probes")
file(REMOVE_RECURSE "${_probe_dir}")
file(MAKE_DIRECTORY "${_probe_dir}")

set(_flags
  -std=c++26 -freflection -nostdinc++ -fno-exceptions -fno-rtti -pthread
  -DOGI_STRICT_RUNTIME=1 -D_GNU_SOURCE
  "-I${SOURCE_DIR}/cppmagic/include"
  "-I${SOURCE_DIR}/common/include"
  "-I${SOURCE_DIR}/common/test"
  "-I${GENERATED_INCLUDE}")

set(_components
  cppmagic core threading coroutine executor reactor structured common)
foreach(_component IN LISTS _components)
  execute_process(
    COMMAND "${CXX}" ${_flags}
            -c "${SOURCE_DIR}/cmake/dependency/consumers/${_component}.cpp"
            -o "${_probe_dir}/${_component}.o"
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _stdout
    ERROR_VARIABLE _stderr)
  if(NOT _result EQUAL 0)
    message(FATAL_ERROR
      "New strict ${_component} representative failed:\n${_stdout}${_stderr}")
  endif()
endforeach()

list(LENGTH _components _component_count)
execute_process(
  COMMAND "${CXX}" ${_flags}
          -c "${SOURCE_DIR}/common/test/test_container_planning.cpp"
          -o "${_probe_dir}/container_planning.o"
  RESULT_VARIABLE _phase14_result
  OUTPUT_VARIABLE _phase14_stdout
  ERROR_VARIABLE _phase14_stderr)
if(NOT _phase14_result EQUAL 0)
  message(FATAL_ERROR
    "Phase 14 strict container-planning representative failed:\n"
    "${_phase14_stdout}${_phase14_stderr}")
endif()
execute_process(
  COMMAND "${CXX}" ${_flags}
          -fsyntax-only "${SOURCE_DIR}/common/test/test_timer.cpp"
  RESULT_VARIABLE _phase16_result
  OUTPUT_VARIABLE _phase16_stdout
  ERROR_VARIABLE _phase16_stderr)
if(NOT _phase16_result EQUAL 0)
  message(FATAL_ERROR
    "Phase 16 strict timer representative failed:\n"
    "${_phase16_stdout}${_phase16_stderr}")
endif()
execute_process(
  COMMAND "${CXX}" ${_flags}
          -fsyntax-only "${SOURCE_DIR}/common/test/test_socket_io.cpp"
  RESULT_VARIABLE _phase17_result
  OUTPUT_VARIABLE _phase17_stdout
  ERROR_VARIABLE _phase17_stderr)
if(NOT _phase17_result EQUAL 0)
  message(FATAL_ERROR
    "Phase 17 strict socket-I/O representative failed:\n"
    "${_phase17_stdout}${_phase17_stderr}")
endif()
math(EXPR _source_count "${_component_count} + 3")
file(WRITE "${_probe_dir}/summary.json"
  "{\n"
  "  \"schema\": 1,\n"
  "  \"strict_sources\": ${_source_count},\n"
  "  \"failures\": 0\n"
  "}\n")
message(STATUS
  "All ${_source_count} representative sources compile under the strict flags")
