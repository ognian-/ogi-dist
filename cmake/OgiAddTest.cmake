include_guard(GLOBAL)

function(ogi_test_command out_var target)
  set(_ogi_test_command "$<TARGET_FILE:${target}>")
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND OGI_SANITIZER_EFFECTIVE MATCHES "^(asan|tsan)$")
    set(_ogi_test_command
      "${CMAKE_COMMAND}"
      "-E"
      "env"
      "OGI_SANITIZER_EFFECTIVE=${OGI_SANITIZER_EFFECTIVE}"
      "/bin/sh"
      "${PROJECT_SOURCE_DIR}/cmake/run-linux-sanitizer-test.sh"
      "$<TARGET_FILE:${target}>")
  endif()
  set(${out_var} ${_ogi_test_command} PARENT_SCOPE)
endfunction()

function(ogi_add_test_executable suite target source library)
  if(ARGC GREATER 4)
    set(_ogi_test_name "${ARGV4}")
  else()
    get_filename_component(_ogi_test_stem "${source}" NAME_WE)
    set(_ogi_test_name "${suite}.${_ogi_test_stem}")
  endif()

  add_executable(${target} ${source})
  target_link_libraries(${target} PRIVATE ${library} ogi_test_options)
  target_compile_definitions(${target} PRIVATE OGI_SRCROOT="${PROJECT_SOURCE_DIR}")
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/test")

  ogi_test_command(_ogi_test_command ${target})
  add_test(NAME ${_ogi_test_name} COMMAND ${_ogi_test_command})
  set_tests_properties(${_ogi_test_name} PROPERTIES
    LABELS ${suite}
    TIMEOUT 120
  )
endfunction()
