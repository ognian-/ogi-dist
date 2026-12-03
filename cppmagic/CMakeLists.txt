add_library(ogi_cppmagic INTERFACE)
add_library(ogi::cppmagic ALIAS ogi_cppmagic)

set_target_properties(ogi_cppmagic PROPERTIES
  EXPORT_NAME cppmagic
  EXPORT_NO_SYSTEM TRUE
)

target_compile_features(ogi_cppmagic INTERFACE cxx_std_26)

target_compile_options(ogi_cppmagic INTERFACE
  $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-freflection>
  $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-nostdinc++>
)

if(OGI_STRICT_RUNTIME)
  target_link_libraries(ogi_cppmagic INTERFACE ogi::strict)
endif()

target_include_directories(ogi_cppmagic INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

if(BUILD_TESTING AND NOT OGI_STRICT_RUNTIME)
  ogi_add_test_executable(cppmagic ogi_cppmagic_test_atomic test/test_atomic.cpp ogi::cppmagic)
  ogi_add_test_executable(cppmagic ogi_cppmagic_test_bit test/test_bit.cpp ogi::cppmagic)
  ogi_add_test_executable(cppmagic ogi_cppmagic_test_coroutine test/test_coroutine.cpp ogi::cppmagic)
  ogi_add_test_executable(cppmagic ogi_cppmagic_test_type_traits test/test_type_traits.cpp ogi::cppmagic)
endif()
