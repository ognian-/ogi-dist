include_guard(GLOBAL)

set(OGI_SANITIZER "none" CACHE STRING
  "Sanitizer for libogi test executables: none, asan, tsan, or ubsan")
set_property(CACHE OGI_SANITIZER PROPERTY STRINGS
  "none" "asan" "tsan" "ubsan")

string(TOLOWER "${OGI_SANITIZER}" _ogi_sanitizer)
if(_ogi_sanitizer STREQUAL "")
  set(_ogi_sanitizer "none")
endif()

if(NOT _ogi_sanitizer MATCHES "^(none|asan|tsan|ubsan)$")
  message(FATAL_ERROR
    "Unsupported OGI_SANITIZER='${OGI_SANITIZER}'. "
    "Expected one of: none, asan, tsan, ubsan.")
endif()

set(OGI_SANITIZER_EFFECTIVE "${_ogi_sanitizer}" CACHE INTERNAL "Normalized libogi sanitizer selection")

add_library(ogi_test_options INTERFACE)

if(NOT OGI_STRICT_RUNTIME)
  target_link_libraries(ogi_test_options INTERFACE ogi::hosted)
endif()

if(_ogi_sanitizer STREQUAL "asan")
  target_compile_options(ogi_test_options INTERFACE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fsanitize=address>
  )
  target_link_options(ogi_test_options INTERFACE
    $<$<LINK_LANG_AND_ID:CXX,GNU>:-fsanitize=address>
  )
  message(STATUS "libogi sanitizer: address")
elseif(_ogi_sanitizer STREQUAL "tsan")
  target_compile_options(ogi_test_options INTERFACE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fsanitize=thread>
  )
  target_link_options(ogi_test_options INTERFACE
    $<$<LINK_LANG_AND_ID:CXX,GNU>:-fsanitize=thread>
  )
  message(STATUS "libogi sanitizer: thread")
elseif(_ogi_sanitizer STREQUAL "ubsan")
  target_compile_options(ogi_test_options INTERFACE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fsanitize=undefined>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-sanitize-recover=undefined>
  )
  target_link_options(ogi_test_options INTERFACE
    $<$<LINK_LANG_AND_ID:CXX,GNU>:-fsanitize=undefined>
    $<$<LINK_LANG_AND_ID:CXX,GNU>:-fno-sanitize-recover=undefined>
  )
  message(STATUS "libogi sanitizer: undefined behavior")
else()
  message(STATUS "libogi sanitizer: none")
endif()

unset(_ogi_sanitizer)
